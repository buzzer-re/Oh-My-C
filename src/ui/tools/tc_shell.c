/* tc_shell.c - bash tool card (port of omp tools/bash.ts createShellRenderer). */
#include "ui/tools/tc.h"
#include "tui/components.h"
#include "core/fs.h"
#include "tools/jobtext.h"
#include "tui/symbols.h"
#include "tui/markdown.h"
#include "tools/outsink.h"

#include <ctype.h>

#include "tui/ansi.h"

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

/* formatBashCommandLines: dim `$ [cd dir &&] [ENV=..] ` + highlighted command */
static void command_lines(const json_t *args, const char *cwd, strvec_t *out) {
    const char *cmd = json_get_str(args, "command");
    char *command = tc_replace_tabs(cmd && *cmd ? cmd : "\xe2\x80\xa6");
    char *wd = display_workdir(json_get_str(args, "cwd"), cwd);
    char *envs = env_assignments(json_get(args, "env"));
    sb_t pre = SB_INIT;
    sb_append(&pre, "$");
    if (wd) sb_appendf(&pre, " cd %s &&", wd);
    if (envs) sb_appendf(&pre, " %s", envs);
    sb_putc(&pre, ' ');
    char *prefix = tc_fg(TUI_TC_DIM, sb_cstr(&pre));
    strvec_t hl = {0};
    highlight_bash(command, &hl);
    for (size_t i = 0; i < hl.n; i++) {
        if (i == 0) strvec_push_own(out, xasprintf("%s%s", prefix, hl.v[i]));
        else strvec_push(out, hl.v[i]);
    }
    if (!hl.n) strvec_push_own(out, tc_trim_end(prefix));
    strvec_free(&hl);
    free(prefix);
    sb_free(&pre);
    free(envs);
    free(wd);
    free(command);
}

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

/* serviceStateSymbol: the glyph of a supervised service's free-form lifecycle state */
static const char *service_state_symbol(const char *state) {
    char *v = str_lower(state ? state : "");
    const char *r = "status.info";
    if (strstr(v, "fail") || strstr(v, "error") || strstr(v, "crash") || strstr(v, "dead")) r = "status.error";
    else if (strstr(v, "stop") || strstr(v, "exit") || strstr(v, "cancel") || strstr(v, "kill")) r = "status.aborted";
    else if (strstr(v, "start") || strstr(v, "pending") || strstr(v, "wait") || strstr(v, "init") || strstr(v, "restart"))
        r = "status.pending";
    else if (strstr(v, "run") || strstr(v, "ready") || strstr(v, "up") || strstr(v, "alive") || strstr(v, "active"))
        r = "status.success";
    free(v);
    return tc_sym(r);
}

static void push_dim(strvec_t *v, char *text) {
    strvec_push_own(v, tc_fg(TUI_TC_DIM, text));
    free(text);
}

/* bashStatsParts: the footer chips under shell output (`⏱ 1.2s/5m`, `✘ 1`, …), dim except the exit code's tint
 * (omp f343972602) */
static void bash_stats_parts(const json_t *d, const char *artifact_id, bool is_error, strvec_t *out) {
    bool timeout_disabled = json_get_bool(d, "timeoutDisabled", false);
    const json_t *as = json_get_obj(d, "async");
    if (as && str_eq(json_get_str(as, "state"), "running"))
        push_dim(out, xasprintf("%s %s", tc_sym("icon.job"), json_get_str(as, "jobId") ? json_get_str(as, "jobId") : ""));
    const json_t *svc = json_get_obj(d, "service");
    if (svc) {
        const char *st = json_get_str(svc, "state") ? json_get_str(svc, "state") : "";
        push_dim(out, xasprintf("%s %s", tc_sym("icon.server"), json_get_str(svc, "name") ? json_get_str(svc, "name") : ""));
        push_dim(out, xasprintf("%s %s", service_state_symbol(st), st));
        push_dim(out, json_get_bool(svc, "ready", false)      ? xasprintf("%s ready", tc_sym("status.success"))
                      : json_get_bool(svc, "timedOut", false) ? xasprintf("%s ready timed out", tc_sym("status.warning"))
                                                              : xasprintf("%s not ready", tc_sym("status.error")));
        if (json_is_num(json_get(svc, "pid")))
            push_dim(out, xasprintf("%s%lld", tc_sym("icon.pid"), (long long)json_get_int(svc, "pid", 0)));
    }
    char *timeout_label = NULL;
    if (timeout_disabled) timeout_label = xstrdup("disabled");
    else if (json_is_num(json_get(d, "timeoutSeconds"))) {
        int64_t ts = json_get_int(d, "timeoutSeconds", 0);
        timeout_label = fmt_duration(ts * 1000);
        if (json_is_num(json_get(d, "requestedTimeoutSeconds")) && json_get_int(d, "requestedTimeoutSeconds", 0) != ts) {
            char *rq = fmt_duration(json_get_int(d, "requestedTimeoutSeconds", 0) * 1000);
            char *t = xasprintf("%s (requested %s clamped)", timeout_label, rq);
            free(timeout_label);
            free(rq);
            timeout_label = t;
        }
    }
    if (json_is_num(json_get(d, "wallTimeMs"))) {
        char *el = fmt_duration((int64_t)json_get_num(d, "wallTimeMs", 0));
        push_dim(out, timeout_label ? xasprintf("%s %s/%s", tc_sym("icon.time"), el, timeout_label)
                                    : xasprintf("%s %s", tc_sym("icon.time"), el));
        free(el);
    } else if (timeout_disabled) push_dim(out, xasprintf("%s disabled", tc_sym("status.disabled")));
    else if (timeout_label) push_dim(out, xasprintf("%s %s", tc_sym("status.pending"), timeout_label));
    free(timeout_label);
    if (artifact_id) push_dim(out, xasprintf("%s local://%s.log", tc_sym("icon.output"), artifact_id)); /* spillUrl (stream b) */
    if (is_error && json_is_num(json_get(d, "exitCode"))) {
        int64_t code = json_get_int(d, "exitCode", 0);
        char *t = xasprintf("%s %lld", tc_sym(code ? "status.error" : "status.success"), (long long)code);
        strvec_push_own(out, tc_fg(code ? TUI_TC_ERROR : TUI_TC_SUCCESS, t));
        free(t);
    }
}

/* callIntent: the model's `i` as its brief label, one line (omp 4d08e232b3); the bash card has no header of its own,
 * so the label heads it muted */
static char *bash_intent_header(const json_t *args) {
    const char *i = json_get_str(args, "i");
    if (!i) return NULL;
    char *l = tool_intent_label(i), *san = tc_sanitize_line(l), *t = str_trim(san);
    free(l);
    free(san);
    for (char *p = t; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
    if (!*t) {
        free(t);
        return NULL;
    }
    tc_status_line_t sl = {.icon = TC_ST_NONE, .spinner = -1, .title = t, .title_slot = TUI_TC_MUTED};
    char *h = tc_status_line(&sl);
    free(t);
    return h;
}

/* ---------- nested tool command cards (tui tools/tool-commands.ts, bash.ts shellToolCommands) ---------- */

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

/* displayLabel: the mounted tool's label, else `server/tool` for an MCP name, else the name */
static char *tool_command_label(const tc_call_t *c, const char *name) {
    const char *l = c->label_of ? c->label_of(name) : NULL;
    char *raw;
    const char *us = !l && !strncmp(name, "mcp__", 5) ? strchr(name + 5, '_') : NULL;
    if (l) raw = xstrdup(l);
    else if (us) raw = xasprintf("%.*s/%s", (int)(us - (name + 5)), name + 5, us + 1);
    else raw = xstrdup(name);
    char *san = tc_sanitize_line(raw);
    free(raw);
    return san;
}

/* opIcon: the theme icon name of an op or a session tool called by name (eval-status.ts OP_ICONS) */
const char *tc_op_icon(const char *op) {
    static const char *const ICONS[][2] = {
        {"read", "icon.file"},        {"write", "tool.write"},      {"writefile", "tool.write"},  {"env", "cmd.gear"},
        {"grep", "icon.search"},      {"glob", "icon.search"},      {"find", "icon.search"},      {"ast_grep", "icon.search"},
        {"run", "tool.bash"},         {"bash", "tool.bash"},        {"todo", "tool.todo"},        {"tool_define", "icon.extensionTool"},
        {"log", "cmd.prompt"},        {"phase", "icon.pin"},        {"output", "icon.output"},    {"pip", "icon.package"},
        {"cd", "icon.folder"},        {"pwd", "icon.folder"},       {"ls", "icon.folder"},        {"time", "icon.time"},
        {"timeit", "icon.time"},      {"reset", "cmd.restart"},     {"workpool", "icon.agents"},  {"mcp_progress", "icon.extensionMcp"},
        {"commit", "icon.git"},       {"dsm", "cmd.stethoscope"},   {"browser", "cmd.globe"},     {"computer", "cmd.computer"},
        {"archive", "cmd.history"},   {"ratchet", "cmd.shield"},    {"edit", "tool.edit"},        {"apply_patch", "tool.edit"},
        {"ast_edit", "tool.edit"},    {"ask", "tool.ask"},          {"task", "tool.task"},        {"web_search", "tool.webSearch"},
        {"lsp", "tool.lsp"},          {"debug", "tool.debug"},      {"github", "tool.gh"},        {"gitlab", "tool.gl"},
        {"wait", "tool.job"},         {"goal", "tool.goal"},        {"resolve", "tool.resolve"},  {"recall", "tool.memory"},
        {"reflect", "tool.memory"},   {"retain", "tool.memory"},    {"eval", "tool.eval"}};
    for (size_t i = 0; i < ARRAY_LEN(ICONS); i++)
        if (str_eq(op, ICONS[i][0])) return ICONS[i][1];
    /* "mcp", which ThemeSymbols.icon resolves through commandIcons to icon.extensionMcp */
    return !strncmp(op, "mcp__", 5) ? "icon.extensionMcp" : "icon.extensionTool";
}

/* toolIcon: the preset's glyph of icon `name` (ThemeSymbols.icon: the key, `icon.<name>`, `cmd.<name>`), the extension
 * tool icon when it has none */
const char *tc_tool_icon(const char *name) {
    char k1[64], k2[64];
    snprintf(k1, sizeof k1, "icon.%s", name);
    snprintf(k2, sizeof k2, "cmd.%s", name);
    const char *g = tui_sym_known(name) ? tc_sym(name) : tui_sym_known(k1) ? tc_sym(k1) : tui_sym_known(k2) ? tc_sym(k2) : "";
    return *g ? g : tc_sym("icon.extensionTool");
}

/* commandGlyph: the command's tool icon, muted as eval's call rows draw it, or the error glyph when it failed */
static char *command_glyph(const char *tool, bool failed) {
    return failed ? tc_status_icon(TC_ST_ERROR, -1) : tc_fg(TUI_TC_MUTED, tc_tool_icon(tc_op_icon(tool)));
}

/* renderToolCommandDispatch: an executed command draws through the wrapped tool's renderer (its parsed arguments as
 * the call, its details as the result); `--help` is a one-line card; no arguments get the generic card. Only the last
 * record of a live run is still running. */
static void tool_command_card(const tc_call_t *c, const json_t *dispatch, const char *output, bool running, int width,
                              strvec_t *out) {
    const char *tool = json_get_str(dispatch, "tool");
    if (!tool) return;
    char *label = tool_command_label(c, tool);
    bool is_error = json_get_int(dispatch, "exitCode", 0) != 0;
    char *glyph = command_glyph(tool, is_error);
    if (str_eq(json_get_str(dispatch, "mode"), "help")) {
        char *desc = tc_fg(TUI_TC_DIM, "--help");
        tc_status_line_t sl = {.icon_override = glyph, .spinner = -1, .title = label, .title_slot = -1, .description = desc};
        char *line = tc_status_line(&sl);
        strvec_push_own(out, tui_truncate_to_width(line, width, "\xe2\x80\xa6"));
        free(line);
        free(desc);
        free(glyph);
        free(label);
        return;
    }
    json_t *content = json_arr();
    if (output && *output) {
        json_t *b = json_obj();
        json_set_str(b, "type", "text");
        json_set_str(b, "text", output);
        json_push(content, b);
    }
    const json_t *args = json_get_obj(dispatch, "args");
    json_t *empty = args ? NULL : json_obj();
    tc_call_t in = {.name = tool, .label = label, .args = args ? args : empty, .content = content,
                    .details = json_get(dispatch, "inner"), .has_result = true, .partial = running, .is_error = is_error,
                    .expanded = c->expanded, .spinner = running ? c->spinner : -1, .elapsed_ms = -1, .exec_started = true,
                    .cwd = c->cwd, .term_rows = c->term_rows, .now_ms = c->now_ms, .label_of = c->label_of,
                    .args_complete = true, .nested = true, .exit_code = (int)json_get_int(dispatch, "exitCode", 0),
                    /* an unmounted MCP name has no presenter: the generic card draws it */
                    .unregistered = !args || (!strncmp(tool, "mcp__", 5) && !(c->label_of && c->label_of(tool)))};
    if (!args || !tc_propose_nested(&in, width, out)) tc_render(&in, width, out);
    json_free(empty);
    json_free(content);
    free(glyph);
    free(label);
}

void tc_bash(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *d = c->details;
    int cw = tc_block_content_width(width, -1, -1);
    strvec_t cmd = {0};
    if (c->args) command_lines(c->args, c->cwd, &cmd);
    /* omp 19.2: a collapsed command keeps its last 19 lines under the "… N earlier lines" marker (20 rows) whatever
     * the terminal height (19.1 sized it from the viewport; checked against omp 19.2.1 at 24 and 50 rows) */
    tc_cap_preview(&cmd, c->expanded, 20);
    char *header = bash_intent_header(c->args);

    if (!c->has_result) {
        char *footer = NULL;
        if (c->exec_started && c->elapsed_ms >= 1000) {
            char *dur = fmt_duration((c->elapsed_ms / 1000) * 1000);
            char *t = xasprintf("elapsed %s", dur);
            footer = tc_fg(TUI_TC_DIM, t);
            free(t);
            free(dur);
        }
        tc_section_t sec = {.lines = cmd};
        tc_block_t blk = {.header = header, .no_bg = true, .footer_meta = footer, .state = TC_STATE_PENDING, .sections = &sec,
                          .nsections = 1, .width = width, .pad_left = -1, .pad_right = -1, .border_slot = -1};
        tc_output_block(&blk, out);
        free(footer);
        free(header);
        strvec_free(&cmd);
        return;
    }

    bool is_error = c->is_error, partial = c->partial;
    bool timed_out = json_get_bool(d, "timedOut", false);
    char *raw = tc_text_of(c->content);
    char *output = strip_bash_notices(raw, d);
    char *display = tc_trim_end(output);

    /* stats footer */
    strvec_t stats = {0};
    if (partial && !json_get(d, "wallTimeMs") && c->elapsed_ms >= 1000) {
        char *dur = fmt_duration((c->elapsed_ms / 1000) * 1000);
        push_dim(&stats, xasprintf("%s %s", tc_sym("icon.time"), dur));
        free(dur);
    }
    bash_stats_parts(d, json_get_str(d, "artifactId"), is_error, &stats);
    char *footer = NULL;
    if (stats.n) {
        char *sep = tc_fg(TUI_TC_DIM, tc_sym("sep.dot"));
        footer = strvec_join(&stats, sep);
        free(sep);
    }

    strvec_t olines = {0};
    bool has_output = false;
    for (const char *p = display; *p; p++)
        if (!isspace((unsigned char)*p)) {
            has_output = true;
            break;
        }
    strvec_t raw_lines = {0};
    if (has_output) {
        tc_split_lines(display, &raw_lines);
        for (size_t i = 0; i < raw_lines.n; i++) {
            char *s = tc_sanitize_line(raw_lines.v[i]);
            free(raw_lines.v[i]);
            raw_lines.v[i] = s;
        }
    }
    tc_pane_t pane = {.lines = &raw_lines, .expanded = c->expanded,
                      .collapsed_max = 10 /* ui/tools/bash.tsx DEFAULT_PREVIEW_LINES */, .tail = true, .visual = true,
                      .width = cw, .style = TUI_TC_TOOL_OUTPUT};
    tc_output_pane(&pane, &olines);
    const json_t *meta = json_get_obj(d, "meta");
    if (meta && (json_get_str(meta, "artifactError") || (json_get_obj(meta, "truncation") && !c->expanded))) {
        /* omp formatStyledTruncationWarning */
        char *wt = out_format_warning(meta);
        if (wt) {
            char *w = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), wt, tc_sym("format.bracketRight"));
            strvec_push_own(&olines, tc_fg(TUI_TC_WARNING, w));
            free(w);
            free(wt);
        }
    }

    /* shellToolCommands: the run's tool command records, and whether the whole call was one executed command whose
     * card stands for the call's entire output (then the Output section is dropped while it has nothing else) */
    const json_t *dispatches = json_get_arr(d, "toolCommands");
    size_t ndisp = json_len(dispatches);
    bool sole = ndisp == 1 && str_eq(json_get_str(json_at(dispatches, 0), "mode"), "execute") &&
                tc_bash_sole_invocation(json_get_str(c->args, "command"), json_get_str(json_at(dispatches, 0), "tool"));
    if (sole) {
        for (size_t i = 0; i < olines.n; i++) free(olines.v[i]);
        olines.n = 0;
        if (meta && (json_get_str(meta, "artifactError") || (json_get_obj(meta, "truncation") && !c->expanded))) {
            char *wt = out_format_warning(meta);
            if (wt) {
                char *w = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), wt, tc_sym("format.bracketRight"));
                strvec_push_own(&olines, tc_fg(TUI_TC_WARNING, w));
                free(w);
                free(wt);
            }
        }
    }
    strvec_t cards = {0};
    const json_t *dp;
    json_arr_foreach(dispatches, di, dp) tool_command_card(c, dp, sole ? display : NULL, partial && di == ndisp - 1, cw, &cards);

    /* the output section: tool commands the run invoked lead what it printed, a blank row between them (omp 18a893ec37) */
    if (cards.n && olines.n) strvec_push(&cards, "");
    for (size_t i = 0; i < olines.n; i++) {
        strvec_push_own(&cards, olines.v[i]);
        olines.v[i] = NULL;
    }
    tc_section_t secs[2];
    size_t nsec = 0;
    secs[nsec++] = (tc_section_t){.lines = cmd};
    char *label = tc_fg(TUI_TC_TOOL_TITLE, "Output");
    if (!((sole || has_output) && cards.n == 0)) secs[nsec++] = (tc_section_t){.label = label, .lines = cards};
    /* bash.ts: shell cards keep the neutral segmented look, the phase colours status and border, never a background wash */
    tc_block_t blk = {.header = header,
                      .no_bg = true,
                      .footer_meta = footer,
                      .state = partial ? TC_STATE_PENDING : is_error ? (timed_out ? TC_STATE_WARNING : TC_STATE_ERROR) : TC_STATE_SUCCESS,
                      .sections = secs, .nsections = nsec, .width = width, .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, out);
    strvec_free(&cards);
    free(label);
    free(header);
    strvec_free(&olines);
    strvec_free(&raw_lines);
    free(footer);
    strvec_free(&stats);
    free(display);
    free(output);
    free(raw);
    strvec_free(&cmd);
}

/* ---------- user `!cmd` (chat/bash-execution.ts + execution-shared.ts) ---------- */

/* execution-shared.ts PREVIEW_LINES: output rows shown while an execution is collapsed */
#define BANG_PREVIEW_LINES 20

/* DynamicBorder.render: a rule, with a pre-styled label after a short lead (`─── label ────`) */
static char *frame_rule(tui_tc_t key, int width, const char *label) {
    const char *h = tc_sym("boxRound.horizontal");
    int cells = MAX(1, width), hw = MAX(1, tui_visible_width(h));
    /* the label sits between single spaces and leaves at least one rule cell after it */
    int lead_w = 3 * hw, room = cells - lead_w - 3;
    sb_t b = SB_INIT;
    if (!label || !*label || room < 1) {
        sb_t r = SB_INIT;
        for (int i = 0; i < cells; i++) sb_append(&r, h);
        tc_fg_sb(&b, key, sb_cstr(&r));
        sb_free(&r);
        return sb_detach(&b);
    }
    char *fit = tui_truncate_to_width(label, room, NULL);
    sb_t r = SB_INIT;
    for (int i = 0; i < 3; i++) sb_append(&r, h);
    tc_fg_sb(&b, key, sb_cstr(&r));
    sb_appendf(&b, " %s ", fit);
    sb_clear(&r);
    int rest = cells - lead_w - tui_visible_width(fit) - 2;
    for (int i = 0; i < rest; i++) sb_append(&r, h);
    tc_fg_sb(&b, key, sb_cstr(&r));
    sb_free(&r);
    free(fit);
    return sb_detach(&b);
}

void tc_render_bang(const tc_bang_t *b, int width, strvec_t *out) {
    /* buildExecutionFrame: bashMode (dim for `!!`) rules around a bold `$ cmd` header, the output pane
     * (leading blank, muted rows, 20-row tail while collapsed), the status footer and the run's state set
     * into the bottom border */
    tui_tc_t key = b->exclude ? TUI_TC_DIM : b->python ? TUI_TC_PYTHON_MODE : TUI_TC_BASH_MODE;
    int pad = tui_padding_x(1); /* exec-run.ts: terminalPaddingX(), tui.tight drops it (omp dd598b052d) */
    strvec_push_own(out, frame_rule(key, width, NULL));
    char *hdr = NULL, *bold = NULL, *head = NULL;
    strvec_t lines = {0};
    if (b->python) {
        /* `>>> ` before the first highlighted code line, a 4-space continuation before the rest */
        hdr = tc_bold(">>>");
        bold = tc_fg(key, hdr);
        head = tc_fg(key, "    ");
        strvec_t code = {0};
        tui_highlight_code(b->command ? b->command : "", "python", tui_theme(), &code);
        for (size_t i = 0; i < code.n; i++) {
            char *l = xasprintf("%s%s%s", i ? head : bold, i ? "" : " ", code.v[i]);
            tc_push_wrapped(&lines, l, MAX(1, width - 2 * pad));
            free(l);
        }
        strvec_free(&code);
    } else {
        hdr = xasprintf("$ %s", b->command ? b->command : "");
        bold = tc_bold(hdr);
        head = tc_fg(key, bold);
        tc_push_wrapped(&lines, head, MAX(1, width - 2 * pad));
    }
    size_t hidden = 0;
    if (b->output && *b->output) {
        strvec_t raw = {0};
        tc_split_lines(b->output, &raw);
        for (size_t i = 0; i < raw.n; i++) {
            char *t = tc_sanitize_line(raw.v[i]);
            free(raw.v[i]);
            raw.v[i] = t;
        }
        if (!b->expanded && raw.n > BANG_PREVIEW_LINES) hidden = raw.n - BANG_PREVIEW_LINES;
        strvec_push(&lines, "");
        /* OutputPane (edge: tail, visual): the collapsed cap counts wrapped rows */
        strvec_t rows = {0};
        for (size_t i = 0; i < raw.n; i++) {
            char *m = tc_fg(TUI_TC_MUTED, raw.v[i]);
            tc_push_wrapped(&rows, m, MAX(1, width - 2 * pad));
            free(m);
        }
        size_t first = !b->expanded && rows.n > BANG_PREVIEW_LINES ? rows.n - BANG_PREVIEW_LINES : 0;
        for (size_t i = first; i < rows.n; i++) strvec_push(&lines, rows.v[i]);
        strvec_free(&rows);
        strvec_free(&raw);
    }
    /* the bottom border keeps the live loader until the run settles, then its exit/cancel marker */
    char *label = NULL;
    if (b->running) {
        /* Loader.inlineText: the status spinner, as on a running tool card's header */
        char *sp = tc_fg(key, tc_spinner_frame(b->spinner));
        char *run = xasprintf("Running\xe2\x80\xa6 (%s to cancel)", tc_sym("key.esc"));
        char *msg = tc_fg(TUI_TC_MUTED, run);
        label = xasprintf("%s %s", sp, msg);
        free(msg);
        free(run);
        free(sp);
    } else {
        if (hidden) { /* buildStatusFooter */
            char *k = tc_expand_key();
            char *t = xasprintf("\xe2\x80\xa6 %zu more lines (%s to expand)", hidden, k);
            free(k);
            strvec_push(&lines, "");
            strvec_push_own(&lines, tc_fg(TUI_TC_DIM, t));
            free(t);
        }
        /* executionStatusLabel */
        if (b->cancelled) label = tc_fg(TUI_TC_WARNING, "cancelled");
        else if (b->exit_code != 0) {
            char *t = xasprintf("exit %d", b->exit_code);
            label = tc_fg(TUI_TC_ERROR, t);
            free(t);
        }
    }
    for (size_t i = 0; i < lines.n; i++) strvec_push_own(out, *lines.v[i] ? xasprintf("%*s%s", pad, "", lines.v[i]) : xstrdup(""));
    strvec_push_own(out, frame_rule(key, width, label));
    free(label);
    strvec_free(&lines);
    free(head);
    free(bold);
    free(hdr);
}
