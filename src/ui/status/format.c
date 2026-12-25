/* format.c - formatting the status line's segments share: context levels, billing, the shown directory (port of omp
 * ui/status/format.ts, and sanitizeStatusText of modes/view-model/chrome/shared.ts). */
#include "ui/status/status.h"

#include <math.h>

char *status_text(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    char *plain = tui_strip_ansi(s ? s : "");
    for (const char *p = plain; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) c = ' ';
        if (c == ' ') {
            if (b.len && !sp) sb_putc(&b, ' ');
            sp = true;
            continue;
        }
        sp = false;
        sb_putc(&b, (char)c);
    }
    free(plain);
    while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
    return sb_detach(&b);
}

/* ---------- context ---------- */

/* a level starts at its percent or its token count, whichever comes first */
status_ctx_level_t status_ctx_level(double percent, int64_t window) {
    static const struct {
        status_ctx_level_t level;
        double percent, tokens;
    } LEVELS[] = {{STATUS_CTX_ERROR, 90, 500000}, {STATUS_CTX_PURPLE, 70, 270000}, {STATUS_CTX_WARNING, 50, 150000}};
    if (!(percent > 0)) return STATUS_CTX_NORMAL;
    for (size_t i = 0; i < ARRAY_LEN(LEVELS); i++) {
        double start = window > 0 ? MIN(LEVELS[i].percent, LEVELS[i].tokens / (double)window * 100) : LEVELS[i].percent;
        if (percent >= start) return LEVELS[i].level;
    }
    return STATUS_CTX_NORMAL;
}

const char *status_ctx_color(status_ctx_level_t level) {
    static const char *const COLORS[] = {"statusLineContext", "warning", "thinkingHigh", "error"};
    return COLORS[level];
}

const char *status_ctx_tone(status_ctx_level_t level) {
    return level == STATUS_CTX_ERROR ? "error" : level == STATUS_CTX_NORMAL ? NULL : "warning";
}

char *status_ctx_usage(const status_facts_t *f) {
    char *n = fmt_number((double)(f->context.window > 0 ? f->context.window : f->context.tokens), -1);
    char *r = f->context.window <= 0      ? xasprintf("%s/?", n)
              : f->context.percent < 0 ? xasprintf("?/%s", n)
                                       : xasprintf("%.1f%%/%s", f->context.percent, n);
    free(n);
    return r;
}

char *status_compaction_mark(const status_facts_t *f) {
    return f->context.compactions > 0 ? xasprintf(" \xc3\x97%d", f->context.compactions) : xstrdup("");
}

char *status_window_label(const status_facts_t *f) {
    char *n = fmt_number((double)f->context.window, -1), *m = status_compaction_mark(f);
    char *r = xasprintf("%s%s", n, m);
    free(n), free(m);
    return r;
}

/* ---------- billing ---------- */

status_spend_t status_spend(const status_facts_t *f) {
    status_spend_t s = {MAX(0, f->usage.cost - f->usage.subagent_cost), f->usage.subagent_cost};
    if (f->forked) s.own = MAX(0, s.own - f->fork_own), s.subagents = MAX(0, s.subagents - f->fork_subagents);
    return s;
}

char *status_billing(const status_facts_t *f) {
    status_spend_t s = status_spend(f);
    if (!(s.own > 0) && !(s.subagents > 0) && !f->subscription && !f->forked) return NULL;
    const char *mark = tui_sym("icon.subscription"), *unit = "$";
    char glyph[32];
    if (f->subscription) {
        unit = "S";
        if (*mark && !strcmp(tui_sym_preset(), "nerd")) snprintf(glyph, sizeof glyph, "%s ", mark), unit = glyph;
    }
    if (!(s.own > 0) && !(s.subagents > 0) && !f->forked) return xstrdup(*mark ? mark : "(sub)");
    sb_t b = SB_INIT;
    char *n = js_to_fixed(s.own, 2);
    sb_appendf(&b, "%s%s", unit, n);
    free(n);
    if (s.subagents > 0) {
        n = js_to_fixed(s.subagents, 2);
        sb_appendf(&b, " (+%s)", n);
        free(n);
    }
    double held = f->forked ? f->fork_own + f->fork_subagents : 0;
    if (held > 0) {
        n = js_to_fixed(held, 2);
        sb_appendf(&b, " [%s%s]", unit, n);
        free(n);
    }
    return sb_detach(&b);
}

/* ---------- the working directory ---------- */

#ifdef _WIN32
#define SCRATCH_NCMP strncasecmp /* names compare without case */
#else
#define SCRATCH_NCMP strncmp
#endif

/* `dir` below `root`: the rest ("" for the root itself), else NULL; `root` without a trailing slash */
static const char *within(const char *root, const char *dir) {
    size_t n = strlen(root);
    if (SCRATCH_NCMP(dir, root, n)) return NULL;
    return !dir[n] ? "" : dir[n] == '/' ? dir + n + 1 : NULL;
}

/* below a directory whose children are throwaway: the rest, else NULL */
static const char *below_scratch(const char *cwd) {
    const char *tmp = env_get("TMPDIR"), *found = NULL;
    char *home_tmp = path_join(home_dir(), "tmp");
#ifdef _WIN32
    /* NORMALIZED_SCRATCH_ROOTS on win32: os.tmpdir(), ~/tmp, %TEMP%, %TMP%, %SystemRoot%\Temp */
    const char *sr = env_get("SystemRoot");
    char *sys_tmp = sr ? path_join(sr, "Temp") : NULL;
    const char *roots[] = {tmp && *tmp ? tmp : "/tmp", home_tmp, env_get("TEMP"), env_get("TMP"), sys_tmp};
#else
    const char *roots[] = {tmp && *tmp ? tmp : "/tmp", home_tmp, "/tmp", "/var/tmp"};
#endif
    for (size_t i = 0; i < ARRAY_LEN(roots) && !found; i++) {
        if (!roots[i]) continue;
        char *r = path_normalize(roots[i]);
        size_t n = strlen(r);
        while (n > 1 && r[n - 1] == '/') r[--n] = 0;
        found = within(r, cwd);
        free(r);
    }
    free(home_tmp);
#ifdef _WIN32
    free(sys_tmp);
#endif
    return found;
}

char *status_cwd(const char *cwd, bool strip, bool abbreviate, bool *scratch) {
    const char *home = home_dir(), *shown = cwd, *rest = strip ? below_scratch(cwd) : NULL;
    *scratch = rest != NULL;
    if (rest) shown = *rest ? rest : cwd;
    else if (strip) {
        static const char *const PROJECTS[] = {"Projects", "repos", NULL}; /* below the home directory; then /work */
        for (size_t i = 0; i < ARRAY_LEN(PROJECTS); i++) {
            char *root = PROJECTS[i] ? path_join(home, PROJECTS[i]) : xstrdup("/work");
            size_t n = strlen(root);
            bool in = str_starts(cwd, root) && cwd[n] == '/' && cwd[n + 1];
            free(root);
            if (!in) continue;
            shown = cwd + n + 1;
            break;
        }
    }
    size_t hl = home ? strlen(home) : 0;
    if (abbreviate && hl > 1 && str_starts(shown, home) && (!shown[hl] || shown[hl] == '/')) return xasprintf("~%s", shown + hl);
    return xstrdup(shown);
}

char *status_clamp_start(const char *s, int max) {
    size_t len = utf8_strlen(s);
    if ((int)len <= max) return xstrdup(s);
    const char *p = s;
    for (size_t skip = len - (size_t)MAX(0, max - 1); skip && *p; skip--) {
        uint32_t cp;
        p += utf8_decode(p, strlen(p), &cp);
    }
    return xasprintf("\xe2\x80\xa6%s", p);
}
