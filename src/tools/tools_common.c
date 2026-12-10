#include "tools.h"
#include "leftover.h"
#include "toolcmd.h"
#include "patch.h"
#include "ai/judgment_native.h"
#include "config/model_resolver.h"
#include "coding/memory.h"
#include "jobs.h"
#include "artifacts.h"
#include "config/settings.h"

#include "core/fs.h"
#include "core/proc.h"
#include <unistd.h>
#include "prompt/template.h"
#include "shell.h"
#include "iurl.h"

/* ---------- env ---------- */

tool_env_t *tool_env_new(const char *cwd) {
    tool_env_t *e = xcalloc(1, sizeof(*e));
    e->cwd = cwd ? path_abs(cwd, NULL) : get_cwd();
    edit_store_init(&e->store);
    e->todo.phases = json_arr();
    e->edit_mode = xstrdup("hashline");
    hmap_init(&e->read_repeats);
    pthread_mutex_init(&e->mu, NULL);
    return e;
}

/* a fresh ToolConversationState (omp 84f5adc3bb): /new and session switches start tools fresh — hashline snapshots,
 * conflict:// ids and repeat-read counts do not carry over from the previous conversation */
void tool_env_reset_conversation(tool_env_t *e) {
    if (!e) return;
    pthread_mutex_lock(&e->mu);
    edit_store_free(&e->store);
    edit_store_init(&e->store);
    conflict_history_free(e->conflicts);
    e->conflicts = NULL;
    hmap_free(&e->read_repeats, free);
    hmap_init(&e->read_repeats);
    pthread_mutex_unlock(&e->mu);
}

void tool_env_free(tool_env_t *e) {
    if (!e) return;
    free(e->cwd);
    edit_store_free(&e->store);
    json_free(e->todo.phases);
    free(e->edit_mode);
    artifacts_unref(e->artifacts);
    free(e->local_dir);
    shell_free(e->shell);
    jobs_free(e->jobs);
    conflict_history_free(e->conflicts);
    hmap_free(&e->read_repeats, free);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

/* exec/non-interactive-env.ts NON_INTERACTIVE_ENV: pagers, prompts and editors that would block a bash command; `PI_BASH_NO_CI`
 * (and its legacy alias) opts out of the automatic `CI=true` */
static const char *g_bash_env[64];
static pthread_once_t g_bash_env_once = PTHREAD_ONCE_INIT;

static void bash_env_init(void) {
    static const char *const base[] = {
        "PAGER=cat", "GIT_PAGER=cat", "MANPAGER=cat", "SYSTEMD_PAGER=cat", "BAT_PAGER=cat", "DELTA_PAGER=cat", "GH_PAGER=cat",
        "GLAB_PAGER=cat", "PSQL_PAGER=cat", "MYSQL_PAGER=cat", "AWS_PAGER=", "HOMEBREW_PAGER=cat", "LESS=FRX",
        "TERM=dumb", "NO_COLOR=1", "PYTHONUNBUFFERED=1",
        "GIT_EDITOR=true", "VISUAL=true", "EDITOR=true", "GIT_TERMINAL_PROMPT=0",
        "GIT_SEQUENCE_EDITOR=true", /* a config-file `sequence.editor` outranks GIT_EDITOR and would block `git rebase -i` */
        "GCM_INTERACTIVE=never",    /* Git Credential Manager GUI/browser auth dialogs ignore GIT_TERMINAL_PROMPT */
        "AGENT=1",
        "npm_config_yes=true", "npm_config_update_notifier=false", "npm_config_fund=false", "npm_config_audit=false",
        "npm_config_progress=false", "PNPM_DISABLE_SELF_UPDATE_CHECK=true", "PNPM_UPDATE_NOTIFIER=false", "YARN_ENABLE_TELEMETRY=0",
        "YARN_ENABLE_PROGRESS_BARS=0", "CARGO_TERM_PROGRESS_WHEN=never", "DEBIAN_FRONTEND=noninteractive", "PIP_NO_INPUT=1",
        "PIP_DISABLE_PIP_VERSION_CHECK=1", "TF_INPUT=0", "TF_IN_AUTOMATION=1", "GH_PROMPT_DISABLED=1", "COMPOSER_NO_INTERACTION=1",
        "CLOUDSDK_CORE_DISABLE_PROMPTS=1", "OMC=1",
        /* AGENT_LOCALE: agent commands pin the locale over the inherited one (byte-order collation, `C` numbers and
         * messages, UTF-8 text) so output doesn't vary by machine; user `!` commands keep theirs */
        "LANG=C.UTF-8", "LC_ALL=C.UTF-8", NULL};
    size_t n = 0;
    for (const char *const *e = base; *e; e++) g_bash_env[n++] = *e;
    /* REJECT_PROMPT_COMMAND: `false` from PATH, else the bare name */
    char *false_path = NULL;
    const char *path = getenv("PATH");
    if (path) {
        strvec_t dirs = str_split(path, ":");
        for (size_t i = 0; i < dirs.n && !false_path; i++) {
            char *cand = path_join(dirs.v[i], "false");
            if (access(cand, X_OK) == 0) false_path = cand;
            else free(cand);
        }
        strvec_free(&dirs);
    }
    g_bash_env[n++] = xasprintf("SSH_ASKPASS=%s", false_path ? false_path : "false"); /* lives for the process */
    free(false_path);
    const char *no_ci = getenv("PI_BASH_NO_CI"), *no_ci2 = getenv("CLAUDE_BASH_NO_CI");
    if (!(no_ci && *no_ci) && !(no_ci2 && *no_ci2)) g_bash_env[n++] = "CI=true";
    g_bash_env[n] = NULL;
}

const char *const *tool_bash_env(void) {
    pthread_once(&g_bash_env_once, bash_env_init);
    return g_bash_env;
}

void tool_session_env(tool_env_t *env, const char *tool_call_id, strvec_t *out) {
    char *file = NULL;
    char *id = env && env->session_ident ? env->session_ident(env, &file) : NULL;
    strvec_push_own(out, xasprintf("PI_SESSION_ID=%s", id ? id : ""));
    /* membership tag for processes the call leaves running: `<session id>@<omc pid>` (leftover.h, omp bashSessionTag) */
    strvec_push_own(out, id && *id ? xasprintf("%s=%s@%lld", LEFTOVER_ENV, id, (long long)getpid()) : xasprintf("%s=", LEFTOVER_ENV));
    strvec_push_own(out, xasprintf("PI_SESSION_FILE=%s", file ? file : ""));
    strvec_push_own(out, xasprintf("PI_TOOL_CALL_ID=%s", tool_call_id ? tool_call_id : ""));
    free(id);
    free(file);
}

void tool_session_shell_env(tool_env_t *env, strvec_t *out) {
    char *file = NULL;
    char *id = env && env->session_ident ? env->session_ident(env, &file) : NULL;
    strvec_push_own(out, xasprintf("PI_SESSION_ID=%s", id ? id : ""));
    strvec_push_own(out, xasprintf("PI_SESSION_FILE=%s", file ? file : ""));
    free(id);
    free(file);
}

const char **tool_bash_env_with(const strvec_t *extra) {
    const char *const *base = tool_bash_env();
    size_t n = 0;
    while (base[n]) n++;
    const char **v = xcalloc(n + (extra ? extra->n : 0) + 1, sizeof *v);
    for (size_t i = 0; i < n; i++) v[i] = base[i];
    for (size_t i = 0; extra && i < extra->n; i++) v[n + i] = extra->v[i];
    return v;
}

char *tool_env_exports(const strvec_t *kv) {
    if (!kv || !kv->n) return xstrdup("");
    sb_t b = SB_INIT;
    sb_append(&b, "export");
    for (size_t i = 0; i < kv->n; i++) {
        const char *eq = strchr(kv->v[i], '=');
        if (!eq) continue;
        sb_appendf(&b, " %.*s='", (int)(eq - kv->v[i]), kv->v[i]);
        for (const char *p = eq + 1; *p; p++) {
            if (*p == '\'') sb_append(&b, "'\\''");
            else sb_putc(&b, *p);
        }
        sb_putc(&b, '\'');
    }
    sb_append(&b, "; ");
    return sb_detach(&b);
}

char *tool_resolve_path(tool_env_t *env, const char *p) {
    if (p && str_starts(p, "local://")) {
        const char *rest = p + 8;
        char *root = env->local_dir ? xstrdup(env->local_dir) : xasprintf("%s/.omc-local", env->cwd);
        fs_mkdir_p(root, 0700);
        char *j = path_join(root, rest);
        char *n = path_normalize(j);
        free(j);
        if (!str_starts(n, root)) { /* escape attempt: clamp to root */
            free(n);
            n = xstrdup(root);
        }
        free(root);
        return n;
    }
    if (p && str_starts(p, "ssh://")) return xstrdup(p); /* remote: resolved by ssh.c */
    if (!p || !*p || !p[strspn(p, "/")]) return xstrdup(env->cwd); /* omp: a bare root (`/`, `//`) means session cwd */
    if (str_starts(p, "file://")) p += 7;
    return path_abs(p, env->cwd);
}

char *tool_root_search_refusal(const char *abs) {
    if (!abs || strstr(abs, "://")) return NULL;
    bool root = abs[0] == '/' && !abs[strspn(abs, "/")];
#ifdef _WIN32
    root = root || (isalpha((unsigned char)abs[0]) && abs[1] == ':' && (!abs[2] || ((abs[2] == '/' || abs[2] == '\\') && !abs[3])));
#endif
    if (!root) return NULL;
    json_t *ctx = json_obj();
    json_set_str(ctx, "root", abs);
    char *m = tool_prompt("root-search-refused", ctx);
    json_free(ctx);
    /* omp names its embedded shell's opt-in flags; real find and rg have none, so the whole-disk advice keeps only "run
     * it in bash" */
    char *r = str_replace(m, " with the opt-in flag (`find / -allow-root \xe2\x80\xa6`, `rg --allow-root \xe2\x80\xa6`)", "");
    free(m);
    size_t n = strlen(r);
    while (n && r[n - 1] == '\n') r[--n] = 0;
    return r;
}

char *tool_resolve_internal_url(tool_env_t *env, const char *url, char **err) {
    *err = NULL;
    if (str_starts(url, "attachment://")) { /* attachment-protocol.ts: the image file behind `attachment://N` */
        char *uri = xstrndup(url, strcspn(url, "?#"));
        json_t *list = env->image_attachments ? env->image_attachments(env) : NULL, *e;
        char *path = NULL;
        sb_t avail = SB_INIT;
        json_arr_foreach(list, i, e) {
            if (!path && str_eq(json_get_str(e, "uri"), uri)) path = xstrdup(json_get_str(e, "sourcePath"));
            sb_appendf(&avail, "%s%s", avail.len ? ", " : "", json_get_str(e, "uri"));
        }
        if (!path)
            *err = xasprintf("Could not resolve image attachment '%s'. Available attachment URIs: %s. Use one of the listed "
                             "attachment URIs, or attach an image first when none are available.",
                             uri, avail.len ? avail.s : "none");
        sb_free(&avail);
        json_free(list);
        free(uri);
        return path;
    }
    if (str_starts(url, "memory://")) { /* file-backed project memory (coding/memory.c) */
        const char *colon = strchr(url + 9, ':');
        char *u = colon ? xstrndup(url, (size_t)(colon - url)) : xstrdup(url);
        char *p = memory_url_resolve(env->cwd, u, err);
        free(u);
        if (!p) return NULL;
        char *r = xasprintf("%s%s", p, colon ? colon : "");
        free(p);
        return r;
    }
    const char *schemes[] = {"skill://", "rule://"};
    size_t si = ARRAY_LEN(schemes);
    for (size_t i = 0; i < ARRAY_LEN(schemes); i++)
        if (str_starts(url, schemes[i])) si = i;
    if (si == ARRAY_LEN(schemes)) return NULL;
    const char *rest = url + strlen(schemes[si]);
    /* split off a trailing :selector */
    const char *colon = strchr(rest, ':');
    char *target = colon ? xstrndup(rest, (size_t)(colon - rest)) : xstrdup(rest);
    const char *sel = colon ? colon : "";
    char *path = NULL;
    if (si == 0) {
        char *slash = strchr(target, '/');
        if (slash) *slash = 0;
        const skill_t *sk = discovery_find_skill(env->disc, target);
        if (!sk && env->rediscover_skills && env->rediscover_skills(env)) sk = discovery_find_skill(env->disc, target);
        if (!sk) {
            sb_t avail = SB_INIT;
            for (size_t i = 0; env->disc && i < env->disc->skills.n; i++)
                sb_appendf(&avail, "%s%s", avail.len ? ", " : "", env->disc->skills.v[i].name);
            *err = xasprintf("Unknown skill: %s\nAvailable: %s", target, avail.len ? avail.s : "none");
            sb_free(&avail);
        }
        else if (slash && slash[1]) {
            char *p = path_join(sk->dir, slash + 1);
            char *n = path_normalize(p);
            free(p);
            if (!str_starts(n, sk->dir)) *err = xasprintf("Path escapes skill directory: %s", url);
            else path = xstrdup(n);
            free(n);
        } else path = xstrdup(sk->path);
    } else if (si == 1) {
        const rule_t *r = discovery_find_rule(env->disc, target);
        if (!r) *err = xasprintf("Unknown rule: %s", target);
        else path = xstrdup(r->path);
    }
    free(target);
    if (!path) return NULL;
    char *r = xasprintf("%s%s", path, sel);
    free(path);
    return r;
}

/* ---------- truncation ---------- */

char *tool_truncate_tail(const char *s, size_t len, size_t max_bytes, size_t max_lines, bool *truncated) {
    *truncated = false;
    size_t start = 0;
    if (max_lines) {
        size_t lines = 0;
        for (size_t i = len; i > 0; i--) {
            if (s[i - 1] == '\n' && i != len) {
                if (++lines >= max_lines) {
                    start = i;
                    *truncated = true;
                    break;
                }
            }
        }
    }
    if (max_bytes && len - start > max_bytes) {
        start = len - max_bytes;
        while (start < len && ((unsigned char)s[start] & 0xC0) == 0x80) start++;
        const char *nl = memchr(s + start, '\n', len - start);
        if (nl && (size_t)(nl - s) < len - 1) start = (size_t)(nl - s) + 1;
        *truncated = true;
    }
    return xstrndup(s + start, len - start);
}

char *tool_truncate_head(const char *s, size_t len, size_t max_bytes, size_t max_lines, bool *truncated) {
    *truncated = false;
    size_t end = len;
    if (max_lines) {
        size_t lines = 0;
        for (size_t i = 0; i < len; i++) {
            if (s[i] == '\n' && ++lines >= max_lines) {
                end = i;
                *truncated = i + 1 < len;
                break;
            }
        }
    }
    if (max_bytes && end > max_bytes) {
        end = max_bytes;
        while (end > 0 && ((unsigned char)s[end] & 0xC0) == 0x80) end--;
        *truncated = true;
    }
    return xstrndup(s, end);
}

/* ---------- schemas ---------- */

json_t *schema_obj(void) {
    json_t *s = json_obj();
    json_set_str(s, "type", "object");
    json_set(s, "properties", json_obj());
    json_set(s, "required", json_arr());
    return s;
}

json_t *schema_lit(const char *json) {
    json_t *s = json_parse_str(json);
    if (!s) {
        fprintf(stderr, "omc: internal error: malformed tool schema literal: %s\n", json);
        abort();
    }
    return s;
}

void schema_prop_json(json_t *schema, const char *name, json_t *prop, bool required) {
    json_set(json_get(schema, "properties"), name, prop);
    if (required) json_push_str(json_get(schema, "required"), name);
}

void schema_prop(json_t *schema, const char *name, const char *type, const char *desc, bool required) {
    json_t *p = json_obj();
    json_set_str(p, "type", type);
    if (desc) json_set_str(p, "description", desc);
    schema_prop_json(schema, name, p, required);
}

/* structured-subagent.ts renderSubagentUserPrompt: only the template is formatted; the trimmed, LF-normalized
 * assignment goes in afterwards with its interior whitespace intact (blank-line runs, Markdown hard breaks, table
 * padding) */
char *tool_subagent_user_prompt(const char *assignment) {
    static const char SLOT[] = "\x01assignment\x01"; /* format() leaves it untouched */
    char *trim = str_trim(assignment ? assignment : "");
    sb_t text = SB_INIT;
    for (const char *p = trim; *p; p++) {
        if (*p == '\r') {
            sb_append(&text, "\n");
            if (p[1] == '\n') p++;
        } else sb_appendn(&text, p, 1);
    }
    free(trim);
    json_t *uc = json_obj();
    json_set_str(uc, "assignment", SLOT);
    char *tpl = prompt_render("coding-agent/prompts/system/subagent-user-prompt.md", uc);
    json_free(uc);
    char *at = tpl ? strstr(tpl, SLOT) : NULL;
    char *out = at ? xasprintf("%.*s%s%s", (int)(at - tpl), tpl, sb_cstr(&text), at + strlen(SLOT))
                   : xstrdup(tpl ? tpl : sb_cstr(&text));
    free(tpl);
    sb_free(&text);
    return out;
}

char *tool_prompt(const char *name, const json_t *ctx) {
    char *rel = xasprintf("coding-agent/prompts/tools/%s.md", name);
    char *r = prompt_render(rel, ctx);
    free(rel);
    /* product name: omp's harness docs scheme is served as omc:// here */
    if (r && strstr(r, "omp://")) {
        char *x = str_replace(r, "omp://", "omc://");
        free(r);
        r = x;
    }
    return r;
}

void format_hashline_header(sb_t *b, const char *display_path, const char *tag) {
    sb_appendf(b, "[%s#%s]\n", display_path, tag);
}

/* ---------- registration ---------- */

/* Built-in tool order (upstream tools/index.ts BUILTIN_TOOLS key order); the request's tool list and the
 * tool-command catalog follow it. Names omc does not implement are kept so the order stays canonical. */
static const char *const BUILTIN_ORDER[] = {
    "read",     "security_scan", "bash",       "powershell", "edit",  "ast_grep",  "ast_edit", "ask",    "debug",
    "ida",      "eval",          "github",     "gitlab",     "glob",    "grep",      "find",     "lsp",    "checkpoint",
    "rewind",   "context_notes", "new_context", "task",   "wait",      "todo",     "web_search", "write",
    "memory_edit", "retain",     "recall",     "reflect", "learn",     "manage_skill", NULL};

/* upstream loadMode "discoverable" built-ins (mountable as bash tool commands unless kept top-level) */
static const char *const DISCOVERABLE[] = {"security_scan", "ast_grep", "ast_edit", "ask",      "debug",  "ida",
                                           "github",        "gitlab",   "grep",     "lsp",      "checkpoint", "rewind", "todo",
                                           "web_search",    "memory_edit", "retain", "recall", "reflect", NULL};
/* discoverable built-ins that stay top-level (tool-commands.ts TOOL_COMMAND_KEEP_TOP_LEVEL) + the bash transport */
static const char *const KEEP_TOP_LEVEL[] = {"todo", "yield", "ask", "grep", "web_search", "bash", NULL};

static bool in_list(const char *const *l, const char *n) {
    for (; *l; l++)
        if (!strcmp(*l, n)) return true;
    return false;
}

const char *const *tools_default_names(void) { return BUILTIN_ORDER; }

static bool setting_on(const char *path, bool def) { return settings_bool(path, def); }

/* upstream resolveBuiltinToolPlan().isToolAllowed for the tools constructed here */
static bool builtin_allowed(tool_env_t *env, const char *name) {
    /* without an edit tool, bash is the remaining way to modify existing files */
    bool no_edit = str_eq(tool_edit_mode_setting(), "none");
    if (!strcmp(name, "edit")) return !no_edit;
    if (!strcmp(name, "bash") || !strcmp(name, "powershell")) return no_edit || setting_on("bash.enabled", true);
    if (!strcmp(name, "todo")) return setting_on("todo.enabled", true) || env->prewalk_owns_todo;
    if (!strcmp(name, "glob")) return setting_on("glob.enabled", true);
    if (!strcmp(name, "grep")) return setting_on("grep.enabled", true);
    if (!strcmp(name, "ast_grep")) return setting_on("astGrep.enabled", false);
    if (!strcmp(name, "ast_edit")) return setting_on("astEdit.enabled", true);
    if (!strcmp(name, "web_search")) return setting_on("web_search.enabled", true);
    if (!strcmp(name, "ask")) return setting_on("ask.enabled", true) && (env->can_prompt_user || env->ask_ui);
    if (!strcmp(name, "find")) {
        json_t *v = settings_get("find.enabled");
        if (json_is_bool(v)) return v->u.b;
        const char *mode = json_sv(v);
        if (mode && !str_eq(mode, "auto")) return str_eq(mode, "on");
        /* hasNativeJudge: the judge role resolves first to a native judgment backend */
        mr_chain_t chain;
        mr_role_chain("judge", NULL, &chain);
        bool native = chain.n && chain.v[0].model && ai_is_judgment_api(chain.v[0].model->api);
        mr_chain_free(&chain);
        return native;
    }
    if (!strcmp(name, "wait"))
        return env->jobs && (setting_on("async.enabled", true) || setting_on("launch.enabled", true));
    if (!strcmp(name, "task"))
        return env->subagent_depth < (int)settings_int("task.maxRecursionDepth", 1) ||
               settings_int("task.maxRecursionDepth", 1) < 0;
    return true;
}

typedef agent_tool_t *(*tool_ctor)(tool_env_t *);
static const struct {
    const char *name;
    tool_ctor ctor;
} CTORS[] = {
    {"read", tool_read_new},       {"bash", tool_bash_new},   {"powershell", tool_powershell_new}, {"edit", tool_edit_new},
    {"ast_grep", tool_ast_grep_new}, {"ast_edit", tool_ast_edit_new}, {"ask", tool_ask_new},
    {"eval", tool_eval_new},       {"glob", tool_glob_new},   {"grep", tool_grep_new},
    {"find", tool_find_new},       {"task", tool_task_new},   {"wait", tool_wait_new},
    {"todo", tool_todo_new},       {"web_search", tool_web_search_new}, {"write", tool_write_new},
};

bool tools_scout_available(void) {
    json_t *dis = settings_get("task.disabledAgents"), *d;
    json_arr_foreach(dis, i, d) if (str_eq(json_sv(d), "scout")) return false;
    return true;
}

bool tools_eager_delegation(const tool_env_t *env) {
    return str_eq(env->delegation_bias, "eager"); /* sessionDelegationBias: `balanced` before a model is bound */
}

void tools_register_builtin(agent_t *a, tool_env_t *env, const strvec_t *enabled) {
    if (str_eq(tool_edit_mode_setting(), "none")) { /* no edit tool to read anchors for */
        free(env->edit_mode);
        env->edit_mode = xstrdup("none");
    } else { /* read (built before edit) words its description for the session's edit mode */
        const char *mode = tool_edit_mode_setting();
        free(env->edit_mode);
        env->edit_mode = xstrdup(str_eq(mode, "magic") || pe_mode_parse(mode) >= 0 ? mode : "hashline");
    }
    env->find_enabled = (!enabled || strvec_contains(enabled, "find")) && builtin_allowed(env, "find");
    for (size_t i = 0; i < ARRAY_LEN(CTORS); i++) {
        /* the Windows powershell tool comes with bash */
        if (enabled && !strvec_contains(enabled, CTORS[i].name) &&
            !(str_eq(CTORS[i].name, "powershell") && strvec_contains(enabled, "bash")))
            continue;
        if (!builtin_allowed(env, CTORS[i].name)) continue;
        agent_tool_t *t = CTORS[i].ctor(env);
        if (t) {
            t->discoverable = in_list(DISCOVERABLE, t->name);
            agent_add_tool(a, t);
        }
    }
}

bool tools_sync_builtin(agent_t *a, tool_env_t *env, const char *name, const strvec_t *enabled) {
    size_t ci = ARRAY_LEN(CTORS);
    for (size_t i = 0; i < ARRAY_LEN(CTORS); i++)
        if (str_eq(CTORS[i].name, name)) ci = i;
    if (ci == ARRAY_LEN(CTORS)) return false;
    bool want = (!enabled || strvec_contains(enabled, name)) && builtin_allowed(env, name), has = false;
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n && !has; i++) has = str_eq(a->all_tools.v[i]->name, name);
    pthread_mutex_unlock(&a->mu);
    if (want == has) return false;
    if (!want) {
        agent_remove_tool(a, name);
        return true;
    }
    agent_tool_t *t = CTORS[ci].ctor(env);
    if (!t) return false;
    t->discoverable = in_list(DISCOVERABLE, t->name);
    agent_add_tool(a, t);
    return true;
}

/* upstream tool `label` / `summary` (catalog line for tool commands) */
static const struct {
    const char *name, *label, *summary;
} TOOL_META[] = {
    {"read", "Read", NULL},
    {"bash", "Bash", NULL},
    {"powershell", "PowerShell", NULL},
    {"edit", "Edit", NULL},
    {"ast_grep", "AST Grep", "Search code with AST patterns (SHOULD be preferred for structural search)"},
    {"ast_edit", "AST Edit", "Perform AST-aware code edits (SHOULD be preferred for codemods)"},
    {"ask", "Ask", "Ask the user to fill in a form"},
    {"debug", "Debug", "Debug a running process with DAP (debugger adapter protocol)"},
    {"eval", "Eval", NULL},
    {"github", "GitHub", "Interact with GitHub repositories, files, pull requests, and Actions"},
    {"gitlab", "GitLab", "Interact with GitLab projects, files, merge requests, discussions, and CI pipelines"},
    {"glob", "Glob", NULL},
    {"grep", "Grep", "Search file contents by regex"},
    {"find", "Find", "Semantic grep: find files and line ranges by describing what they do"},
    {"lsp", "LSP", "Query LSP (language server) for diagnostics, hover info, and references"},
    {"checkpoint", "Checkpoint", "Mark a conversation checkpoint before exploratory work; rewind keeps only its report"},
    {"rewind", "Rewind", "Rewind to a previously created checkpoint"},
    {"task", "Task", NULL},
    {"wait", "Wait", "Wait for the next result of a background job or service you started, or a reply you asked for"},
    {"todo", "Todo", "Write a structured todo list to track progress within a session"},
    {"web_search", "Web Search", NULL},
    {"write", "Write", NULL},
};

static void apply_meta(agent_tool_t *t) {
    for (size_t i = 0; i < ARRAY_LEN(TOOL_META); i++) {
        if (strcmp(TOOL_META[i].name, t->name) != 0) continue;
        free(t->label);
        t->label = xstrdup(TOOL_META[i].label);
        if (TOOL_META[i].summary && !t->summary) t->summary = xstrdup(TOOL_META[i].summary);
        return;
    }
}

static int order_index(const agent_tool_t *t) {
    /* special tools are never selected: SessionTools appends them after the presented set */
    if (toolcmd_is_special(t->name)) return 3000;
    if (t->external) return 2000; /* presentationOrder: non-built-ins follow every built-in, sorted by name */
    for (int i = 0; BUILTIN_ORDER[i]; i++)
        if (!strcmp(BUILTIN_ORDER[i], t->name)) return i;
    return 1000; /* other host-native tools (hidden, session) keep their relative order */
}

static int order_cmp(const agent_tool_t *x, const agent_tool_t *y) {
    int a = order_index(x), b = order_index(y);
    if (a != b) return a < b ? -1 : 1;
    return a == 2000 ? strcmp(x->name, y->name) : 0;
}

void tools_finalize(agent_t *a, const strvec_t *requested) {
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n; i++) apply_meta(a->all_tools.v[i]);
    /* stable sort all_tools by canonical order (presentationOrder) */
    for (size_t i = 1; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        size_t j = i;
        while (j > 0 && order_cmp(a->all_tools.v[j - 1], t) > 0) {
            a->all_tools.v[j] = a->all_tools.v[j - 1];
            j--;
        }
        a->all_tools.v[j] = t;
    }
    /* tool commands run inside `bash`: mounting engages only while it is enabled, and every mountable tool is
     * presented top-level otherwise; explicitly requested tools stay top-level */
    bool have_bash = false;
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (t->hidden && !t->mounted) continue;
        if (!strcmp(t->name, "bash")) have_bash = true;
    }
    /* they are bash functions: a PowerShell fallback (Windows without a bash) presents them all top-level */
    bool commands = !a->restrict_tools && settings_bool("tools.commands", true) && have_bash && !proc_shell_is_powershell();
    a->tool_commands = commands;
    bool deferrable = false;
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (toolcmd_is_special(t->name)) continue;
        if (t->mounted) {
            t->mounted = false;
            t->hidden = false;
        }
        if (t->hidden) continue;
        bool pinned = requested && strvec_contains(requested, t->name);
        if (commands && t->discoverable && !pinned && !in_list(KEEP_TOP_LEVEL, t->name) && toolcmd_name_ok(t->name)) {
            t->mounted = true;
            t->hidden = true;
        }
        if (!t->hidden && str_eq(t->name, "ast_edit")) deferrable = true; /* AstEditTool.deferrable */
    }
    /* special tools: commands while bash is on; top-level otherwise, when they have something to act on */
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (!toolcmd_is_special(t->name)) continue;
        tool_env_t *env = t->ud;
        bool applies = str_eq(t->name, "resolve") || str_eq(t->name, "reject")
                           ? deferrable
                           : str_eq(t->name, "propose") ? env && env->plan_mode_active && env->plan_mode_active(env) : true;
        t->mounted = false;
        t->hidden = commands || !applies || a->restrict_tools;
    }
    a->tools.n = 0;
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (!a->all_tools.v[i]->hidden) vec_push(&a->tools, a->all_tools.v[i]);
    /* eval's bridge reaches every session tool: top-level ones, then mounted tool commands */
    agent_tool_t *ev = NULL, *wr = NULL;
    bool read_active = false;
    json_t *names = json_arr();
    for (size_t i = 0; i < a->tools.n; i++) {
        const char *n = a->tools.v[i]->name;
        /* checkpoint/rewind/yield need direct tool events: omitted from (and refused by) the bridge */
        if (!str_eq(n, "checkpoint") && !str_eq(n, "rewind") && !str_eq(n, "yield")) json_push_str(names, n);
        /* edit's unambiguous wire alias */
        if (str_eq(n, "edit") && a->tools.v[i]->ud && str_eq(((tool_env_t *)a->tools.v[i]->ud)->edit_mode, "apply_patch")) {
            bool taken = false; /* exact registered names shadow aliases */
            for (size_t j = 0; j < a->all_tools.n && !taken; j++) taken = str_eq(a->all_tools.v[j]->name, "apply_patch");
            if (!taken) json_push_str(names, "apply_patch");
        }
        if (!strcmp(a->tools.v[i]->name, "eval")) ev = a->tools.v[i];
        if (!strcmp(a->tools.v[i]->name, "write")) wr = a->tools.v[i];
        if (!strcmp(a->tools.v[i]->name, "read")) read_active = true;
    }
    if (wr) write_set_read_active(wr, read_active);
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (a->all_tools.v[i]->mounted && !str_eq(a->all_tools.v[i]->name, "checkpoint") && !str_eq(a->all_tools.v[i]->name, "rewind"))
            json_push_str(names, a->all_tools.v[i]->name);
    if (ev) eval_set_tool_names(ev, names);
    json_free(names);
    pthread_mutex_unlock(&a->mu);
}
