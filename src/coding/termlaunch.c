/* termlaunch.c - terminal launches into a multiplexer pane or window (see termlaunch.h). */
#include "coding/termlaunch.h"

#include "core/fs.h"
#include "core/json.h"
#include "core/proc.h"
#include "tui/notify.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <unistd.h>

/* ---------- providers (terminal-launch/providers.ts, the capability entries of each backend) ---------- */

typedef struct {
    const char *label;    /* placement display name; NULL: the placement is not supported */
    bool posix;           /* shellGrammar "posix" */
    bool cwd_shell_input; /* the cwd is typed into the shell too */
} caps_t;

typedef struct {
    const char *id, *display;
    const char *reason; /* unsupported provider: why */
    caps_t pane, window;
} provider_t;

static const provider_t PROVIDERS[] = {
    {.id = "herdr", .display = "Herdr", .pane = {.label = "pane"}, .window = {.label = "tab"}},
    {.id = "tmux", .display = "tmux", .pane = {.label = "pane"}, .window = {.label = "window"}},
    {.id = "screen", .display = "screen", .reason = "screen has no supported native launch command."},
    {.id = "zellij", .display = "Zellij", .pane = {.label = "pane"}, .window = {.label = "tab"}},
    {.id = "cmux",
     .display = "CMUX",
     .pane = {.label = "pane", .posix = true, .cwd_shell_input = true},
     .window = {.label = "workspace", .posix = true}},
    {.id = "wmux", .display = "wmux", .reason = "wmux launch is not implemented by this API."},
    {.id = "orca",
     .display = "Orca",
     .pane = {.label = "pane", .posix = true, .cwd_shell_input = true},
     .window = {.label = "tab", .posix = true, .cwd_shell_input = true}},
};
#define NPROVIDERS (sizeof PROVIDERS / sizeof *PROVIDERS)

static const provider_t *provider_of(const char *id) {
    for (size_t i = 0; id && i < NPROVIDERS; i++)
        if (!strcmp(PROVIDERS[i].id, id)) return &PROVIDERS[i];
    return NULL;
}

static const caps_t *caps_of(const provider_t *p, tl_placement_t placement) {
    const caps_t *c = placement == TL_PANE ? &p->pane : &p->window;
    return p->reason || !c->label ? NULL : c;
}

static const char *placement_name(tl_placement_t p) { return p == TL_PANE ? "pane" : "window"; }

/* supportedProvidersMessage */
static char *supported_message(tl_placement_t placement) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < NPROVIDERS; i++) {
        if (!caps_of(&PROVIDERS[i], placement)) continue;
        sb_append(&b, b.len ? ", " : "");
        sb_append(&b, PROVIDERS[i].display);
    }
    char *r = b.len ? xasprintf("Supported %s launch providers: %s.", placement_name(placement), sb_cstr(&b))
                    : xasprintf("No supported %s launch providers are configured.", placement_name(placement));
    sb_free(&b);
    return r;
}

const char *tl_detect_multiplexer(void) {
    const char *classified = tui_classify_multiplexer();
    if (classified) return classified;
    return env_get("HC_TERMINAL_ID") ? "herdr" : NULL;
}

char *tl_placement(const char *multiplexer, tl_placement_t placement, tl_placement_info_t *out) {
    char *supported = supported_message(placement);
    const provider_t *p = provider_of(multiplexer);
    char *err = NULL;
    if (!p) err = xasprintf("No terminal multiplexer was detected. %s", supported);
    else if (p->reason) err = xasprintf("%s does not support terminal launches: %s %s", p->display, p->reason, supported);
    else if (!caps_of(p, placement))
        err = xasprintf("%s does not support %s launches. %s", p->display, placement_name(placement), supported);
    free(supported);
    if (err) return err;
    const caps_t *c = caps_of(p, placement);
    *out = (tl_placement_info_t){.multiplexer = p->id, .display_name = p->display, .placement_label = c->label,
                                 .posix_grammar = c->posix};
    return NULL;
}

/* ---------- shell quoting (utils/shell-quote.ts) ---------- */

static void quote_arg(sb_t *b, const char *s, size_t n) {
    sb_putc(b, '\'');
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\'') sb_append(b, "'\\''");
        else sb_putc(b, s[i]);
    }
    sb_putc(b, '\'');
}

char *tl_quote_posix_argv(const strvec_t *argv) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < argv->n; i++) {
        if (i) sb_putc(&b, ' ');
        quote_arg(&b, argv->v[i], strlen(argv->v[i]));
    }
    return sb_detach(&b);
}

/* quotePosixArgumentAsciiSafe: ASCII runs single-quoted, other runs as printf octal escapes (no newline byte in them,
 * so command substitution keeps them whole) */
static void quote_arg_ascii_safe(sb_t *b, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (!*p) {
        sb_append(b, "''");
        return;
    }
    while (*p) {
        const unsigned char *q = p;
        bool ascii = *p <= 0x7f;
        while (*q && (*q <= 0x7f) == ascii) q++;
        if (ascii) quote_arg(b, (const char *)p, (size_t)(q - p));
        else {
            sb_append(b, "\"$(printf '");
            for (; p < q; p++) sb_appendf(b, "\\%03o", *p);
            sb_append(b, "')\"");
        }
        p = q;
    }
}

char *tl_quote_posix_argv_ascii_safe(const strvec_t *argv, const char *cwd) {
    sb_t b = SB_INIT;
    if (cwd) {
        sb_append(&b, "cd ");
        quote_arg_ascii_safe(&b, cwd);
        sb_append(&b, " && ");
    }
    for (size_t i = 0; i < argv->n; i++) {
        if (i) sb_putc(&b, ' ');
        quote_arg_ascii_safe(&b, argv->v[i]);
    }
    return sb_detach(&b);
}

/* ---------- validation (terminal-launch/validate.ts, for provider-default requests) ---------- */

/* terminalControlBytes: U+0000-U+001F, U+007F-U+009F */
static bool has_control_bytes(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) return true;
        if (*p == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) return true;
    }
    return false;
}

char *tl_validate(const tl_request_t *r) {
    const provider_t *p = provider_of(r->multiplexer);
    if (!p) return xstrdup("The requested terminal multiplexer is not recognized.");
    if (p->reason) return xstrdup(p->reason);
    const caps_t *c = caps_of(p, r->placement);
    if (!c) return xasprintf("%s does not support %s launches.", p->id, placement_name(r->placement));
    if (!r->command || !r->command->n) return xstrdup("A terminal launch requires a non-empty command.");
    if (c->posix)
        for (size_t i = 0; i < r->command->n; i++)
            if (has_control_bytes(r->command->v[i])) return xstrdup("Shell-input command arguments cannot contain terminal control bytes.");
    if (!r->cwd || !*r->cwd) return xstrdup("A terminal launch requires a valid working directory.");
    /* backends pass cwd to the CLI and also run the CLI there; a relative path would resolve twice */
    if (!path_is_absolute(r->cwd)) return xstrdup("A terminal launch working directory must be an absolute path.");
    if (c->cwd_shell_input && has_control_bytes(r->cwd))
        return xstrdup("Shell-input launch working directories cannot contain terminal control bytes.");
    if (c->posix && !r->posix_grammar)
        return xasprintf("%s shell-input launch requires shellGrammar: \"posix\" to confirm the destination shell grammar.",
                         p->id);
    if (!c->posix && r->posix_grammar) return xasprintf("%s launch does not use a shell-grammar assertion.", p->id);
    return NULL;
}

/* ---------- running provider CLIs (terminal-launch/shared.ts) ---------- */

/* omp awaits the CLI off its UI loop; omc runs it on the UI thread, so a CLI that never returns is killed here and
 * reported as one that did not exit successfully instead of freezing the TUI */
#define CLI_TIMEOUT_MS 15000

static int default_cli(const strvec_t *argv, const char *cwd, char **out, void *ud) {
    (void)ud;
    const char **av = xmalloc((argv->n + 1) * sizeof *av);
    for (size_t i = 0; i < argv->n; i++) av[i] = argv->v[i];
    av[argv->n] = NULL;
    proc_opts_t o = {.cwd = cwd, .timeout_ms = CLI_TIMEOUT_MS};
    proc_result_t res = {0};
    int rc = proc_run(av, &o, &res);
    free(av);
    int status = res.timed_out                            ? -1
                 : rc != 0 || res.spawn_errno             ? -2
                 : res.term_signal || res.exit_code < 0 ? -1
                                                         : res.exit_code;
    *out = res.out;
    res.out = NULL;
    proc_result_free(&res);
    return status;
}

static tl_cli_fn g_cli = default_cli;
static void *g_cli_ud;
static char *g_zellij_version; /* the installed Zellij version is stable for the lifetime of a CLI runner */

void tl_set_cli(tl_cli_fn fn, void *ud) {
    g_cli = fn ? fn : default_cli;
    g_cli_ud = ud;
    free(g_zellij_version);
    g_zellij_version = NULL;
}

typedef struct {
    const tl_request_t *r;
    char *err;
    bool other; /* not a TerminalLaunchError */
} ctx_t;

/* launchError: a sanitized message, without argv, stdout or stderr */
static bool fail(ctx_t *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *m = xvasprintf(fmt, ap);
    va_end(ap);
    if (c->err) free(m);
    else c->err = m;
    return false;
}

static int cli_run(const strvec_t *argv, const char *cwd, char **out) {
    *out = NULL;
    return g_cli(argv, cwd, out, g_cli_ud);
}

/* runStep: stdout (owned) of a CLI step that must exit 0 */
static bool run_step(ctx_t *c, const char *op, const strvec_t *argv, char **out) {
    char *o = NULL;
    int rc = cli_run(argv, c->r->cwd, &o);
    if (rc != 0) {
        free(o);
        if (rc == -2) return fail(c, "%s %s could not start its CLI.", c->r->multiplexer, op);
        if (rc == -1) return fail(c, "%s %s did not exit successfully.", c->r->multiplexer, op);
        return fail(c, "%s %s failed (exit %d).", c->r->multiplexer, op, rc);
    }
    *out = o ? o : xstrdup("");
    return true;
}

/* oneLineId: the trimmed single-line ID (owned), NULL on failure */
static char *one_line_id(ctx_t *c, const char *op, const char *stdout_text) {
    char *t = str_trim(stdout_text);
    if (!*t || strpbrk(t, "\r\n")) {
        free(t);
        fail(c, "%s %s did not return a valid ID.", c->r->multiplexer, op);
        return NULL;
    }
    return t;
}

/* parseJson: a JSON object (owned), NULL on failure */
static json_t *parse_json(ctx_t *c, const char *op, const char *stdout_text) {
    json_t *j = json_parse(stdout_text, strlen(stdout_text), NULL);
    if (json_is_obj(j)) return j;
    json_free(j);
    fail(c, "%s %s returned invalid JSON.", c->r->multiplexer, op);
    return NULL;
}

static bool blank(const char *s) {
    for (; s && *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* nestedString: the non-blank string at the NULL-terminated key path, else NULL (borrowed) */
static const char *nested_string(const json_t *j, ...) {
    va_list ap;
    va_start(ap, j);
    for (const char *k; (k = va_arg(ap, const char *));) j = json_is_obj(j) ? json_get(j, k) : NULL;
    va_end(ap);
    const char *s = json_sv(j);
    return s && !blank(s) ? s : NULL;
}

static strvec_t argv_of(const char *first, ...) {
    strvec_t v = {0};
    va_list ap;
    va_start(ap, first);
    for (const char *s = first; s; s = va_arg(ap, const char *)) strvec_push(&v, s);
    va_end(ap);
    return v;
}

static bool all_digits(const char *s) {
    if (!*s) return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s)) return false;
    return true;
}

/* ---------- tmux (terminal-launch/tmux.ts) ---------- */

/* tmux consumes the escape before a trailing separator; existing backslashes stay */
static char *tmux_escape(const char *value) {
    size_t n = strlen(value);
    if (!n || value[n - 1] != ';') return xstrdup(value);
    size_t bs = 0;
    while (bs + 1 < n && value[n - 2 - bs] == '\\') bs++;
    sb_t b = SB_INIT;
    sb_appendn(&b, value, n - bs - 1);
    for (size_t i = 0; i < bs + 1; i++) sb_putc(&b, '\\');
    sb_putc(&b, ';');
    return sb_detach(&b);
}

static bool launch_tmux(ctx_t *c, tl_result_t *res) {
    const tl_request_t *r = c->r;
    if (!tui_multiplexer_session("tmux")) return fail(c, "tmux launch requires an active TMUX session or an explicit target.");
    bool pane = r->placement == TL_PANE;
    const char *op = pane ? "split-window" : "new-window";
    const char *target = pane ? env_get("TMUX_PANE") : NULL;
    if (pane && !target) return fail(c, "tmux split-window requires a target pane ID or TMUX_PANE.");
    if (r->command->n == 1 && strchr(r->command->v[0], '='))
        return fail(c, "tmux direct execution cannot safely run a single executable name containing '='.");
    strvec_t argv = argv_of("tmux", op, NULL);
    if (pane) strvec_push(&argv, "-h");
    /* tmux format-expands the -c start directory (`#{...}`, `#S`, `#(cmd)`); `##` is a literal `#` */
    char *cwd = str_replace(r->cwd, "#", "##");
    strvec_push(&argv, "-c");
    strvec_push_own(&argv, tmux_escape(cwd));
    free(cwd);
    if (target) {
        strvec_push(&argv, "-t");
        strvec_push_own(&argv, tmux_escape(target));
    }
    strvec_push(&argv, "-P");
    strvec_push(&argv, "-F");
    strvec_push(&argv, pane ? "#{pane_id}" : "#{window_id}");
    strvec_push(&argv, "--");
    /* tmux execs a multi-argument command directly but runs a single argument through its configured
     * `default-shell -c`; env turns a one-element command into a multi-argument direct launch */
    if (r->command->n == 1) {
        strvec_push(&argv, "/usr/bin/env");
        strvec_push(&argv, "--");
    }
    for (size_t i = 0; i < r->command->n; i++) strvec_push_own(&argv, tmux_escape(r->command->v[i]));
    char *out = NULL;
    bool ok = run_step(c, op, &argv, &out);
    strvec_free(&argv);
    char *id = ok ? one_line_id(c, op, out) : NULL;
    free(out);
    if (!id) return false;
    if (id[0] != (pane ? '%' : '@') || !all_digits(id + 1)) {
        free(id);
        return fail(c, "tmux %s returned an invalid ID.", op);
    }
    res->id = id;
    return true;
}

/* ---------- Zellij (terminal-launch/zellij.ts) ---------- */

/* the first `\d+\.\d+\.\d+` in `s` (owned) or NULL */
static char *find_version(const char *s) {
    for (const char *p = s; *p; p++) {
        const char *q = p;
        int parts = 0;
        while (parts < 3) {
            if (!isdigit((unsigned char)*q)) break;
            while (isdigit((unsigned char)*q)) q++;
            if (++parts < 3) {
                if (*q != '.') break;
                q++;
            }
        }
        if (parts == 3) return xstrndup(p, (size_t)(q - p));
    }
    return NULL;
}

static int version_cmp(const char *a, const char *b) {
    for (int i = 0; i < 3; i++) {
        unsigned long long x = strtoull(a, (char **)&a, 10), y = strtoull(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

/* older Zellij CLIs fail on these flags with a bare usage error; name the required version instead */
static bool zellij_require(ctx_t *c, const char *minimum, const char *flag) {
    if (!g_zellij_version) {
        strvec_t argv = argv_of("zellij", "--version", NULL);
        char *out = NULL;
        bool ok = run_step(c, "--version", &argv, &out);
        strvec_free(&argv);
        if (!ok) return false;
        g_zellij_version = find_version(out);
        free(out);
    }
    if (!g_zellij_version)
        return fail(c, "zellij %s requires Zellij %s or newer, and the installed version could not be determined.", flag,
                    minimum);
    if (version_cmp(g_zellij_version, minimum) < 0)
        return fail(c, "zellij %s requires Zellij %s or newer (found %s).", flag, minimum, g_zellij_version);
    return true;
}

static bool launch_zellij(ctx_t *c, tl_result_t *res) {
    const tl_request_t *r = c->r;
    if (!tui_multiplexer_session("zellij")) return fail(c, "zellij launch requires an active Zellij session.");
    bool pane = r->placement == TL_PANE;
    const char *op = pane ? "new-pane" : "new-tab";
    /* `new-tab -- <command>` and the printed tab ID both arrived in 0.44.0 */
    if (!pane && !zellij_require(c, "0.44.0", "new-tab -- <command>")) return false;
    strvec_t argv = argv_of("zellij", "action", op, NULL);
    if (pane) {
        strvec_push(&argv, "--direction");
        strvec_push(&argv, "right");
    }
    strvec_push(&argv, "--cwd");
    strvec_push(&argv, r->cwd);
    strvec_push(&argv, "--");
    for (size_t i = 0; i < r->command->n; i++) strvec_push(&argv, r->command->v[i]);
    char *step = xasprintf("action %s", op);
    char *out = NULL;
    bool ok = run_step(c, step, &argv, &out);
    strvec_free(&argv);
    char *t = ok ? str_trim(out) : NULL;
    /* Zellij before 0.44.0 runs a new-pane command but prints no pane ID */
    char *id = t && *t ? one_line_id(c, step, out) : NULL;
    bool empty = t && !*t;
    free(t);
    free(out);
    free(step);
    if (empty) return true;
    if (!id) return false;
    const char *digits = pane && str_starts(id, "terminal_") ? id + strlen("terminal_") : id;
    if (!all_digits(digits)) {
        free(id);
        return fail(c, "zellij %s returned an invalid ID.", op);
    }
    if (pane && digits == id) {
        res->id = xasprintf("terminal_%s", id);
        free(id);
    } else res->id = id;
    return true;
}

/* ---------- Herdr (terminal-launch/herdr.ts) ---------- */

/* a Herdr surface whose shell has not been given the launch line yet */
typedef struct {
    char *id;          /* the ID the launch reports */
    const char *op;    /* the step that types the launch line (appended to type_argv) into the surface's shell */
    strvec_t type_argv;
    strvec_t close;    /* closes the surface if typing fails, so a failed launch leaves no empty pane or tab */
} surface_t;

static void surface_free(surface_t *s) {
    free(s->id);
    strvec_free(&s->type_argv);
    strvec_free(&s->close);
}

static bool shell_neutral_word(const char *s) {
    if (!*s) return false;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr("_./-", *s)) return false;
    return true;
}

/* `herdr pane run` and `hc send` type text into the pane's interactive shell, whose grammar is unknown. Typing only
 * `/bin/sh` and the absolute path of a self-deleting script keeps argv exact in any shell; running it through
 * `/bin/sh` works even when the temp mount is `noexec`. The script is written before the surface exists, so a local
 * failure leaves no orphaned pane or tab. */
static bool prepare_launch_script(ctx_t *c, char **dir, char **typed) {
    char *d = fs_mktempdir("omc-herdr-");
    if (!d) {
        c->other = true;
        return fail(c, "mkdtemp: %s", strerror(errno));
    }
    char *script = path_join(d, "launch");
    if (!shell_neutral_word(script)) {
        fs_rm_rf(d);
        free(d);
        free(script);
        return fail(c, "Herdr launch needs a temporary directory path made of letters, digits, and ./_- only.");
    }
    /* no `exec`: it would parse a command name starting with `-` as an option */
    sb_t b = SB_INIT;
    sb_append(&b, "rm -rf -- ");
    quote_arg(&b, d, strlen(d));
    sb_putc(&b, '\n');
    char *cmd = tl_quote_posix_argv(c->r->command);
    sb_append(&b, cmd);
    free(cmd);
    sb_putc(&b, '\n');
    int rc = fs_write(script, sb_cstr(&b), b.len);
    sb_free(&b);
    if (rc != 0) {
        fs_rm_rf(d);
        free(d);
        free(script);
        c->other = true;
        return fail(c, "write launch script: %s", strerror(-rc));
    }
    *dir = d;
    *typed = xasprintf("/bin/sh %s", script);
    free(script);
    return true;
}

typedef bool (*create_fn)(ctx_t *c, const strvec_t *create_argv, surface_t *s);

/* launchInNewSurface: prepare the script, create the surface, type the launch line into it. The script removes itself
 * once it runs; a failure removes it, and closes the surface when typing failed after it was created. */
static bool launch_in_new_surface(ctx_t *c, create_fn create, const strvec_t *create_argv, tl_result_t *res) {
    char *dir = NULL, *typed = NULL;
    if (!prepare_launch_script(c, &dir, &typed)) return false;
    surface_t s = {0};
    bool created = create(c, create_argv, &s);
    bool ok = false;
    if (created) {
        strvec_t argv = {0};
        for (size_t i = 0; i < s.type_argv.n; i++) strvec_push(&argv, s.type_argv.v[i]);
        strvec_push(&argv, typed);
        char *out = NULL;
        ok = run_step(c, s.op, &argv, &out);
        free(out);
        strvec_free(&argv);
    }
    if (ok) {
        res->id = s.id;
        s.id = NULL;
    } else {
        fs_rm_rf(dir);
        if (created) { /* best effort: the launch error is what the caller reports */
            char *out = NULL;
            cli_run(&s.close, c->r->cwd, &out);
            free(out);
        }
    }
    surface_free(&s);
    free(dir);
    free(typed);
    return ok;
}

static json_t *run_json(ctx_t *c, const char *op, const strvec_t *argv) {
    char *out = NULL;
    if (!run_step(c, op, argv, &out)) return NULL;
    json_t *j = parse_json(c, op, out);
    free(out);
    return j;
}

static bool create_herdr_pane(ctx_t *c, const strvec_t *create_argv, surface_t *s) {
    json_t *created = run_json(c, "pane split", create_argv);
    if (!created) return false;
    const char *pane = nested_string(created, "result", "pane", "pane_id", NULL);
    bool ok = pane ? true : fail(c, "Herdr pane split returned no pane ID.");
    if (ok) {
        s->id = xstrdup(pane);
        s->op = "pane run";
        s->type_argv = argv_of("herdr", "pane", "run", pane, NULL);
        s->close = argv_of("herdr", "pane", "close", pane, NULL);
    }
    json_free(created);
    return ok;
}

static bool create_herdr_tab(ctx_t *c, const strvec_t *create_argv, surface_t *s) {
    json_t *created = run_json(c, "tab create", create_argv);
    if (!created) return false;
    const char *tab = nested_string(created, "result", "tab", "tab_id", NULL);
    const char *pane = nested_string(created, "result", "root_pane", "pane_id", NULL);
    bool ok = tab && pane ? true : fail(c, "Herdr tab create returned incomplete IDs.");
    if (ok) { /* closing a new tab's only pane closes the tab */
        s->id = xstrdup(tab);
        s->op = "pane run";
        s->type_argv = argv_of("herdr", "pane", "run", pane, NULL);
        s->close = argv_of("herdr", "pane", "close", pane, NULL);
    }
    json_free(created);
    return ok;
}

/* the Herdr TUI (`HERDR_*` panes): `herdr pane split` / `herdr tab create`, then `herdr pane run` */
static bool launch_herdr_tui(ctx_t *c, tl_result_t *res) {
    const tl_request_t *r = c->r;
    bool ok;
    if (r->placement == TL_PANE) {
        const char *target = env_get("HERDR_PANE_ID");
        if (!target) return fail(c, "Herdr pane launch requires a pane ID.");
        strvec_t argv = argv_of("herdr", "pane", "split", target, "--direction", "right", "--cwd", r->cwd, NULL);
        ok = launch_in_new_surface(c, create_herdr_pane, &argv, res);
        strvec_free(&argv);
    } else {
        const char *workspace = env_get("HERDR_WORKSPACE_ID");
        if (!workspace) return fail(c, "Herdr tab launch requires a workspace ID.");
        strvec_t argv = argv_of("herdr", "tab", "create", "--workspace", workspace, "--cwd", r->cwd, NULL);
        ok = launch_in_new_surface(c, create_herdr_tab, &argv, res);
        strvec_free(&argv);
    }
    return ok;
}

/* herdr-core labels that make the Herdr desktop app show a terminal in a space, and in a tab of it */
#define SPACE_LABEL "herdr.space"
#define TAB_LABEL "herdr.tab"

static bool create_hc_terminal(ctx_t *c, const strvec_t *create_argv, surface_t *s) {
    json_t *created = run_json(c, "hc run", create_argv);
    if (!created) return false;
    const char *address = nested_string(created, "address", NULL);
    bool ok = address ? true : fail(c, "herdr-core run returned no terminal address.");
    if (ok) { /* ending its shell closes its pane or tab in the app */
        s->id = xstrdup(address);
        s->op = "hc send";
        s->type_argv = argv_of("hc", "send", "--json", "--", address, NULL);
        s->close = argv_of("hc", "kill", "--json", "--", address, NULL);
    }
    json_free(created);
    return ok;
}

/* the Herdr desktop app (herdr-core terminals, HC_TERMINAL_ID): a core terminal labelled `herdr.space=<space>` shows
 * as a new tab of that space, one also labelled `herdr.tab=<tab>` as a pane of that tab. A pane joins this terminal's
 * tab; a tab opens in this terminal's space. `hc run` without argv starts the user's shell and the launch line is
 * typed into it; `--no-parent` keeps it alive past this process. */
static bool launch_herdr_desktop(ctx_t *c, const char *caller, tl_result_t *res) {
    const tl_request_t *r = c->r;
    strvec_t get = argv_of("hc", "get", "--json", "--", caller, NULL);
    json_t *shown = run_json(c, "hc get", &get);
    strvec_free(&get);
    if (!shown) return false;
    const char *space = nested_string(shown, "labels", SPACE_LABEL, NULL);
    const char *tab = nested_string(shown, "labels", TAB_LABEL, NULL);
    strvec_t argv = argv_of("hc", "run", "--bg", "--json", "--no-parent", "--cwd", r->cwd, NULL);
    bool ok = true;
    if (r->placement == TL_PANE && (!space || !tab))
        ok = fail(c, "Herdr desktop pane launch requires a terminal shown in a Herdr tab.");
    else if (!space) ok = fail(c, "Herdr desktop tab launch requires a space ID or a terminal shown in one.");
    if (ok) {
        strvec_push(&argv, "--label");
        strvec_push_own(&argv, xasprintf(SPACE_LABEL "=%s", space));
        if (r->placement == TL_PANE) {
            strvec_push(&argv, "--label");
            strvec_push_own(&argv, xasprintf(TAB_LABEL "=%s", tab));
        }
    }
    json_free(shown);
    if (ok) ok = launch_in_new_surface(c, create_hc_terminal, &argv, res);
    strvec_free(&argv);
    return ok;
}

static bool launch_herdr(ctx_t *c, tl_result_t *res) {
#ifdef _WIN32
    return fail(c, "Herdr launches are not supported on Windows.");
#endif
    /* HERDR_* first: a Herdr TUI running inside a desktop terminal is the inner layer */
    if (tui_multiplexer_session("herdr")) return launch_herdr_tui(c, res);
    const char *caller = env_get("HC_TERMINAL_ID");
    if (caller) return launch_herdr_desktop(c, caller, res);
    return fail(c, "Herdr launch requires an active Herdr pane or workspace, or a Herdr desktop terminal.");
}

/* ---------- Orca (terminal-launch/orca.ts) ---------- */

/* Orca's documented CLI resolution order (stablyai/orca skills/orca-cli/SKILL.md), owned */
static char *orca_cli(void) {
    /* Orca exports the matching executable name for managed WSL sessions */
    char *override = str_trim(env_get("ORCA_CLI_COMMAND"));
    if (*override) return override;
    free(override);
    if (!blank(env_get("ORCA_DEV_REPO_ROOT"))) return xstrdup("orca-dev");
#ifdef __linux__
    /* outside Orca's terminals, Linux `orca` is normally the GNOME screen reader */
    if (!tui_multiplexer_session("orca")) return xstrdup("orca-ide");
#endif
    return xstrdup("orca");
}

static json_t *orca_envelope(ctx_t *c, const char *op, const strvec_t *argv) {
    json_t *payload = run_json(c, op, argv);
    if (!payload) return NULL;
    const json_t *ok = json_get(payload, "ok");
    if (json_is_bool(ok) && ok->u.b) return payload;
    json_free(payload);
    fail(c, "Orca %s returned an unsuccessful response.", op);
    return NULL;
}

/* terminalIdentityPart: a non-blank string as is, a finite number as String(number); owned or NULL */
static char *identity_part(const json_t *v) {
    if (json_is_str(v)) return blank(json_sv(v)) ? NULL : xstrdup(json_sv(v));
    if (!json_is_num(v)) return NULL;
    sb_t b = SB_INIT;
    if (v->is_int) sb_appendf(&b, "%lld", (long long)v->u.num.i);
    else json_js_num_sb(&b, v->u.num.d);
    return sb_detach(&b);
}

static double num_of(const json_t *v) { return v->is_int ? (double)v->u.num.i : v->u.num.d; }

typedef struct {
    json_t *payload;          /* owned */
    const json_t *terminals;  /* borrowed from payload */
    bool truncated;
    double total;
} orca_listing_t;

static bool orca_list(ctx_t *c, const char *cli, const char *worktree, const double *limit, orca_listing_t *out) {
    strvec_t argv = argv_of(cli, "terminal", "list", NULL);
    strvec_push_own(&argv, xasprintf("--worktree=id:%s", worktree));
    if (limit) {
        sb_t b = SB_INIT;
        sb_append(&b, "--limit=");
        json_js_num_sb(&b, *limit);
        strvec_push_own(&argv, sb_detach(&b));
    }
    strvec_push(&argv, "--json");
    json_t *payload = orca_envelope(c, "terminal list", &argv);
    strvec_free(&argv);
    if (!payload) return false;
    const json_t *result = json_get_obj(payload, "result");
    const json_t *terminals = json_get_arr(result, "terminals");
    const json_t *truncated = json_get(result, "truncated");
    const json_t *total = json_get(result, "totalCount");
    double t = json_is_num(total) ? num_of(total) : 0;
    if (!terminals || !json_is_bool(truncated) || !json_is_num(total) || t > 9007199254740991.0 ||
        t < -9007199254740991.0 || t != floor(t) || t < (double)json_len(terminals)) {
        json_free(payload);
        return fail(c, "Orca terminal list did not report valid listing completeness.");
    }
    *out = (orca_listing_t){.payload = payload, .terminals = terminals, .truncated = truncated->u.b, .total = t};
    return true;
}

/* resolvePaneHandle: the terminal handle of this Orca pane (ORCA_PANE_KEY `<tabId>:<leafId>` in ORCA_WORKTREE_ID) */
static char *orca_pane_handle(ctx_t *c, const char *cli) {
    const char *pane_key = env_get("ORCA_PANE_KEY"), *worktree = env_get("ORCA_WORKTREE_ID");
    if (!pane_key || !worktree) {
        fail(c, "Orca pane launch requires ORCA_PANE_KEY and ORCA_WORKTREE_ID or an explicit terminal handle.");
        return NULL;
    }
    /* Orca limits terminal.list by default; a missing pane in the first page is not proof it exited */
    orca_listing_t listing;
    if (!orca_list(c, cli, worktree, NULL, &listing)) return NULL;
    if (listing.truncated) {
        double limit = listing.total;
        json_free(listing.payload);
        if (!orca_list(c, cli, worktree, &limit, &listing)) return NULL;
    }
    char *match = NULL;
    size_t matches = 0;
    bool ok = !listing.truncated && (double)json_len(listing.terminals) == listing.total;
    if (!ok) fail(c, "Orca terminal list changed during resolution; provide a terminal handle.");
    const json_t *term;
    if (ok) json_arr_foreach(listing.terminals, i, term) {
        if (!json_is_obj(term) || !json_get(term, "handle") || !json_get(term, "worktreeId") || !json_get(term, "tabId") ||
            !json_get(term, "leafId")) {
            ok = fail(c, "Orca terminal list returned invalid terminal information.");
            break;
        }
        const char *handle = json_sv(json_get(term, "handle"));
        char *wt = identity_part(json_get(term, "worktreeId"));
        char *tab = identity_part(json_get(term, "tabId"));
        char *leaf = identity_part(json_get(term, "leafId"));
        bool valid = handle && !blank(handle) && wt && tab && leaf;
        if (valid && !strcmp(wt, worktree)) {
            char *key = xasprintf("%s:%s", tab, leaf);
            if (!strcmp(key, pane_key) && ++matches == 1) match = xstrdup(handle);
            free(key);
        }
        free(wt);
        free(tab);
        free(leaf);
        if (!valid) {
            ok = fail(c, "Orca terminal list returned invalid terminal information.");
            break;
        }
    }
    json_free(listing.payload);
    if (ok && matches != 1)
        fail(c, matches == 0 ? "Orca could not resolve ORCA_PANE_KEY to a terminal handle."
                             : "Orca resolved ORCA_PANE_KEY to multiple terminal handles.");
    if (!ok || matches != 1) {
        free(match);
        return NULL;
    }
    return match;
}

static bool launch_orca(ctx_t *c, tl_result_t *res) {
    const tl_request_t *r = c->r;
    char *cli = orca_cli();
    char *shell = tl_quote_posix_argv_ascii_safe(r->command, r->cwd);
    bool ok = false;
    strvec_t argv = {0};
    const char *op;
    if (r->placement == TL_PANE) {
        op = "terminal split";
        char *target = orca_pane_handle(c, cli);
        if (target) {
            argv = argv_of(cli, "terminal", "split", NULL);
            strvec_push_own(&argv, xasprintf("--terminal=%s", target));
            strvec_push(&argv, "--direction=horizontal");
            ok = true;
        }
        free(target);
    } else {
        op = "terminal create";
        const char *worktree = env_get("ORCA_WORKTREE_ID");
        if (!worktree) fail(c, "Orca terminal creation requires a worktree selector or ORCA_WORKTREE_ID.");
        else {
            /* `--flag=value` keeps values that start with `--` from being parsed as flags */
            argv = argv_of(cli, "terminal", "create", NULL);
            strvec_push_own(&argv, xasprintf("--worktree=id:%s", worktree));
            ok = true;
        }
    }
    if (ok) {
        strvec_push_own(&argv, xasprintf("--command=%s", shell));
        strvec_push(&argv, "--json");
        json_t *payload = orca_envelope(c, op, &argv);
        ok = payload != NULL;
        if (ok) {
            bool pane = r->placement == TL_PANE;
            const char *handle = nested_string(payload, "result", pane ? "split" : "terminal", "handle", NULL);
            if (!handle) ok = fail(c, "Orca %s returned no terminal handle.", op);
            else {
                res->id = xstrdup(handle);
                /* Orca falls back to a background terminal when its UI cannot adopt the tab */
                const char *surface = pane ? NULL : nested_string(payload, "result", "terminal", "surface", NULL);
                if (str_eq(surface, "background"))
                    res->warning = xstrdup("Orca could not show the tab; the command is running in a background terminal.");
            }
            json_free(payload);
        }
    }
    strvec_free(&argv);
    free(shell);
    free(cli);
    return ok;
}

/* ---------- CMUX (terminal-launch/cmux.ts) ---------- */

/* cmuxId: a non-blank string or a finite number under the first key present */
static char *cmux_id(const json_t *payload, const char *k1, const char *k2) {
    const char *keys[] = {k1, k2};
    for (size_t i = 0; i < 2; i++) {
        const json_t *v = json_get(payload, keys[i]);
        if (json_is_str(v) && !blank(json_sv(v))) return xstrdup(json_sv(v));
        if (json_is_num(v) && isfinite(v->u.num.d)) {
            sb_t b = SB_INIT;
            json_js_num_sb(&b, v->u.num.d);
            return sb_detach(&b);
        }
    }
    return NULL;
}

static bool launch_cmux(ctx_t *c, tl_result_t *res) {
    const tl_request_t *r = c->r;
    const char *workspace = env_get("CMUX_WORKSPACE_ID"), *surface = env_get("CMUX_SURFACE_ID");
    if (workspace && !*workspace) workspace = NULL; /* omp tests them for truthiness: an empty one is absent */
    if (surface && !*surface) surface = NULL;
    if (!workspace && !surface) return fail(c, "CMUX launch requires a CMUX context or explicit target ID.");
    bool pane = r->placement == TL_PANE;
    const char *op = pane ? "new-split" : "workspace create";
    strvec_t argv;
    char *shell;
    if (pane) { /* the provider default: the ambient workspace and surface, split to the right */
        argv = argv_of("cmux", "--json", "new-split", "right", NULL);
        if (workspace) {
            strvec_push(&argv, "--workspace");
            strvec_push(&argv, workspace);
        }
        if (surface) {
            strvec_push(&argv, "--surface");
            strvec_push(&argv, surface);
        }
        shell = tl_quote_posix_argv_ascii_safe(r->command, r->cwd);
    } else {
        argv = argv_of("cmux", "--json", "workspace", "create", "--cwd", r->cwd, NULL);
        shell = tl_quote_posix_argv_ascii_safe(r->command, NULL);
    }
    strvec_push(&argv, "--command");
    strvec_push_own(&argv, shell);
    json_t *out = run_json(c, op, &argv);
    strvec_free(&argv);
    if (!out) return false;
    /* cmuxPayload: an unsuccessful envelope as is, else its `data` object when it has one */
    const json_t *payload = out, *data = json_get(out, "data");
    const json_t *okv = json_get(out, "ok");
    bool refused = json_is_bool(okv) && !okv->u.b;
    if (!refused && json_is_obj(data)) payload = data;
    okv = json_get(payload, "ok");
    bool ok = !(json_is_bool(okv) && !okv->u.b);
    if (!ok) fail(c, "CMUX %s returned an unsuccessful response.", op);
    else res->id = cmux_id(payload, pane ? "pane_id" : "workspace_id", pane ? "pane_ref" : "workspace_ref");
    json_free(out);
    return ok;
}

/* ---------- launch (terminal-launch.ts) ---------- */

tl_status_t tl_launch(const tl_request_t *r, tl_result_t *res, char **err) {
    *res = (tl_result_t){0};
    *err = tl_validate(r);
    if (*err) return TL_ERR_LAUNCH;
    ctx_t c = {.r = r};
    bool ok = !strcmp(r->multiplexer, "tmux")     ? launch_tmux(&c, res)
              : !strcmp(r->multiplexer, "zellij") ? launch_zellij(&c, res)
              : !strcmp(r->multiplexer, "herdr")  ? launch_herdr(&c, res)
              : !strcmp(r->multiplexer, "cmux")   ? launch_cmux(&c, res)
                                                  : launch_orca(&c, res);
    if (ok) return TL_OK;
    tl_result_free(res);
    *err = c.err;
    return c.other ? TL_ERR_OTHER : TL_ERR_LAUNCH;
}

void tl_result_free(tl_result_t *res) {
    free(res->id);
    free(res->warning);
    *res = (tl_result_t){0};
}
