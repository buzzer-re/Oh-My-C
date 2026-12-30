/* tc_shell.c - shell calls (`bash`, `powershell` on Windows): omp ui/tools/bash.tsx and ui/styles/tools/bash.ts. omp's `shell`
 * kind shows its own shell engine's trace; omc runs the system's shell, so it sends what omp sends for a call without a
 * trace: the command as `code`. */
#include "ui/tools/tc_view.h"

#include <ctype.h>
#include <math.h>

#include "core/fs.h"
#include "tools/jobtext.h"
#include "tools/outsink.h"
#include "tui/ansi.h"
#include "tui/term/painters.h"
#include "ui/tools/tc_run.h"

#define INPUT_ROWS 20  /* rows of a collapsed command, its end kept (omp PREVIEW_WINDOW_ROWS) */
#define OUTPUT_ROWS 10 /* rows of a collapsed output (DEFAULT_PREVIEW_LINES) */

/* ---------- command line ---------- */

/* `cd <dir> &&` prefix for a `cwd` arg outside/inside the project (formatToolWorkingDirectory) */
static char *display_workdir(const char *workdir, const char *cwd) {
    if (!workdir || !*workdir) return NULL;
    char *abs = path_is_absolute(workdir) || !cwd ? xstrdup(workdir) : xasprintf("%s/%s", cwd, workdir);
    size_t n = strlen(abs);
    while (n > 1 && abs[n - 1] == '/') abs[--n] = 0;
    if (cwd && !strcmp(abs, cwd)) {
        free(abs);
        return NULL;
    }
    char *r = tc_rel_path(abs, cwd);
    free(abs);
    char *t = tc_replace_tabs(r);
    free(r);
    return t;
}

static int cmp_keys(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static char *env_assignments(const json_t *env) {
    if (!json_is_obj(env) || json_len(env) == 0) return NULL;
    strvec_t keys = {0};
    const char *k;
    json_t *v;
    json_obj_foreach(env, i, k, v) strvec_push(&keys, k);
    xqsort(keys.v, keys.n, sizeof(char *), cmp_keys);
    sb_t b = SB_INIT;
    for (size_t j = 0; j < keys.n; j++) {
        json_t *val = json_get(env, keys.v[j]);
        char *s = json_is_str(val) ? xstrdup(json_sv(val)) : json_dump(val, 0);
        if (j) sb_putc(&b, ' ');
        sb_appendf(&b, "%s=\"", keys.v[j]);
        for (const char *p = s; *p; p++) {
            switch (*p) {
            case '\\': sb_append(&b, "\\\\"); break;
            case '\n': sb_append(&b, "\\n"); break;
            case '\r': sb_append(&b, "\\r"); break;
            case '\t': sb_append(&b, "\\t"); break;
            case '"': sb_append(&b, "\\\""); break;
            case '$': sb_append(&b, "\\$"); break;
            case '`': sb_append(&b, "\\`"); break;
            default: sb_putc(&b, *p);
            }
        }
        sb_putc(&b, '"');
        free(s);
    }
    strvec_free(&keys);
    return sb_detach(&b);
}

/* commandLine: `cd <dir> && NAME="…"`, the dim part ahead of the command; "" when neither */
static char *command_prefix(const json_t *args, const char *cwd) {
    char *dir = display_workdir(json_get_str(args, "cwd"), cwd), *env = env_assignments(json_get(args, "env"));
    sb_t b = SB_INIT;
    if (dir) sb_appendf(&b, "cd %s &&", dir);
    if (env) sb_appendf(&b, "%s%s", b.len ? " " : "", env);
    free(env);
    free(dir);
    return sb_detach(&b);
}

/* bash.ts isSoleInvocation: `command` is one simple invocation of `tool` (no pipes, lists, redirections or
 * substitutions) */
bool tc_bash_sole_invocation(const char *command, const char *tool) {
    if (!command || !tool) return false;
    char *line = str_trim(command);
    size_t tl = strlen(tool);
    bool ok = *line && (!strcmp(line, tool) || (!strncmp(line, tool, tl) && (line[tl] == ' ' || line[tl] == '\t')));
    char quote = 0;
    for (size_t i = 0; ok && line[i]; i++) {
        char ch = line[i];
        if (quote == '\'') {
            if (ch == '\'') quote = 0;
            continue;
        }
        if (ch == '\\') {
            if (line[i + 1]) i++;
            continue;
        }
        if (quote == '"') {
            if (ch == '"') quote = 0;
            else if (ch == '$' || ch == '`') ok = false;
            continue;
        }
        if (ch == '\'' || ch == '"') quote = ch;
        else if (strchr("|&;<>()$`\n", ch)) ok = false;
    }
    free(line);
    return ok;
}

/* ---------- shell highlighting ----------
 * omp highlights through syntect's Sublime Bash grammar, where a whole simple command (name + arguments)
 * is scoped meta.function-call (function color), strings/variables/comments/keywords keep their own
 * colors, and operators/terminators are keyword.operator. This tokenizer reproduces those scopes for
 * one-line commands. */

static bool bash_kw(const char *w, size_t n) {
    static const char *kws[] = {"if", "then", "else", "elif", "fi", "for", "while", "until", "do", "done", "case",
                                "esac", "in", "function", "select", "time", "!", "{", "}"};
    for (size_t i = 0; i < ARRAY_LEN(kws); i++)
        if (strlen(kws[i]) == n && !strncmp(w, kws[i], n)) return true;
    return false;
}

static void put(sb_t *b, tui_tc_t slot, const char *s, size_t n) {
    char *t = xstrndup(s, n);
    tc_fg_sb(b, slot, t);
    free(t);
}

/* `$NAME`, `${...}`, `$(...)`-less variable length at s (0 when not a variable) */
static size_t var_len(const char *s) {
    if (s[0] != '$') return 0;
    if (s[1] == '{') {
        const char *e = strchr(s, '}');
        return e ? (size_t)(e - s) + 1 : strlen(s);
    }
    size_t i = 1;
    if (isdigit((unsigned char)s[1]) || strchr("@*#?$!-", s[1])) return s[1] ? 2 : 1;
    while (isalnum((unsigned char)s[i]) || s[i] == '_') i++;
    return i > 1 ? i : 0;
}

static void highlight_bash_line(const char *s, sb_t *b) {
    size_t n = strlen(s), i = 0;
    bool cmd_start = true; /* next word is in command position */
    bool in_cmd = false;   /* inside a simple command (meta.function-call) */
    while (i < n) {
        char c = s[i];
        if (c == ' ' || c == '\t') {
            size_t j = i;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            /* spaces inside a command belong to its function-call scope */
            bool more = j < n && !strchr(";|&#)", s[j]);
            bool opt = in_cmd && s[j] == '-' && j + 1 < n && s[j + 1] != ' ';
            if (opt) put(b, TUI_TC_SYNTAX_PUNCTUATION, s + i, j - i);
            else if (in_cmd && more) put(b, TUI_TC_SYNTAX_FUNCTION, s + i, j - i);
            else sb_appendn(b, s + i, j - i);
            i = j;
            continue;
        }
        if (c == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            put(b, TUI_TC_SYNTAX_COMMENT, s + i, n - i);
            break;
        }
        if (c == ';' || c == '|' || c == '&') {
            size_t j = i + 1;
            if ((c == '|' || c == '&') && s[j] == c) j++;
            else if (c == ';' && s[j] == ';') j++;
            else if (c == '&' && s[j] == '>') {
                j++;
                if (s[j] == '>') j++;
                put(b, TUI_TC_SYNTAX_OPERATOR, s + i, j - i);
                i = j;
                continue;
            }
            put(b, TUI_TC_SYNTAX_OPERATOR, s + i, j - i);
            i = j;
            cmd_start = true;
            in_cmd = false;
            continue;
        }
        if (c == '(' || c == ')') {
            put(b, TUI_TC_SYNTAX_PUNCTUATION, s + i, 1);
            i++;
            cmd_start = c == '(';
            in_cmd = false;
            continue;
        }
        /* redirections: [n]> [n]>> < <<< >&n */
        {
            size_t j = i;
            while (j < n && isdigit((unsigned char)s[j])) j++;
            if (j < n && (s[j] == '>' || s[j] == '<') && (j == i || (j > i && in_cmd))) {
                size_t k = j + 1;
                while (k < n && (s[k] == '>' || s[k] == '<' || s[k] == '&')) k++;
                while (k < n && isdigit((unsigned char)s[k]) && s[k - 1] == '&') k++;
                if (j > i) put(b, TUI_TC_SYNTAX_NUMBER, s + i, j - i);
                put(b, TUI_TC_SYNTAX_OPERATOR, s + j, k - j);
                i = k;
                continue;
            }
        }
        if (c == '\'' || c == '"') {
            /* quotes are punctuation.definition.string, the body string, `$` punctuation + variable */
            size_t j = i + 1;
            put(b, TUI_TC_SYNTAX_PUNCTUATION, s + i, 1);
            size_t seg = j;
            while (j < n && s[j] != c) {
                if (c == '"' && s[j] == '\\' && j + 1 < n) {
                    j += 2;
                    continue;
                }
                size_t vl = c == '"' ? var_len(s + j) : 0;
                if (vl) {
                    if (j > seg) put(b, TUI_TC_SYNTAX_STRING, s + seg, j - seg);
                    put(b, TUI_TC_SYNTAX_PUNCTUATION, s + j, 1);
                    put(b, TUI_TC_SYNTAX_VARIABLE, s + j + 1, vl - 1);
                    j += vl;
                    seg = j;
                    continue;
                }
                j++;
            }
            if (j > seg) put(b, TUI_TC_SYNTAX_STRING, s + seg, j - seg);
            if (j < n) {
                put(b, TUI_TC_SYNTAX_PUNCTUATION, s + j, 1);
                j++;
            }
            i = j;
            if (cmd_start) cmd_start = false, in_cmd = true;
            continue;
        }
        {
            size_t vl = var_len(s + i);
            if (vl) {
                put(b, TUI_TC_SYNTAX_PUNCTUATION, s + i, 1);
                put(b, TUI_TC_SYNTAX_VARIABLE, s + i + 1, vl - 1);
                i += vl;
                if (cmd_start) cmd_start = false, in_cmd = true;
                continue;
            }
        }
        /* a word */
        size_t j = i;
        while (j < n && !strchr(" \t;|&()<>'\"", s[j]) && !(s[j] == '$' && j > i && var_len(s + j))) j++;
        if (j == i) j = i + 1;
        if (cmd_start && bash_kw(s + i, j - i)) {
            put(b, TUI_TC_SYNTAX_KEYWORD, s + i, j - i);
            i = j;
            continue;
        }
        const char *eq = memchr(s + i, '=', j - i);
        if (cmd_start && eq && eq > s + i) {
            /* NAME=value assignment prefix */
            put(b, TUI_TC_SYNTAX_VARIABLE, s + i, (size_t)(eq - s - i));
            put(b, TUI_TC_SYNTAX_OPERATOR, eq, 1);
            if (s + j > eq + 1) put(b, TUI_TC_SYNTAX_STRING, eq + 1, (size_t)(s + j - eq - 1));
            i = j;
            continue;
        }
        if (in_cmd && s[i] == '-' && j - i > 1) {
            /* option: `-`/`--` punctuation (with the space before it), name variable.parameter */
            size_t d = i;
            while (d < j && s[d] == '-') d++;
            put(b, TUI_TC_SYNTAX_PUNCTUATION, s + i, d - i);
            put(b, TUI_TC_SYNTAX_VARIABLE, s + d, j - d);
            i = j;
            continue;
        }
        put(b, TUI_TC_SYNTAX_FUNCTION, s + i, j - i);
        cmd_start = false;
        in_cmd = true;
        i = j;
    }
}

static void highlight_bash(const char *code, strvec_t *out) {
    strvec_t lines = {0};
    tc_split_lines(code, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        sb_t b = SB_INIT;
        highlight_bash_line(lines.v[i], &b);
        strvec_push_own(out, sb_detach(&b));
    }
    strvec_free(&lines);
}

/* ---------- output ---------- */

/* drop a trailing notice line (stripTrailingNotice with trimResult) */
static void strip_trailing(char **text, const char *notice) {
    char *t = *text;
    char *at = NULL;
    for (char *p = strstr(t, notice); p; p = strstr(p + 1, notice)) at = p;
    if (!at) return;
    char *end = at + strlen(notice);
    char *start = at;
    if (start > t && start[-1] == '\n') start--;
    if (*end == '\n') end++;
    sb_t b = SB_INIT;
    sb_appendn(&b, t, (size_t)(start - t));
    sb_append(&b, end);
    char *r = tc_trim_end(sb_cstr(&b));
    sb_free(&b);
    free(t);
    *text = r;
}

/* remove LLM-facing notices omc appends to bash output so they aren't printed twice */
static char *strip_bash_notices(const char *raw, const json_t *d) {
    char *t = xstrdup(raw ? raw : "");
    const json_t *as = json_get_obj(d, "async");
    if (as && str_eq(json_get_str(as, "state"), "running")) {
        /* the trailing `[backgrounded as <id>, …]` / `[backgrounded as <id> (<reason>), …]` line */
        char *n = xasprintf("[backgrounded as %s", json_get_str(as, "jobId") ? json_get_str(as, "jobId") : "");
        char *at = strstr(t, n);
        if (at && (at == t || at[-1] == '\n') && (at[strlen(n)] == ',' || at[strlen(n)] == ' ')) {
            *at = 0;
            char *r = tc_trim_end(t);
            free(t);
            t = r;
        }
        free(n);
    }
    /* the details.meta notice (truncation / column cap / artifact) appended at the message boundary */
    if (json_get_obj(d, "meta")) {
        char *st = out_strip_notice(t, json_get_obj(d, "meta"));
        free(t);
        t = st;
    }
    if (json_get(d, "exitCode")) {
        char *n = tool_exit_code_notice((int)json_get_int(d, "exitCode", 0));
        strip_trailing(&t, n);
        free(n);
    }
    char *p = strstr(t, "\n\n[timed out after ");
    if (!p && str_starts(t, "[timed out after ")) p = t;
    if (p) *p = 0;
    p = strstr(t, "\n\nCommand terminated by signal ");
    if (p) *p = 0;
    if (str_ends(t, "\n\n[aborted]")) t[strlen(t) - strlen("\n\n[aborted]")] = 0;
    if (json_get(d, "wallTimeMs") && json_get_bool(d, "wallTimeNoticeEmitted", true)) {
        char *n = tool_wall_time_notice((int64_t)json_get_num(d, "wallTimeMs", 0));
        strip_trailing(&t, n);
        free(n);
    }
    return t;
}

/* ---------- presenter ---------- */

/* serviceStateIcon: the glyph of a supervised service's free-form lifecycle state */
static const char *service_state_icon(const char *state) {
    char *v = str_lower(state ? state : "");
    const char *r = "status.info";
    if (strstr(v, "fail") || strstr(v, "error") || strstr(v, "crash") || strstr(v, "dead")) r = "status.error";
    else if (strstr(v, "stop") || strstr(v, "exit") || strstr(v, "cancel") || strstr(v, "kill")) r = "status.aborted";
    else if (strstr(v, "start") || strstr(v, "pending") || strstr(v, "wait") || strstr(v, "init") || strstr(v, "restart"))
        r = "status.pending";
    else if (strstr(v, "run") || strstr(v, "ready") || strstr(v, "up") || strstr(v, "alive") || strstr(v, "active"))
        r = "status.success";
    free(v);
    return r;
}

/* a footer fact of the look: an icon (symbol key), what separates it, the text and its color (dim without one) */
static void add_stat(json_t *stats, const char *icon, const char *sep, char *text, const char *color) {
    json_t *s = json_obj();
    if (icon) json_set_str(s, "icon", icon);
    if (sep) json_set_str(s, "sep", sep);
    json_set(s, "text", json_str_own(text));
    if (color) json_set_str(s, "color", color);
    json_push(stats, s);
}

static char *str_of(const json_t *o, const char *key) { return xstrdup(json_get_str(o, key) ? json_get_str(o, key) : ""); }

static bool async_running(const json_t *d) { return str_eq(json_get_str(json_get_obj(d, "async"), "state"), "running"); }

static void add_timing(const json_t *d, json_t *stats) {
    bool disabled = json_get_bool(d, "timeoutDisabled", false);
    char *limit = disabled ? xstrdup("disabled") : NULL;
    if (!disabled && json_is_num(json_get(d, "timeoutSeconds"))) {
        int64_t s = json_get_int(d, "timeoutSeconds", 0), asked = json_get_int(d, "requestedTimeoutSeconds", s);
        limit = fmt_duration(s * 1000);
        if (asked != s) {
            char *rq = fmt_duration(asked * 1000), *t = xasprintf("%s (requested %s clamped)", limit, rq);
            free(rq);
            free(limit);
            limit = t;
        }
    }
    if (json_is_num(json_get(d, "wallTimeMs"))) {
        char *took = fmt_duration((int64_t)json_get_num(d, "wallTimeMs", 0));
        add_stat(stats, "icon.time", NULL, limit ? xasprintf("%s/%s", took, limit) : xstrdup(took), NULL);
        free(took);
    } else if (limit) {
        add_stat(stats, disabled ? "status.disabled" : "status.pending", NULL, xstrdup(limit), NULL);
    }
    free(limit);
}

/* footerStats: the chips under the output (`⏱ 1.2s/5m`, `✘ 1`, …) */
/* formatToolCommandsOmitted: the calls a live frame left out (owned), NULL when none */
static char *earlier_commands(const json_t *d) {
    int64_t n = json_get_int(d, "toolCommandsOmitted", 0);
    return n > 0 ? xasprintf("+%lld earlier tool command%s", (long long)n, n == 1 ? "" : "s") : NULL;
}

static json_t *footer_stats(const json_t *d, bool is_error) {
    json_t *stats = json_arr();
    const json_t *svc = json_get_obj(d, "service");
    char *earlier = earlier_commands(d);
    if (earlier) add_stat(stats, NULL, NULL, earlier, NULL);
    if (async_running(d)) add_stat(stats, "icon.job", NULL, str_of(json_get_obj(d, "async"), "jobId"), NULL);
    if (svc) {
        add_stat(stats, "icon.server", NULL, str_of(svc, "name"), NULL);
        add_stat(stats, service_state_icon(json_get_str(svc, "state")), NULL, str_of(svc, "state"), NULL);
        if (json_get_bool(svc, "ready", false)) add_stat(stats, "status.success", NULL, xstrdup("ready"), NULL);
        else if (json_get_bool(svc, "timedOut", false)) add_stat(stats, "status.warning", NULL, xstrdup("ready timed out"), NULL);
        else add_stat(stats, "status.error", NULL, xstrdup("not ready"), NULL);
        if (json_is_num(json_get(svc, "pid")))
            add_stat(stats, "icon.pid", "", xasprintf("%lld", (long long)json_get_int(svc, "pid", 0)), NULL);
    }
    add_timing(d, stats);
    const char *spill = json_get_str(d, "artifactId");
    if (spill) add_stat(stats, "icon.output", NULL, xasprintf("local://%s.log", spill), NULL); /* spillUrl */
    if (is_error && json_is_num(json_get(d, "exitCode"))) {
        int64_t code = json_get_int(d, "exitCode", 0);
        add_stat(stats, code ? "status.error" : "status.success", NULL, xasprintf("%lld", (long long)code), code ? "error" : "success");
    }
    return stats;
}

/* footFacts: the run box's quiet facts */
static void foot_facts(const json_t *d, bool live, strvec_t *facts) {
    const json_t *svc = json_get_obj(d, "service");
    if (live && async_running(d)) strvec_push_own(facts, xasprintf("Job %s", json_get_str(json_get_obj(d, "async"), "jobId")));
    if (svc) {
        strvec_push_own(facts, xasprintf("Service %s", json_get_str(svc, "name")));
        strvec_push_own(facts, str_of(svc, "state"));
        strvec_push(facts, json_get_bool(svc, "ready", false)      ? "ready"
                           : json_get_bool(svc, "timedOut", false) ? "ready timed out"
                                                                   : "not ready");
        if (json_is_num(json_get(svc, "pid"))) strvec_push_own(facts, xasprintf("PID %lld", (long long)json_get_int(svc, "pid", 0)));
    }
    if (json_get_str(d, "artifactId")) strvec_push_own(facts, xasprintf("Artifact %s", json_get_str(d, "artifactId")));
    char *earlier = earlier_commands(d);
    if (earlier) strvec_push_own(facts, earlier);
}

static tc_run_state_t run_state(const tc_call_t *c) {
    const json_t *d = c->details;
    bool failed = c->is_error || json_get_int(d, "exitCode", 0) != 0;
    if ((c->sealed && c->partial) || str_eq(json_get_str(d, "source"), "interrupt_skipped")) return TC_RUN_CANCELLED;
    if (async_running(d) && (c->partial || (!c->is_error && !json_get(d, "exitCode")))) return TC_RUN_BACKGROUND;
    if (c->partial) return TC_RUN_RUNNING;
    return json_get_bool(d, "timedOut", false) ? TC_RUN_TIMED_OUT : failed ? TC_RUN_FAILED : TC_RUN_DONE;
}

/* the head and the command, for a call and its result alike */
static tui_node_t *run_of(const tc_call_t *c, tc_view_t *v, tc_run_state_t state) {
    const char *name = json_get_str(c->args, "name"), *command = json_get_str(c->args, "command"), *i = json_get_str(c->args, "i");
    char *title = name && *name ? xasprintf("Bash \xc2\xb7 %s", name) : xstrdup("Bash"), *prefix = command_prefix(c->args, c->cwd);
    char *line = tc_replace_tabs(command && *command ? command : PT_ELLIPSIS);
    char *text = xasprintf("%s%s%s", prefix, *prefix ? " " : "", line);
    json_t *term = tc_view_term(v);
    json_set_str(term, "look", "bash");
    tc_head_str(v, "title", title);
    tc_head_str(v, "command", text);
    if (i) {
        /* callIntent, on one line: the card has no header of its own, so the label heads it muted */
        char *label = tool_intent_label(i), *one = tc_sanitize_line(label), *t = str_trim(one);
        for (char *p = t; *p; p++)
            if (*p == '\n' || *p == '\r') *p = ' ';
        if (*t) {
            tc_head_str(v, "target", t);
            json_set_str(tc_view_head(v), "targetKind", "text");
            json_set_str(term, "intent", t);
        }
        free(t);
        free(one);
        free(label);
    }
    tui_node_t *run = tc_run_box("run", state);
    if (c->args) {
        if (*prefix) json_set_str(term, "prefix", prefix);
        tui_node_add(run, tc_run_input(text, "omp.tool.bash.command", "bash", true));
    }
    v->preview = json_str("children");
    tc_view_add(v, run);
    free(text);
    free(line);
    free(prefix);
    free(title);
    return run;
}

/* shellToolCommands: a run that was one executed command, whose card stands for the call's entire output */
static bool sole_command(const tc_call_t *c, const json_t *dispatches) {
    const json_t *only = json_len(dispatches) == 1 ? json_at(dispatches, 0) : NULL;
    return str_eq(json_get_str(only, "mode"), "execute") &&
           tc_bash_sole_invocation(json_get_str(c->args, "command"), json_get_str(only, "tool"));
}

static bool bash_present(const tc_call_t *c, tc_view_t *v) {
    const json_t *d = c->details;
    if (!c->has_result) {
        tui_node_t *run = run_of(c, v, TC_RUN_RUNNING);
        if (c->exec_started)
            tui_node_add(run, tc_run_foot(&(tc_run_foot_t){.state = c->sealed ? TC_RUN_CANCELLED : TC_RUN_RUNNING, .elapsed_ms = c->elapsed_ms}));
        return true;
    }
    tc_run_state_t state = run_state(c);
    tui_node_t *run = run_of(c, v, state);
    json_t *term = tc_view_term(v), *head = tc_view_head(v);
    int64_t exit_code = json_get_int(d, "exitCode", 0);
    bool timed_out = json_get_bool(d, "timedOut", false);
    if (!c->partial && exit_code) json_set_int(head, "exit", exit_code);
    if (!c->partial && timed_out) json_set_str(head, "note", "timed out");
    if (state == TC_RUN_TIMED_OUT) v->tone = "warning";

    char *raw = tc_text_of(c->content), *stripped = strip_bash_notices(raw, d), *output = tc_trim_end(stripped);
    const json_t *dispatches = json_get_arr(d, "toolCommands"), *dispatch;
    bool sole = sole_command(c, dispatches);
    /* keys count from the run's first call, so a row keeps its node as older ones drop out */
    size_t first = (size_t)json_get_int(d, "toolCommandsOmitted", 0);
    json_arr_foreach(dispatches, i, dispatch) {
        tui_node_t *n = tc_dispatch_node(c, dispatch, sole ? output : NULL, c->partial && i + 1 == json_len(dispatches), first + i);
        if (n) tui_node_add(run, n);
    }
    if (!sole && output[strspn(output, " \t\r\n\v\f")]) tui_node_add(run, tc_run_output(output, "omp.tool.bash.output", OUTPUT_ROWS, "output"));
    free(output);
    free(stripped);
    free(raw);

    /* the notices of a result shown in part */
    const json_t *meta = json_get_obj(d, "meta");
    bool warned = json_get_str(meta, "artifactError") || (json_get_obj(meta, "truncation") && !c->expanded);
    char *warning = warned ? out_format_warning(meta) : NULL;
    tc_run_foot_t foot = {.state = state, .exit_code = exit_code, .elapsed_ms = -1, .meta = meta};
    if (c->partial) foot.elapsed_ms = c->elapsed_ms;
    else if (state == TC_RUN_BACKGROUND) foot.elapsed_ms = -1;
    else if (json_is_num(json_get(d, "wallTimeMs"))) foot.elapsed_ms = llround(json_get_num(d, "wallTimeMs", 0));
    else if (c->has_took) foot.elapsed_ms = c->took_ms;
    foot_facts(d, c->partial, &foot.facts);
    tui_node_add(run, tc_run_foot(&foot));

    json_set_bool(term, "result", true);
    json_set_str(term, "outcome", c->partial ? "running" : !c->is_error ? "success" : timed_out ? "warning" : "error");
    json_set(term, "stats", footer_stats(d, c->is_error));
    if (c->partial && !json_get(d, "wallTimeMs")) json_set_bool(term, "liveClock", true);
    if (warning) json_set(term, "warning", json_str_own(warning));
    if (sole) json_set_bool(term, "sole", true);
    return true;
}

/* ---------- look ---------- */

/* the command: a dim `$ prefix`, then its highlighted lines */
static void input_rows(tui_node_t *n, tui_paint_t *cx, strvec_t *rows) {
    const tui_node_t *input = tc_look_find(tc_look_at(n, 0), "input");
    if (!input) return;
    const char *prefix = json_sv(tc_look_term(n, "prefix")), *text = tc_look_text(input);
    if (prefix) text += MIN(strlen(prefix) + 1, strlen(text));
    strvec_t lines = {0};
    highlight_bash(text, &lines);
    const char *lead = pt_fg(cx, TUI_TC_DIM, prefix ? pt_fmt(cx, "$ %s ", prefix) : "$ ");
    for (size_t i = 0; i < lines.n; i++) strvec_push(rows, i ? lines.v[i] : pt_fmt(cx, "%s%s", lead, lines.v[i]));
    strvec_free(&lines);
    tc_cap_preview(rows, tc_look_expanded(n), INPUT_ROWS);
}

/* the clock of a run that lasts a second or more, in whole seconds; NULL before */
static const char *clock_text(const tui_node_t *n, tui_paint_t *cx) {
    int64_t ms = tc_look_elapsed(n, cx);
    return ms < 1000 ? NULL : pt_keep(cx, fmt_duration(ms / 1000 * 1000));
}

static const char *stats_line(const tui_node_t *n, tui_paint_t *cx) {
    const char *sep = pt_fg(cx, TUI_TC_DIM, tc_sym("sep.dot")), *clock = NULL;
    const json_t *stat;
    sb_t b = SB_INIT;
    if (tc_look_term(n, "liveClock") && (clock = clock_text(n, cx)))
        sb_append(&b, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%s %s", tc_sym("icon.time"), clock)));
    json_arr_foreach(tc_look_term(n, "stats"), i, stat) {
        const char *gap = json_get_str(stat, "sep"), *color = json_get_str(stat, "color");
        const char *t = pt_fmt(cx, "%s%s%s", tc_sym(json_get_str(stat, "icon")), gap ? gap : " ", json_get_str(stat, "text"));
        if (b.len) sb_append(&b, sep);
        sb_append(&b, pt_fg(cx, !color ? TUI_TC_DIM : !strcmp(color, "error") ? TUI_TC_ERROR : TUI_TC_SUCCESS, t));
    }
    return b.len ? pt_keep(cx, sb_detach(&b)) : NULL;
}

/* the tool commands the run invoked lead what it printed, a blank row between them (omp 18a893ec37) */
static void output_rows(tui_node_t *n, tui_paint_t *cx, int cw, strvec_t *rows) {
    const tui_node_t *run = tc_look_at(n, 0), *printed = tc_look_find(run, "output");
    for (size_t i = 0; i < tui_node_count(run); i++) {
        tui_node_t *c = tui_node_at(run, i);
        if (!str_eq(tui_node_role(c), TC_COMMAND_ROLE)) continue;
        const tui_block_t *b = tui_paint_child(cx, c, cw, -1);
        for (size_t r = 0; r < b->rows.n; r++) strvec_push(rows, b->rows.v[r]);
    }
    const char *warning = json_sv(tc_look_term(n, "warning"));
    if (rows->n && (printed || warning)) strvec_push(rows, "");
    if (printed) {
        strvec_t lines = {0};
        tc_split_lines(tc_look_text(printed), &lines);
        for (size_t i = 0; i < lines.n; i++) {
            char *l = tc_sanitize_line(lines.v[i]);
            free(lines.v[i]);
            lines.v[i] = l;
        }
        tc_pane_t pane = {.lines = &lines, .expanded = tc_look_expanded(n), .collapsed_max = OUTPUT_ROWS, .tail = true, .visual = true,
                          .width = cw, .style = TUI_TC_TOOL_OUTPUT};
        tc_output_pane(&pane, rows);
        strvec_free(&lines);
    }
    if (warning)
        strvec_push(rows, pt_fg(cx, TUI_TC_WARNING, pt_fmt(cx, "%s%s%s", tc_sym("format.bracketLeft"), warning, tc_sym("format.bracketRight"))));
}

/* Shell cards keep the neutral segmented look: the phase colours their border, never a background wash. */
static void paint_bash(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *intent = json_sv(tc_look_term(n, "intent")), *outcome = json_sv(tc_look_term(n, "outcome"));
    bool result = tc_look_term(n, "result") != NULL;
    char *header = NULL;
    if (intent) {
        tc_status_line_t sl = {.icon = TC_ST_NONE, .spinner = -1, .title = intent, .title_slot = TUI_TC_MUTED};
        header = tc_status_line(&sl);
    }
    tc_section_t secs[2] = {0};
    size_t nsecs = 1;
    input_rows(n, cx, &secs[0].lines);
    const char *foot = NULL;
    if (result) {
        foot = stats_line(n, cx);
        output_rows(n, cx, tc_block_content_width(width, -1, -1), &secs[1].lines);
        /* a call whose card or output shows all there is drops the empty section */
        if (secs[1].lines.n || !tc_look_term(n, "sole")) secs[1].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Output"), nsecs = 2;
    } else if (str_eq(tc_look_str(n, "status"), "running")) {
        const char *clock = clock_text(n, cx);
        if (clock) foot = pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "elapsed %s", clock));
    }
    tc_block_t blk = {.header = header, .no_bg = true, .footer_meta = foot, .sections = secs, .nsections = nsecs, .width = width,
                      .state = !result || str_eq(outcome, "running") ? TC_STATE_PENDING
                               : str_eq(outcome, "error")            ? TC_STATE_ERROR
                               : str_eq(outcome, "warning")          ? TC_STATE_WARNING
                                                                     : TC_STATE_SUCCESS,
                      .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, &out->rows);
    strvec_free(&secs[0].lines);
    strvec_free(&secs[1].lines);
    free(header);
}

void tc_shell_init(void) {
    static const tc_presenter_t PRESENTER = {.present = bash_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = paint_bash, .margin = true};
    tc_presenter_define("bash", &PRESENTER);
    tc_presenter_define("powershell", &PRESENTER);
    tc_look_define("bash", &LOOK);
}
