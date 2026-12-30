#define _GNU_SOURCE /* sched_getaffinity / CPU_COUNT (Linux) */
#include "discovery.h"
#include "agent/agent.h"

#include "config/settings.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "text/glob.h"
#include "text/yaml.h"
#include "core/embed.h"
#include "coding/plugins.h"
#include "coding/memory.h"
#include "coding/atimports.h"
#include "config/model_resolver.h"

#include <unistd.h>

#include <ctype.h>
#include <strings.h>
#include <sys/utsname.h>
#ifdef __linux__
#include <sched.h>
#endif

/* ---------- cgroup limits (omp utils/cgroup.ts) ---------- */

/* parseCount: a non-negative integer file; `max`, `-1` and absence are no limit (-1) */
static int64_t cg_count(const char *path) {
    char *t = fs_read(path, NULL);
    if (!t) return -1;
    char *v = str_trim(t);
    free(t);
    int64_t n = -1;
    if (*v && v[strspn(v, "0123456789")] == 0 && strlen(v) <= 18) n = strtoll(v, NULL, 10);
    free(v);
    return n;
}

static void cg_tighter_mem(int64_t *cur, int64_t next) {
    if (next >= 0 && (*cur < 0 || next < *cur)) *cur = next;
}

static void cg_tighter_cpu(double *cur, double next) {
    if (next >= 0 && (*cur < 0 || next < *cur)) *cur = next;
}

/* the cgroup's directory and each ancestor's up to the mount, as `fn(dir)` */
static void cg_ancestry(const char *mount, const char *cgroup, void (*fn)(const char *dir, void *ud), void *ud) {
    char *dir = xasprintf("/%s", cgroup);
    char *norm = path_normalize(dir);
    free(dir);
    for (;;) {
        char *full = strcmp(norm, "/") ? xasprintf("%s%s", mount, norm) : xstrdup(mount);
        fn(full, ud);
        free(full);
        if (!strcmp(norm, "/")) break;
        char *sl = strrchr(norm, '/');
        if (sl == norm) sl[1] = 0;
        else *sl = 0;
    }
    free(norm);
}

typedef struct {
    int64_t mem;
    double cpu;
} cg_limits_t;

static void cg_v2(const char *dir, void *ud) {
    cg_limits_t *l = ud;
    char *p = xasprintf("%s/memory.max", dir);
    cg_tighter_mem(&l->mem, cg_count(p));
    free(p);
    p = xasprintf("%s/cpu.max", dir);
    char *t = fs_read(p, NULL);
    free(p);
    if (t) { /* `$MAX $PERIOD`, `max` for no quota */
        char q[32] = "", per[32] = "";
        if (sscanf(t, "%31s %31s", q, per) == 2 && q[strspn(q, "0123456789")] == 0 && per[strspn(per, "0123456789")] == 0 &&
            *q && *per && atoll(per) > 0)
            cg_tighter_cpu(&l->cpu, (double)atoll(q) / (double)atoll(per));
        free(t);
    }
}

static void cg_v1_mem(const char *dir, void *ud) {
    cg_limits_t *l = ud;
    char *p = xasprintf("%s/memory.limit_in_bytes", dir);
    int64_t n = cg_count(p);
    free(p);
    if (n >= 0 && n < (INT64_C(1) << 60)) cg_tighter_mem(&l->mem, n); /* v1 reports "unlimited" as about 2^63 */
}

static void cg_v1_cpu(const char *dir, void *ud) {
    cg_limits_t *l = ud;
    char *p = xasprintf("%s/cpu.cfs_quota_us", dir), *q = xasprintf("%s/cpu.cfs_period_us", dir);
    int64_t quota = cg_count(p), period = cg_count(q);
    free(p);
    free(q);
    if (quota >= 0 && period > 0) cg_tighter_cpu(&l->cpu, (double)quota / (double)period);
}

/* v1Mount: a controller's hierarchy, mounted under its controller list (`cpu,cpuacct`) or its own name (owned) */
static char *cg_v1_mount(const char *mount, const char *controllers, const char *name) {
    char *joint = xasprintf("%s/%s", mount, controllers);
    if (fs_exists(joint)) return joint;
    free(joint);
    return xasprintf("%s/%s", mount, name);
}

void discovery_cgroup_limits(const char *root, int64_t *memory_bytes, double *cpu_cores) {
    cg_limits_t l = {-1, -1};
    char *mp = path_join(root, "proc/self/cgroup");
    char *membership = fs_read(mp, NULL);
    free(mp);
    char *mount = path_join(root, "sys/fs/cgroup");
    for (char *line = membership, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *first = strchr(line, ':'), *second = first ? strchr(first + 1, ':') : NULL;
        if (!second) continue;
        *second = 0;
        const char *controllers = first + 1, *cgroup = second + 1;
        if (!*controllers) { /* v2's single hierarchy lists no controllers */
            cg_ancestry(mount, cgroup, cg_v2, &l);
            continue;
        }
        char *names = xasprintf(",%s,", controllers);
        if (strstr(names, ",memory,")) {
            char *m = cg_v1_mount(mount, controllers, "memory");
            cg_ancestry(m, cgroup, cg_v1_mem, &l);
            free(m);
        }
        if (strstr(names, ",cpu,")) {
            char *m = cg_v1_mount(mount, controllers, "cpu");
            cg_ancestry(m, cgroup, cg_v1_cpu, &l);
            free(m);
        }
        free(names);
    }
    free(membership);
    free(mount);
    *memory_bytes = l.mem;
    *cpu_cores = l.cpu;
}

/* ---------- frontmatter (flat YAML subset; nested values kept as strings) ---------- */

static json_t *scalar(const char *v) {
    char *t = str_trim(v);
    size_t n = strlen(t);
    json_t *r;
    if (n >= 2 && ((t[0] == '"' && t[n - 1] == '"') || (t[0] == '\'' && t[n - 1] == '\''))) {
        t[n - 1] = 0;
        r = json_str(t + 1);
    } else if (!strcmp(t, "true") || !strcmp(t, "false")) {
        r = json_bool(t[0] == 't');
    } else if (n && t[0] == '[' && t[n - 1] == ']') {
        r = json_arr();
        t[n - 1] = 0;
        strvec_t parts = str_split(t + 1, ",");
        for (size_t i = 0; i < parts.n; i++) {
            char *x = str_trim(parts.v[i]);
            size_t xl = strlen(x);
            if (xl >= 2 && (x[0] == '"' || x[0] == '\'') && x[xl - 1] == x[0]) {
                x[xl - 1] = 0;
                json_push_str(r, x + 1);
            } else if (xl) {
                json_push_str(r, x);
            }
            free(x);
        }
        strvec_free(&parts);
    } else {
        r = json_str(t);
    }
    free(t);
    return r;
}

static json_t *frontmatter_parse_flat(const char *text, const char **body);

json_t *frontmatter_parse(const char *text, const char **body) {
    *body = text;
    if (strncmp(text, "---", 3) != 0) return json_obj();
    char *err = NULL;
    const char *b2 = NULL;
    json_t *j = yaml_frontmatter(text, strlen(text), &b2, &err);
    if (j && json_is_obj(j) && !err) {
        if (b2) *body = b2;
        return j;
    }
    json_free(j);
    free(err);
    return frontmatter_parse_flat(text, body);
}

static json_t *frontmatter_parse_flat(const char *text, const char **body) {
    json_t *o = json_obj();
    *body = text;
    if (strncmp(text, "---", 3) != 0 || (text[3] != '\n' && text[3] != '\r')) return o;
    const char *start = strchr(text, '\n') + 1;
    const char *end = start;
    for (;;) {
        if (strncmp(end, "---", 3) == 0 && (end[3] == '\n' || end[3] == '\r' || end[3] == 0)) break;
        const char *nl = strchr(end, '\n');
        if (!nl) return o;
        end = nl + 1;
    }
    char *fm = xstrndup(start, (size_t)(end - start));
    const char *after = strchr(end, '\n');
    *body = after ? after + 1 : end + strlen(end);
    strvec_t lines = str_split_lines(fm, strlen(fm));
    char *cur_key = NULL;
    for (size_t i = 0; i < lines.n; i++) {
        char *l = lines.v[i];
        if (!*l || l[0] == '#') continue;
        if ((l[0] == ' ' || l[0] == '\t') && cur_key) {
            char *t = str_trim(l);
            if (t[0] == '-' && (t[1] == ' ' || !t[1])) {
                json_t *arr = json_get(o, cur_key);
                if (!json_is_arr(arr)) {
                    arr = json_arr();
                    json_set(o, cur_key, arr);
                }
                json_push(arr, scalar(t + 1));
            } else {
                /* continuation of folded/plain value */
                json_t *prev = json_get(o, cur_key);
                char *joined = xasprintf("%s%s%s", json_sv(prev) ? json_sv(prev) : "", json_sv(prev) && *json_sv(prev) ? " " : "", t);
                json_set_str(o, cur_key, joined);
                free(joined);
            }
            free(t);
            continue;
        }
        char *colon = strchr(l, ':');
        if (!colon) continue;
        *colon = 0;
        char *key = str_trim(l);
        const char *val = colon + 1;
        while (*val == ' ') val++;
        free(cur_key);
        cur_key = xstrdup(key);
        if (!*val || !strcmp(val, "|") || !strcmp(val, ">") || !strcmp(val, "|-") || !strcmp(val, ">-"))
            json_set_str(o, key, "");
        else json_set(o, key, scalar(val));
        free(key);
    }
    free(cur_key);
    strvec_free(&lines);
    free(fm);
    return o;
}

/* ---------- helpers ---------- */

char *find_repo_root(const char *cwd) {
    char *cur = xstrdup(cwd);
    for (;;) {
        char *g = path_join(cur, ".git");
        bool found = fs_exists(g);
        free(g);
        if (found) return cur;
        if (path_is_root(cur)) break;
        char *p = path_dirname(cur);
        free(cur);
        cur = p;
    }
    free(cur);
    return NULL;
}

static char *cmp_path(const char *p);

strvec_t discovery_project_ancestors(const char *cwd) {
    if (!project_trusted()) return (strvec_t){0};
    strvec_t out = {0};
    /* getProjectWalkDirs: canonical comparisons, so a $HOME reached through a symlink still matches a realpath cwd
     * (omp bb95baf02d) */
    char *root = find_repo_root(cwd);
    char *home = cmp_path(home_dir()), *stop = cmp_path(root ? root : home_dir());
    char *cur = xstrdup(cwd);
    for (;;) {
        char *here = cmp_path(cur);
        if (strcmp(here, home) != 0) strvec_push(&out, cur);
        bool at_stop = !strcmp(here, stop);
        free(here);
        if (at_stop) break;
        char *parent = path_dirname(cur);
        bool top = !strcmp(parent, cur);
        free(cur);
        cur = parent;
        if (top) break;
    }
    free(cur);
    free(home);
    free(stop);
    free(root);
    return out;
}

static char *read_nonempty(const char *path) {
    if (!fs_is_file(path)) return NULL;
    size_t n;
    char *s = fs_read_limit(path, 1u << 20, &n, NULL);
    if (!s) return NULL;
    char *t = str_trim(s);
    bool empty = !*t;
    free(t);
    if (empty) {
        free(s);
        return NULL;
    }
    return s;
}

static bool dir_nonempty(const char *d) {
    dirlist_t dl;
    if (fs_list_dir(d, &dl) != 0) return false;
    bool r = dl.n > 0;
    dirlist_free(&dl);
    return r;
}

static void add_file(discovery_t *d, const char *path, int depth) {
    for (size_t i = 0; i < d->files.n; i++)
        if (!strcmp(d->files.v[i].path, path)) return;
    char *raw = read_nonempty(path);
    if (!raw) return;
    /* loadProjectContextFiles: `@path` includes expand against the file's own directory */
    char *c = at_imports_expand(raw, path);
    free(raw);
    ctx_file_t f = {xstrdup(path), c, depth};
    vec_push(&d->files, f);
}

/* normalizePathForComparison: the real path, else the path as given (owned) */
static char *cmp_path(const char *p) {
    char *r = path_real(p);
    return r ? r : path_normalize(p);
}

/* isWithin (helpers.ts): child at or below parent, lexically */
static bool path_within(const char *parent, const char *child) {
    size_t n = strlen(parent);
    if (!strcmp(parent, "/")) return child[0] == '/';
    return !strncmp(parent, child, n) && (child[n] == 0 || child[n] == '/');
}

/* getProjectDiscoveryCeilings: home, os.tmpdir() ($TMPDIR, $TMP, $TEMP, else /tmp), /tmp, /var/tmp */
static strvec_t project_ceilings(void) {
    strvec_t c = {0};
    const char *tmp = NULL, *envs[] = {"TMPDIR", "TMP", "TEMP"};
    for (size_t i = 0; i < ARRAY_LEN(envs) && !tmp; i++) {
        const char *e = getenv(envs[i]);
        if (e && *e) tmp = e;
    }
    const char *roots[] = {home_dir(), tmp ? tmp : "/tmp", "/tmp", "/var/tmp"};
    for (size_t i = 0; i < ARRAY_LEN(roots); i++) {
        char *n = cmp_path(roots[i]);
        strvec_push(&c, n);
        free(n);
    }
    return c;
}

/* isForeignUserConfigRoot: an inactive default user layout (<dir>/.omc/agent or <dir>/.omp/agent that is not the
 * active agent dir) is not a project anchor without a repo */
static bool foreign_user_root(const char *dir) {
    const char *names[] = {".omc/agent", ".omp/agent"};
    char *active = cmp_path(omc_agent_dir());
    bool r = false;
    for (size_t i = 0; i < ARRAY_LEN(names) && !r; i++) {
        char *a = path_join(dir, names[i]);
        if (fs_is_dir(a)) {
            char *n = cmp_path(a);
            r = strcmp(n, active) != 0;
            free(n);
        }
        free(a);
    }
    free(active);
    return r;
}

strvec_t discovery_native_ancestors(const char *cwd) {
    if (!project_trusted()) return (strvec_t){0};
    strvec_t out = {0}, ceil = project_ceilings();
    char *root = find_repo_root(cwd);
    char *stop = cmp_path(root ? root : home_dir()), *home = cmp_path(home_dir());
    char *cur = path_normalize(cwd);
    for (;;) {
        char *n = cmp_path(cur);
        if (strvec_contains(&ceil, n)) {
            free(n);
            break;
        }
        /* isUserConfigRoot: <dir>/.omc is the user's config root only for home itself */
        if (strcmp(n, home) != 0 && (root || !foreign_user_root(cur))) strvec_push(&out, cur);
        bool at_stop = !strcmp(n, stop);
        free(n);
        if (at_stop) break;
        char *parent = path_dirname(cur);
        bool top = !strcmp(parent, cur);
        free(cur);
        cur = parent;
        if (top) break;
    }
    free(cur);
    free(stop);
    free(home);
    free(root);
    strvec_free(&ceil);
    return out;
}

strvec_t discovery_standalone_dirs(const char *cwd) {
    if (!project_trusted()) return (strvec_t){0};
    strvec_t out = {0};
    char *home = path_normalize(home_dir()), *wd = path_normalize(cwd);
    char *repo_found = find_repo_root(wd);
    char *repo = repo_found ? path_normalize(repo_found) : NULL;
    free(repo_found);
    bool cwd_under_home = path_within(home, wd);
    bool repo_is_home = repo && !strcmp(repo, home);
    bool repo_under_home = repo && path_within(home, repo) && !repo_is_home;
    bool scan_to_home = repo && cwd_under_home && repo_under_home;
    const char *boundary = scan_to_home ? home : repo ? repo : cwd_under_home ? home : "/";
    bool include_boundary = !repo ? cwd_under_home : strcmp(boundary, home) != 0 || repo_is_home;
    char *cur = xstrdup(wd);
    for (;;) {
        bool at_boundary = !strcmp(cur, boundary);
        bool at_home = scan_to_home && !strcmp(cur, home);
        /* a file whose directory name starts with "." is never standalone context, except at the project root (the
         * repository root, or cwd without one: a repo cloned to ~/.dotfiles, omp 2ff9b5cda3) */
        const char *base = path_basename(cur);
        bool config_dir = base[0] == '.' && strcmp(cur, repo ? repo : wd) != 0;
        if (!(at_home || (at_boundary && !include_boundary)) && !config_dir) strvec_push(&out, cur);
        if (at_boundary) break;
        char *parent = path_dirname(cur);
        bool top = !strcmp(parent, cur);
        free(cur);
        cur = parent;
        if (top) break;
    }
    free(cur);
    free(repo);
    free(wd);
    free(home);
    return out;
}

/* ---------- skills ---------- */

bool discovery_add_skill(discovery_t *d, const char *name, const char *description, const char *path, const char *dir,
                         bool hide) {
    for (size_t k = 0; k < d->skills.n; k++)
        if (!strcmp(d->skills.v[k].name, name)) return false;
    skill_t s = {xstrdup(name), xstrdup(description ? description : ""), xstrdup(path), xstrdup(dir), hide, false, NULL};
    vec_push(&d->skills, s);
    return true;
}

/* one skill directory `sd` (its SKILL.md; the folder name stands in for a missing `name`) */
static void load_skill_dir(discovery_t *d, const char *sd, const char *folder, bool require_description) {
    char *sf = path_join(sd, "SKILL.md");
    char *text = read_nonempty(sf);
    if (text) {
        const char *body;
        json_t *fm = frontmatter_parse(text, &body);
        json_t *en = json_get(fm, "enabled");
        const char *raw = json_get_str(fm, "name");
        char *name = raw ? str_trim(raw) : xstrdup("");
        if (!*name) {
            free(name);
            name = xstrdup(folder);
        }
        bool has_desc = json_get_str(fm, "description") && *json_get_str(fm, "description");
        if (!(json_is_bool(en) && !en->u.b) && !(require_description && !has_desc) && !strchr(name, '/') && !strchr(name, '\\'))
            discovery_add_skill(d, name, json_get_str(fm, "description"), sf, sd,
                                json_get_bool(fm, "hide", false) || json_get_bool(fm, "disableModelInvocation", false) ||
                                    json_get_bool(fm, "disable-model-invocation", false));
        free(name);
        json_free(fm);
        free(text);
    }
    free(sf);
}

static void scan_skills_dir_opt(discovery_t *d, const char *dir, bool require_description) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return;
    for (size_t i = 0; i < dl.n; i++) {
        if (!dl.v[i].is_dir || dl.v[i].name[0] == '.') continue;
        char *sd = path_join(dir, dl.v[i].name);
        load_skill_dir(d, sd, dl.v[i].name, require_description);
        free(sd);
    }
    dirlist_free(&dl);
}

/* loadSkillPath + withExplicitSkills (`--skill <path>`, omp 91be0a8307): a skill directory holding SKILL.md, a SKILL.md
 * file (its directory loads) or a skills root, loaded even under --no-skills; each replaces a discovered skill of the
 * same name. A missing path, or a file not named SKILL.md, is a warning. */
void discovery_add_explicit_skills(discovery_t *d, const strvec_t *paths) {
    if (!paths || !paths->n) return;
    discovery_t ex = {0};
    for (size_t i = 0; i < paths->n; i++) {
        char *p = path_abs(paths->v[i], NULL);
        if (!fs_exists(p)) LOGW("Skill path does not exist: %s", p);
        else if (!fs_is_dir(p) && strcmp(path_basename(p), "SKILL.md") != 0) LOGW("Skill file must be named SKILL.md: %s", p);
        else {
            char *dir = fs_is_dir(p) ? xstrdup(p) : path_dirname(p);
            load_skill_dir(&ex, dir, path_basename(dir), true); /* includeSelf */
            scan_skills_dir_opt(&ex, dir, true);
            free(dir);
        }
        free(p);
    }
    for (size_t i = 0; i < ex.skills.n; i++) {
        size_t w = 0;
        for (size_t k = 0; k < d->skills.n; k++) {
            skill_t *s = &d->skills.v[k];
            if (strcmp(s->name, ex.skills.v[i].name) != 0) {
                d->skills.v[w++] = *s;
                continue;
            }
            free(s->name);
            free(s->description);
            free(s->path);
            free(s->dir);
            free(s->plugin_root);
        }
        d->skills.n = w;
        vec_push(&d->skills, ex.skills.v[i]);
    }
    ex.skills.n = 0;
    discovery_free(&ex);
}

static void scan_skills_dir(discovery_t *d, const char *dir) { scan_skills_dir_opt(d, dir, false); }

static bool managed_name_ok(const char *n) {
    size_t len = strlen(n);
    if (len < 1 || len > 64) return false;
    for (size_t i = 0; i < len; i++)
        if (!((n[i] >= 'a' && n[i] <= 'z') || (n[i] >= '0' && n[i] <= '9') || (i > 0 && n[i] == '-'))) return false;
    return true;
}

/* auto-learn managed skills: lowest priority, valid names only, descriptions re-sanitized on read
 * (discovery/builtin.ts loadManagedSkills + extensibility/skills.ts managed pass) */
static void scan_managed_skills(discovery_t *d) {
    char *dir = omc_agent_path("managed-skills");
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) == 0) {
        for (size_t i = 0; i < dl.n; i++) {
            if (!dl.v[i].is_dir || dl.v[i].name[0] == '.') continue;
            char *sd = path_join(dir, dl.v[i].name);
            char *sf = path_join(sd, "SKILL.md");
            char *text = read_nonempty(sf);
            if (text) {
                const char *body;
                json_t *fm = frontmatter_parse(text, &body);
                const char *raw = json_get_str(fm, "name");
                char *name = raw && *raw ? str_trim(raw) : xstrdup(dl.v[i].name);
                const char *desc = json_get_str(fm, "description");
                if (desc && *desc && managed_name_ok(name)) {
                    char *clean = memory_neutralize(desc);
                    if (discovery_add_skill(d, name, clean, sf, sd,
                                            json_get_bool(fm, "hide", false) || json_get_bool(fm, "disableModelInvocation", false)))
                        d->skills.v[d->skills.n - 1].managed = true;
                    free(clean);
                }
                free(name);
                json_free(fm);
                free(text);
            }
            free(sf);
            free(sd);
        }
        dirlist_free(&dl);
    }
    free(dir);
}

/* omp compareSkillOrder: case-insensitive name, then exact name, then path */
static int cmp_skill(const void *a, const void *b) {
    const skill_t *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    if (c) return c;
    c = strcmp(x->name, y->name);
    if (c) return c;
    return strcmp(x->path, y->path);
}

/* ---------- rules ---------- */

static rule_t *add_rule_text(discovery_t *d, char *text, const char *path, const char *default_name);

static void add_rule(discovery_t *d, const char *path, const char *default_name) {
    char *text = read_nonempty(path);
    if (text) add_rule_text(d, text, path, default_name);
}

/* ---------- rule frontmatter (capability/rule.ts, discovery/helpers.ts buildRule) ---------- */

static void push_unique_own(strvec_t *v, char *s) {
    if (*s && !strvec_contains(v, s)) strvec_push_own(v, s);
    else free(s);
}

/* normalizeRuleField: a string or a list of strings, trimmed, without blanks or repeats */
static void rule_field(const json_t *v, strvec_t *out) {
    if (json_is_str(v)) push_unique_own(out, str_trim(json_sv(v)));
    const json_t *x;
    if (json_is_arr(v)) json_arr_foreach(v, i, x) if (json_is_str(x)) push_unique_own(out, str_trim(json_sv(x)));
}

/* normalizeScopeField: each value split at its top-level commas (splitScopeTokens), leftover quotes stripped */
static void rule_scope_field(const json_t *v, strvec_t *out) {
    strvec_t vals = {0};
    rule_field(v, &vals);
    for (size_t i = 0; i < vals.n; i++) {
        int paren = 0, bracket = 0, brace = 0;
        char quote = 0;
        const char *start = vals.v[i];
        for (const char *p = start;; p++) {
            if (*p && quote) {
                if (*p == quote && p[-1] != '\\') quote = 0;
                continue;
            }
            if (!*p || (*p == ',' && !paren && !bracket && !brace)) {
                char *raw = xstrndup(start, (size_t)(p - start)), *t = str_trim(raw);
                free(raw);
                size_t n = strlen(t);
                if (n >= 2 && (t[0] == '"' || t[0] == '\'') && t[n - 1] == t[0]) {
                    t[n - 1] = 0;
                    char *u = str_trim(t + 1);
                    free(t);
                    t = u;
                }
                push_unique_own(out, t);
                if (!*p) break;
                start = p + 1;
            } else if (*p == '"' || *p == '\'') quote = *p;
            else if (*p == '(') paren++;
            else if (*p == ')') paren = MAX(0, paren - 1);
            else if (*p == '[') bracket++;
            else if (*p == ']') bracket = MAX(0, bracket - 1);
            else if (*p == '{') brace++;
            else if (*p == '}') brace = MAX(0, brace - 1);
        }
    }
    strvec_free(&vals);
}

/* isLikelyFileGlob: a condition that is a file glob (`*.rs`, `src/[ab].ts`), not a regex */
static bool likely_file_glob(const char *s) {
    if (!*s || strpbrk(s, "\\^$+|()") || !strpbrk(s, "?*[]{}")) return false;
    if (strchr(s, '/')) return true;
    if (s[0] != '*' || s[1] != '.' || !s[2]) return false;
    for (const char *p = s + 2; *p; p++)
        if (isspace((unsigned char)*p)) return false;
    return true;
}

bool rule_from_markdown(const char *name, const char *text, const char *path, rule_t *out) {
    memset(out, 0, sizeof *out);
    const char *body;
    json_t *fm = frontmatter_parse(text, &body);
    json_t *en = json_get(fm, "enabled");
    if (json_is_bool(en) && !en->u.b) {
        json_free(fm);
        return false;
    }
    out->name = xstrdup(name); /* omp names rules after their file, never frontmatter `name` */
    out->path = xstrdup(path);
    out->provider = "native";
    out->description = xstrdup(json_get_str(fm, "description") ? json_get_str(fm, "description") : "");
    /* omp parseFrontmatter: the body after frontmatter is trimmed; a file without frontmatter is kept
     * verbatim (CRLF normalized) */
    out->content = body != text ? str_trim(body) : str_replace(text, "\r\n", "\n");
    out->always = json_get_bool(fm, "alwaysApply", false);
    const json_t *g = json_get(fm, "globs"), *x;
    if (json_is_str(g)) strvec_push(&out->globs, json_sv(g)); /* a string glob is one pattern */
    else if (json_is_arr(g)) json_arr_foreach(g, i, x) if (json_is_str(x)) strvec_push(&out->globs, json_sv(x));

    const json_t *cond = json_get(fm, "condition");
    if (!cond || cond->type == JSON_NULL) cond = json_get(fm, "ttsr_trigger");
    if (!cond || cond->type == JSON_NULL) cond = json_get(fm, "ttsrTrigger");
    strvec_t conds = {0}, inferred = {0};
    rule_field(cond, &conds);
    for (size_t i = 0; i < conds.n; i++) {
        if (!likely_file_glob(conds.v[i])) {
            strvec_push(&out->condition, conds.v[i]);
            continue;
        }
        strvec_push_own(&inferred, xasprintf("tool:edit(%s)", conds.v[i]));
        strvec_push_own(&inferred, xasprintf("tool:write(%s)", conds.v[i]));
    }
    if (!out->condition.n && inferred.n) strvec_push(&out->condition, ".*");
    rule_scope_field(json_get(fm, "scope"), &out->scope);
    for (size_t i = 0; i < inferred.n; i++)
        if (!strvec_contains(&out->scope, inferred.v[i])) strvec_push(&out->scope, inferred.v[i]);
    strvec_free(&conds);
    strvec_free(&inferred);
    rule_field(json_get(fm, "astCondition"), &out->ast_condition);
    if (json_get_str(fm, "question")) {
        out->question = str_trim(json_get_str(fm, "question"));
        if (!*out->question) {
            free(out->question);
            out->question = NULL;
        }
    }
    /* parseRuleAgents: scope tokens, lowercased, without spaces around the commas of a `{a, b}` group */
    strvec_t agents = {0};
    rule_scope_field(json_get(fm, "agents"), &agents);
    for (size_t i = 0; i < agents.n; i++) {
        sb_t b = SB_INIT;
        for (const char *p = agents.v[i]; *p; p++) {
            const char *q = p;
            while (isspace((unsigned char)*q)) q++;
            if (*q == ',') {
                for (q++; isspace((unsigned char)*q);) q++;
                sb_putc(&b, ',');
                p = q - 1;
            } else {
                sb_putc(&b, (char)tolower((unsigned char)*p));
            }
        }
        push_unique_own(&out->agents, sb_detach(&b));
    }
    strvec_free(&agents);

    const char *im = json_get_str(fm, "interruptMode"), *rm = json_get_str(fm, "repeatMode");
    if (str_eq(im, "never") || str_eq(im, "prose-only") || str_eq(im, "tool-only") || str_eq(im, "always")) out->interrupt_mode = xstrdup(im);
    if (str_eq(rm, "once") || str_eq(rm, "after-gap") || str_eq(rm, "always")) out->repeat_mode = xstrdup(rm);
    json_free(fm);
    return true;
}

void rule_clear(rule_t *r) {
    free(r->name);
    free(r->description);
    free(r->path);
    free(r->content);
    free(r->question);
    free(r->interrupt_mode);
    free(r->repeat_mode);
    strvec_free(&r->globs);
    strvec_free(&r->condition);
    strvec_free(&r->ast_condition);
    strvec_free(&r->scope);
    strvec_free(&r->agents);
    memset(r, 0, sizeof *r);
}

static char *dup_or_null(const char *s) { return s ? xstrdup(s) : NULL; }

static strvec_t strvec_copy(const strvec_t *v) {
    strvec_t r = {0};
    for (size_t i = 0; i < v->n; i++) strvec_push(&r, v->v[i]);
    return r;
}

void rule_copy(rule_t *dst, const rule_t *src) {
    *dst = (rule_t){.name = dup_or_null(src->name), .description = dup_or_null(src->description), .path = dup_or_null(src->path),
                    .content = dup_or_null(src->content), .globs = strvec_copy(&src->globs), .always = src->always,
                    .condition = strvec_copy(&src->condition), .ast_condition = strvec_copy(&src->ast_condition),
                    .question = dup_or_null(src->question), .scope = strvec_copy(&src->scope), .agents = strvec_copy(&src->agents),
                    .interrupt_mode = dup_or_null(src->interrupt_mode), .repeat_mode = dup_or_null(src->repeat_mode),
                    .builtin = src->builtin, .provider = src->provider, .user_level = src->user_level, .ttsr_rejected = src->ttsr_rejected};
}

bool rule_has_trigger(const rule_t *r) { return r->condition.n || r->ast_condition.n || r->question; }

bool rule_applies_to_agent(const rule_t *r, const char *agent) {
    if (!r->agents.n || !agent) return true;
    char *name = str_trim(agent);
    for (char *p = name; *p; p++) *p = (char)tolower((unsigned char)*p);
    bool hit = false;
    for (size_t i = 0; i < r->agents.n && !hit; i++)
        hit = !strcmp(r->agents.v[i], name) || glob_match(r->agents.v[i], name, GLOB_PATHNAME);
    free(name);
    return hit;
}

void discovery_scope_rules(discovery_t *d, const char *agent) {
    size_t n = 0;
    for (size_t i = 0; i < d->rules.n; i++) {
        if (rule_applies_to_agent(&d->rules.v[i], agent)) d->rules.v[n++] = d->rules.v[i];
        else rule_clear(&d->rules.v[i]);
    }
    d->rules.n = n;
}

/* takes ownership of text; returns the added rule or NULL (duplicate or disabled; the first rule of a name wins) */
static rule_t *add_rule_text(discovery_t *d, char *text, const char *path, const char *name) {
    rule_t r;
    bool ok = !discovery_find_rule(d, name) && rule_from_markdown(name, text, path, &r);
    free(text);
    if (!ok) return NULL;
    vec_push(&d->rules, r);
    return &d->rules.v[d->rules.n - 1];
}

/* a provider's rules directory: *.md and *.mdc */
static void scan_rules_dir(discovery_t *d, const char *dir, const char *provider, bool user) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return;
    size_t first = d->rules.n;
    for (size_t i = 0; i < dl.n; i++) {
        const char *ext = str_ends(dl.v[i].name, ".md") ? ".md" : ".mdc";
        if (dl.v[i].is_dir || !str_ends(dl.v[i].name, ext)) continue;
        char *p = path_join(dir, dl.v[i].name);
        char *nm = xstrndup(dl.v[i].name, strlen(dl.v[i].name) - strlen(ext));
        add_rule(d, p, nm);
        free(nm);
        free(p);
    }
    dirlist_free(&dl);
    for (size_t i = first; i < d->rules.n; i++) d->rules.v[i].provider = provider, d->rules.v[i].user_level = user;
}

/* findNearestProjectConfigDir: the closest non-empty .omc (preferred) or .omp along the native walk (owned) */
static char *nearest_native_dir(const strvec_t *walk) {
    for (size_t i = 0; i < walk->n; i++) {
        const char *names[] = {".omc", ".omp"};
        for (size_t k = 0; k < 2; k++) {
            char *p = path_join(walk->v[i], names[k]);
            if (fs_is_dir(p) && dir_nonempty(p)) return p;
            free(p);
        }
    }
    return NULL;
}

/* ---------- main discovery ---------- */

static void filter_skills(discovery_t *d);

void discover_all(const char *cwd, discovery_t *d, bool no_context, bool no_skills, bool no_rules) {
    memset(d, 0, sizeof(*d));
    const char *agent = omc_agent_dir();
    const char *home = home_dir();
    /* builtin.ts getProjectAncestorDirs (native dirs and skills), agents.ts getProjectPathCandidates and claude.ts
     * loadSkills (.agent(s)/AGENTS.md, .claude/skills), helpers.ts loadStandaloneContextFiles (AGENTS.md, CLAUDE.md):
     * three walks with their own bounds, all closest first */
    strvec_t native_walk = discovery_native_ancestors(cwd), project_walk = discovery_project_ancestors(cwd);
    bool trusted = project_trusted();
    char *native = nearest_native_dir(&native_walk);
    if (!no_context) {
        char *u = path_join(agent, "AGENTS.md");
        add_file(d, u, 0);
        free(u);
        const char *uagents[] = {".agent/AGENTS.md", ".agents/AGENTS.md"};
        for (size_t i = 0; i < 2; i++) {
            char *p = path_join(home, uagents[i]);
            add_file(d, p, 0);
            free(p);
        }
        if (native) {
            char *p = path_join(native, "AGENTS.md");
            add_file(d, p, 1000);
            free(p);
        }
        /* farthest first; one file per depth: .agent(s)/AGENTS.md (project walk) beats AGENTS.md beats CLAUDE.md
         * (standalone walk) */
        strvec_t standalone = discovery_standalone_dirs(cwd), up = {0};
        size_t top = 0;
        for (char *cur = path_normalize(cwd);;) {
            strvec_push(&up, cur);
            if (strvec_contains(&project_walk, cur) || strvec_contains(&standalone, cur)) top = up.n;
            char *parent = path_dirname(cur);
            bool root = !strcmp(parent, cur);
            free(cur);
            cur = parent;
            if (root) {
                free(cur);
                break;
            }
        }
        for (size_t i = top; i > 0; i--) {
            const char *dirp = up.v[i - 1];
            bool in_project = strvec_contains(&project_walk, dirp), in_standalone = strvec_contains(&standalone, dirp);
            const char *per_depth[] = {".agents/AGENTS.md", ".agent/AGENTS.md", "AGENTS.md", "CLAUDE.md"};
            bool taken = false;
            for (size_t k = 0; k < ARRAY_LEN(per_depth) && !taken; k++) {
                if (!(k < 2 ? in_project : in_standalone)) continue;
                char *p = path_join(dirp, per_depth[k]);
                size_t before = d->files.n;
                add_file(d, p, (int)(i - 1));
                if (d->files.n > before) taken = true;
                free(p);
            }
            json_t *extra = settings_get("contextFiles.extra"), *x;
            json_arr_foreach(extra, k, x) {
                if (!in_standalone || !json_is_str(x) || strchr(json_sv(x), '/')) continue;
                char *p = path_join(dirp, json_sv(x));
                add_file(d, p, (int)(i - 1));
                free(p);
            }
        }
        strvec_free(&up);
        strvec_free(&standalone);
        /* claude.ts loadContextFiles: <cwd>/.claude/CLAUDE.md (omp 55237d7e69 dropped the Gemini and Copilot
         * providers) */
        if (trusted) {
            char *ccm = path_join(cwd, ".claude/CLAUDE.md");
            add_file(d, ccm, 0);
            free(ccm);
        }
    }
    if (!no_rules) {
        /* builtin provider (priority 100): project rules/, user rules/, sticky RULES.md files */
        /* project rules/ come from <cwd>/.omc or <cwd>/.omp only (omp builtin getConfigDirs) */
        if (strcmp(cwd, home) != 0 && trusted) {
            const char *pd[] = {".omc", ".omp"};
            for (size_t k = 0; k < 2; k++) {
                char *cd = path_join(cwd, pd[k]);
                if (fs_is_dir(cd) && dir_nonempty(cd)) {
                    char *rd = path_join(cd, "rules");
                    scan_rules_dir(d, rd, "native", false);
                    free(rd);
                    free(cd);
                    break;
                }
                free(cd);
            }
        }
        char *ur = path_join(agent, "rules");
        scan_rules_dir(d, ur, "native", true);
        free(ur);
        char *u = path_join(agent, "RULES.md");
        size_t before = d->rules.n;
        add_rule(d, u, "RULES");
        if (d->rules.n > before) d->rules.v[d->rules.n - 1].always = d->rules.v[d->rules.n - 1].user_level = true;
        free(u);
        if (native) {
            char *p = path_join(native, "RULES.md");
            before = d->rules.n;
            add_rule(d, p, "RULES@project");
            if (d->rules.n > before) d->rules.v[d->rules.n - 1].always = true;
            free(p);
        }
        /* agents provider (priority 70): .agent/rules and .agents/rules up the project walk, then in home */
        static const char *const AGENT_RULES[] = {".agent/rules", ".agents/rules"};
        for (size_t i = 0; trusted && i < project_walk.n; i++)
            for (size_t k = 0; k < ARRAY_LEN(AGENT_RULES); k++) {
                char *p = path_join(project_walk.v[i], AGENT_RULES[k]);
                scan_rules_dir(d, p, "agents", false);
                free(p);
            }
        for (size_t k = 0; k < ARRAY_LEN(AGENT_RULES); k++) {
            char *p = path_join(home, AGENT_RULES[k]);
            scan_rules_dir(d, p, "agents", true);
            free(p);
        }
        /* omp 55237d7e69 removed the Cursor, Windsurf, Cline and GitHub rule providers */
        /* builtin-defaults provider (priority 1): every other source wins a name conflict */
        if (settings_bool("ttsr.builtinRules", true)) {
            const char *pre = "prompts/coding-agent/discovery/builtin-rules/";
            for (size_t i = 0; i < omc_embedded_count; i++) {
                const char *nm = omc_embedded[i].name;
                if (!str_starts(nm, pre) || !str_ends(nm, ".md")) continue;
                char *base = xstrndup(nm + strlen(pre), strlen(nm) - strlen(pre) - 3);
                char *text = xstrndup((const char *)omc_embedded[i].data, omc_embedded[i].len);
                char *label = xasprintf("builtin-defaults:%s.md", base);
                rule_t *r = add_rule_text(d, text, label, base);
                if (r) r->builtin = r->user_level = true, r->provider = "builtin-defaults";
                free(label);
                free(base);
            }
        }
    }
    /* skills.ts loadSkills: `skills.enabled` is the master switch (managed skills included); the per-source
     * toggles gate native (.omc/.omp) and .agents/.agent user/project skills */
    if (!no_skills && settings_bool("skills.enabled", true)) {
        bool pi_project = settings_bool("skills.enablePiProject", true), pi_user = settings_bool("skills.enablePiUser", true);
        bool agents_project = settings_bool("skills.enableAgentsProject", true);
        bool agents_user = settings_bool("skills.enableAgentsUser", true);
        /* first wins, in omp provider-priority order: native (.omc/.omp project + agent dir, 100),
         * Claude project dirs (80), Agent Plugins (75), .agents/.agent (70), Claude Code plugins (70) */
        for (size_t i = 0; i < native_walk.n && pi_project; i++) { /* every ancestor's .omc/.omp skills, closest first */
            const char *pd[] = {".omc/skills", ".omp/skills"};
            for (size_t k = 0; k < 2; k++) {
                char *p = path_join(native_walk.v[i], pd[k]);
                scan_skills_dir_opt(d, p, true);
                free(p);
            }
        }
        if (pi_user) {
            char *u = path_join(agent, "skills");
            scan_skills_dir_opt(d, u, true);
            free(u);
        }
        /* claude.ts loadSkills: cwd up to the repo root (else home, else /), home skipped ($HOME/.claude is Claude
         * Code's user config, which omp 55237d7e69 stopped reading) */
        for (size_t i = 0; i < project_walk.n && settings_bool("skills.enableClaudeProject", true); i++) {
            char *p = path_join(project_walk.v[i], ".claude/skills");
            scan_skills_dir(d, p);
            free(p);
        }
        plugin_roots_t roots;
        plugin_roots_list(cwd, &roots);
        plugin_skills_standard(&roots, d);
        /* agents.ts getProjectPathCandidates: the same walk */
        for (size_t i = 0; i < project_walk.n && agents_project; i++) {
            const char *dirs[] = {".agent/skills", ".agents/skills"};
            for (size_t k = 0; k < ARRAY_LEN(dirs); k++) {
                char *p = path_join(project_walk.v[i], dirs[k]);
                scan_skills_dir(d, p);
                free(p);
            }
        }
        const char *uskills[] = {".agent/skills", ".agents/skills"};
        for (size_t i = 0; i < ARRAY_LEN(uskills) && agents_user; i++) {
            char *p = path_join(home, uskills[i]);
            scan_skills_dir(d, p);
            free(p);
        }
        plugin_skills_legacy(&roots, d);
        plugin_roots_free(&roots);
        /* codex.ts (70) and opencode.ts (55): project skills only */
        const char *tool_skills[] = {".codex/skills", ".opencode/skills"};
        for (size_t i = 0; i < ARRAY_LEN(tool_skills) && trusted; i++) {
            char *p = path_join(cwd, tool_skills[i]);
            scan_skills_dir(d, p);
            free(p);
        }
        /* `skills.customDirectories` (~ expanded, description required), after every provider */
        json_t *custom = settings_get("skills.customDirectories"), *cx;
        json_arr_foreach(custom, ci, cx) {
            if (!json_is_str(cx) || !*json_sv(cx)) continue;
            char *p = path_abs(json_sv(cx), config_base_dir(cwd));
            scan_skills_dir_opt(d, p, true);
            free(p);
        }
        scan_managed_skills(d);
        filter_skills(d);
        /* skills.manualSkills: matching skills leave the model's catalog and stay manually invocable */
        json_t *manual = settings_get("skills.manualSkills");
        if (json_is_arr(manual)) {
            const json_t *pat;
            json_arr_foreach(manual, i, pat) {
                glob_pat_t *g = json_sv(pat) ? glob_compile(json_sv(pat), 0) : NULL;
                for (size_t k = 0; g && k < d->skills.n; k++)
                    if (glob_pat_match(g, d->skills.v[k].name)) d->skills.v[k].hide = true;
                glob_pat_free(g);
            }
        }
        if (d->skills.n > 1) xqsort(d->skills.v, d->skills.n, sizeof(skill_t), cmp_skill);
    }
    free(native);
    strvec_free(&native_walk);
    strvec_free(&project_walk);
}

void discovery_free_skills(discovery_t *d) {
    for (size_t i = 0; i < d->skills.n; i++) {
        free(d->skills.v[i].name);
        free(d->skills.v[i].description);
        free(d->skills.v[i].path);
        free(d->skills.v[i].dir);
        free(d->skills.v[i].plugin_root);
    }
    vec_free(&d->skills);
}

void discovery_copy_skills(discovery_t *dst, const discovery_t *src) {
    discovery_free_skills(dst);
    for (size_t i = 0; src && i < src->skills.n; i++) {
        const skill_t *s = &src->skills.v[i];
        skill_t c = {xstrdup(s->name), xstrdup(s->description ? s->description : ""), s->path ? xstrdup(s->path) : NULL,
                     s->dir ? xstrdup(s->dir) : NULL, s->hide, s->managed, s->plugin_root ? xstrdup(s->plugin_root) : NULL};
        vec_push(&dst->skills, c);
    }
}

bool discovery_same_skills(const discovery_t *a, const discovery_t *b) {
    if (a->skills.n != b->skills.n) return false;
    for (size_t i = 0; i < a->skills.n; i++) {
        bool held = false;
        for (size_t k = 0; !held && k < b->skills.n; k++)
            held = str_eq(a->skills.v[i].name, b->skills.v[k].name) && str_eq(a->skills.v[i].path, b->skills.v[k].path);
        if (!held) return false;
    }
    return true;
}

void discovery_free(discovery_t *d) {
    for (size_t i = 0; i < d->files.n; i++) {
        free(d->files.v[i].path);
        free(d->files.v[i].content);
    }
    vec_free(&d->files);
    discovery_free_skills(d);
    for (size_t i = 0; i < d->rules.n; i++) rule_clear(&d->rules.v[i]);
    vec_free(&d->rules);
}

const skill_t *discovery_find_skill(const discovery_t *d, const char *name) {
    for (size_t i = 0; d && i < d->skills.n; i++)
        if (!strcmp(d->skills.v[i].name, name)) return &d->skills.v[i];
    return NULL;
}

const rule_t *discovery_find_rule(const discovery_t *d, const char *name) {
    for (size_t i = 0; d && i < d->rules.n; i++)
        if (!strcmp(d->rules.v[i].name, name)) return &d->rules.v[i];
    return NULL;
}

/* ---------- system prompt ---------- */

bool rule_disabled(const rule_t *r) {
    json_t *disabled = settings_get("ttsr.disabledRules"), *x;
    json_arr_foreach(disabled, i, x) {
        if (!json_is_str(x)) continue;
        char *t = str_trim(json_sv(x));
        bool hit = *t && !strcmp(t, r->name);
        free(t);
        if (hit) return true;
    }
    return r->builtin && !settings_bool("ttsr.builtinRules", true);
}

bool discovery_rule_listed(const rule_t *r) {
    if (rule_disabled(r)) return false;
    if (rule_has_trigger(r) && !r->ttsr_rejected && settings_bool("ttsr.enabled", true)) return false;
    return r->always || (r->description && *r->description);
}

static void push_url_doc(strvec_t *out, const char *name, const char *from, const char *to) {
    char *rel = xasprintf("coding-agent/prompts/internal-urls/%s.md", name);
    char *doc = prompt_load(rel);
    free(rel);
    if (!doc) return;
    char *t = str_trim(doc);
    if (from) {
        char *r = str_replace(t, from, to);
        free(t);
        t = r;
    }
    strvec_push_own(out, t);
    free(doc);
}

strvec_t internal_url_docs(const sysprompt_url_host_t *h) {
    /* omp InternalUrlRouter registration order: skill rule memory agent history session artifact local proc cfg
     * ssh security vault issue/pr mr git mcp omp. security/vault have no omc handler. */
    strvec_t out = {0};
    if (h->skill_uri_access) push_url_doc(&out, "skill", NULL, NULL);
    if (h->rule_count > 0) push_url_doc(&out, "rule", NULL, NULL);
    if (h->memory_local) push_url_doc(&out, "memory", NULL, NULL);
    { /* agent-protocol.ts: a subagent's `agent://all` is refused, so it goes unadvertised */
        json_t *c = json_obj();
        json_set_bool(c, "subagent", h->subagent);
        json_set_bool(c, "messaging", h->messaging); /* off: no `write = message`, no peer guidance (omp 00b6a639ce) */
        /* task.crossInstance (agent://peers, agent://<pid>) runs over omp's per-user daemon, which omc doesn't have */
        json_set_bool(c, "crossInstanceAgents", false);
        char *doc = prompt_render("coding-agent/prompts/internal-urls/agent.md", c);
        json_free(c);
        if (doc) {
            strvec_push_own(&out, str_trim(doc));
            free(doc);
        }
    }
    push_url_doc(&out, "history", NULL, NULL);
    push_url_doc(&out, "session", NULL, NULL);
    push_url_doc(&out, "local", NULL, NULL);
    push_url_doc(&out, "proc", NULL, NULL);
    if (h->settings_approval) push_url_doc(&out, "cfg", "omp settings", "omc settings");
    char *ssh = which("ssh");
    if (ssh) push_url_doc(&out, "ssh", NULL, NULL);
    free(ssh);
    char *gh = which("gh"); /* omp advertises issue:// / pr:// only when the gh CLI is installed */
    if (gh) push_url_doc(&out, "issue", NULL, NULL);
    free(gh);
    char *glab = which("glab"); /* mr:// only when the glab CLI is installed */
    if (glab) push_url_doc(&out, "mr", NULL, NULL);
    free(glab);
    push_url_doc(&out, "git", NULL, NULL);
    if (h->mcp_uri_access) push_url_doc(&out, "mcp", NULL, NULL);
    push_url_doc(&out, "omp", "omp://", "omc://");
    return out;
}

/* InternalUrlRouter.reference(): the protocol handlers' promptReference entries in registration order (proc, ssh
 * when the ssh CLI is installed, issue/pr when gh is, mr when glab is, git, help); the body of help://read/urls, inlined into the system
 * prompt when `read` is off */
strvec_t internal_url_reference(void) {
    strvec_t out = {0};
    push_url_doc(&out, "proc-reference", NULL, NULL);
    char *ssh = which("ssh");
    if (ssh) push_url_doc(&out, "ssh-reference", NULL, NULL);
    free(ssh);
    char *gh = which("gh");
    if (gh) push_url_doc(&out, "issue-reference", NULL, NULL);
    free(gh);
    char *glab = which("glab");
    if (glab) push_url_doc(&out, "mr-reference", NULL, NULL);
    free(glab);
    push_url_doc(&out, "git-reference", NULL, NULL);
    push_url_doc(&out, "help-reference", NULL, NULL);
    return out;
}


/* `imports`: a file read here expands its `@path` imports (APPEND_SYSTEM.md, omp b11df904a7) */
static char *load_override(const char *cwd, const char *name, bool imports) {
    const char *dirs[] = {".omc", ".omp"};
    char *found = NULL, *c = NULL;
    for (size_t i = 0; i < 2 && !c && project_trusted(); i++) {
        char *p = path_join3(cwd, dirs[i], name);
        c = read_nonempty(p);
        if (c) found = p;
        else free(p);
    }
    if (!c) {
        char *p = omc_agent_path(name);
        c = read_nonempty(p);
        if (c) found = p;
        else free(p);
    }
    if (c && imports) {
        char *e = at_imports_expand(c, found);
        free(c);
        c = e;
    }
    free(found);
    return c;
}

/* skills.ts loadSkills: `skills.ignoredSkills` drops matching authored skills, `skills.includeSkills` (the
 * `--skills` flag) keeps only matching ones, a `skill:<name>` entry of the effective disabledExtensions (minus
 * enabledExtensions) hides that skill; managed skills are exempt (Bun.Glob name matching) */
static bool skill_name_matches(const json_t *patterns, const char *name) {
    json_t *p;
    json_arr_foreach(patterns, i, p) if (json_is_str(p) && glob_match(json_sv(p), name, 0)) return true;
    return false;
}

static bool skill_disabled(const char *name) {
    char *id = xasprintf("skill:%s", name);
    bool r = settings_extension_disabled(id);
    free(id);
    return r;
}

static void filter_skills(discovery_t *d) {
    json_t *inc = settings_get("skills.includeSkills"), *ign = settings_get("skills.ignoredSkills");
    bool any_disabled = json_len(settings_get("disabledExtensions")) > 0;
    if (!json_len(inc) && !json_len(ign) && !any_disabled) return;
    size_t w = 0;
    for (size_t i = 0; i < d->skills.n; i++) {
        skill_t *s = &d->skills.v[i];
        bool keep = s->managed || ((!json_len(ign) || !skill_name_matches(ign, s->name)) &&
                                   (!json_len(inc) || skill_name_matches(inc, s->name)) &&
                                   (!any_disabled || !skill_disabled(s->name)));
        if (keep) d->skills.v[w++] = *s;
        else {
            free(s->name);
            free(s->description);
            free(s->path);
            free(s->dir);
            free(s->plugin_root);
        }
    }
    d->skills.n = w;
}

/* filterSkillsByAllowlist: keep the skills whose name one of `allow`'s exact names or globs matches (Bun.Glob) */
void discovery_keep_skills(discovery_t *d, const json_t *allow) {
    size_t w = 0;
    for (size_t i = 0; i < d->skills.n; i++) {
        skill_t *s = &d->skills.v[i];
        if (skill_name_matches(allow, s->name)) {
            d->skills.v[w++] = *s;
            continue;
        }
        free(s->name);
        free(s->description);
        free(s->path);
        free(s->dir);
        free(s->plugin_root);
    }
    d->skills.n = w;
}

/* compileModelPatterns + matchModelPattern (utils/model-patterns.ts): the value of the longest key occurring in
 * `model` (case-insensitive substring; equal lengths keep key order) */
static const char *model_pattern_match(const json_t *record, const char *model) {
    if (!json_is_obj(record) || !model || !*model) return NULL;
    const char *best = NULL;
    size_t best_len = 0;
    const char *k;
    json_t *v;
    json_obj_foreach(record, i, k, v) {
        size_t n = strlen(k);
        if (!json_is_str(v) || (best && n <= best_len) || !str_istr(model, k)) continue;
        best = json_sv(v);
        best_len = n;
    }
    return best;
}

/* validateSystemPromptTemplates: blank model patterns and template paths that are neither absolute nor `~/`-relative
 * make the setting invalid, which leaves its default (no per-model templates) */
static const json_t *system_prompt_templates(void) {
    const json_t *rec = settings_get("systemPromptTemplates");
    if (!json_is_obj(rec)) return NULL;
    const char *k;
    json_t *v;
    json_obj_foreach(rec, i, k, v) {
        char *t = str_trim(k);
        bool blank = !*t;
        free(t);
        const char *p = json_sv(v);
        if (blank || !p || !(path_is_absolute(p) || !strncmp(p, "~/", 2))) {
            LOGW("systemPromptTemplates: invalid entry \"%s\" (blank model pattern, or a template path that is not "
                 "absolute or ~/-relative); ignoring the setting", k);
            return NULL;
        }
    }
    return rec;
}

/* discoverSystemPromptOverride: project (.omc/.omp) then user (agent dir); a blank template is ignored */
static void discover_system_override(const char *cwd, char **text, char **templ, char **templ_path) {
    for (int level = project_trusted() ? 0 : 1; level < 2; level++) {
        const char *dirs[] = {".omc", ".omp"};
        for (size_t k = 0; k < (level ? 1u : 2u); k++) {
            char *tp = level ? omc_agent_path("SYSTEM.md") : path_join3(cwd, dirs[k], "SYSTEM.md");
            char *t = read_nonempty(tp);
            if (t) { /* discoverSystemPromptOverride: SYSTEM.md expands its `@path` imports */
                *text = at_imports_expand(t, tp);
                free(t);
                free(tp);
                return;
            }
            free(tp);
        }
        for (size_t k = 0; k < (level ? 1u : 2u); k++) {
            char *tp = level ? omc_agent_path("SYSTEM_TEMPLATE.md") : path_join3(cwd, dirs[k], "SYSTEM_TEMPLATE.md");
            char *t = read_nonempty(tp);
            if (t) {
                *templ = t;
                *templ_path = tp;
                return;
            }
            free(tp);
        }
    }
}

/* resolvePromptInput: a file's contents (`imports`: with its `@path` imports expanded), else the literal text */
static char *maybe_file(const char *s, bool imports) {
    if (!s) return NULL;
    char *p = path_expand_home(s);
    if (fs_is_file(p)) {
        char *c = fs_read(p, NULL);
        if (c && imports) { /* literal text is never expanded */
            char *e = at_imports_expand(c, p);
            free(c);
            c = e;
        }
        free(p);
        return c;
    }
    free(p);
    return xstrdup(s);
}

/* readPromptFile (sdk.ts): a CLI prompt file named at launch, read on every rebuild; a later read that fails (a mid-save
 * truncation, a moved file; for a template also an empty or malformed one) keeps the text the model already has */
static pthread_mutex_t g_prompt_files_mu = PTHREAD_MUTEX_INITIALIZER;
typedef enum { PF_TEXT, PF_IMPORTS, PF_TEMPLATE } prompt_file_kind_t;
static char *prompt_file(json_t *loaded, const char *path, prompt_file_kind_t kind) {
    char *t = fs_read(path, NULL);
    if (t && kind == PF_IMPORTS) {
        char *e = at_imports_expand(t, path);
        free(t);
        t = e;
    } else if (t && kind == PF_TEMPLATE) {
        char *tr = str_trim(t), *err = NULL;
        if (!*tr || !tpl_check(t, &err)) {
            free(t);
            t = NULL;
        }
        free(err);
        free(tr);
    }
    pthread_mutex_lock(&g_prompt_files_mu);
    if (t) json_set_str(loaded, path, t);
    else if (json_get_str(loaded, path)) {
        LOGW("Prompt file unreadable; keeping its last loaded text (path %s)", path);
        t = xstrdup(json_get_str(loaded, path));
    }
    pthread_mutex_unlock(&g_prompt_files_mu);
    return t;
}

/* bytes of the JS `\s` character at p (ASCII whitespace, NBSP, U+1680, U+2000-U+200A, U+2028/9, U+202F, U+205F, U+3000,
 * U+FEFF), 0 when it is none */
static size_t js_space_len(const char *p) {
    const unsigned char *u = (const unsigned char *)p;
    if (*u == ' ' || (*u >= '\t' && *u <= '\r')) return 1;
    if (u[0] == 0xC2 && u[1] == 0xA0) return 2;
    if (u[0] == 0xE1 && u[1] == 0x9A && u[2] == 0x80) return 3;
    if (u[0] == 0xE2 && u[1] == 0x80 && ((u[2] >= 0x80 && u[2] <= 0x8A) || u[2] == 0xA8 || u[2] == 0xA9 || u[2] == 0xAF)) return 3;
    if (u[0] == 0xE2 && u[1] == 0x81 && u[2] == 0x9F) return 3;
    if (u[0] == 0xE3 && u[1] == 0x80 && u[2] == 0x80) return 3;
    if (u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) return 3;
    return 0;
}

char *discovery_skill_description(const char *description) {
    sb_t b = SB_INIT;
    bool gap = false;
    for (const char *p = description ? description : ""; *p;) {
        size_t n = js_space_len(p);
        if (n) {
            gap = b.len > 0;
            p += n;
            continue;
        }
        if (gap) sb_putc(&b, ' ');
        gap = false;
        sb_putc(&b, *p++);
    }
    return sb_detach(&b);
}

/* ---------- model instructions (session/model-instructions.ts) ---------- */

#define MI_GLOB_RULE "must be a glob or a non-empty list of globs, without surrounding spaces"

static bool mi_glob_ok(const json_t *v) {
    if (!json_is_str(v)) return false;
    const char *s = json_sv(v);
    char *t = str_trim(s);
    bool ok = *s && !strcmp(t, s);
    free(t);
    return ok;
}

/* globList: a glob or a non-empty list of them */
static bool mi_glob_list(const json_t *v) {
    if (json_is_str(v)) return mi_glob_ok(v);
    if (!json_is_arr(v) || !json_len(v)) return false;
    json_t *x;
    json_arr_foreach(v, i, x) if (!mi_glob_ok(x)) return false;
    return true;
}

static bool mi_glob_any(const json_t *v, const char *provider, const char *id) {
    if (json_is_str(v)) return mr_model_glob(json_sv(v), provider, id);
    json_t *x;
    json_arr_foreach(v, i, x) if (mr_model_glob(json_sv(x), provider, id)) return true;
    return false;
}

/* parseModelInstructionFile: {models, exclude, at, text}, or NULL with *err naming every problem (parseFrontmatter
 * with level "fatal" and no repair: CRLF normalized, kebab-case keys camelCased, a frontmatter that is not a mapping
 * read as none) */
static json_t *mi_parse(const char *content, const char *path, const strvec_t *anchors, char **err) {
    char *crlf = str_replace(content, "\r\n", "\n");
    char *norm = str_replace(crlf, "\r", "\n");
    free(crlf);
    json_t *fm = NULL;
    char *body = NULL;
    const char *end = !strncmp(norm, "---", 3) ? strstr(norm + 3, "\n---") : NULL;
    if (end) {
        size_t ml = end > norm + 4 ? (size_t)(end - (norm + 4)) : 0;
        char *yerr = NULL;
        json_t *y = yaml_parse(ml ? norm + 4 : "", ml, &yerr);
        if (yerr) {
            *err = xasprintf("Failed to parse YAML frontmatter (%s): %s", path, yerr);
            free(yerr);
            json_free(y);
            free(norm);
            return NULL;
        }
        fm = json_obj();
        const char *k;
        json_t *v;
        if (json_is_obj(y)) json_obj_foreach(y, i, k, v) {
            sb_t key = SB_INIT;
            sb_append(&key, "");
            for (const char *p = k; *p; p++) {
                if (*p == '-' && p[1] >= 'a' && p[1] <= 'z') sb_putc(&key, (char)(*++p - 'a' + 'A'));
                else sb_putc(&key, *p);
            }
            json_set(fm, sb_cstr(&key), json_clone(v));
            sb_free(&key);
        }
        json_free(y);
        body = str_trim(end + 4);
    } else {
        fm = json_obj();
        body = xstrdup(norm);
    }
    free(norm);
    sb_t probs = SB_INIT;
    const char *k;
    json_t *v;
    json_obj_foreach(fm, i, k, v) if (!str_eq(k, "models") && !str_eq(k, "exclude") && !str_eq(k, "at")) {
        char *q = json_quote(k);
        sb_appendf(&probs, "%sunknown key %s", probs.len ? "; " : "", q);
        free(q);
    }
    const json_t *models = json_get(fm, "models"), *exclude = json_get(fm, "exclude"), *atv = json_get(fm, "at");
    if (!mi_glob_list(models)) sb_appendf(&probs, "%smodels " MI_GLOB_RULE, probs.len ? "; " : "");
    if (exclude && !mi_glob_list(exclude)) sb_appendf(&probs, "%sexclude " MI_GLOB_RULE, probs.len ? "; " : "");
    const char *at = !atv || json_is_null(atv) ? "append" : json_sv(atv);
    if (!at || !strvec_contains(anchors, at)) {
        sb_appendf(&probs, "%sat must be one of ", probs.len ? "; " : "");
        for (size_t i = 0; i < anchors->n; i++) sb_appendf(&probs, "%s%s", i ? ", " : "", anchors->v[i]);
    }
    if (!*body) sb_appendf(&probs, "%sbody must not be empty", probs.len ? "; " : "");
    json_t *out = NULL;
    if (probs.len) *err = xasprintf("%s: %s", path, sb_cstr(&probs));
    else {
        out = json_obj();
        json_set(out, "models", json_clone(models));
        json_set(out, "exclude", exclude ? json_clone(exclude) : json_arr());
        json_set_str(out, "at", at);
        json_set_str(out, "text", body);
    }
    sb_free(&probs);
    free(body);
    json_free(fm);
    return out;
}

typedef struct {
    char *name;
    bool project;
    json_t *file;
} mi_file_t;

/* compileModelInstructions' order: user files first, then by name (localeCompare: case-insensitive first, lowercase
 * before uppercase on ties) */
static int mi_cmp(const void *a, const void *b) {
    const mi_file_t *x = a, *y = b;
    if (x->project != y->project) return x->project ? 1 : -1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : -strcmp(x->name, y->name);
}

json_t *discovery_model_instructions(const char *cwd, const char *provider, const char *id) {
    json_t *out = json_arr();
    if (!provider || !id) return out;
    /* builtin getConfigDirs: the project's .omc (or .omp) unless cwd is home, then the agent dir; each only when it
     * is a non-empty directory. The project file of a name comes first, so it shadows the user one. */
    char *dirs[2] = {0};
    bool project[2] = {true, false};
    if (strcmp(cwd, home_dir()) != 0 && project_trusted()) {
        const char *pd[] = {".omc", ".omp"};
        for (size_t k = 0; k < 2 && !dirs[0]; k++) {
            char *cd = path_join(cwd, pd[k]);
            if (fs_is_dir(cd) && dir_nonempty(cd)) dirs[0] = cd;
            else free(cd);
        }
    }
    if (fs_is_dir(omc_agent_dir()) && dir_nonempty(omc_agent_dir())) dirs[1] = xstrdup(omc_agent_dir());
    VEC(mi_file_t) files = {0};
    strvec_t anchors = {0};
    for (size_t d = 0; d < 2; d++) {
        if (!dirs[d]) continue;
        char *mdir = path_join(dirs[d], "model-instructions");
        dirlist_t dl;
        if (fs_list_dir(mdir, &dl) == 0) {
            for (size_t i = 0; i < dl.n; i++) {
                const char *fn = dl.v[i].name;
                if (dl.v[i].is_dir || fn[0] == '.' || !str_ends(fn, ".md")) continue;
                char *name = xstrndup(fn, strlen(fn) - 3);
                bool shadowed = false;
                for (size_t j = 0; j < files.n && !shadowed; j++) shadowed = str_eq(files.v[j].name, name);
                char *p = path_join(mdir, fn);
                char *content = shadowed ? NULL : fs_read(p, NULL);
                if (content) {
                    /* the valid `at` values: the bundled template's anchors, then `append` */
                    if (!anchors.n) {
                        size_t n = 0;
                        const char *t = embed_get("prompts/coding-agent/prompts/system/system-prompt.md", &n);
                        tpl_blocks(t, &anchors, NULL);
                        strvec_push(&anchors, "append");
                    }
                    char *err = NULL;
                    json_t *f = mi_parse(content, p, &anchors, &err);
                    if (f) {
                        mi_file_t m = {.name = name, .project = project[d], .file = f};
                        vec_push(&files, m);
                        name = NULL;
                    } else {
                        LOGW("Skipped model instruction file (warning %s)", err);
                        free(err);
                    }
                    free(content);
                }
                free(p);
                free(name);
            }
            dirlist_free(&dl);
        }
        free(mdir);
        free(dirs[d]);
    }
    strvec_free(&anchors);
    if (files.n) xqsort(files.v, files.n, sizeof *files.v, mi_cmp);
    for (size_t i = 0; i < files.n; i++) {
        json_t *f = files.v[i].file;
        if (mi_glob_any(json_get(f, "models"), provider, id) && !mi_glob_any(json_get(f, "exclude"), provider, id)) {
            json_t *e = json_obj();
            json_set_str(e, "at", json_get_str(f, "at"));
            json_set_str(e, "text", json_get_str(f, "text"));
            json_push(out, e);
        }
        json_free(f);
        free(files.v[i].name);
    }
    vec_free(&files);
    return out;
}

/* renderBase's placement: each instruction at its anchor when the template declares it; the others (and `append`)
 * are left for the project block's append slot */
typedef struct {
    const json_t *instructions;
    strvec_t unplaced;
} mi_place_t;

static void place_instructions(void *ud, tpl_doc_t *d, const char *tpl) {
    mi_place_t *mp = ud;
    strvec_free(&mp->unplaced);
    memset(&mp->unplaced, 0, sizeof mp->unplaced);
    if (!json_len(mp->instructions)) return;
    strvec_t declared = {0};
    tpl_blocks(tpl, &declared, NULL);
    json_t *x;
    json_arr_foreach(mp->instructions, i, x) {
        const char *at = json_get_str(x, "at"), *text = json_get_str(x, "text");
        if (!str_eq(at, "append") && strvec_contains(&declared, at)) tpl_doc_add(d, at, TPL_APPEND, text, 0);
        else strvec_push(&mp->unplaced, text);
    }
    strvec_free(&declared);
}

json_t *build_system_prompt(const sysprompt_opts_t *o) {
    json_t *data = json_obj();
    json_t *tools = json_arr();
    json_t *refs = json_obj();
    json_t *info = json_arr();
    for (size_t i = 0; o->tool_names && i < o->tool_names->n; i++) {
        json_push_str(tools, o->tool_names->v[i]);
        const char *ref = o->tool_refs ? json_get_str(o->tool_refs, o->tool_names->v[i]) : NULL;
        if (!ref) ref = o->tool_names->v[i];
        json_set_str(refs, o->tool_names->v[i], ref);
        json_t *ti = json_obj();
        json_set_str(ti, "name", ref);
        const char *lbl = o->tool_labels ? json_get_str(o->tool_labels, o->tool_names->v[i]) : NULL;
        json_set_str(ti, "label", lbl ? lbl : "");
        json_push(info, ti);
    }
    /* mounted tool commands count as present for prompt gates and are referred to by their bare name, which is also
     * the command to run; the Tool Inventory list stays limited to tools with a top-level definition */
    json_t *xe;
    bool dynamic = false;
    json_arr_foreach(o->mounted_commands, xi, xe) {
        const char *n = json_get_str(xe, "name");
        dynamic |= json_get_bool(xe, "dynamic", false);
        if (!n || json_get(refs, n)) continue;
        json_push_str(tools, n);
        json_set_str(refs, n, n);
    }
    json_set(data, "tools", tools);
    json_set(data, "toolRefs", refs);
    json_set(data, "toolInfo", info);
    json_set_bool(data, "toolListMode", true);
    json_set(data, "mountedCommands", o->mounted_commands ? json_clone(o->mounted_commands) : json_arr());
    json_set_bool(data, "hasDynamicToolCommands", dynamic);
    json_set_str(data, "toolCommandDocs", o->tool_command_docs ? o->tool_command_docs : "");
    json_set_bool(data, "autoQaEnabled", o->auto_qa);
    json_set_bool(data, "intentTracing", agent_intent_tracing());
    json_set_str(data, "intentField", agent_intent_tracing() ? INTENT_FIELD : "");
    json_t *env = json_arr();
    struct utsname un;
    if (uname(&un) == 0) {
        json_t *e1 = json_obj();
        json_set_str(e1, "label", "OS");
        char *v = xasprintf("%s %s", !strcmp(un.sysname, "Linux") ? "linux" : !strcmp(un.sysname, "Darwin") ? "darwin" : un.sysname,
                            un.release);
        json_set_str(e1, "value", v);
        free(v);
        json_push(env, e1);
        json_t *e2 = json_obj();
        json_set_str(e2, "label", "Arch");
        json_set_str(e2, "value", !strcmp(un.machine, "aarch64") ? "arm64" : !strcmp(un.machine, "x86_64") ? "x64" : un.machine);
        json_push(env, e2);
    }
#ifdef __linux__
    /* describeResourceLimits: inside a container free and nproc show the host's memory and CPUs, so the cgroup's
     * tighter limits are named */
    {
        int64_t mem;
        double cpu;
        discovery_cgroup_limits("/", &mem, &cpu);
        int64_t host_mem = (int64_t)sysconf(_SC_PHYS_PAGES) * (int64_t)sysconf(_SC_PAGESIZE);
        cpu_set_t cs;
        int host_cpus = sched_getaffinity(0, sizeof cs, &cs) == 0 ? CPU_COUNT(&cs) : (int)sysconf(_SC_NPROCESSORS_ONLN);
        if (mem >= 0 && mem < host_mem) {
            char *a = fmt_bytes(mem), *b = fmt_bytes(host_mem);
            json_t *e = json_obj();
            json_set_str(e, "label", "Memory limit");
            json_set(e, "value", json_str_own(xasprintf("%s (cgroup; free/meminfo show the host's %s)", a, b)));
            json_push(env, e);
            free(a);
            free(b);
        }
        if (cpu >= 0 && cpu < host_cpus) {
            char *c = js_to_fixed(cpu, 2); /* Number(cores.toFixed(2)) */
            if (strchr(c, '.')) {
                size_t n = strlen(c);
                while (c[n - 1] == '0') c[--n] = 0;
                if (c[n - 1] == '.') c[--n] = 0;
            }
            json_t *e = json_obj();
            json_set_str(e, "label", "CPU limit");
            json_set(e, "value", json_str_own(xasprintf("%s %s (cgroup quota; nproc shows %d)", c, str_eq(c, "1") ? "core" : "cores", host_cpus)));
            json_push(env, e);
            free(c);
        }
    }
#endif
    json_set(data, "environment", env);
    json_t *cf = json_arr();
    for (size_t i = 0; o->disc && !o->subagent && i < o->disc->files.n; i++) {
        json_t *f = json_obj();
        json_set_str(f, "path", o->disc->files.v[i].path); /* absolute, as omp renders it */
        json_set_str(f, "content", o->disc->files.v[i].content);
        json_push(cf, f);
    }
    /* each additional workspace root contributes its own context files (AGENTS.md, ...), deduped against the
     * ones already loaded (system-prompt.ts loadProjectContextFiles per root + dedupeContainedContextFiles) */
    for (size_t r = 0; o->additional_roots && o->disc && !o->subagent && r < o->additional_roots->n; r++) {
        if (str_eq(o->additional_roots->v[r], o->cwd)) continue;
        discovery_t extra;
        discover_all(o->additional_roots->v[r], &extra, false, true, true);
        for (size_t i = 0; i < extra.files.n; i++) {
            bool dup = false;
            json_t *f;
            json_arr_foreach(cf, k, f) dup |= str_eq(json_get_str(f, "path"), extra.files.v[i].path) ||
                                             str_eq(json_get_str(f, "content"), extra.files.v[i].content);
            if (dup) continue;
            json_t *nf = json_obj();
            json_set_str(nf, "path", extra.files.v[i].path);
            json_set_str(nf, "content", extra.files.v[i].content);
            json_push(cf, nf);
        }
        discovery_free(&extra);
    }
    /* omp e11a302d3a: a fence a file leaves open is closed at its end, so it never leaves the rest of the prompt
     * unformatted; v19.4: rendering no longer formats, so each file is formatted on its own */
    json_t *cfe;
    json_arr_foreach(cf, i, cfe) {
        char *closed = prompt_close_code_fence(json_get_str(cfe, "content"));
        char *fmt = prompt_format(closed);
        json_set_str(cfe, "content", fmt);
        free(fmt);
        free(closed);
    }
    json_set(data, "contextFiles", cf);
    json_t *roots = json_arr();
    for (size_t r = 0; o->additional_roots && r < o->additional_roots->n; r++)
        if (!str_eq(o->additional_roots->v[r], o->cwd)) json_push_str(roots, o->additional_roots->v[r]);
    json_set(data, "additionalWorkspaceRoots", roots);
    json_t *skills = json_arr(), *rules = json_arr(), *always = json_arr();
    bool has_read = o->tool_names && strvec_contains(o->tool_names, "read");
    /* sdk.ts: skills: cfgSkillful ? skills : [] (the `skillful` setting, /skillful session override) */
    bool skillful = settings_bool("skillful", true);
    for (size_t i = 0; o->disc && has_read && skillful && i < o->disc->skills.n; i++) {
        if (o->disc->skills.v[i].hide) continue;
        json_t *s = json_obj();
        json_set_str(s, "name", o->disc->skills.v[i].name);
        char *desc = discovery_skill_description(o->disc->skills.v[i].description);
        json_set_str(s, "description", desc);
        free(desc);
        json_push(skills, s);
    }
    for (size_t i = 0; o->disc && i < o->disc->rules.n; i++) {
        const rule_t *r = &o->disc->rules.v[i];
        if (!discovery_rule_listed(r)) continue;
        json_t *x = json_obj();
        json_set_str(x, "name", r->name);
        json_set_str(x, "description", r->description);
        json_set_str(x, "content", r->content);
        json_t *g = json_arr();
        for (size_t k = 0; k < r->globs.n; k++) json_push_str(g, r->globs.v[k]);
        json_set(x, "globs", g);
        json_push(r->always ? always : rules, x);
    }
    json_set(data, "skills", skills);
    json_set(data, "rules", rules);
    json_set(data, "alwaysApplyRules", always);
    json_t *urls = json_arr();
    sysprompt_url_host_t host = {
        .skill_uri_access = json_len(skills) > 0,
        .rule_count = json_len(rules),
        .memory_local = !o->no_memory && str_eq(memory_backend(), "local"),
        .settings_approval = o->tui_transcript,
        .subagent = o->subagent,
        .messaging = o->irc_enabled,
        .mcp_uri_access = !o->no_mcp_servers,
    };
    strvec_t docs = internal_url_docs(&host);
    for (size_t i = 0; i < docs.n; i++) json_push_str(urls, docs.v[i]);
    strvec_free(&docs);
    json_set(data, "internalUrls", urls);
    json_t *uref = json_arr();
    strvec_t refs_doc = internal_url_reference();
    for (size_t i = 0; i < refs_doc.n; i++) json_push_str(uref, refs_doc.v[i]);
    strvec_free(&refs_doc);
    json_set(data, "internalUrlReference", uref);
    json_set_str(data, "cwd", o->cwd);
    json_set_str(data, "model", settings_bool("includeModelInPrompt", true) && o->model_name ? o->model_name : "");
    /* delegation (sdk.ts buildSystemPrompt options): model catalog bias, task.eager/batch/maxConcurrency, IRC */
    const char *bias = o->delegation_bias ? o->delegation_bias : "balanced";
    /* sdk.ts: task.eager shapes only the main agent's prompt; subagents follow their model's own policy */
    const char *eager = o->subagent ? "default" : settings_str("task.eager", "default");
    bool eager_tasks = !str_eq(eager, "default");
    /* an explicit eager-tasks mode lifts balanced/restrained wording to eager; gated has its own eager-tasks text */
    json_set_str(data, "delegationTier", eager_tasks && !str_eq(bias, "gated") ? "eager" : bias);
    json_set_bool(data, "eagerTasks", eager_tasks);
    json_set_bool(data, "eagerTasksAlways", str_eq(eager, "always"));
    json_set_bool(data, "taskBatch", settings_bool("task.batch", true));
    json_set_bool(data, "taskIrcEnabled", o->irc_enabled);
    bool scout = true;
    json_t *dis = settings_get("task.disabledAgents"), *dv;
    json_arr_foreach(dis, di, dv) if (str_eq(json_sv(dv), "scout")) scout = false;
    json_set_bool(data, "scoutAvailable", scout);
    json_set_bool(data, "renderMermaid", false);
    /* renderBlocks (omp 486054d7bc): the TUI transcript draws `:::` rich blocks, file:line chips and diff fences */
    json_set_bool(data, "renderBlocks", o->tui_transcript);
    json_set_bool(data, "subagent", o->subagent);
    /* interactiveChrome: a reader sees the reply rendered (TUI, RPC/ACP); a print run's reply is read as plain text */
    json_set_bool(data, "interactiveChrome", !o->print_mode);
    /* personality: "none" (and every subagent: sdk.ts passes "none" for agentKind "sub", and for a print run) skips
     * the file lookup */
    const char *pers = o->subagent || o->print_mode ? "none" : settings_str("personality", "default");
    char *pfile = pers && strcmp(pers, "none") != 0 ? load_override(o->cwd, "PERSONALITY.md", false) : NULL;
    if (pfile) {
        json_set_str(data, "personality", pfile);
        free(pfile);
    } else if (pers && strcmp(pers, "none") != 0) {
        char *rel = xasprintf("coding-agent/prompts/system/personalities/%s.md", pers);
        char *pt = prompt_load(rel);
        free(rel);
        if (pt) {
            char *t = str_trim(pt);
            json_set_str(data, "personality", t);
            free(t);
            free(pt);
        }
    }
    char *append = o->append_prompt_file ? prompt_file(o->prompt_files, o->append_prompt_file, PF_IMPORTS) : maybe_file(o->append_prompt, true);
    if (!append) append = load_override(o->cwd, "APPEND_SYSTEM.md", true);
    /* composeAppendPrompt: generated blocks (memory, auto-learn) then the user's append in its own section */
    if (o->generated_append && *o->generated_append) {
        char *ua = append ? str_trim(append) : NULL;
        if (!ua || !*ua) {
            free(append);
            append = xstrdup(o->generated_append);
        } else { /* prompt.doc(userAppendPromptTemplate, { userAppend }).block("generated").append(part) */
            json_t *uc = json_obj();
            json_set_str(uc, "userAppend", append);
            tpl_doc_t *d = prompt_doc("coding-agent/prompts/system/user-append.md", uc);
            tpl_doc_add(d, "generated", TPL_APPEND, o->generated_append, 0);
            free(append);
            append = prompt_doc_render(d);
            tpl_doc_free(d);
            json_free(uc);
        }
        free(ua);
    }
    json_set_str(data, "appendPrompt", append ? append : "");
    char *custom = o->custom_prompt_file ? prompt_file(o->prompt_files, o->custom_prompt_file, PF_TEXT) : maybe_file(o->custom_prompt, false);
    /* explicit prompt inputs win over discovered SYSTEM.md / SYSTEM_TEMPLATE.md (project level first; at one
     * level the literal SYSTEM.md wins over the template) */
    char *templ = o->template_file && !custom ? prompt_file(o->prompt_files, o->template_file, PF_TEMPLATE) : NULL;
    char *templ_file = templ ? xstrdup(o->template_file) : NULL;
    if (!custom && !templ) discover_system_override(o->cwd, &custom, &templ, &templ_file);
    /* systemPromptTemplates (omp 8a09723b3f..f79f5c869c): a per-model file is discovered input like
     * SYSTEM_TEMPLATE.md, read only when no prompt above applies; missing or empty falls back to the bundled prompt */
    const char *mtp = !custom && !templ ? model_pattern_match(system_prompt_templates(), o->model_key) : NULL;
    if (mtp) {
        char *file = path_expand_home(mtp);
        size_t n = 0;
        char *t = fs_is_file(file) ? fs_read(file, &n) : NULL;
        char *trimmed = t ? str_trim(t) : NULL;
        if (!t) LOGW("systemPromptTemplates template not found; using the bundled prompt (model %s, path %s)", o->model_key, file);
        else if (!*trimmed) LOGW("Ignoring empty systemPromptTemplates template; using the bundled prompt (model %s, path %s)", o->model_key, file);
        else {
            templ = xstrdup(t);
            free(templ_file);
            templ_file = xstrdup(file);
        }
        free(trimmed);
        free(t);
        free(file);
    }
    json_t *blocks = json_arr();
    char *rendered = NULL;
    const ai_model_t *im = o->instruction_model;
    json_t *instructions = im ? discovery_model_instructions(o->cwd, im->provider, im->id) : json_arr();
    mi_place_t mp = {.instructions = instructions};
    if (templ) {
        /* a user-authored template renders missing values as nothing; an invalid one is ignored for the bundled
         * prompt */
        tpl_opts_t to = {.lenient = true, .name = templ_file};
        char *err = NULL;
        tpl_doc_t *td = tpl_doc_new(templ, data, &to);
        place_instructions(&mp, td, templ);
        rendered = tpl_doc_render(td, &err);
        tpl_doc_free(td);
        if (!rendered)
            LOGW("Ignoring invalid system prompt template file; using the bundled prompt (path %s, error %s)",
                 templ_file ? templ_file : "", err ? err : "?");
        free(err);
        free(templ);
    }
    free(templ_file);
    if (rendered) {
        /* the user's template */
    } else if (custom) {
        json_set_str(data, "customPrompt", custom);
        rendered = prompt_render_doc("coding-agent/prompts/system/custom-system-prompt.md", data, place_instructions, &mp);
    } else {
        rendered = prompt_render_doc("coding-agent/prompts/system/system-prompt.md", data, place_instructions, &mp);
        char *fixed = str_replace(rendered, "You are omp's trusted coding assistant.", "You are omc's trusted coding assistant.");
        free(rendered);
        rendered = fixed;
    }
    json_push_str(blocks, rendered);
    free(rendered);
    /* prompt.doc(projectPromptTemplate, data).block("append").append(resolvedAppendPrompt) */
    tpl_doc_t *pd = prompt_doc("coding-agent/prompts/system/project-prompt.md", data);
    if (append && *append) tpl_doc_add(pd, "append", TPL_APPEND, append, 0);
    for (size_t i = 0; i < mp.unplaced.n; i++) tpl_doc_add(pd, "append", TPL_APPEND, mp.unplaced.v[i], 0);
    strvec_free(&mp.unplaced);
    json_free(instructions);
    char *proj = prompt_doc_render(pd);
    tpl_doc_free(pd);
    char *pt = str_trim(proj);
    if (*pt) json_push_str(blocks, pt);
    free(pt);
    free(proj);
    free(custom);
    free(append);
    json_free(data);
    return blocks;
}
