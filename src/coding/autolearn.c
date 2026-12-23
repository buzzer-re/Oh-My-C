/* autolearn.c - experimental auto-learn: managed skills, `learn` / `manage_skill`, controller + capture. */
#include "autolearn.h"
#include "coding/xdnotice.h"

#include "coding/app.h"
#include "coding/goal.h"
#include "coding/guards.h"
#include "coding/memory.h"
#include "coding/persistent.h"
#include "config/settings.h"
#include "core/embed.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "text/yaml.h"
#include "tools/tools.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_MANAGED_SKILL_BYTES 64000

/* ---------- managed skills (autolearn/managed-skills.ts) ---------- */

char *autolearn_managed_dir(void) { return omc_agent_path("managed-skills"); }

bool autolearn_valid_skill_name(const char *n) {
    size_t len = n ? strlen(n) : 0;
    if (len < 1 || len > 64) return false;
    for (size_t i = 0; i < len; i++) {
        char c = n[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!(alnum || (i > 0 && c == '-'))) return false;
    }
    return true;
}

char *autolearn_sanitize_skill_name(const char *raw, char **err) {
    char *t = str_trim(raw ? raw : "");
    char *n = str_lower(t);
    free(t);
    if (!autolearn_valid_skill_name(n)) {
        free(n);
        if (err)
            *err = xasprintf("Invalid skill name \"%s\". Use lowercase letters, digits, and hyphens (1-64 chars, starting "
                             "with a letter or digit).",
                             raw ? raw : "");
        return NULL;
    }
    return n;
}

/* per-name serialization of create/update/delete (in-process) */
static pthread_mutex_t g_skill_mu = PTHREAD_MUTEX_INITIALIZER;

static int assert_root_safe(char **err) {
    char *root = autolearn_managed_dir();
    struct stat st;
    int rc = 0;
    if (lstat(root, &st) == 0 && S_ISLNK(st.st_mode)) {
        struct stat t;
        if (stat(root, &t) != 0) {
            *err = xasprintf("The managed-skills root %s is a broken symlink; refusing to write.", root);
            rc = -1;
        } else if (!S_ISDIR(t.st_mode)) {
            *err = xasprintf("The managed-skills root %s links to a non-directory; refusing to write.", root);
            rc = -1;
        }
    }
    free(root);
    return rc;
}

/* MANAGED_SKILL_PROVENANCE_KEY (omp 464e873354): where a managed skill came from; never rendered into a prompt */
#define PROVENANCE_KEY "x-omp-provenance"
#define MAX_PROVENANCE_ENTRIES 20

/* provenanceString: single-line, control-free */
static char *prov_string(const json_t *v) {
    if (!json_is_str(v)) return xstrdup("");
    sb_t b = SB_INIT;
    for (const char *p = json_sv(v); *p; p++)
        if ((unsigned char)*p >= 0x20 && *p != 0x7f) sb_putc(&b, *p);
    char *t = str_trim(sb_cstr(&b));
    sb_free(&b);
    return t;
}

/* readManagedSkillProvenance: the stored block, NULL when absent or unusable */
static json_t *read_provenance(const json_t *fm) {
    const json_t *r = json_get_obj(fm, PROVENANCE_KEY);
    const char *gen = json_get_str(r, "generator");
    char *updated = r ? prov_string(json_get(r, "updated")) : NULL;
    if (!r || !(str_eq(gen, "manage_skill") || str_eq(gen, "learn")) || !*updated) {
        free(updated);
        return NULL;
    }
    json_t *o = json_obj();
    json_set_str(o, "generator", gen);
    char *created = prov_string(json_get(r, "created"));
    if (*created) json_set_str(o, "created", created);
    free(created);
    json_set_str(o, "updated", updated);
    free(updated);
    static const char *const lists[] = {"sessions", "projects"};
    for (size_t l = 0; l < 2; l++) {
        json_t *a = json_arr();
        const json_t *e;
        json_arr_foreach(json_get_arr(r, lists[l]), i, e) {
            char *t = prov_string(e);
            if (*t) json_push_str(a, t);
            free(t);
        }
        json_set(o, lists[l], a);
    }
    return o;
}

/* appendRecent: `value` moved to the most recent end, at most MAX_PROVENANCE_ENTRIES kept */
static json_t *append_recent(const json_t *list, const char *value) {
    json_t *n = json_arr();
    const json_t *e;
    json_arr_foreach(list, i, e) if (json_is_str(e) && !str_eq(json_sv(e), value)) json_push_str(n, json_sv(e));
    if (value && *value) json_push_str(n, value);
    while (json_len(n) > MAX_PROVENANCE_ENTRIES) json_free(json_arr_remove(n, 0));
    return n;
}

/* nextProvenance: `created` survives updates; the writer's session and project move to the recent end */
static json_t *next_provenance(const char *action, const json_t *prior, const char *generator, const char *session_id,
                               const char *project) {
    char now[64];
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    snprintf(now, sizeof now, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
             tmv.tm_min, tmv.tm_sec, (int)(ts.tv_nsec / 1000000));
    json_t *o = json_obj();
    json_set_str(o, "generator", generator);
    const char *created = str_eq(action, "create") ? now : json_get_str(prior, "created");
    if (created) json_set_str(o, "created", created);
    json_set_str(o, "updated", now);
    json_set(o, "sessions", append_recent(json_get_arr(prior, "sessions"), session_id));
    json_set(o, "projects", append_recent(json_get_arr(prior, "projects"), project));
    return o;
}

static char *skill_frontmatter_ex(const char *name, const char *description, const json_t *provenance) {
    json_t *o = json_obj();
    json_set_str(o, "name", name);
    char *d = memory_neutralize(description);
    json_set_str(o, "description", d);
    free(d);
    if (provenance) json_set(o, PROVENANCE_KEY, json_clone(provenance));
    char *y = yaml_dump(o);
    json_free(o);
    size_t n = strlen(y);
    while (n && (y[n - 1] == '\n' || y[n - 1] == ' ')) n--;
    char *r = xasprintf("---\n%.*s\n---\n", (int)n, y);
    free(y);
    return r;
}

int autolearn_write_skill(const char *action, const char *raw_name, const char *raw_desc, const char *raw_body,
                          char **out_path, char **err) {
    return autolearn_write_skill_ex(action, raw_name, raw_desc, raw_body, NULL, NULL, NULL, out_path, err);
}

int autolearn_write_skill_ex(const char *action, const char *raw_name, const char *raw_desc, const char *raw_body,
                             const char *generator, const char *session_id, const char *project, char **out_path, char **err) {
    *err = NULL;
    if (out_path) *out_path = NULL;
    char *name = autolearn_sanitize_skill_name(raw_name, err);
    if (!name) return -1;
    char *desc = memory_neutralize(raw_desc ? raw_desc : "");
    char *body = str_trim(raw_body ? raw_body : "");
    int rc = -1;
    char *content = NULL, *dir = NULL, *file = NULL;
    if (!*desc) {
        *err = xasprintf("Managed skill \"%s\" needs a non-empty description.", name);
        goto out;
    }
    if (!*body) {
        *err = xasprintf("Managed skill \"%s\" needs a non-empty body.", name);
        goto out;
    }
    /* fail an oversized write before touching the filesystem; an update re-renders once the stored provenance is known */
    json_t *prov = generator ? next_provenance(action, NULL, generator, session_id, project) : NULL;
    char *fm = skill_frontmatter_ex(name, desc, prov);
    json_free(prov);
    content = xasprintf("%s\n%s\n", fm, body);
    free(fm);
    size_t bytes = strlen(content);
    if (bytes > MAX_MANAGED_SKILL_BYTES) {
        *err = xasprintf("Managed skill is %zu bytes; the limit is %d. Trim the body or description.", bytes,
                         MAX_MANAGED_SKILL_BYTES);
        goto out;
    }
    pthread_mutex_lock(&g_skill_mu);
    if (assert_root_safe(err) != 0) goto unlock;
    char *root = autolearn_managed_dir();
    dir = path_join(root, name);
    free(root);
    file = path_join(dir, "SKILL.md");
    struct stat st;
    if (lstat(dir, &st) == 0 && S_ISLNK(st.st_mode)) {
        *err = xasprintf("Managed skill \"%s\" resolves through a symlink; refusing to write outside the managed directory.", name);
        goto unlock;
    }
    if (!strcmp(action, "create")) {
        fs_mkdir_p(dir, 0755);
        int fd = open(file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
        if (fd < 0) {
            if (errno == EEXIST) *err = xasprintf("Managed skill \"%s\" already exists. Use action \"update\" to change it.", name);
            else *err = xasprintf("%s: %s", file, strerror(errno));
            goto unlock;
        }
        ssize_t w = write(fd, content, bytes);
        close(fd);
        if (w != (ssize_t)bytes) {
            *err = xasprintf("%s: short write", file);
            goto unlock;
        }
        rc = 0;
        goto unlock;
    }
    if (lstat(file, &st) != 0) {
        *err = xasprintf("Managed skill \"%s\" does not exist. Use action \"create\" to add it.", name);
        goto unlock;
    }
    if (S_ISLNK(st.st_mode)) {
        *err = xasprintf("Managed skill \"%s\" SKILL.md is a symlink; refusing to overwrite it.", name);
        goto unlock;
    }
    if (!S_ISREG(st.st_mode)) {
        *err = xasprintf("Managed skill \"%s\" SKILL.md is not a regular file; refusing to overwrite it.", name);
        goto unlock;
    }
    if (st.st_nlink > 1) {
        *err = xasprintf("Managed skill \"%s\" SKILL.md has %lu hard links; refusing to overwrite a file that may be "
                         "user-authored elsewhere.",
                         name, (unsigned long)st.st_nlink);
        goto unlock;
    }
    int fd = open(file, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP) *err = xasprintf("Managed skill \"%s\" SKILL.md is a symlink; refusing to overwrite it.", name);
        else *err = xasprintf("%s: %s", file, strerror(errno));
        goto unlock;
    }
    struct stat ost;
    if (fstat(fd, &ost) != 0 || !S_ISREG(ost.st_mode) || ost.st_nlink > 1) {
        close(fd);
        *err = xasprintf("Managed skill \"%s\" SKILL.md is not a regular file; refusing to overwrite it.", name);
        goto unlock;
    }
    if (generator) { /* carry the stored provenance forward: created date, contributing sessions and projects */
        size_t cur_len = 0;
        char *cur = fs_read(file, &cur_len);
        json_t *fmj = cur ? yaml_frontmatter(cur, cur_len, NULL, NULL) : NULL;
        json_t *prior = read_provenance(fmj);
        json_t *np = next_provenance(action, prior, generator, session_id, project);
        char *fm2 = skill_frontmatter_ex(name, desc, np);
        free(content);
        content = xasprintf("%s\n%s\n", fm2, body);
        bytes = strlen(content);
        free(fm2);
        json_free(np);
        json_free(prior);
        json_free(fmj);
        free(cur);
        if (bytes > MAX_MANAGED_SKILL_BYTES) {
            close(fd);
            *err = xasprintf("Managed skill is %zu bytes; the limit is %d. Trim the body or description.", bytes, MAX_MANAGED_SKILL_BYTES);
            goto unlock;
        }
    }
    if (ftruncate(fd, 0) != 0 || write(fd, content, bytes) != (ssize_t)bytes) {
        close(fd);
        *err = xasprintf("%s: %s", file, strerror(errno));
        goto unlock;
    }
    close(fd);
    rc = 0;
unlock:
    pthread_mutex_unlock(&g_skill_mu);
out:
    if (rc == 0 && out_path) {
        *out_path = file;
        file = NULL;
    }
    free(file);
    free(dir);
    free(content);
    free(name);
    free(desc);
    free(body);
    return rc;
}

int autolearn_delete_skill(const char *raw, char **err) {
    *err = NULL;
    char *name = autolearn_sanitize_skill_name(raw, err);
    if (!name) return -1;
    int rc = -1;
    pthread_mutex_lock(&g_skill_mu);
    if (assert_root_safe(err) == 0) {
        char *root = autolearn_managed_dir();
        char *dir = path_join(root, name);
        free(root);
        struct stat st;
        if (lstat(dir, &st) != 0) *err = xasprintf("Managed skill \"%s\" does not exist.", name);
        else if (S_ISLNK(st.st_mode))
            *err = xasprintf("Managed skill \"%s\" is a symlink; refusing to delete outside the managed directory.", name);
        else if (fs_rm_rf(dir) != 0) *err = xasprintf("%s: %s", dir, strerror(errno));
        else rc = 0;
        free(dir);
    }
    pthread_mutex_unlock(&g_skill_mu);
    free(name);
    return rc;
}

/* ---------- session skill refresh (session.refreshSkills) ---------- */

typedef struct skill_graveyard {
    discovery_t disc;
    struct skill_graveyard *next;
} graveyard_t;

struct autolearn {
    app_t *app;
    pthread_mutex_t mu;
    int tool_calls;
    bool turn_started_in_goal;
    /* private capture */
    pthread_t th;
    bool th_running, in_flight, pending;
    agent_t *capture;
    volatile sig_atomic_t stop;
};

/* swap the session's skill registry for `fresh`'s skills; the replaced list stays alive until the session ends
 * because concurrent skill:// readers may still hold pointers into it */
static void adopt_skills(app_t *a, discovery_t *fresh) {
    graveyard_t *g = xcalloc(1, sizeof *g);
    pthread_mutex_lock(&a->mu);
    g->disc.skills = a->disc.skills;
    a->disc.skills = fresh->skills;
    fresh->skills.v = NULL;
    fresh->skills.n = fresh->skills.cap = 0;
    g->next = a->skill_graveyard;
    a->skill_graveyard = g;
    pthread_mutex_unlock(&a->mu);
}

void autolearn_adopt_skills(app_t *a, discovery_t *fresh) { adopt_skills(a, fresh); }

void autolearn_free_skill_graveyard(app_t *a) {
    while (a->skill_graveyard) {
        graveyard_t *g = a->skill_graveyard;
        a->skill_graveyard = g->next;
        discovery_free(&g->disc);
        free(g);
    }
}

/* session-tools.ts reloadSkills: after a tool wrote or deleted a skill, rediscover for the registry only
 * (skill:// and /skill: resolve it at once). The system prompt keeps its list so the provider cache prefix
 * survives; autolearn_take_skill_notice tells the model instead. */
static void refresh_skills(app_t *a) {
    if (a->opts.no_skills) return;
    discovery_t fresh = {0};
    discover_all(a->cwd, &fresh, true, false, true);
    discovery_add_explicit_skills(&fresh, &a->skill_paths); /* --skill paths survive reloads (omp 64e6e6160f) */
    adopt_skills(a, &fresh);
    discovery_free(&fresh);
}

/* UNKNOWN_SKILL_REDISCOVERY_INTERVAL_MS: a typo read in a loop costs one pass per interval */
#define UNKNOWN_SKILL_REDISCOVERY_INTERVAL_MS 2000

/* rediscoverSkillsForUnknownName + #adoptNewSkills: a skill:// name no loaded skill owns (one created or installed
 * since) rediscovers, at most once per interval; the result is adopted only when the list differs. Concurrent
 * misses share one pass (the skill mutex). Returns whether the registry changed. */
bool autolearn_rediscover_skills(tool_env_t *env) {
    app_t *a = env ? env->session : NULL;
    if (!a || a->opts.no_skills) return false;
    static pthread_mutex_t pass_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&pass_mu);
    int64_t now = now_ms();
    if (now < a->next_unknown_skill_rediscovery) {
        pthread_mutex_unlock(&pass_mu);
        return false;
    }
    a->next_unknown_skill_rediscovery = now + UNKNOWN_SKILL_REDISCOVERY_INTERVAL_MS;
    discovery_t fresh = {0};
    discover_all(a->cwd, &fresh, true, false, true);
    discovery_add_explicit_skills(&fresh, &a->skill_paths);
    bool changed = !discovery_same_skills(&fresh, &a->disc);
    if (changed) adopt_skills(a, &fresh);
    discovery_free(&fresh);
    pthread_mutex_unlock(&pass_mu);
    return changed;
}

/* session-tools.ts takeSkillNotice: the hidden notice of skills the live registry has gained, changed or lost since
 * the system prompt and the notices still in context listed them. A changed description is announced again because
 * the model routes on it. Gated like the prompt's skill list: `skillful` on and an enabled tool that reads
 * skill:// (read). */
json_t *autolearn_take_skill_notice(app_t *a) {
    if (!a || !a->agent || !settings_bool("skillful", true)) return NULL;
    if (!agent_find_tool(a->agent, "read")) return NULL;
    json_t *known = json_obj(); /* name -> description */
    for (size_t i = 0; i < a->prompt_skills.skills.n; i++) {
        const skill_t *s = &a->prompt_skills.skills.v[i];
        if (!s->hide) json_set_str(known, s->name, s->description ? s->description : "");
    }
    pthread_mutex_lock(&a->agent->mu);
    json_t *m;
    json_arr_foreach(a->agent->messages, i, m) {
        if (!str_eq(json_get_str(m, "customType"), "skill-notice")) continue;
        const json_t *d = json_get_obj(m, "details");
        const json_t *ann = json_get_arr(d, "announced"), *rm = json_get_arr(d, "removed"), *x;
        if (!ann || !rm) continue;
        json_arr_foreach(ann, k, x) if (json_get_str(x, "name") && json_get_str(x, "description"))
            json_set_str(known, json_get_str(x, "name"), json_get_str(x, "description"));
        json_arr_foreach(rm, k, x) if (json_sv(x)) json_del(known, json_sv(x));
    }
    pthread_mutex_unlock(&a->agent->mu);
    json_t *added = json_arr(), *updated = json_arr(), *removed = json_arr(), *announced = json_arr();
    pthread_mutex_lock(&a->mu);
    for (int pass = 0; pass < 2; pass++) /* added before updated, like [...added, ...updated] */
        for (size_t i = 0; i < a->disc.skills.n; i++) {
            const skill_t *s = &a->disc.skills.v[i];
            if (s->hide) continue;
            const char *was = json_get_str(known, s->name);
            const char *desc = s->description ? s->description : "";
            if (pass == 0 ? was != NULL : (!was || str_eq(was, desc))) continue;
            json_t *e = json_obj();
            json_set_str(e, "name", s->name);
            json_set_str(e, "description", desc);
            json_push(announced, json_clone(e));
            json_push(pass == 0 ? added : updated, e);
        }
    const char *k;
    json_t *v;
    json_obj_foreach(known, ki, k, v) {
        bool live = false;
        for (size_t i = 0; !live && i < a->disc.skills.n; i++) live = !a->disc.skills.v[i].hide && str_eq(a->disc.skills.v[i].name, k);
        if (!live) json_push_str(removed, k);
    }
    pthread_mutex_unlock(&a->mu);
    json_free(known);
    if (!json_len(added) && !json_len(updated) && !json_len(removed)) {
        json_free(added);
        json_free(updated);
        json_free(removed);
        json_free(announced);
        return NULL;
    }
    json_t *ctx = json_obj();
    json_set(ctx, "added", added);
    json_set(ctx, "updated", updated);
    json_set(ctx, "removed", json_clone(removed));
    char *body = prompt_render("coding-agent/prompts/system/skill-notice.md", ctx);
    json_free(ctx);
    json_t *msg = msg_developer_text(body ? body : "");
    free(body);
    json_set_str(msg, "customType", "skill-notice");
    json_set_str(msg, "attribution", "agent");
    json_set_bool(msg, "display", false);
    json_t *det = json_obj();
    json_set(det, "announced", announced);
    json_set(det, "removed", removed);
    json_set(msg, "details", det);
    return msg;
}

static bool claimed_by_authored(app_t *a, const char *name) {
    for (size_t i = 0; i < a->disc.skills.n; i++)
        if (!strcmp(a->disc.skills.v[i].name, name) && !a->disc.skills.v[i].managed) return true;
    return false;
}

/* ---------- tools ---------- */

static const char *LEARN_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"memory\":{\"type\":\"string\",\"description\":\"the durable, self-contained lesson to remember (what, when, why)\"},"
    "\"context\":{\"type\":\"string\",\"description\":\"optional source context for the lesson\"},"
    "\"skill\":{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"enum\":[\"create\",\"update\"],\"type\":\"string\"},"
    "\"name\":{\"type\":\"string\",\"description\":\"kebab-case skill name\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"one-line description of when to use the skill\"},"
    "\"body\":{\"type\":\"string\",\"description\":\"the SKILL.md body in markdown (no frontmatter)\"}},"
    "\"required\":[\"action\",\"name\",\"description\",\"body\"],"
    "\"description\":\"also create or enhance a managed skill in the same call\",\"additionalProperties\":false}},"
    "\"required\":[\"memory\"],\"additionalProperties\":false}";

static const char *MANAGE_SKILL_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"enum\":[\"create\",\"update\",\"delete\"],\"type\":\"string\"},"
    "\"name\":{\"type\":\"string\",\"description\":\"kebab-case skill name\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"one-line description of when to use the skill (required for create/update)\"},"
    "\"body\":{\"type\":\"string\",\"description\":\"the SKILL.md body in markdown, no frontmatter (required for create/update)\"}},"
    "\"required\":[\"action\",\"name\"],\"additionalProperties\":false}";

static app_t *tool_app(tool_ctx_t *ctx, agent_tool_t *self) {
    tool_env_t *env = self->ud;
    return ctx && ctx->app ? ctx->app : env ? env->session : NULL;
}

static bool blank_str(const json_t *v) {
    if (!json_is_str(v)) return false;
    char *t = str_trim(json_sv(v));
    bool b = !*t;
    free(t);
    return b;
}

const json_t *autolearn_requested_skill(const json_t *skill) {
    if (!json_truthy(skill)) return NULL;
    bool all_blank = blank_str(json_get(skill, "name")) && blank_str(json_get(skill, "description")) && blank_str(json_get(skill, "body"));
    return all_blank ? NULL : skill;
}

static int learn_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    app_t *a = tool_app(ctx, self);
    const char *backend = memory_backend();
    if (str_eq(json_get_str(args, "scope"), "global") && strcmp(backend, "mnemopi") != 0) {
        tool_result_error(out, "Global memory scope is only available with the Mnemopi backend.");
        return 0;
    }
    const char *memory_message = "Lesson stored";
    if (!strcmp(backend, "local")) {
        char *msg = NULL;
        int stored = memory_save_lesson(omc_agent_dir(), a->cwd, json_get_str(args, "memory"), json_get_str(args, "context"), &msg);
        free(msg);
        if (stored <= 0) {
            tool_result_error(out, "Lesson was empty after sanitization; nothing stored.");
            return 0;
        }
    } else if (!strcmp(backend, "mnemopi")) {
        tool_result_error(out, "Mnemopi backend is not initialised for this session.");
        return 0;
    } else {
        tool_result_error(out, "Hindsight backend is not initialised for this session.");
        return 0;
    }
    const json_t *skill = autolearn_requested_skill(json_get_obj(args, "skill"));
    if (skill) {
        const char *sname = json_get_str(skill, "name");
        const char *action = json_get_str(skill, "action");
        char *safe = autolearn_sanitize_skill_name(sname, NULL);
        if (str_eq(action, "create") && safe && claimed_by_authored(a, safe)) {
            tool_result_error(out,
                              "%s. Did not create managed skill \"%s\": an authored skill of that name already exists, and "
                              "managed skills cannot override authored ones. Choose a different name.",
                              memory_message, sname);
            out->details = json_obj();
            json_set(out->details, "skill", json_null());
            json_set_bool(out->details, "shadowed", true);
            free(safe);
            return 0;
        }
        free(safe);
        char *err = NULL;
        if (autolearn_write_skill_ex(action ? action : "create", sname, json_get_str(skill, "description"),
                                     json_get_str(skill, "body"), "learn", a->agent ? a->agent->session_id : NULL, a->cwd, NULL,
                                     &err) != 0) {
            tool_result_error(out, "%s, but the managed skill could not be written: %s", memory_message, err);
            free(err);
            return 0;
        }
        refresh_skills(a);
        tool_result_textf(out, "%s. %s managed skill \"%s\".", memory_message, str_eq(action, "create") ? "Created" : "Updated", sname);
        out->details = json_obj();
        json_set_str(out->details, "skill", sname);
        json_set_str(out->details, "action", action ? action : "create"); /* an update is not labelled a create */
        return 0;
    }
    tool_result_textf(out, "%s.", memory_message);
    out->details = json_obj();
    json_set(out->details, "skill", json_null());
    return 0;
}

static int manage_skill_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    app_t *a = tool_app(ctx, self);
    const char *action = json_get_str(args, "action");
    const char *name = json_get_str(args, "name");
    char *err = NULL;
    out->details = json_obj();
    json_set_str(out->details, "action", action);
    json_set_str(out->details, "name", name);
    if (str_eq(action, "delete")) {
        if (autolearn_delete_skill(name, &err) != 0) {
            tool_result_error(out, "%s", err);
            free(err);
            return 0;
        }
        refresh_skills(a);
        tool_result_textf(out, "Deleted managed skill \"%s\".", name);
        return 0;
    }
    const char *desc = json_get_str(args, "description"), *body = json_get_str(args, "body");
    if (!desc || !body) {
        tool_result_error(out, "\"%s\" requires both \"description\" and \"body\".", action);
        return 0;
    }
    char *safe = autolearn_sanitize_skill_name(name, &err);
    if (!safe) {
        tool_result_error(out, "%s", err);
        free(err);
        return 0;
    }
    if (str_eq(action, "create") && claimed_by_authored(a, safe)) {
        tool_result_error(out,
                          "Cannot create managed skill \"%s\": an authored skill of that name already exists, and managed "
                          "skills cannot override authored ones. Choose a different name.",
                          name);
        json_set_bool(out->details, "shadowed", true);
        free(safe);
        return 0;
    }
    free(safe);
    char *path = NULL;
    if (autolearn_write_skill_ex(action, name, desc, body, "manage_skill", a->agent ? a->agent->session_id : NULL, a->cwd, &path,
                                 &err) != 0) {
        tool_result_error(out, "%s", err);
        free(err);
        return 0;
    }
    refresh_skills(a);
    char *root = autolearn_managed_dir();
    char *rel = path_relative(root, path);
    tool_result_textf(out, "%s managed skill \"%s\" (managed-skills/%s).", str_eq(action, "create") ? "Created" : "Updated", name, rel);
    free(rel);
    free(root);
    free(path);
    return 0;
}

static agent_tool_t *learn_tool_new(tool_env_t *env) {
    json_t *ctx = json_obj();
    json_set_bool(ctx, "globalScope", false); /* only the (unported) Mnemopi backend has a shared bank */
    char *desc = tool_prompt("learn", ctx);
    json_free(ctx);
    agent_tool_t *t = agent_tool_new("learn", "Learn", desc ? desc : "", schema_lit(LEARN_SCHEMA), learn_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    t->summary = xstrdup("Capture a reusable lesson to memory (and optionally a managed skill)");
    t->ud = env;
    return t;
}

static agent_tool_t *manage_skill_tool_new(tool_env_t *env) {
    /* readonly description = the raw markdown import (not rendered) */
    size_t len = 0;
    const char *raw = embed_get("prompts/coding-agent/prompts/tools/manage-skill.md", &len);
    char *desc = raw ? xstrndup(raw, len) : tool_prompt("manage-skill", NULL);
    agent_tool_t *t = agent_tool_new("manage_skill", "Manage Skill", desc ? desc : "", schema_lit(MANAGE_SKILL_SCHEMA),
                                     manage_skill_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    t->summary = xstrdup("Create, update, or delete an isolated managed skill");
    t->ud = env;
    return t;
}

void autolearn_register_tools(app_t *a, agent_t *ag) {
    if (!settings_bool("autolearn.enabled", false) || a->opts.no_memory) return; /* `memory: false` agents */
    const strvec_t *req = a->opts.tools;
    bool top = !a->opts.subagent;
    /* allowed: top-level, or an explicit tool list (tools/index.ts isToolAllowed) */
    if (!top && !req) return;
    bool want_ms = !req || strvec_contains(req, "manage_skill") || top;
    if (want_ms) agent_add_tool(ag, manage_skill_tool_new(a->env));
    const char *b = memory_backend();
    /* hindsight / mnemopi are not ported: omc treats them like "off" (no learn tool) */
    if (!strcmp(b, "local") && (!req || strvec_contains(req, "learn") || top)) agent_add_tool(ag, learn_tool_new(a->env));
}

void autolearn_reconcile(app_t *a) {
    if (!a || !a->agent || a->opts.no_tools || agent_is_running(a->agent)) return;
    agent_remove_tool(a->agent, "learn");
    agent_remove_tool(a->agent, "manage_skill");
    autolearn_register_tools(a, a->agent);
    tools_finalize(a->agent, a->opts.tools);
    memory_start(a);
    app_rebuild_system_prompt(a);
    xdnotice_sync(a, NULL);
}

char *autolearn_instructions(agent_t *ag) {
    bool ms = false, learn = false;
    for (size_t i = 0; i < ag->tools.n; i++) {
        if (!strcmp(ag->tools.v[i]->name, "manage_skill")) ms = true;
        if (!strcmp(ag->tools.v[i]->name, "learn")) learn = true;
    }
    if (!ms) return NULL;
    char *g = prompt_load("coding-agent/prompts/system/autolearn-guidance.md");
    char *gt = str_trim(g ? g : "");
    free(g);
    if (!learn) return gt;
    char *l = prompt_load("coding-agent/prompts/system/autolearn-guidance-learn.md");
    char *lt = str_trim(l ? l : "");
    free(l);
    char *r = xasprintf("%s\n\n%s", gt, lt);
    free(gt);
    free(lt);
    return r;
}

/* ---------- controller + private capture (autolearn/controller.ts, sdk.ts createAutoLearnCaptureRunner) ---------- */

autolearn_t *autolearn_new(app_t *a) {
    autolearn_t *al = xcalloc(1, sizeof *al);
    al->app = a;
    pthread_mutex_init(&al->mu, NULL);
    return al;
}

/* the capture runs detached from the UI, so its skill mutations are reported as one notice per capture
 * (omp 7715002b8f): `auto-learn: Created "x", Updated "y".` */
static void report_skill_mutations(app_t *a, agent_t *ag) {
    sb_t b = SB_INIT;
    pthread_mutex_lock(&ag->mu);
    const json_t *m;
    json_arr_foreach(ag->messages, i, m) {
        if (!str_eq(json_get_str(m, "role"), "toolResult") || json_get_bool(m, "isError", false)) continue;
        const char *tool = json_get_str(m, "toolName");
        if (!str_eq(tool, "learn") && !str_eq(tool, "manage_skill")) continue;
        const json_t *d = json_get_obj(m, "details");
        const char *name = json_get_str(d, "name") ? json_get_str(d, "name") : json_get_str(d, "skill");
        const char *action = json_get_str(d, "action");
        const char *verb = str_eq(action, "create") ? "Created" : str_eq(action, "update") ? "Updated" : str_eq(action, "delete") ? "Deleted" : NULL;
        if (!name || !verb) continue;
        sb_appendf(&b, "%s%s \"%s\"", b.len ? ", " : "", verb, name);
    }
    pthread_mutex_unlock(&ag->mu);
    if (b.len) app_notice(a, "info", "auto-learn: %s.", b.s);
    sb_free(&b);
}

/* a detached snapshot of the source turn: the capture's first request keeps the primary's history bytes */
static json_t *capture_messages(json_t *src, const ai_model_t *model) {
    /* a fresh capture transport skips inherited native reasoning on its first request; keep that history stable when the
     * transport warms */
    const char *off = getenv("PI_OPENROUTER_RESPONSES");
    bool strip_inherited = model && (str_eq(model->api, "openai-responses") || (str_eq(model->api, "openrouter") && !str_eq(off, "0")));
    json_t *m;
    json_arr_foreach(src, i, m) {
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "assistant")) {
            if (strip_inherited && str_eq(json_get_str(m, "provider"), model->provider) && str_eq(json_get_str(m, "api"), model->api) &&
                str_eq(json_get_str(m, "model"), model->id)) {
                json_t *b;
                json_arr_foreach(json_get(m, "content"), k, b) if (str_eq(json_get_str(b, "type"), "thinking")) json_del(b, "thinkingSignature");
            }
            json_del(m, "responseId");
            json_del(m, "providerPayload");
        } else if (str_eq(role, "user") || str_eq(role, "developer")) {
            json_del(m, "providerPayload");
        }
    }
    return src;
}

static int refused_capture_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    char *t = prompt_load("coding-agent/prompts/system/autolearn-capture-refused.md");
    char *refused = str_trim(t ? t : "");
    free(t);
    tool_result_error(out, "%s", refused);
    free(refused);
    return 0;
}

/* refusedCaptureTool: the same request shape, and a call that runs nothing */
agent_tool_t *autolearn_refused_tool(const agent_tool_t *tool) {
    agent_tool_t *r = agent_tool_new(tool->name, tool->label, tool->description, json_clone(tool->parameters), refused_capture_execute);
    r->hidden = tool->hidden;
    r->lenient_args = tool->lenient_args;
    r->mounted = tool->mounted;
    r->discoverable = tool->discoverable;
    r->strict = tool->strict;
    r->intent_mode = tool->intent_mode;
    if (tool->summary) r->summary = xstrdup(tool->summary);
    if (tool->examples) r->examples = json_clone(tool->examples);
    if (tool->mcp_server) r->mcp_server = xstrdup(tool->mcp_server);
    if (tool->mcp_tool) r->mcp_tool = xstrdup(tool->mcp_tool);
    return r;
}

/* captureToolList: the primary turn's list in its order, so the request keeps the primary prompt's cache prefix, with
 * every tool but the capture tools refused; capture tools the primary list lacks go last. Takes `capture`'s tools. */
void autolearn_capture_tool_list(agent_t *ag, agent_tool_t *const *primary, size_t n, agent_tool_t **capture, size_t ncapture) {
    for (size_t i = 0; i < n; i++) {
        agent_tool_t *own = NULL;
        for (size_t k = 0; k < ncapture && !own; k++) {
            if (capture[k] && str_eq(capture[k]->name, primary[i]->name)) {
                own = capture[k];
                capture[k] = NULL;
            }
        }
        agent_add_tool(ag, own ? own : autolearn_refused_tool(primary[i]));
    }
    for (size_t k = 0; k < ncapture; k++)
        if (capture[k]) agent_add_tool(ag, capture[k]);
}

/* createAutoLearnCaptureRunner's turn-end bound: `autolearn.maxTurns` model requests, or a repeated tool call (the
 * model.toolCallLoopGuard rules), stop the detached capture, with a notice saying why (omp 082b93960d) */
typedef struct {
    app_t *app;
    agent_t *ag;
    guards_t *guard;
    int turns, max;
    bool stopped;
} capture_watch_t;

static void capture_on_event(void *ud, const agent_event_t *ev) {
    capture_watch_t *w = ud;
    if (ev->type != AGENT_EV_TURN_END || w->stopped || !ev->message) return;
    /* only a turn the loop goes on with (its tool calls ran) */
    const char *stop = json_get_str(ev->message, "stopReason");
    if (str_eq(stop, "aborted") || str_eq(stop, "error")) return;
    bool calls = false;
    const json_t *b;
    json_arr_foreach(json_get_arr(ev->message, "content"), i, b) calls |= str_eq(json_get_str(b, "type"), "toolCall");
    if (!calls) return;
    if (++w->turns >= w->max) {
        LOGW("Auto-learn capture reached its model-turn limit; stopping capture turns=%d", w->turns);
        w->stopped = true;
        agent_abort(w->ag);
        app_notice(w->app, "info", "auto-learn: Auto-learn capture stopped after %d model requests (autolearn.maxTurns).", w->turns);
        return;
    }
    int count = 0;
    char *tool = guards_loop_observe(w->guard, ev->message, ev->tool_results, ev->unresolved_ids, &count);
    if (!tool) return;
    LOGW("Auto-learn capture tool-call loop detected; stopping capture toolName=%s count=%d", tool, count);
    w->stopped = true;
    agent_abort(w->ag);
    app_notice(w->app, "info", "auto-learn: Auto-learn capture stopped: it repeated %s %d times.", tool, count);
    free(tool);
}

static void *capture_thread(void *p) {
    autolearn_t *al = p;
    app_t *a = al->app;
    for (;;) {
        /* capture tools resolve per run, so live autolearn.enabled / backend changes apply */
        agent_tool_t *capture[2] = {0};
        size_t ncapture = 0;
        if (settings_bool("autolearn.enabled", false)) {
            capture[ncapture++] = manage_skill_tool_new(a->env);
            if (str_eq(memory_backend(), "local")) capture[ncapture++] = learn_tool_new(a->env);
        }
        agent_t *ag = agent_new();
        ag->app = a;
        /* one snapshot of the source turn: the primary keeps running while a capture is built */
        pthread_mutex_lock(&a->agent->mu);
        const ai_model_t *model = a->agent->model ? a->agent->model : a->model;
        agent_set_model(ag, model);
        ag->thinking = a->agent->thinking;
        agent_set_system_prompt_parts(ag, json_clone(a->agent->system_prompt));
        json_t *source = json_clone(a->agent->messages);
        /* the primary's cache key; the provider session id stays the capture's own (#10869) */
        char *cache_key = a->agent->session_id ? xstrdup(a->agent->session_id) : NULL;
        if (ncapture) autolearn_capture_tool_list(ag, (agent_tool_t *const *)a->agent->tools.v, a->agent->tools.n, capture, ncapture);
        pthread_mutex_unlock(&a->agent->mu);
        ag->hooks.prepare_request = a->agent->hooks.prepare_request;
        ag->hooks.transform_context = a->agent->hooks.transform_context;
        ag->hooks.prepare_context = a->agent->hooks.prepare_context;
        ag->hooks.ud = a;
        free(ag->session_id);
        ag->session_id = uuid_v7();
        ag->base_opts.prompt_cache_key = cache_key;
        if (ncapture && model && !al->stop) {
            agent_replace_messages(ag, capture_messages(source, model));
            source = NULL;
            char *nudge = prompt_load("coding-agent/prompts/system/autolearn-nudge-autocontinue.md");
            char *nt = str_trim(nudge ? nudge : "");
            free(nudge);
            json_t *msgs = json_arr();
            /* role custom, display false, attribution agent: the model reads it as a hidden developer turn */
            json_t *m = msg_developer_text(nt);
            json_set_str(m, "customType", "autolearn-nudge");
            json_set_bool(m, "display", false);
            json_set_str(m, "attribution", "agent");
            json_set_bool(m, PERSIST_SIDE_START_KEY, true); /* the capture replays the primary's Persistent controls */
            json_push(msgs, m);
            free(nt);
            pthread_mutex_lock(&al->mu);
            al->capture = ag;
            bool stop = al->stop;
            pthread_mutex_unlock(&al->mu);
            if (!stop) {
                /* autolearn.maxTurns is read live per capture */
                capture_watch_t w = {.app = a, .ag = ag, .guard = guards_new(), .max = (int)settings_int("autolearn.maxTurns", 10)};
                agent_subscribe(ag, capture_on_event, &w);
                agent_prompt(ag, msgs);
                agent_unsubscribe(ag, capture_on_event, &w);
                guards_free(w.guard);
                report_skill_mutations(a, ag);
            } else json_free(msgs);
            pthread_mutex_lock(&al->mu);
            al->capture = NULL;
            pthread_mutex_unlock(&al->mu);
        }
        json_free(source);
        agent_free(ag);
        free(cache_key);
        pthread_mutex_lock(&al->mu);
        bool again = al->pending && !al->stop;
        al->pending = false;
        if (!again) al->in_flight = false;
        pthread_mutex_unlock(&al->mu);
        if (!again) break;
    }
    return NULL;
}

static void start_capture(autolearn_t *al) {
    /* called with al->mu held */
    if (al->th_running) {
        pthread_mutex_unlock(&al->mu);
        pthread_join(al->th, NULL);
        pthread_mutex_lock(&al->mu);
        al->th_running = false;
    }
    al->in_flight = true;
    if (pthread_create(&al->th, NULL, capture_thread, al) == 0) al->th_running = true;
    else al->in_flight = false;
}

void autolearn_on_event(autolearn_t *al, const agent_event_t *ev) {
    if (!al) return;
    app_t *a = al->app;
    if (ev->type == AGENT_EV_AGENT_START) {
        al->turn_started_in_goal = a->goal && goal_enabled(a->goal);
        return;
    }
    if (ev->type == AGENT_EV_TOOL_END) {
        __atomic_add_fetch(&al->tool_calls, 1, __ATOMIC_RELAXED);
        return;
    }
    if (ev->type != AGENT_EV_AGENT_END) return;
    int calls = __atomic_exchange_n(&al->tool_calls, 0, __ATOMIC_RELAXED);
    bool started_goal = al->turn_started_in_goal;
    al->turn_started_in_goal = false;
    const json_t *last = last_assistant(ev->messages);
    if (last && str_eq(json_get_str(last, "stopReason"), "aborted")) return;
    if (!settings_bool("autolearn.enabled", false)) return;
    if (calls < settings_int("autolearn.minToolCalls", 5)) return;
    if (a->plan_mode) return;
    if (started_goal || (a->goal && goal_enabled(a->goal))) return;
    if (!settings_bool("autolearn.autoContinue", false)) return;
    pthread_mutex_lock(&al->mu);
    if (al->in_flight) al->pending = true;
    else if (!al->stop) start_capture(al);
    pthread_mutex_unlock(&al->mu);
}

void autolearn_wait(autolearn_t *al, int64_t timeout_ms) {
    if (!al) return;
    int64_t end = mono_ms() + timeout_ms;
    for (;;) {
        pthread_mutex_lock(&al->mu);
        bool busy = al->in_flight;
        pthread_mutex_unlock(&al->mu);
        if (!busy || mono_ms() >= end) return;
        sleep_ms(20);
    }
}

void autolearn_free(autolearn_t *al) {
    if (!al) return;
    pthread_mutex_lock(&al->mu);
    al->stop = 1;
    al->pending = false;
    if (al->capture) agent_abort(al->capture);
    bool join = al->th_running;
    pthread_mutex_unlock(&al->mu);
    if (join) pthread_join(al->th, NULL);
    pthread_mutex_destroy(&al->mu);
    free(al);
}
