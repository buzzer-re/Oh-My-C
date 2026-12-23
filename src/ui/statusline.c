/* statusline.c - status band and composer chrome (port of omp packages/tui/src/status-line/
 * component.ts / segments.ts / presets.ts / separators.ts, prompt/composer-hints.ts and the
 * composer wiring of interactive-mode.ts).
 *
 * The status line renders in one of five layouts: `box` (powerline groups joined by the
 * context gauge, embedded in the box composer's top border), `band` (box opened by a soft cap,
 * the band composer's top row; omp's default), `plain-full` / `plain-left` (standalone bottom
 * bar) and `plain-right` (the chip on the claude/rule composers' top rule). */
#include "coding/cachewarm.h"
#include "tui/motion.h"
#include "ui/ui.h"

#include "coding/agents.h"
#include "coding/modelctl.h"
#include "tools/jobs.h"
#include "tools/outsink.h"
#include "ui/tools/tc.h"
#include "config/settings.h"
#include "core/proc.h"
#include "tui/color.h"
#include "tui/composer.h"
#include "img/img.h"

#include <ctype.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

/* ---------- small helpers ---------- */

static const char *sym(const char *k) { return tui_sym(k); }

static char *with_icon(const char *icon, const char *text) {
    return icon && *icon ? xasprintf("%s %s", icon, text) : xstrdup(text);
}

static bool g_recording;
void ui_status_set_recording(bool on) { g_recording = on; }

/* setAwaitingAnswer: the turn waits on an ask the user hasn't answered; the brand's spinner turns into a question mark */
static bool g_awaiting_answer;
void ui_status_set_awaiting_answer(ui_t *u, bool awaiting) {
    if (g_awaiting_answer == awaiting) return;
    g_awaiting_answer = awaiting;
    if (u && u->tui) tui_request_render(u->tui);
}

static char *fgw(tui_tc_t slot, const char *s) { return xasprintf("%s%s\x1b[39m", tui_fg_seq(TH(), slot), s); }

static char *fg_rgb(uint32_t rgb, const char *s) {
    char b[32];
    return xasprintf("%s%s\x1b[39m", tui_rgb_fg(TH(), rgb, b, sizeof b), s);
}

static char *sanitize_status(const char *s) {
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

/* ---------- state ---------- */

typedef struct {
    int64_t active_ms, started; /* turn meter (time_spent, brand spinner) */
    bool brand_working;
    uint32_t fade_from, fade_to;
    int64_t fade_start; /* 0 = no fade */
    int fade_timer;
    int tick_timer;
    int clock_timer; /* #syncClock: 1 s repaints while the bar shows a clock (time, a running time_spent, a /loop deadline) */
    /* git */
    pthread_mutex_t gmu;
    char *git_root;
    int64_t git_fetched;
    bool git_inflight, git_have;
    int staged, unstaged, untracked;
    /* branch + worktree label: read off the UI thread, so a stalled filesystem can't block rendering */
    pthread_cond_t head_cv;
    char *head_cwd, *head_branch, *head_label;
    int64_t head_fetched;
    bool head_inflight, head_waited;
    /* SessionStatusLine VCS reads (omp 8b4f42c26f, 3312978e51): read again when a run starts, a turn ends and after
     * a user `!`/`$` command, never polled; reads start at least VCS_READ_INTERVAL_MS apart, a skipped one is owed
     * and paid on a timer once the run yields */
    bool vcs_stale_head, vcs_stale_status, vcs_owed;
    int64_t vcs_read_at;
    int vcs_timer;
    /* composer hint usage */
    json_t *hint_uses;
} sl_state_t;

static sl_state_t g_sl = {.gmu = PTHREAD_MUTEX_INITIALIZER, .head_cv = PTHREAD_COND_INITIALIZER, .vcs_stale_head = true,
                          .vcs_stale_status = true};

static const char *composer_shape(void) {
    const char *s = settings_str("composer.shape", "band");
    return s && *s ? s : "band";
}

const char *ui_composer_shape(void) { return composer_shape(); }

/* ---------- key hints (upstream key-hint-format.ts) ---------- */

static const char *g_hint_preset; /* ui_key_hint_ascii: format with this preset instead of the active one */

static const char *hint_sym(const char *k) { return g_hint_preset ? tui_sym_in(g_hint_preset, k) : tui_sym(k); }

/* keyLabel in setup: spelled out in words (Enter, Esc, Up) whatever the preset, since setup runs before the user picks
 * glyphs their font can draw (omp 7eae353369, 9815419650) */
char *ui_key_hint_ascii(const char *key) {
    g_hint_preset = "ascii";
    char *r = ui_key_hint(key);
    g_hint_preset = NULL;
    return r;
}

char *ui_editor_key_ascii(const char *action) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    return keys && keys->n ? ui_key_hint_ascii(keys->v[0]) : xstrdup("");
}

static int g_hint_mac = -1; /* ui_key_hint_mac: Mac labels whatever the platform */

/* the terminal runs on a Mac, even with omc on another machine (ssh, a Linux VM): Mac-only terminals say so in
 * TERM_PROGRAM, iTerm2 also in LC_TERMINAL (forwarded over ssh) */
bool ui_terminal_is_mac(void) {
    const char *tp = env_get("TERM_PROGRAM"), *lt = env_get("LC_TERMINAL");
    return omc_platform_darwin() || (tp && (str_eq(tp, "Apple_Terminal") || str_eq(tp, "iTerm.app") || str_eq(tp, "Monad"))) ||
           (lt && str_eq(lt, "iTerm2"));
}

/* a chord done in the terminal itself (Cmd+click on a link): Mac labels in a Mac terminal; omc extension, omp goes by
 * its own platform */
char *ui_key_hint_terminal(const char *key) {
    g_hint_mac = ui_terminal_is_mac();
    char *r = ui_key_hint(key);
    g_hint_mac = -1;
    return r;
}

char *ui_key_hint(const char *key) {
    const bool mac = g_hint_mac >= 0 ? g_hint_mac != 0 : omc_platform_darwin();
    static const char *const MODS[4][3] = {
        {"ctrl", "key.ctrl", "key.ctrlMac"}, {"alt", "key.alt", "key.altMac"}, {"shift", "key.shift", "key.shift"}, {"super", "key.super", "key.superMac"}};
    static const char *const KEYS[][2] = {{"esc", "key.esc"},     {"escape", "key.esc"}, {"enter", "key.enter"},
                                          {"return", "key.enter"}, {"space", "key.space"}, {"tab", "key.tab"},
                                          {"backspace", "key.backspace"}, {"delete", "key.delete"}, {"up", "key.up"},
                                          {"down", "key.down"},   {"left", "key.left"},  {"right", "key.right"}};
    static const char *const WORDS[][2] = {{"home", "Home"}, {"end", "End"}, {"pageup", "PgUp"}, {"pagedown", "PgDn"}, {"insert", "Ins"}};
    strvec_t parts = {0};
    size_t kl = strlen(key);
    bool plus_key = kl > 0 && key[kl - 1] == '+';
    char *k = xstrndup(key, plus_key ? kl - 1 : kl);
    for (char *p = k, *q; p; p = q) {
        q = strchr(p, '+');
        if (q) *q++ = 0;
        if (*p || !q) strvec_push(&parts, p);
    }
    free(k);
    if (plus_key) {
        if (parts.n) parts.n--, free(parts.v[parts.n]);
        strvec_push(&parts, "+");
    }
    if (!parts.n) {
        strvec_free(&parts);
        return xstrdup("");
    }
    /* the base key first: a key a theme blanks (symbols.overrides "") draws its chord as nothing, so its modifiers
     * never dangle without it (omp 6e040cec4f) */
    char *base = parts.v[parts.n - 1];
    sb_t lab = SB_INIT;
    char *lower = str_lower(base);
    bool done = false;
    for (int m = 0; m < 4 && !done; m++)
        if (str_eq(lower, MODS[m][0])) sb_append(&lab, hint_sym(MODS[m][mac ? 2 : 1])), done = true;
    for (size_t i = 0; i < ARRAY_LEN(KEYS) && !done; i++)
        if (str_eq(lower, KEYS[i][0])) sb_append(&lab, hint_sym(KEYS[i][1])), done = true;
    for (size_t i = 0; i < ARRAY_LEN(WORDS) && !done; i++)
        if (str_eq(lower, WORDS[i][0])) sb_append(&lab, WORDS[i][1]), done = true;
    if (!done) {
        if (strlen(base) == 1) {
            sb_putc(&lab, parts.n == 1 ? base[0] : (char)toupper((unsigned char)base[0]));
        } else {
            sb_putc(&lab, (char)toupper((unsigned char)base[0]));
            sb_append(&lab, base + 1);
        }
    }
    free(lower);
    sb_t b = SB_INIT;
    if (lab.len) {
        for (int m = 0; m < 4; m++) {
            bool has = false;
            for (size_t i = 0; i + 1 < parts.n; i++)
                if (str_ieq(parts.v[i], MODS[m][0])) has = true;
            if (!has) continue;
            const char *label = hint_sym(MODS[m][mac ? 2 : 1]);
            if (!*label) continue; /* a blanked modifier keeps no joiner (omp 7bcde47caf) */
            bool letter = false;
            for (const char *c = label; *c; c++)
                if (isalnum((unsigned char)*c)) letter = true;
            sb_append(&b, label);
            sb_append(&b, letter ? "+" : hint_sym("key.joiner"));
        }
        sb_append(&b, sb_cstr(&lab));
    }
    sb_free(&lab);
    strvec_free(&parts);
    return sb_detach(&b);
}

char *ui_double_tap_hint(const char *key) {
    char *l = ui_key_hint(key);
    if (!*l) return l; /* a blanked key draws nothing */
    bool letter = false;
    for (const char *c = l; *c; c++)
        if (isalnum((unsigned char)*c)) letter = true;
    char *r = xasprintf("%s%s%s", l, letter ? " " : sym("key.joiner"), l);
    free(l);
    return r;
}

/* ---------- composer hint usage (persisted like omp's agent.db usage counters) ---------- */

static char *hint_path(void) { return omc_agent_path("usage.json"); }

static void hints_load(void) {
    if (g_sl.hint_uses) return;
    char *p = hint_path();
    size_t n = 0;
    char *d = fs_read_limit(p, 1 << 16, &n, NULL);
    json_t *j = d ? json_parse(d, n, NULL) : NULL;
    free(d);
    free(p);
    if (!json_is_obj(j)) {
        json_free(j);
        j = json_obj();
    }
    g_sl.hint_uses = j;
}

static int hint_uses(const char *id) {
    hints_load();
    return (int)json_get_int(json_get(g_sl.hint_uses, "hint"), id, 0);
}

void ui_hint_record(const char *id) {
    hints_load();
    json_t *h = json_get(g_sl.hint_uses, "hint");
    if (!json_is_obj(h)) {
        json_set(g_sl.hint_uses, "hint", json_obj());
        h = json_get(g_sl.hint_uses, "hint");
    }
    json_set_int(h, id, json_get_int(h, id, 0) + 1);
    char *s = json_dump(g_sl.hint_uses, 0);
    char *p = hint_path();
    char *dir = path_dirname(p);
    fs_mkdir_p(dir, 0700);
    fs_write_atomic(p, s, strlen(s), 0600);
    free(dir);
    free(p);
    free(s);
}

/* the composer's hint while an ask waits above it */
#define ASK_COMPOSER_HINT "\xe2\x86\x91 answer the questions above, or type here to skip them"

/* #composerHint / resolveComposerHint: `<key>` accent + dim italic label */
static char *composer_hint(void *ud) {
    ui_t *u = ud;
    /* an ask above holding the keys: its key hints; the keys here: what typing does */
    tui_component_t *ask = ui_ask_current(u);
    if (ask) return ui_ask_holds_keys(u) ? ui_form_dialog_key_hints(ask) : xstrdup(ASK_COMPOSER_HINT);
    size_t running = 0;
    agents_counts(&running, NULL);
    if (running && !u->focus_id && hint_uses("agents") < 3) { /* the ←← gesture opens the agent hub */
        char *key = ui_double_tap_hint("left");
        char *k = fgw(TUI_TC_ACCENT, key);
        char *r = xasprintf("%s %s%sto see %zu running %s%s\x1b[39m", k, tui_fg_seq(TH(), TUI_TC_DIM), tui_em_on(), running,
                            running == 1 ? "agent" : "agents", tui_em_off());
        free(k);
        free(key);
        return r;
    }
    if (hint_uses("effort") >= 3) return NULL;
    if (json_len(ui_view_app(u)->agent->messages) > 0) return NULL;
    char *key = ui_key_hint("shift+tab");
    char *k = fgw(TUI_TC_ACCENT, key);
    char *r = xasprintf("%s %s%sto change thinking effort%s\x1b[39m", k, tui_fg_seq(TH(), TUI_TC_DIM), tui_em_on(),
                        tui_em_off());
    free(k);
    free(key);
    return r;
}

/* ---------- settings ---------- */

typedef struct {
    strvec_t left, right;
    const char *separator;
    json_t *opts; /* merged segment options (owned) */
} sl_settings_t;

static void preset_def(const char *name, sl_settings_t *s) {
    static const struct {
        const char *name, *left, *right, *sep, *opts;
    } P[] = {
        {"default", "pi vim model mode collab stream path git pr context_pct cost", "session_name", "powerline-thin",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":40,\"stripWorkPrefix\":true},"
         "\"git\":{\"showBranch\":true,\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true}}"},
        {"minimal", "vim path git", "session_name mode context_pct", "slash",
         "{\"path\":{\"abbreviate\":true,\"maxLength\":30},\"git\":{\"showBranch\":true,\"showStaged\":false,\"showUnstaged\":false,"
         "\"showUntracked\":false}}"},
        {"compact", "vim model mode git pr", "session_name cost context_pct", "powerline-thin",
         "{\"model\":{\"showThinkingLevel\":false},\"git\":{\"showBranch\":true,\"showStaged\":true,\"showUnstaged\":true,"
         "\"showUntracked\":false}}"},
        {"full", "pi vim hostname model mode path git pr subagents",
         "session_name cache_hit token_in token_out token_rate cache_read cache usage cost context_pct time_spent time", "powerline",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":50},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true},\"time\":{\"format\":\"24h\",\"showSeconds\":false}}"},
        {"nerd", "pi vim hostname model mode path git pr session subagents",
         "session_name token_in token_out cache_read cache_write token_rate cache usage cost context_pct context_total time_spent time",
         "powerline",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":60},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true},\"time\":{\"format\":\"24h\",\"showSeconds\":true}}"},
        {"ascii", "vim model mode path git pr", "session_name token_total cost context_pct", "ascii",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":40},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true}}"},
        {"custom", "vim model mode path git pr", "session_name token_total cost context_pct", "powerline-thin", "{}"},
    };
    size_t idx = 0;
    for (size_t i = 0; i < ARRAY_LEN(P); i++)
        if (str_eq(name, P[i].name)) idx = i;
    char *l = xstrdup(P[idx].left), *r = xstrdup(P[idx].right);
    for (char *t = strtok(l, " "); t; t = strtok(NULL, " ")) strvec_push(&s->left, t);
    for (char *t = strtok(r, " "); t; t = strtok(NULL, " ")) strvec_push(&s->right, t);
    free(l);
    free(r);
    s->separator = P[idx].sep;
    s->opts = json_parse_str(P[idx].opts);
}

static void load_settings(sl_settings_t *s) {
    memset(s, 0, sizeof *s);
    const char *preset = settings_str("statusLine.preset", "default");
    preset_def(preset, s);
    if (str_eq(preset, "custom")) {
        json_t *l = settings_get("statusLine.leftSegments"), *r = settings_get("statusLine.rightSegments"), *x;
        if (json_is_arr(l)) {
            strvec_free(&s->left);
            json_arr_foreach(l, i, x) if (json_is_str(x)) strvec_push(&s->left, json_sv(x));
        }
        if (json_is_arr(r)) {
            strvec_free(&s->right);
            json_arr_foreach(r, i, x) if (json_is_str(x)) strvec_push(&s->right, json_sv(x));
        }
    }
    const char *sep = settings_str("statusLine.separator", NULL);
    if (sep && *sep) s->separator = sep;
    json_t *so = settings_get("statusLine.segmentOptions");
    if (json_is_obj(so)) json_merge(s->opts, so);
}

static void free_settings(sl_settings_t *s) {
    strvec_free(&s->left);
    strvec_free(&s->right);
    json_free(s->opts);
}

static bool seg_bool(const sl_settings_t *s, const char *seg, const char *key, bool def) {
    return json_get_bool(json_get(s->opts, seg), key, def);
}

/* ---------- git (cheap HEAD read on the render path; status refreshed off-thread, 10s TTL) ---------- */

static char *find_git_dir(const char *cwd, char **root) {
    char *d = xstrdup(cwd);
    for (int depth = 0; depth < 64; depth++) {
        char *g = path_join(d, ".git");
        if (fs_is_dir(g)) {
            *root = d;
            return g;
        }
        if (fs_is_file(g)) { /* worktree / submodule: "gitdir: <path>" */
            char *txt = fs_read_limit(g, 4096, NULL, NULL);
            free(g);
            if (txt && str_starts(txt, "gitdir:")) {
                char *t = str_trim(txt + 7);
                char *abs = path_abs(t, d);
                free(t);
                free(txt);
                *root = d;
                return abs;
            }
            free(txt);
            *root = d;
            return NULL;
        }
        free(g);
        if (path_is_root(d) || !*d) break;
        char *p = path_dirname(d);
        free(d);
        d = p;
    }
    free(d);
    *root = NULL;
    return NULL;
}

static char *git_branch(const char *cwd) {
    char *root = NULL;
    char *gd = find_git_dir(cwd, &root);
    free(root);
    if (!gd) return NULL;
    char *head = path_join(gd, "HEAD");
    free(gd);
    char *txt = fs_read_limit(head, 4096, NULL, NULL);
    free(head);
    if (!txt) return NULL;
    char *t = str_trim(txt);
    free(txt);
    char *r;
    if (str_starts(t, "ref:")) {
        char *ref = str_trim(t + 4);
        r = xstrdup(str_starts(ref, "refs/heads/") ? ref + 11 : ref);
        free(ref);
    } else {
        r = xstrdup("detached");
    }
    free(t);
    return r;
}

/* resolveWorktreeContext + the path segment's label: NULL unless `cwd` is in a linked worktree (its .git is a file
 * naming <common>/worktrees/<name> with a commondir); else "<project>" or "<project>/<worktree dir>" (owned) */
static char *worktree_label(const char *cwd) {
    char *root = NULL;
    char *gd = find_git_dir(cwd, &root);
    char *label = NULL;
    char *cdf = gd ? path_join(gd, "commondir") : NULL;
    char *common_rel = cdf ? fs_read_limit(cdf, 4096, NULL, NULL) : NULL;
    if (gd && root && common_rel) {
        char *t = str_trim(common_rel);
        char *common = path_abs(t, gd);
        free(t);
        char *primary = !strcmp(path_basename(common), ".git") ? path_dirname(common) : xstrdup(common);
        const char *base = path_basename(primary);
        size_t bl = strlen(base);
        char *project = bl > 4 && str_ends(base, ".git") ? xstrndup(base, bl - 4) : xstrdup(base);
        if (*project) {
            char *branch = git_branch(cwd);
            const char *wt = path_basename(root);
            label = str_eq(branch, wt) ? xstrdup(project) : xasprintf("%s/%s", project, wt);
            free(branch);
        }
        free(project);
        free(primary);
        free(common);
    }
    free(common_rel);
    free(cdf);
    free(gd);
    free(root);
    return label;
}

#define VCS_READ_INTERVAL_MS 5000
#define GIT_HEAD_FIRST_WAIT_MS 100

static void *git_head_thread(void *arg) {
    char *cwd = arg;
    char *branch = git_branch(cwd), *label = worktree_label(cwd);
    pthread_mutex_lock(&g_sl.gmu);
    bool changed = !str_eq(g_sl.head_cwd, cwd) || !str_eq(g_sl.head_branch, branch) || !str_eq(g_sl.head_label, label);
    free(g_sl.head_cwd), free(g_sl.head_branch), free(g_sl.head_label);
    g_sl.head_cwd = cwd, g_sl.head_branch = branch, g_sl.head_label = label;
    g_sl.head_fetched = mono_ms();
    g_sl.head_inflight = g_sl.head_waited = false;
    pthread_cond_broadcast(&g_sl.head_cv);
    pthread_mutex_unlock(&g_sl.gmu);
    if (changed && g_ui && g_ui->tui) tui_request_render(g_ui->tui);
    return NULL;
}

/* omp's footer caches the branch (#cachedBranch) instead of reading it on every render. Stale values come back at
 * once while a refresh runs; only the first read for a directory waits, briefly, so the first frame has the branch.
 * Both results are owned; either can be NULL. */
static void git_head(const char *cwd, char **branch, char **label) {
    pthread_mutex_lock(&g_sl.gmu);
    bool same = str_eq(g_sl.head_cwd, cwd);
    if (!g_sl.head_inflight && (!same || g_sl.vcs_stale_head)) {
        g_sl.head_inflight = true;
        g_sl.vcs_stale_head = false;
        g_sl.vcs_read_at = mono_ms();
        g_sl.vcs_owed = false;
        pthread_t th;
        if (pthread_create(&th, NULL, git_head_thread, xstrdup(cwd)) == 0) pthread_detach(th);
        else g_sl.head_inflight = false;
    }
    if (!same && g_sl.head_inflight && !g_sl.head_waited) {
        g_sl.head_waited = true; /* once: a read that never returns must not slow every later frame */
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += GIT_HEAD_FIRST_WAIT_MS * 1000000L;
        if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
        while (g_sl.head_inflight && !str_eq(g_sl.head_cwd, cwd))
            if (pthread_cond_timedwait(&g_sl.head_cv, &g_sl.gmu, &until) != 0) break;
        same = str_eq(g_sl.head_cwd, cwd);
    }
    *branch = same && g_sl.head_branch ? xstrdup(g_sl.head_branch) : NULL;
    *label = same && g_sl.head_label ? xstrdup(g_sl.head_label) : NULL;
    pthread_mutex_unlock(&g_sl.gmu);
}

static void *git_status_thread(void *arg) {
    char *cwd = arg;
    const char *argv[] = {"git", "--no-optional-locks", "status", "--porcelain=v1", "-z", "--untracked-files=normal", NULL};
    char *out = proc_capture(argv, cwd, 5000);
    int st = 0, un = 0, ut = 0;
    bool ok = out != NULL;
    if (out) {
        /* -z records: "XY path\0" (renames carry an extra "\0orig") */
        const char *p = out;
        while (*p) {
            size_t n = strlen(p);
            if (n >= 3) {
                char x = p[0], y = p[1];
                if (x == '?' && y == '?') ut++;
                else {
                    if (x != ' ' && x != '!') st++;
                    if (y != ' ' && y != '!') un++;
                }
                if (x == 'R' || x == 'C') {
                    p += n + 1;
                    if (*p) p += strlen(p);
                }
            }
            p += n + 1;
        }
        free(out);
    }
    pthread_mutex_lock(&g_sl.gmu);
    bool changed = !g_sl.git_have || g_sl.staged != st || g_sl.unstaged != un || g_sl.untracked != ut;
    if (ok) g_sl.staged = st, g_sl.unstaged = un, g_sl.untracked = ut, g_sl.git_have = true;
    g_sl.git_fetched = mono_ms();
    g_sl.git_inflight = false;
    pthread_mutex_unlock(&g_sl.gmu);
    if (changed && g_ui && g_ui->tui) tui_request_render(g_ui->tui);
    free(cwd);
    return NULL;
}

static bool git_status(const char *cwd, int *st, int *un, int *ut) {
    pthread_mutex_lock(&g_sl.gmu);
    bool stale = !g_sl.git_inflight && (!g_sl.git_fetched || g_sl.vcs_stale_status);
    if (stale) {
        g_sl.git_inflight = true;
        g_sl.vcs_stale_status = false;
        g_sl.vcs_read_at = mono_ms();
        g_sl.vcs_owed = false;
        pthread_t th;
        if (pthread_create(&th, NULL, git_status_thread, xstrdup(cwd)) == 0) pthread_detach(th);
        else g_sl.git_inflight = false;
    }
    bool have = g_sl.git_have;
    *st = g_sl.staged, *un = g_sl.unstaged, *ut = g_sl.untracked;
    pthread_mutex_unlock(&g_sl.gmu);
    return have;
}

/* #markVcsStale: the repository may have changed; read on the next paint, or owe the read when the last one started
 * too recently */
void ui_statusline_vcs_mark(void) {
    pthread_mutex_lock(&g_sl.gmu);
    if (mono_ms() - g_sl.vcs_read_at >= VCS_READ_INTERVAL_MS) g_sl.vcs_stale_head = g_sl.vcs_stale_status = true;
    else g_sl.vcs_owed = true;
    pthread_mutex_unlock(&g_sl.gmu);
}

static void vcs_owed_cb(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&g_sl.gmu);
    g_sl.vcs_timer = 0;
    g_sl.vcs_stale_head = g_sl.vcs_stale_status = true;
    pthread_mutex_unlock(&g_sl.gmu);
    if (u && u->tui) tui_request_render(u->tui);
}

/* #settleVcs: nothing marks the facts stale for a while (the run yielded): pay an owed read once the interval passed */
void ui_statusline_vcs_settle(ui_t *u) {
    pthread_mutex_lock(&g_sl.gmu);
    bool arm = g_sl.vcs_owed && !g_sl.vcs_timer && u && u->tui;
    int64_t wait = MAX(0, g_sl.vcs_read_at + VCS_READ_INTERVAL_MS - mono_ms());
    pthread_mutex_unlock(&g_sl.gmu);
    if (!arm) return;
    int id = tui_add_timer(u->tui, (int)MAX(1, wait), false, vcs_owed_cb, u);
    pthread_mutex_lock(&g_sl.gmu);
    g_sl.vcs_timer = id;
    pthread_mutex_unlock(&g_sl.gmu);
}

/* refreshVcs: after a user `!` / `$` command (no run follows to yield, so settle now) */
void ui_statusline_refresh_vcs(ui_t *u) {
    ui_statusline_vcs_mark();
    ui_statusline_vcs_settle(u);
    if (u && u->tui) tui_request_render(u->tui);
}

/* ---------- segment context ---------- */

typedef struct {
    ui_t *u;
    app_t *a;
    const sl_settings_t *set;
    const char *title;    /* session title or NULL */
    bool accent;          /* session accent applies */
    uint32_t accent_rgb;  /* when accent */
    double pct;           /* context percent, <0 unknown */
    int64_t window, ctx_tokens;
    int compactions; /* compactions on the active branch (the window's ` ×N` mark) */
    bool auto_compact;
    int64_t now;
    int path_max; /* override of path.maxLength (-1 = option) */
} segctx_t;

/* theme.fg for accent-role text: the session accent when enabled, else the theme color */
static char *accent_fg(const segctx_t *c, tui_tc_t slot, const char *s) {
    return c->accent ? fg_rgb(c->accent_rgb, s) : fgw(slot, s);
}

static ai_effort_t effective_effort(const app_t *a) {
    return a->model && a->model->reasoning ? a->thinking : EFFORT_OFF;
}

static char *thinking_display(const segctx_t *c) {
    const app_t *a = c->a;
    if (!seg_bool(c->set, "model", "showThinkingLevel", true) || !a->model || !a->model->reasoning) return xstrdup("");
    /* auto: "<autoPending> auto", then "<autoPending> high" once a turn is classified (the auto indicator stays on a
     * resolved level so it reads differently from a pinned one) */
    if (a->auto_thinking)
        return xasprintf("%s %s", sym("thinking.autoPending"),
                         a->auto_resolved < 0 ? "auto" : effort_name((ai_effort_t)a->auto_resolved));
    if (a->thinking == EFFORT_OFF) return xasprintf("%s off", sym("status.disabled"));
    char key[48];
    snprintf(key, sizeof key, "thinking.%s", effort_name(a->thinking));
    const char *d = sym(key);
    return xstrdup(*d ? d : effort_name(a->thinking));
}

static int64_t turn_elapsed(void) { return g_sl.started ? MAX(0, mono_ms() - g_sl.started) : -1; }

static uint32_t mix_rgb(uint32_t a, uint32_t b, double t) {
    int r = (int)floor(((a >> 16) & 255) + ((((b >> 16) & 255) - (double)((a >> 16) & 255)) * t) + 0.5);
    int g = (int)floor(((a >> 8) & 255) + ((((b >> 8) & 255) - (double)((a >> 8) & 255)) * t) + 0.5);
    int bl = (int)floor((a & 255) + (((b & 255) - (double)(a & 255)) * t) + 0.5);
    return (uint32_t)(r << 16 | g << 8 | bl);
}

static uint32_t brand_sample(uint32_t settled, int64_t now) {
    if (!g_sl.fade_start) return settled;
    double t = (double)(now - g_sl.fade_start) / 450.0;
    if (t >= 1) {
        g_sl.fade_start = 0;
        return settled;
    }
    double e = t < 0.5 ? 4 * t * t * t : 1 - pow(-2 * t + 2, 3) / 2;
    return mix_rgb(g_sl.fade_from, g_sl.fade_to, e);
}

static void fade_tick(void *ud) {
    ui_t *u = ud;
    if (!g_sl.fade_start || mono_ms() - g_sl.fade_start >= 450) {
        if (g_sl.fade_timer) tui_remove_timer(u->tui, g_sl.fade_timer);
        g_sl.fade_timer = 0;
    }
    tui_request_render(u->tui);
}

static uint32_t brand_rgb(const segctx_t *c, bool working, bool visible) {
    uint32_t idle = tui_theme_rgb(TH(), TUI_TC_DIM);
    uint32_t work = c->accent ? c->accent_rgb : tui_theme_rgb(TH(), TUI_TC_ACCENT);
    int64_t now = mono_ms();
    if (working != g_sl.brand_working) {
        uint32_t prev = g_sl.brand_working ? work : idle;
        g_sl.fade_from = brand_sample(prev, now);
        g_sl.fade_to = working ? work : idle;
        /* with decorative motion off the brand snaps to its settled color; otherwise it eases over */
        g_sl.fade_start = tui_motion_effects_enabled() ? now : 0;
        g_sl.brand_working = working;
        if (g_sl.fade_start && visible && !g_sl.fade_timer && c->u && c->u->tui) g_sl.fade_timer = tui_add_timer(c->u->tui, 40, true, fade_tick, c->u);
    }
    return brand_sample(working ? work : idle, now);
}

/* returns owned content or NULL when not visible */
/* #syncPromptCacheTimer: repaint as a warm entry expires, nothing else would */
static int g_cache_wake_timer;
static int64_t g_cache_wake_at;

static void cache_wake_cb(void *ud) {
    ui_t *u = ud;
    g_cache_wake_timer = 0;
    g_cache_wake_at = 0;
    tui_request_render(u->tui);
}

static void cache_wake_sync(const segctx_t *c, const cache_status_t *st, int64_t now) {
    int64_t wake = st && !st->cold && st->expires_at >= 0 ? st->expires_at : 0;
    ui_t *u = c->u;
    if (!u || !u->tui) return;
    if (wake <= now) wake = 0;
    if (g_cache_wake_at == wake) return;
    if (g_cache_wake_timer) tui_remove_timer(u->tui, g_cache_wake_timer);
    g_cache_wake_timer = 0;
    g_cache_wake_at = wake;
    if (wake) g_cache_wake_timer = tui_add_timer(u->tui, (int)MIN(wake - now, (int64_t)86400000), false, cache_wake_cb, u);
}

/* SessionManager.getTreePosition, memoized while the session's entries and leaf stay the same (the walk is linear in
 * the session) */
static struct {
    const session_t *s;
    size_t n;
    char *leaf;
    bool ok;
    session_tree_pos_t pos;
} g_tree;

static bool tree_position(const session_t *s, session_tree_pos_t *out) {
    memset(out, 0, sizeof *out);
    if (!s) return false;
    session_lock(s);
    size_t n = json_len(s->entries);
    if (g_tree.s != s || g_tree.n != n || !str_eq(g_tree.leaf, s->leaf_id)) {
        free(g_tree.leaf);
        g_tree.s = s;
        g_tree.n = n;
        g_tree.leaf = s->leaf_id ? xstrdup(s->leaf_id) : NULL;
        g_tree.ok = session_tree_position(s, &g_tree.pos);
    }
    session_unlock(s);
    *out = g_tree.pos;
    return g_tree.ok;
}

/* modelLabel: segmentOptions.model `display` id|full shows the selector instead of the name, `showProvider` prefixes
 * the provider, `maxLength` cuts the end with `…`; sanitized to one row (ids and providers come from custom configs) */
static char *model_label(const segctx_t *c) {
    const ai_model_t *m = c->a->model;
    const char *id = m && m->id && *m->id ? m->id : "no-model";
    const char *raw = m && m->name && *m->name ? m->name : id;
    const char *name = str_starts(raw, "Claude ") ? raw + 7 : raw;
    const json_t *o = json_get(c->set->opts, "model");
    const char *display = json_get_str(o, "display");
    char *label = str_eq(display, "id")                          ? xstrdup(id)
                  : str_eq(display, "full") && strcmp(name, id) ? xasprintf("%s (%s)", id, name)
                  : str_eq(display, "full")                      ? xstrdup(id)
                                                                 : xstrdup(name);
    if (json_get_bool(o, "showProvider", false) && m && m->provider && *m->provider) {
        /* id and full keep the provider id; name mode shows its display name */
        const char *prov = str_eq(display, "id") || str_eq(display, "full") ? m->provider : catalog_provider_display_name(m->provider);
        char *p = xasprintf("%s/%s", prov, label);
        free(label);
        label = p;
    }
    char *clean = sanitize_status(label);
    free(label);
    const json_t *ml = json_get(o, "maxLength");
    if (json_is_num(ml)) {
        char *t = tui_truncate_to_width(clean, (int)MAX(0, json_get_int(o, "maxLength", 0)), NULL);
        free(clean);
        clean = t;
    }
    return clean;
}

static char *draft_segment(ui_t *u);

static char *render_segment(const char *id, const segctx_t *c) {
    const app_t *a = c->a;
    if (str_eq(id, "pi")) {
        if (c->u && c->u->focus_id) { /* focused subagent: ghost + its id */
            const char *g = sym("icon.ghost");
            char *t = *g ? xasprintf("%s %s", g, c->u->focus_id) : xstrdup(c->u->focus_id);
            char *r = fgw(TUI_TC_WARNING, t);
            free(t);
            return r;
        }
        char *draft = draft_segment(c->u); /* the draft's mode takes the brand's (and the spinner's) place */
        if (draft) return draft;
        int64_t el = turn_elapsed();
        bool vis = strvec_contains(&c->set->left, "pi") || strvec_contains(&c->set->right, "pi");
        uint32_t rgb = brand_rgb(c, el >= 0, vis);
        char *content;
        if (el >= 0) {
            const char *const *frames;
            size_t nf = tui_sym_spinner("activity", &frames);
            const char *fr = nf ? frames[tui_shared_spinner_frame((int)nf)] : "";
            /* waiting on the user's answer to an ask, a question mark stands in for the spinner */
            if (g_awaiting_answer) fr = *sym("cmd.question") ? sym("cmd.question") : "?";
            int64_t s = el / 1000;
            char t[16];
            if (s < 60) snprintf(t, sizeof t, "%llds", (long long)s);
            else if (s < 3600) snprintf(t, sizeof t, "%lldm", (long long)(s / 60));
            else snprintf(t, sizeof t, "%lldh", (long long)MIN(99, s / 3600));
            content = xasprintf("%s %s", fr, t);
        } else {
            content = xstrdup(sym("icon.omp"));
        }
        char *r = fg_rgb(rgb, content);
        free(content);
        return r;
    }
    if (str_eq(id, "model")) {
        char *name = model_label(c);
        char *td = thinking_display(c);
        bool compact = settings_bool("statusLine.compactThinkingLevel", true) && *td;
        char *icon, *wi;
        if (compact && a->auto_thinking && a->auto_resolved >= 0) {
            /* the auto glyph's lead, then the resolved level's glyph lead (else `high`) before the name */
            const char *ap = sym("thinking.autoPending");
            const char *lv = effort_name((ai_effort_t)a->auto_resolved);
            char key[48];
            snprintf(key, sizeof key, "%s%s", a->auto_resolved == EFFORT_OFF ? "status.disabled" : "thinking.",
                     a->auto_resolved == EFFORT_OFF ? "" : lv);
            const char *g = sym(key);
            size_t al = strcspn(ap, " "), gl = strcspn(g, " ");
            icon = NULL;
            /* the auto marker keeps its separator beside the level icon: two cell-filling glyphs would touch (omp 28d37faef2) */
            wi = *g ? xasprintf("%.*s %.*s %s", (int)al, ap, (int)gl, g, name) : xasprintf("%.*s %s %s", (int)al, ap, lv, name);
        } else {
            if (compact) {
                char *sp = strchr(td, ' ');
                icon = sp ? xstrndup(td, (size_t)(sp - td)) : xstrdup(td);
            } else {
                icon = xstrdup(sym("icon.model"));
            }
            wi = with_icon(icon, name);
        }
        char *content = accent_fg(c, TUI_TC_STATUS_LINE_MODEL, wi);
        if (a->advisor_enabled) {
            /* modelAdvisorBadge: success while an advisor runs; a configured advisor without a model is
             * dim, with the closed eye (nothing will review the turn) */
            const char *ai = a->advisor ? sym("icon.advisor") : *sym("icon.advisorClosed") ? sym("icon.advisorClosed") : sym("icon.advisor");
            if (*ai) {
                char *sp = xasprintf(" %s", ai);
                char *badge = tui_fgs(NULL, a->advisor ? TUI_TC_SUCCESS : TUI_TC_DIM, sp);
                char *n = xasprintf("%s%s", content, badge);
                free(content), free(badge), free(sp);
                content = n;
            }
        }
        /* fast-mode icon and thinking tail trail the model name in its colour */
        sb_t tail = SB_INIT;
        if (app_fast_mode_active((app_t *)a)) { /* facts.fastTier: Ultrafast draws the rocket (symbols.icon("rocket")) */
            const char *fi = str_eq(app_effective_service_tier((app_t *)a, a->model), "ultrafast") ? sym("cmd.rocket") : sym("icon.fast");
            if (*fi) sb_appendf(&tail, " %s", fi);
        }
        if (!compact && *td) sb_appendf(&tail, "%s%s", sym("sep.dot"), td);
        if (tail.len) {
            char *tc = accent_fg(c, TUI_TC_STATUS_LINE_MODEL, sb_cstr(&tail));
            char *n = xasprintf("%s%s", content, tc);
            free(content), free(tc);
            content = n;
        }
        sb_free(&tail);
        /* Anthropic usage-limit stage (wrap-up allowance or low priority) */
        char *slow = app_anthropic_slow_label((app_t *)a);
        if (slow) {
            char *t = xasprintf("%s%s", sym("sep.dot"), slow);
            char *w = tui_fgs(NULL, TUI_TC_WARNING, t);
            char *n = xasprintf("%s%s", content, w);
            free(content), free(t), free(w);
            content = n;
            free(slow);
        }
        free(wi), free(icon), free(td), free(name);
        return content;
    }
    if (str_eq(id, "mode")) {
        const char *pause = sym("icon.pause");
        if (a->plan_mode) {
            char *w = with_icon(sym("icon.plan"), "Plan");
            char *r = accent_fg(c, TUI_TC_ACCENT, w);
            free(w);
            return r;
        }
        const goal_t *g = app_goal((app_t *)a);
        if (g) {
            const char *st = goal_status(g);
            const char *icon = sym("icon.goal");
            tui_tc_t color = TUI_TC_ACCENT;
            if (str_eq(st, "paused") || !goal_enabled(g)) icon = *pause ? pause : sym("status.pending"), color = TUI_TC_WARNING;
            else if (str_eq(st, "complete")) icon = sym("status.success"), color = TUI_TC_SUCCESS;
            else if (str_eq(st, "budget-limited")) icon = sym("status.warning"), color = TUI_TC_WARNING;
            else if (str_eq(st, "dropped")) icon = sym("status.aborted"), color = TUI_TC_DIM;
            char *w = with_icon(icon, "Goal");
            if (settings_bool("goal.statusInFooter", true)) { /* formatGoalBudget: used[/budget] */
                char *used = fmt_number((double)goal_used(g), -1), *bud = goal_budget(g) ? fmt_number((double)goal_budget(g), -1) : NULL;
                char *nw = bud ? xasprintf("%s %s/%s", w, used, bud) : xasprintf("%s %s", w, used);
                free(w), free(used), free(bud);
                w = nw;
            }
            char *r = color == TUI_TC_ACCENT ? accent_fg(c, color, w) : fgw(color, w);
            free(w);
            return r;
        }
        const loop_state_t *lp = c->u ? c->u->loop : NULL;
        if (lp && lp->enabled) { /* /loop: state, budget left, condition */
            const char *icon = lp->paused && *pause ? pause : sym("icon.loop");
            char *label = loop_status_label(lp);
            sb_t b = SB_INIT;
            char *w = with_icon(icon, label);
            sb_append(&b, w);
            char *limit = loop_format_limit(&lp->limit, mono_ms());
            if (limit) sb_appendf(&b, " %s", limit);
            if (lp->has_cond) {
                char *cs = loop_summarize_condition(&lp->cond, 40);
                sb_appendf(&b, " %s", cs);
                free(cs);
            }
            char *r = fgw(lp->paused ? TUI_TC_WARNING : TUI_TC_CUSTOM_MESSAGE_LABEL, sb_cstr(&b));
            sb_free(&b);
            free(w), free(label), free(limit);
            return r;
        }
        return NULL;
    }
    if (str_eq(id, "path")) {
        bool strip = seg_bool(c->set, "path", "stripWorkPrefix", true);
        const char *cwd = a->cwd;
        bool scratch = false;
        char *disp = xstrdup(cwd);
        const char *tmp = env_get("TMPDIR");
        char *home_tmp = path_join(home_dir(), "tmp");
#ifdef _WIN32
        /* NORMALIZED_SCRATCH_ROOTS on win32: os.tmpdir(), ~/tmp, %TEMP%, %TMP%, %SystemRoot%\Temp; names compare
         * without case */
        const char *sr = env_get("SystemRoot");
        char *sys_tmp = sr ? path_join(sr, "Temp") : NULL;
        const char *roots[] = {tmp && *tmp ? tmp : "/tmp", home_tmp, env_get("TEMP"), env_get("TMP"), sys_tmp};
#define SCRATCH_NCMP strncasecmp
#else
        const char *roots[] = {tmp && *tmp ? tmp : "/tmp", home_tmp, "/tmp", "/var/tmp"};
#define SCRATCH_NCMP strncmp
#endif
        for (size_t i = 0; i < ARRAY_LEN(roots) && !scratch; i++) {
            if (!roots[i]) continue;
            char *r = path_normalize(roots[i]);
            size_t rl = strlen(r);
            while (rl > 1 && r[rl - 1] == '/') r[--rl] = 0;
            if ((strlen(cwd) == rl && !SCRATCH_NCMP(cwd, r, rl)) || (!SCRATCH_NCMP(cwd, r, rl) && cwd[rl] == '/')) {
                scratch = true;
                free(disp);
                disp = xstrdup(cwd[rl] == '/' && cwd[rl + 1] ? cwd + rl + 1 : cwd);
            }
            free(r);
        }
        if (!scratch) {
            char *pr = path_join(home_dir(), "Projects"), *rp = path_join(home_dir(), "repos");
            const char *dr[] = {pr, rp, "/work"};
            for (size_t i = 0; i < 3; i++) {
                size_t rl = strlen(dr[i]);
                if (str_starts(cwd, dr[i]) && cwd[rl] == '/' && cwd[rl + 1]) {
                    free(disp);
                    disp = xstrdup(cwd + rl + 1);
                    break;
                }
            }
            free(pr), free(rp);
        }
        free(home_tmp);
#ifdef _WIN32
        free(sys_tmp);
#endif
#undef SCRATCH_NCMP
        char *pwd = xstrdup(strip ? disp : cwd);
        free(disp);
        /* a linked git worktree (/wt, PR checkouts): the project name, plus the worktree dir when it is not the
         * branch name (resolveWorktreeContext) */
        char *head_branch = NULL, *wt_label = NULL;
        if (strip) git_head(cwd, &head_branch, &wt_label);
        free(head_branch);
        bool is_wt = wt_label != NULL;
        if (is_wt) {
            free(pwd);
            pwd = wt_label;
        }
        if (!is_wt && seg_bool(c->set, "path", "abbreviate", true)) {
            const char *h = home_dir();
            size_t hl = h ? strlen(h) : 0;
            if (hl > 1 && str_starts(pwd, h) && (pwd[hl] == 0 || pwd[hl] == '/')) {
                char *n = xasprintf("~%s", pwd + hl);
                free(pwd);
                pwd = n;
            }
        }
        int maxl = c->path_max >= 0 ? c->path_max : (int)json_get_int(json_get(c->set->opts, "path"), "maxLength", 40);
        /* path.truncate: `start` (default) keeps the tail (clampStart, UTF-16 units; paths are near-always BMP), `end`
         * keeps the head, cut in terminal cells (truncateToWidth) */
        if (str_eq(json_get_str(json_get(c->set->opts, "path"), "truncate"), "end")) {
            char *n = tui_truncate_to_width(pwd, MAX(0, maxl), NULL);
            free(pwd);
            pwd = n;
        } else if ((int)utf8_strlen(pwd) > maxl) {
            size_t ulen = utf8_strlen(pwd);
            size_t keep = (size_t)MAX(0, maxl - 1), skip = ulen - keep;
            const char *p = pwd;
            while (skip && *p) {
                uint32_t cp;
                p += utf8_decode(p, strlen(p), &cp);
                skip--;
            }
            char *n = xasprintf("\xe2\x80\xa6%s", p);
            free(pwd);
            pwd = n;
        }
        char *w = with_icon(is_wt ? sym("icon.worktree") : scratch && strip ? sym("icon.scratchFolder") : sym("icon.folder"), pwd);
        char *r = fgw(TUI_TC_STATUS_LINE_PATH, w);
        free(w), free(pwd);
        return r;
    }
    if (str_eq(id, "git")) {
        if (!settings_bool("git.enabled", true)) return NULL;
        char *branch = NULL, *head_label = NULL;
        git_head(a->cwd, &branch, &head_label);
        free(head_label);
        if (!branch) return NULL;
        int st = 0, un = 0, ut = 0;
        bool have = git_status(a->cwd, &st, &un, &ut);
        bool dirty = have && (st || un || ut);
        sb_t b = SB_INIT;
        bool show_branch = seg_bool(c->set, "git", "showBranch", true);
        if (show_branch) {
            char *w = with_icon(sym("icon.branch"), branch);
            sb_append(&b, w);
            free(w);
        }
        if (have) {
            strvec_t ind = {0};
            char t[32];
            if (seg_bool(c->set, "git", "showUnstaged", true) && un) snprintf(t, sizeof t, "*%d", un), strvec_push_own(&ind, fgw(TUI_TC_STATUS_LINE_DIRTY, t));
            if (seg_bool(c->set, "git", "showStaged", true) && st) snprintf(t, sizeof t, "+%d", st), strvec_push_own(&ind, fgw(TUI_TC_STATUS_LINE_STAGED, t));
            if (seg_bool(c->set, "git", "showUntracked", true) && ut) snprintf(t, sizeof t, "?%d", ut), strvec_push_own(&ind, fgw(TUI_TC_STATUS_LINE_UNTRACKED, t));
            if (ind.n) {
                char *it = strvec_join(&ind, " ");
                if (!b.len && !show_branch) {
                    char *w = with_icon(sym("icon.git"), it);
                    sb_append(&b, w);
                    free(w);
                } else {
                    if (b.len) sb_putc(&b, ' ');
                    sb_append(&b, it);
                }
                free(it);
            }
            strvec_free(&ind);
        }
        free(branch);
        if (!b.len) {
            sb_free(&b);
            return NULL;
        }
        char *r = fgw(dirty ? TUI_TC_STATUS_LINE_GIT_DIRTY : TUI_TC_STATUS_LINE_GIT_CLEAN, b.s);
        sb_free(&b);
        return r;
    }
    if (str_eq(id, "context_pct")) {
        double pct = c->pct < 0 ? 0 : c->pct;
        tui_tc_t color = TUI_TC_STATUS_LINE_CONTEXT;
        /* getContextUsageLevel */
        double w = (double)c->window;
        double thr[3][2] = {{90, 500000}, {70, 270000}, {50, 150000}};
        tui_tc_t cols[3] = {TUI_TC_ERROR, TUI_TC_THINKING_HIGH, TUI_TC_WARNING};
        for (int i = 0; i < 3; i++) {
            if (!(pct > 0)) break;
            double t = w > 0 ? MIN(thr[i][0], thr[i][1] / w * 100) : thr[i][0];
            if (pct >= t) {
                color = cols[i];
                break;
            }
        }
        char *txt;
        if (c->pct < 0 && c->window > 0) txt = fmt_number((double)c->window, -1);
        else if (c->window <= 0) {
            char *n = fmt_number((double)c->ctx_tokens, -1);
            txt = xasprintf("%s/?", n);
            free(n);
        } else {
            char *n = fmt_number((double)c->window, -1);
            txt = xasprintf("%.1f%%/%s", c->pct, n);
            free(n);
        }
        char *t = fgw(color, txt);
        free(txt);
        char *autoi = xstrdup("");
        if (c->auto_compact && *sym("icon.auto")) {
            char *ai = fgw(color, sym("icon.auto"));
            free(autoi);
            autoi = xasprintf(" %s", ai);
            free(ai);
        }
        char *body = xasprintf("%s%s", t, autoi);
        char *r = with_icon(sym("icon.context"), body);
        free(t), free(autoi), free(body);
        return r;
    }
    if (str_eq(id, "context_total")) {
        if (!c->window) return NULL;
        char *n = fmt_number((double)c->window, -1);
        char *w = with_icon(sym("icon.context"), n);
        char *r = fgw(TUI_TC_STATUS_LINE_CONTEXT, w);
        if (c->compactions > 0) { /* `1M ×2`, the mark dim (omp 6f9e20382b) */
            char *m = xasprintf(" \xc3\x97%d", c->compactions), *dm = fgw(TUI_TC_DIM, m), *rr = xasprintf("%s%s", r, dm);
            free(m), free(dm), free(r);
            r = rr;
        }
        free(n), free(w);
        return r;
    }
    if (str_eq(id, "cost")) {
        /* a fork or branch counts from zero and shows what its copy held bracketed, `$0.42 [$3.10]` (omp 7ec130f963:
         * the session header's forkBaseline {own, subagents} as stream d's fork writes it) */
        const json_t *fb = a->session && a->session->header ? json_get_obj(a->session->header, "forkBaseline") : NULL;
        double held = fb ? MAX(0, json_get_num(fb, "own", 0)) + MAX(0, json_get_num(fb, "subagents", 0)) : 0;
        double since = MAX(0, a->total_cost - held);
        if (!(since > 0) && !fb) return NULL;
        char t[96];
        int n = snprintf(t, sizeof t, "$%.2f", since);
        if (held > 0) snprintf(t + n, sizeof t - (size_t)n, " [$%.2f]", held);
        return fgw(TUI_TC_STATUS_LINE_COST, t);
    }
    if (str_eq(id, "tree")) { /* treeSegment (omp c9f03a4657); none while a subagent is focused: /tree acts on main */
        session_tree_pos_t tp;
        if ((c->u && c->u->focus_id) || !tree_position(a->session, &tp)) return NULL;
        char label[64] = "";
        if (tp.branch_count) snprintf(label, sizeof label, "%d/%d", tp.branch_index, tp.branch_count);
        if (tp.ahead > 0)
            snprintf(label + strlen(label), sizeof label - strlen(label), "%s%d ahead", *label ? " \xc2\xb7 " : "", tp.ahead);
        if (!*label) return NULL;
        char *w = with_icon(sym("icon.worktree"), label), *acc = fgw(TUI_TC_ACCENT, w), *hint = fgw(TUI_TC_DIM, "/tree");
        char *r = xasprintf("%s %s", acc, hint);
        free(w), free(acc), free(hint);
        return r;
    }
    if (str_eq(id, "stream")) { /* streamSegment: `● REC` while /record runs (omc has no live stream) */
        if (!g_recording) return NULL;
        return xasprintf("%s\xe2\x97\x8f REC\x1b[39m", tui_fg_seq(TH(), TUI_TC_THINKING_HIGH));
    }
    if (str_eq(id, "cache")) {
        /* one glyph, no words: the cache icon dim while cached, struck through in the warning colour once the next message
         * re-sends the prefix */
        cache_status_t st;
        int64_t now = now_ms();
        if (!cachewarm_status((app_t *)a, now, c->ctx_tokens, &st)) {
            cache_wake_sync(c, NULL, now);
            return NULL;
        }
        cache_wake_sync(c, &st, now);
        char *r = st.cold ? fgw(TUI_TC_WARNING, sym("icon.cacheCold")) : fgw(TUI_TC_DIM, sym("icon.cacheWarm"));
        cache_status_free(&st);
        return r;
    }
    if (str_eq(id, "session_name")) {
        if (!c->title) return NULL;
        char *s = sanitize_status(c->title);
        char *r = accent_fg(c, TUI_TC_ACCENT, s);
        free(s);
        /* a pinned session shows the pin, in the theme accent, beside its title */
        const char *pin = sym("icon.pin");
        if (a->session && session_pin_cached(session_id(a->session)) && pin && *pin) {
            char *p = fg(TUI_TC_ACCENT, pin), *wi = xasprintf("%s %s", p, r);
            free(p);
            free(r);
            r = wi;
        }
        return r;
    }
    if (str_eq(id, "session")) {
        const char *sid = a->session ? session_id(a->session) : NULL;
        char d[16];
        snprintf(d, sizeof d, "%.13s", sid && *sid ? sid : "new"); /* the full UUIDv7 timestamp */
        return with_icon(sym("icon.session"), d);
    }
    if (str_eq(id, "hostname")) {
        char h[256] = "";
        gethostname(h, sizeof h - 1);
        char *dot = strchr(h, '.');
        if (dot) *dot = 0;
        char *w = with_icon(sym("icon.host"), h);
        if (!c->accent) return w;
        char *r = fg_rgb(c->accent_rgb, w);
        free(w);
        return r;
    }
    if (str_eq(id, "time") || str_eq(id, "time_spent")) {
        if (str_eq(id, "time_spent")) {
            int64_t ms = g_sl.active_ms + (g_sl.started ? mono_ms() - g_sl.started : 0);
            if (ms < 1000) return NULL;
            char t[32];
            if (ms < 60000) {
                int64_t tenths = (ms + 50) / 100;
                if (tenths < 600) snprintf(t, sizeof t, "%.1fs", tenths / 10.0);
                else snprintf(t, sizeof t, "1m");
            } else if (ms < 3600000) {
                int64_t m = ms / 60000, s = (ms % 60000) / 1000;
                if (s) snprintf(t, sizeof t, "%lldm%llds", (long long)m, (long long)s);
                else snprintf(t, sizeof t, "%lldm", (long long)m);
            } else {
                int64_t h = ms / 3600000, m = (ms % 3600000) / 60000;
                if (m) snprintf(t, sizeof t, "%lldh%lldm", (long long)h, (long long)m);
                else snprintf(t, sizeof t, "%lldh", (long long)h);
            }
            return with_icon(sym("icon.time"), t);
        }
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        json_t *to = json_get(c->set->opts, "time");
        bool h12 = str_eq(json_get_str(to, "format"), "12h");
        int hours = tm.tm_hour;
        const char *suffix = "";
        if (h12) {
            suffix = hours >= 12 ? "pm" : "am";
            hours = hours % 12 ? hours % 12 : 12;
        }
        char t[32];
        if (json_get_bool(to, "showSeconds", false)) snprintf(t, sizeof t, "%d:%02d:%02d%s", hours, tm.tm_min, tm.tm_sec, suffix);
        else snprintf(t, sizeof t, "%d:%02d%s", hours, tm.tm_min, suffix);
        return with_icon(sym("icon.time"), t);
    }
    if (str_starts(id, "token_") || str_starts(id, "cache_")) {
        json_t *st = app_stats((app_t *)a);
        double in = json_get_num(st, "input", 0), out = json_get_num(st, "output", 0), cr = json_get_num(st, "cacheRead", 0),
               cw = json_get_num(st, "cacheWrite", 0);
        json_free(st);
        double v = 0;
        const char *icon = "";
        tui_tc_t color = TUI_TC_STATUS_LINE_SPEND;
        if (str_eq(id, "token_in")) v = in, icon = sym("icon.input");
        else if (str_eq(id, "token_out")) v = out, icon = sym("icon.output"), color = TUI_TC_STATUS_LINE_OUTPUT;
        else if (str_eq(id, "token_total")) v = in + out + cw, icon = sym("icon.tokens");
        else if (str_eq(id, "cache_read")) v = cr, icon = sym("icon.cache");
        else if (str_eq(id, "cache_write")) v = cw, icon = sym("icon.cache");
        else if (str_eq(id, "cache_hit")) {
            /* the session's own assistant turns in the active window, so side requests, subagent rollups and history
             * before a compaction do not skew current cache health (omp cfe964d2ab) */
            double ai = in, acr = cr, acw = cw;
            if (((app_t *)a)->session) session_assistant_cache_usage(((app_t *)a)->session, &ai, &acr, &acw);
            if (!acr || !(acr + acw + ai)) return NULL;
            char t[32];
            snprintf(t, sizeof t, "%.2f%%", acr / (acr + acw + ai) * 100);
            char *p = fgw(TUI_TC_STATUS_LINE_SPEND, t);
            char *r = xasprintf("%s %s", sym("icon.cache"), p);
            free(p);
            return r;
        } else return NULL; /* token_rate: no live meter yet */
        if (!(v > 0)) return NULL;
        char *n = fmt_number(v, -1);
        char *w = with_icon(icon, n);
        char *r = fgw(color, w);
        free(n), free(w);
        return r;
    }
    return NULL; /* vim, collab, stream, pr, subagents, status, usage: nothing to show */
}

/* ---------- context estimate ---------- */

/* Tokens of the request before any provider usage: system prompt + tool schemas, estimated
 * at ~4.1 characters per token (omp counts with its native tokenizer; 4.1 matches it on
 * the default system prompt + tool schemas). */
static int64_t estimate_context(const app_t *a) {
    agent_t *ag = a->agent;
    size_t chars = 0;
    pthread_mutex_lock(&ag->mu);
    json_t *x;
    json_arr_foreach(ag->system_prompt, i, x) if (json_is_str(x)) chars += strlen(json_sv(x));
    for (size_t i = 0; i < ag->tools.n; i++) {
        json_t *w = agent_tool_wire(ag->tools.v[i]);
        char *s = json_dump(json_get(w, "parameters"), 0);
        chars += strlen(s) + strlen(json_get_str(w, "name") ? json_get_str(w, "name") : "") +
                 strlen(json_get_str(w, "description") ? json_get_str(w, "description") : "");
        free(s);
        json_free(w);
    }
    pthread_mutex_unlock(&ag->mu);
    return (int64_t)((double)chars / 4.1);
}

/* estimateImageTokens on the OpenAI-compatible wire rule (32px patches, `original`: 6000px edge, 10000 patch
 * budget, x1.2) from the header dimensions; an unreadable header bills as 65535x65535 */
static int64_t image_tokens(const char *b64) {
    int w = 65535, h = 65535;
    if (b64 && *b64) {
        size_t take = MIN(strlen(b64), (size_t)(4 * ((64 * 1024 + 2) / 3)));
        size_t n = 0;
        unsigned char *hd = base64_decode(b64, take - take % 4, &n);
        img_meta_t m;
        if (hd && img_sniff(hd, n, &m) && m.w > 0 && m.h > 0) w = m.w, h = m.h;
        free(hd);
    }
    double lw = MAX(w, h);
    if (lw > 6000) {
        double sc = 6000 / lw;
        w = (int)MAX(1.0, floor(w * sc + 0.5));
        h = (int)MAX(1.0, floor(h * sc + 0.5));
    }
    int64_t patches = (int64_t)((w + 31) / 32) * ((h + 31) / 32);
    if (patches > 10000) {
        double shrink = sqrt(32.0 * 32.0 * 10000 / ((double)w * h));
        double sw = w * shrink / 32, sh = h * shrink / 32;
        double adj = shrink * MIN(floor(sw) / sw, floor(sh) / sh);
        int64_t rw = (int64_t)floor(w * adj), rh = (int64_t)floor(h * adj);
        patches = rw <= 0 || rh <= 0 ? 10000 : MIN((int64_t)10000, ((rw + 31) / 32) * ((rh + 31) / 32));
    }
    return (int64_t)ceil(patches * 1.2);
}

/* rough token count of transcript messages (text at ~4.1 chars/token, images by patches) */
static int64_t estimate_messages(const json_t *msgs, size_t from) {
    size_t chars = 0;
    int64_t img = 0;
    for (size_t i = from; i < json_len(msgs); i++) {
        const json_t *m = json_at(msgs, i), *c = json_get(m, "content"), *b;
        if (json_is_str(c)) chars += strlen(json_sv(c));
        json_arr_foreach(c, k, b) {
            const char *t = json_get_str(b, "type");
            if (str_eq(t, "image")) img += image_tokens(json_get_str(b, "data"));
            else if (str_eq(t, "toolCall")) {
                char *a = json_dump(json_get(b, "arguments"), 0);
                chars += strlen(a) + (json_get_str(b, "name") ? strlen(json_get_str(b, "name")) : 0);
                free(a);
            } else {
                const char *x = json_get_str(b, "text") ? json_get_str(b, "text") : json_get_str(b, "thinking");
                if (x) chars += strlen(x);
            }
        }
    }
    return (int64_t)((double)chars / 4.1) + img;
}

static int64_t prompt_tokens(const json_t *usage) {
    if (json_get(usage, "contextTokens")) return MAX(0, json_get_int(usage, "contextTokens", 0));
    return json_get_int(usage, "input", 0) + json_get_int(usage, "cacheRead", 0) + json_get_int(usage, "cacheWrite", 0);
}

/* omp SessionStats.getContextBreakdown: the newest successful assistant turn after the last history rewrite
 * (compaction / branch summary) anchors on its provider-reported prompt tokens, and the messages after it are
 * estimated; without an anchor, system prompt + tools + every message are estimated. Never negative. */
static int64_t context_used(app_t *a) {
    agent_t *ag = a->agent;
    static size_t memo_n = (size_t)-1;
    static const void *memo_last, *memo_model;
    static int64_t memo_used;
    pthread_mutex_lock(&ag->mu);
    json_t *msgs = ag->messages;
    size_t n = json_len(msgs), floor_i = 0;
    const void *last = n ? (const void *)json_at(msgs, n - 1) : NULL;
    if (n == memo_n && last == memo_last && memo_model == (const void *)a->model) {
        pthread_mutex_unlock(&ag->mu);
        return memo_used;
    }
    int64_t floor_ts = 0;
    for (size_t i = n; i-- > 0;)
        if (json_get_bool(json_at(msgs, i), "historyRewrite", false)) {
            floor_i = i + 1;
            floor_ts = json_get_int(json_at(msgs, i), "timestamp", 0);
            break;
        }
    int64_t used = -1;
    for (size_t i = n; i-- > floor_i;) {
        const json_t *m = json_at(msgs, i);
        if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
        const char *stop = json_get_str(m, "stopReason");
        if (str_eq(stop, "error") || str_eq(stop, "aborted")) continue;
        if (json_get_int(m, "timestamp", 0) < floor_ts) continue; /* kept from before the rewrite */
        int64_t pt = prompt_tokens(json_get(m, "usage"));
        if (pt <= 0) continue;
        used = pt + estimate_messages(msgs, i + 1);
        break;
    }
    /* unanchored: -(message estimate + 1), so the system prompt / tools part is added fresh every frame */
    if (used < 0) used = -1 - estimate_messages(msgs, 0);
    pthread_mutex_unlock(&ag->mu);
    memo_n = n, memo_last = last, memo_model = a->model;
    memo_used = used;
    return used;
}

/* the context gauge's used-token figure (SessionStats.getContextBreakdown usedTokens) */
int64_t ui_context_used(app_t *a) {
    int64_t used = context_used(a);
    return used < 0 ? estimate_context(a) + (-used - 1) : used;
}

/* SessionEntryIndex.compactionCount (omp e6c1c986b6): compactions on the active branch, memoized per leaf and entry
 * count so a frame does not walk the branch again */
static int compaction_count(app_t *a) {
    static const session_t *memo_s;
    static char *memo_leaf;
    static size_t memo_n;
    static int memo_count;
    session_t *s = a->session;
    if (!s) return 0;
    session_lock(s);
    size_t n = json_len(s->entries);
    if (memo_s == s && memo_n == n && str_eq(memo_leaf, s->leaf_id)) {
        session_unlock(s);
        return memo_count;
    }
    int count = 0;
    const char *cur = s->leaf_id;
    for (size_t steps = 0; cur && steps <= n; steps++) {
        const json_t *e = session_get(s, cur);
        if (!e) break;
        if (str_eq(json_get_str(e, "type"), "compaction")) count++;
        cur = json_get_str(e, "parentId");
    }
    memo_s = s;
    memo_n = n;
    free(memo_leaf);
    memo_leaf = s->leaf_id ? xstrdup(s->leaf_id) : NULL;
    memo_count = count;
    session_unlock(s);
    return count;
}

static void fill_context(segctx_t *c) {
    app_t *a = c->a;
    c->window = a->model ? a->model->context_window : 0;
    int64_t used = context_used(a);
    if (used < 0) used = estimate_context(a) + (-used - 1);
    c->ctx_tokens = used;
    c->pct = c->window > 0 ? (double)used / (double)c->window * 100 : -1;
    c->auto_compact = settings_bool("compaction.enabled", true);
    c->compactions = compaction_count(a);
}

/* compactionMark: ` ×2` after the context window once the active branch was compacted twice; "" before the first */
static char *compaction_mark(const segctx_t *c) {
    return c->compactions > 0 ? xasprintf(" \xc3\x97%d", c->compactions) : xstrdup("");
}

/* the gauge's window label: `1M`, `1M ×2` once compacted twice */
static char *window_label(const segctx_t *c) {
    char *n = fmt_number((double)c->window, -1), *m = compaction_mark(c);
    char *r = xasprintf("%s%s", n, m);
    free(n), free(m);
    return r;
}

/* auto-compaction trigger and speculation start, percent of the window (-1 = none) */
/* resolveSpeculationMethod: the first available method of compaction.methodOrder; local methods (snapcompact
 * on a model that takes images, shake, smolscan) are instant, so nothing is speculated; spotlight is never available */
static bool speculates(const ai_model_t *m) {
    static const char *const def[] = {"remote", "snapcompact", "handoff", "spotlight", "shake", "smolscan", "soft"};
    json_t *order = settings_get("compaction.methodOrder");
    size_t n = json_is_arr(order) ? json_len(order) : ARRAY_LEN(def);
    for (size_t i = 0; i < n; i++) {
        const char *c = json_is_arr(order) ? json_sv(json_at(order, i)) : def[i];
        if (!c) continue;
        if (!strcmp(c, "remote")) {
            bool native = m && settings_bool("compaction.remoteEnabled", true) &&
                          (str_eq(m->api, "openai-responses") || str_eq(m->api, "openai-codex-responses") ||
                           str_eq(m->api, "azure-openai-responses") ||
                           (str_eq(m->provider, "anthropic") && str_eq(m->api, "anthropic-messages")));
            if (native || !str_empty(settings_str("compaction.remoteEndpoint", ""))) return true;
        } else if (!strcmp(c, "snapcompact")) {
            if (m && m->input_image && !model_compat_bool(m, "stripImageInput", false)) return false;
        } else if (!strcmp(c, "shake") || !strcmp(c, "smolscan")) {
            return false;
        } else if (!strcmp(c, "handoff") || !strcmp(c, "soft")) {
            return true;
        }
    }
    return false;
}

static void compaction_bounds(const ai_model_t *m, int64_t window, double *thr, double *spec) {
    *thr = *spec = -1;
    if (window <= 0 || !settings_bool("compaction.enabled", true)) return;
    int64_t t = app_compaction_threshold(m, window);
    if (t <= 0 || t > window) return;
    *thr = (double)t / window * 100;
    if (!speculates(m)) return;
    int64_t lead = MIN(32000, MAX(8192, (int64_t)floor(t * 0.125)));
    *spec = (double)MAX(0, t - lead) / window * 100;
}

static char *fmt_embedded_pct(double p) {
    return p > 0 && p < 1 ? xasprintf("%.1f%%", p) : xasprintf("%.0f%%", floor(p + 0.5));
}

static int embedded_min_width(const segctx_t *c) {
    int w = 0;
    if (c->pct >= 0) {
        char *s = fmt_embedded_pct(c->pct);
        w = (int)strlen(s) + 2;
        free(s);
    }
    char *n = window_label(c);
    w += tui_visible_width(n) + 2;
    free(n);
    return w;
}

static char *repeat(const char *g, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) sb_append(&b, g);
    return sb_detach(&b);
}

static char *gauge_fill(int gap, const segctx_t *c, bool embed) {
    char ub[32], tb[32];
    const char *used = c->accent ? tui_rgb_fg(TH(), c->accent_rgb, ub, sizeof ub) : tui_fg_seq(TH(), TUI_TC_BORDER_ACCENT);
    const char *H = sym("boxRound.horizontal");
    const char *mode = settings_str("statusLine.contextLine", "embedded");
    double pct = c->pct;
    if (str_eq(mode, "off") || (pct < 0 && c->window <= 0)) {
        char *r = repeat(H, gap);
        char *o = xasprintf("\x1b[49m%s%s\x1b[39m", used, r);
        free(r);
        return o;
    }
    double clamped = pct < 0 ? 0 : MIN(100.0, MAX(0.0, pct));
    char *plabel = xstrdup(""), *wlabel = xstrdup("");
    int pstart = -1, wstart = -1, scale = gap;
    bool overflow = pct > 100;
    if (embed && gap >= embedded_min_width(c)) {
        free(plabel), free(wlabel);
        plabel = pct < 0 ? xstrdup("") : fmt_embedded_pct(overflow ? pct : clamped);
        wlabel = window_label(c);
        if (overflow) {
            pstart = gap - (int)strlen(plabel);
            wstart = pstart - 1 - tui_visible_width(wlabel);
        } else {
            wstart = gap - tui_visible_width(wlabel) - 1;
        }
        scale = wstart;
    }
    int ucount = MIN(scale, MAX(1, (int)floor(clamped / 100 * scale + 0.5)));
    int spec_i = -1, thr_i = -1;
    if ((str_eq(mode, "annotated") || str_eq(mode, "embedded")) && c->auto_compact && gap >= 8) {
        double thr, spec;
        compaction_bounds(c->a->model, c->window, &thr, &spec);
        if (thr >= 0) {
#define CELL(p) MIN(scale - 1, MAX(0, (int)floor((p) / 100 * scale + 0.5)))
            thr_i = CELL(thr);
            if (spec >= 0) spec_i = CELL(spec);
#undef CELL
            if (spec_i == thr_i) spec_i = -1;
        }
    }
    int plen = (int)strlen(plabel), wlen = tui_visible_width(wlabel);
    if (plen && pstart < 0) {
        int maxs = scale - plen - 1, pref = MIN(maxs, MAX(1, ucount));
        for (int d = 0; d <= maxs; d++) {
            int l = pref - d;
#define OVL(s) ((spec_i >= (s) && spec_i < (s) + plen) || (thr_i >= (s) && thr_i < (s) + plen))
            if (l >= 1 && !OVL(l)) {
                pstart = l;
                break;
            }
            if (!d) continue;
            int r = pref + d;
            if (r <= maxs && !OVL(r)) {
                pstart = r;
                break;
            }
#undef OVL
        }
    }
    uint32_t raw = c->accent ? c->accent_rgb : tui_theme_rgb(TH(), TUI_TC_BORDER_ACCENT);
    const char *thr_col = tui_rgb_fg(TH(), tui_adjust_hsv(raw, 0, 0.7, 0.75), tb, sizeof tb);
    const char *unused = tui_fg_seq(TH(), TUI_TC_BORDER), *specc = tui_fg_seq(TH(), TUI_TC_MUTED),
               *ovc = tui_fg_seq(TH(), TUI_TC_ERROR);
    int pend = pstart >= 0 ? pstart + plen : -1, wend = wstart >= 0 ? wstart + wlen : -1;
    sb_t out = SB_INIT;
    sb_append(&out, "\x1b[49m");
    const char *active = NULL;
    int i = 0;
    while (i < gap) {
        const char *color;
        char *text;
        if (i >= pstart && i < pend) {
            int e = MIN(pend, gap);
            color = overflow ? ovc : used;
            text = xstrndup(plabel + (i - pstart), (size_t)(e - i));
            i = e;
        } else if (i == thr_i) {
            color = thr_col;
            text = xstrdup(sym("context.compaction"));
            i++;
        } else if (i == spec_i) {
            color = specc;
            text = xstrdup(sym("context.speculation"));
            i++;
        } else {
            bool inw = i >= wstart && i < wend;
            int e = MIN(inw ? wend : i < ucount ? ucount : gap, gap);
            if (pstart > i && pstart < e) e = pstart;
            if (thr_i > i && thr_i < e) e = thr_i;
            if (spec_i > i && spec_i < e) e = spec_i;
            if (!inw && wstart > i && wstart < e) e = wstart;
            if (inw) {
                color = thr_col;
                text = tui_slice_cols(wlabel, i - wstart, e - i); /* cells: the ` ×N` mark is multibyte */
            } else {
                color = i < ucount ? used : unused;
                text = repeat(H, e - i);
            }
            i = e;
        }
        if (!active || strcmp(color, active)) {
            sb_append(&out, color);
            active = color;
        }
        sb_append(&out, text);
        free(text);
    }
    sb_append(&out, "\x1b[39m");
    free(plabel), free(wlabel);
    return sb_detach(&out);
}

/* ---------- layouts ---------- */

typedef enum { L_BOX, L_BAND, L_PLAIN_FULL, L_PLAIN_LEFT, L_PLAIN_RIGHT } layout_t;

typedef struct {
    const char *left, *right;      /* separators */
    const char *cap_l, *cap_r;     /* endCaps.left / endCaps.right; NULL = none */
} sepdef_t;

/* sym(key).trim() into a static slot */
static const char *trimmed_sym(char *dst, size_t cap, const char *key) {
    char *t = str_trim(sym(key));
    snprintf(dst, cap, "%s", t);
    free(t);
    return dst;
}

static sepdef_t get_sep(const char *style, bool plain) {
    static char slash[8], pipe_[8], dot[16], block[16], al[16], ar[16];
    if (plain) {
        /* plainSeparator (omp 1984760ff6, #19084): a plain bar and the rule chip join with the plain glyph of the
         * configured separator; the powerline styles need a filled bar, so they keep the theme's dot; `none` joins
         * with the spaces alone */
        if (str_eq(style, "slash")) return (sepdef_t){trimmed_sym(slash, sizeof slash, "sep.slash"), slash, NULL, NULL};
        if (str_eq(style, "pipe")) return (sepdef_t){trimmed_sym(pipe_, sizeof pipe_, "sep.pipe"), pipe_, NULL, NULL};
        if (str_eq(style, "block")) return (sepdef_t){trimmed_sym(block, sizeof block, "sep.block"), block, NULL, NULL};
        if (str_eq(style, "none")) return (sepdef_t){"", "", NULL, NULL};
        if (str_eq(style, "ascii"))
            return (sepdef_t){trimmed_sym(al, sizeof al, "sep.asciiLeft"), trimmed_sym(ar, sizeof ar, "sep.asciiRight"), NULL, NULL};
        trimmed_sym(dot, sizeof dot, "sep.dot");
        if (!*dot) snprintf(dot, sizeof dot, "\xc2\xb7");
        return (sepdef_t){dot, dot, NULL, NULL};
    }
    if (str_eq(style, "powerline")) return (sepdef_t){sym("sep.powerlineLeft"), sym("sep.powerlineRight"), sym("sep.powerlineRight"), sym("sep.powerlineLeft")};
    if (str_eq(style, "slash") || str_eq(style, "pipe")) {
        char *t = str_trim(sym(str_eq(style, "slash") ? "sep.slash" : "sep.pipe"));
        char *dst = str_eq(style, "slash") ? slash : pipe_;
        snprintf(dst, 8, "%s", t);
        free(t);
        return (sepdef_t){dst, dst, NULL, NULL};
    }
    if (str_eq(style, "block")) return (sepdef_t){sym("sep.block"), sym("sep.block"), NULL, NULL};
    if (str_eq(style, "none")) return (sepdef_t){sym("sep.space"), sym("sep.space"), NULL, NULL};
    if (str_eq(style, "ascii")) return (sepdef_t){sym("sep.asciiLeft"), sym("sep.asciiRight"), NULL, NULL};
    return (sepdef_t){sym("sep.powerlineThinLeft"), sym("sep.powerlineThinRight"), sym("sep.powerlineRight"), sym("sep.powerlineLeft")};
}

static bool is_ctx_seg(const char *id) { return str_eq(id, "context_pct") || str_eq(id, "context_total"); }

static void build_ctx(segctx_t *c, ui_t *u, const sl_settings_t *set) {
    memset(c, 0, sizeof *c);
    c->u = u;
    c->a = ui_view_app(u);
    c->set = set;
    c->title = ui_session_title(u); /* the session title stays the main one */
    if (c->title && !*c->title) c->title = NULL;
    c->accent = c->title && settings_bool("statusLine.sessionAccent", true);
    if (c->accent) c->accent_rgb = tui_session_accent(c->title, TH());
    c->path_max = -1;
    c->now = now_ms();
    fill_context(c);
}

static int group_width(const int *w, int n, int cap, int sepw) {
    if (!n) return 0;
    int s = 0;
    for (int i = 0; i < n; i++) s += w[i];
    return s + (n - 1) * (sepw + 2) + 2 + cap;
}

static bool g_focus_render; /* rendering the bar of a focused subagent view (dimmed; caps stay bright) */

static char *render_group(strvec_t *parts, bool left, const sepdef_t *sd, bool transparent, const char *bg, const char *fgt,
                          const char *sepc, const char *band_cap) {
    if (!parts->n) return xstrdup("");
    const char *sep = left ? sd->left : sd->right;
    const char *cap = sd->cap_l && !transparent ? (left ? sd->cap_r : sd->cap_l) : "";
    char prefix[64];
    if (str_starts(bg, "\x1b[48;")) snprintf(prefix, sizeof prefix, "\x1b[38;%s", bg + 5);
    else snprintf(prefix, sizeof prefix, "%s", bg); /* "\x1b[49m": no fill to borrow */
    const char *undim = g_focus_render ? "\x1b[22m" : "";
    char *cap_text = *cap ? xasprintf("%s%s%s\x1b[0m", prefix, undim, cap) : xstrdup("");
    char *open = left && band_cap && *band_cap ? xasprintf("%s%s%s\x1b[0m", prefix, undim, band_cap) : xstrdup("");
    char *joiner = xasprintf(" %s%s%s ", sepc, sep, fgt);
    char *joined = strvec_join(parts, joiner);
    char *content = xasprintf("%s%s %s \x1b[0m", bg, fgt, joined);
    char *r = left ? xasprintf("%s%s%s", open, content, cap_text) : xasprintf("%s%s", cap_text, content);
    free(cap_text), free(open), free(joiner), free(joined), free(content);
    return r;
}

static void sv_unshift(strvec_t *v, char *s) {
    strvec_push_own(v, s);
    memmove(&v->v[1], &v->v[0], sizeof(char *) * (v->n - 1));
    v->v[0] = s;
}

/* runningBackgroundJobCount: running jobs of the viewed session outside the subagent badge (a task job counts only
 * until its agent shows as running) */
size_t ui_background_job_count(ui_t *u) {
    app_t *a = ui_view_app(u);
    if (!a || !a->env || !a->env->jobs) return 0;
    /* every running job of the viewed session's tree (its subagents' managers too: omp shares one manager) */
    json_t *snap = agents_job_tree(a, 0), *running = agents_running(), *j;
    size_t n = 0;
    json_arr_foreach(json_get_arr(snap, "running"), i, j) {
        const char *aid = json_get_str(j, "agentId");
        bool badge = false;
        json_t *r;
        json_arr_foreach(running, k, r) if (str_eq(json_get_str(r, "id"), aid) && str_eq(json_get_str(j, "type"), "task")) badge = true;
        if (!badge) n++;
    }
    json_free(snap);
    json_free(running);
    return n;
}

static void clock_tick(void *ud) {
    ui_t *u = ud;
    tui_request_render(u->tui);
}

/* #syncClock: run the clock while a segment reads it, also with nothing else repainting the idle screen; checked on
 * every bar render, so a mode change (a duration-limited /loop starting or ending) or a settings preview syncs it */
static void sync_clock(ui_t *u, const sl_settings_t *set) {
    if (!u->tui) return;
    bool spent = strvec_contains(&set->left, "time_spent") || strvec_contains(&set->right, "time_spent");
    bool needs = strvec_contains(&set->left, "time") || strvec_contains(&set->right, "time") || (spent && g_sl.started) ||
                 (u->loop && u->loop->enabled && u->loop->limit.kind == LOOP_LIMIT_DURATION);
    if (needs && !g_sl.clock_timer) g_sl.clock_timer = tui_add_timer(u->tui, 1000, true, clock_tick, u);
    else if (!needs && g_sl.clock_timer) {
        tui_remove_timer(u->tui, g_sl.clock_timer);
        g_sl.clock_timer = 0;
    }
}

static char *render_status(ui_t *u, int width, layout_t layout) {
    sl_settings_t set;
    load_settings(&set);
    sync_clock(u, &set);
    bool plain = layout != L_BOX && layout != L_BAND;
    segctx_t c;
    build_ctx(&c, u, &set);
    g_focus_render = u->focus_id != NULL;
    sepdef_t sd = get_sep(set.separator, plain);
    bool transparent_layout = layout == L_PLAIN_FULL || layout == L_PLAIN_LEFT;
    const char *bg = transparent_layout || settings_bool("statusLine.transparent", false) ? "\x1b[49m" : tui_bg_seq(TH(), TUI_TC_STATUS_LINE_BG);
    bool transparent = !strcmp(bg, "\x1b[49m");
    const char *fgt = tui_fg_seq(TH(), TUI_TC_TEXT), *sepc = tui_fg_seq(TH(), TUI_TC_STATUS_LINE_SEP);

    strvec_t left = {0}, right = {0}, lids = {0}, rids = {0};
    if (layout != L_PLAIN_RIGHT && !strvec_contains(&set.left, "pi") && !strvec_contains(&set.right, "pi")) {
        char *draft = draft_segment(u); /* without the brand the draft's mode leads the bar */
        if (draft) strvec_push_own(&left, draft), strvec_push(&lids, "draft");
    }
    if (layout != L_PLAIN_RIGHT)
        for (size_t i = 0; i < set.left.n; i++) {
            if (layout == L_BAND && str_eq(set.left.v[i], "session_name")) continue;
            char *r = render_segment(set.left.v[i], &c);
            if (r && *r) strvec_push_own(&left, r), strvec_push(&lids, set.left.v[i]);
            else free(r);
        }
    if (layout != L_PLAIN_LEFT)
        for (size_t i = 0; i < set.right.n; i++) {
            if (layout == L_BAND && str_eq(set.right.v[i], "session_name")) continue;
            char *r = render_segment(set.right.v[i], &c);
            if (r && *r) strvec_push_own(&right, r), strvec_push(&rids, set.right.v[i]);
            else free(r);
        }
    bool has_ctx = false, has_non = false;
    for (size_t i = 0; i < lids.n; i++) is_ctx_seg(lids.v[i]) ? (has_ctx = true) : (has_non = true);
    for (size_t i = 0; i < rids.n; i++) is_ctx_seg(rids.v[i]) ? (has_ctx = true) : (has_non = true);
    bool embed = !plain && str_eq(settings_str("statusLine.contextLine", "embedded"), "embedded") && c.window > 0 && has_ctx && has_non;
    if (embed) {
        for (int side = 0; side < 2; side++) {
            strvec_t *p = side ? &right : &left, *ids = side ? &rids : &lids;
            size_t w = 0;
            for (size_t i = 0; i < ids->n; i++) {
                if (is_ctx_seg(ids->v[i])) {
                    free(p->v[i]);
                    free(ids->v[i]);
                    continue;
                }
                p->v[w] = p->v[i];
                ids->v[w] = ids->v[i];
                w++;
            }
            p->n = ids->n = w;
        }
    }
    if (layout != L_PLAIN_LEFT) {
        /* live-work badges lead the right group: background jobs, then running subagents in front */
        size_t agents = 0;
        agents_counts(&agents, NULL);
        size_t jobs = ui_background_job_count(u);
        if (jobs) {
            char *t = xasprintf("%s %zu", sym("icon.job"), jobs);
            sv_unshift(&right, fgw(TUI_TC_STATUS_LINE_SUBAGENTS, t));
            sv_unshift(&rids, xstrdup("jobs"));
            free(t);
        }
        if (agents) {
            char *t = xasprintf("%s %zu", sym("icon.agents"), agents);
            sv_unshift(&right, fgw(TUI_TC_STATUS_LINE_SUBAGENTS, t));
            sv_unshift(&rids, xstrdup("subagent-badge"));
            free(t);
        }
    }
    int W = MAX(0, width);
    int lw[64], rw[64];
    int nl = (int)MIN(left.n, 64), nr = (int)MIN(right.n, 64);
    left.n = (size_t)nl, right.n = (size_t)nr;
    for (int i = 0; i < nl; i++) lw[i] = tui_visible_width(left.v[i]);
    for (int i = 0; i < nr; i++) rw[i] = tui_visible_width(right.v[i]);
    int lsw = tui_visible_width(sd.left), rsw = tui_visible_width(sd.right);
    bool caps = sd.cap_l && !transparent;
    int lcap = caps ? tui_visible_width(sd.cap_r) : 0, rcap = caps ? tui_visible_width(sd.cap_l) : 0;
    const char *band_cap = layout == L_BAND && caps ? sym("sep.powerlineCapLeft") : "";
    int bcap = *band_cap ? tui_visible_width(band_cap) : 0;
    int lwidth = group_width(lw, nl, lcap + bcap, lsw), rwidth = group_width(rw, nr, rcap, rsw);
    int emb_w = embed ? embedded_min_width(&c) : 0;
#define MINGAP() (!emb_w ? ((nl > 0 && nr > 0) ? 1 : 0) : (nl + nr == 1 && lwidth + rwidth + emb_w > W) ? 1 : emb_w)
#define TOTAL() (lwidth + rwidth + MINGAP())
    if (W > 0) {
        int ni = -1;
        for (size_t i = 0; i < rids.n; i++)
            if (str_eq(rids.v[i], "session_name")) ni = (int)i;
        if (ni >= 0 && TOTAL() > W) {
            int cur = rw[ni], shrink = MIN(MAX(0, cur - 8), TOTAL() - W);
            if (shrink > 0) {
                char *t = tui_truncate_to_width(right.v[ni], cur - shrink, NULL);
                free(right.v[ni]);
                right.v[ni] = t;
                int nw = tui_visible_width(t);
                rwidth += nw - cur;
                rw[ni] = nw;
            }
        }
        while (TOTAL() > W && nr > 0) {
            int rem = rw[nr - 1];
            free(right.v[--nr]);
            right.n = (size_t)nr;
            rwidth = nr > 0 ? rwidth - rem - rsw - 2 : 0;
        }
        int pi = -1;
        for (int i = 0; i < nl; i++)
            if (str_eq(lids.v[i], "path")) pi = i;
        if (pi >= 0 && TOTAL() > W) {
            int over = TOTAL() - W, cur = lw[pi], shrinkable = cur - 8;
            if (shrinkable > 0) {
                int by = MIN(shrinkable, over);
                int curmax = (int)json_get_int(json_get(set.opts, "path"), "maxLength", 40);
                int nm = MAX(4, MIN(curmax, cur) - by);
                c.path_max = nm;
                char *rr = render_segment("path", &c);
                if (rr) {
                    int pw = tui_visible_width(rr);
                    for (int k = 0; k < 8; k++) {
                        int saved = cur - pw;
                        if (saved >= by) break;
                        int next = MAX(4, nm - (by - saved));
                        if (next >= nm) break;
                        nm = next;
                        c.path_max = nm;
                        char *adj = render_segment("path", &c);
                        if (!adj) break;
                        free(rr);
                        rr = adj;
                        pw = tui_visible_width(rr);
                    }
                    free(left.v[pi]);
                    left.v[pi] = rr;
                    lwidth += pw - cur;
                    lw[pi] = pw;
                }
                c.path_max = -1;
            }
        }
        while (TOTAL() > W && nl > 0) {
            int di = nl - 1;
            for (int i = nl - 1; i >= 0; i--)
                if (!str_eq(lids.v[i], "path")) {
                    di = i;
                    break;
                }
            int rem = lw[di];
            free(left.v[di]);
            free(lids.v[di]);
            memmove(&left.v[di], &left.v[di + 1], sizeof(char *) * (size_t)(nl - di - 1));
            memmove(&lids.v[di], &lids.v[di + 1], sizeof(char *) * (size_t)(nl - di - 1));
            memmove(&lw[di], &lw[di + 1], sizeof(int) * (size_t)(nl - di - 1));
            nl--;
            left.n = lids.n = (size_t)nl;
            lwidth = nl > 0 ? lwidth - rem - lsw - 2 : 0;
        }
    }
#undef TOTAL
#undef MINGAP
    char *lg = render_group(&left, true, &sd, transparent, bg, fgt, sepc, band_cap);
    char *rg = render_group(&right, false, &sd, transparent, bg, fgt, sepc, NULL);
    char *res;
    if (!*lg && !*rg) res = xstrdup("");
    else if (W == 0 || (plain && (!nl || !nr))) res = xasprintf("%s%s%s", lg, *lg && *rg ? " " : "", rg);
    else {
        int gap = MAX(1, W - lwidth - rwidth);
        if (plain) {
            char *sp = repeat(" ", gap);
            res = xasprintf("%s%s%s", lg, sp, rg);
            free(sp);
        } else {
            char *g = gauge_fill(gap, &c, embed);
            res = xasprintf("%s%s%s", lg, g, rg);
            free(g);
        }
    }
    free(lg), free(rg);
    strvec_free(&left), strvec_free(&right), strvec_free(&lids), strvec_free(&rids);
    free_settings(&set);
    g_focus_render = false;
    if (u->focus_id && *res) { /* #dimWhileFocusProxied: re-open faint after every full reset */
        char *body = str_replace(res, "\x1b[0m", "\x1b[0m\x1b[2m");
        free(res);
        res = xasprintf("\x1b[2m%s\x1b[22m", body);
        free(body);
    }
    return res;
}

/* editor top chrome provider */
static char *status_top(void *ud, int avail, int *width) {
    ui_t *u = ud;
    const tui_composer_style_t *st = tui_composer_style(composer_shape());
    layout_t l = st->status_attachment == TUI_ATTACH_TOP_BAND        ? L_BAND
                 : st->status_attachment == TUI_ATTACH_TOP_RULE_CHIP ? L_PLAIN_RIGHT
                                                                     : L_BOX;
    char *s = render_status(u, avail, l);
    *width = tui_visible_width(s);
    return s;
}

char *ui_status_render(ui_t *u, int width, const char *layout) {
    layout_t l = str_eq(layout, "box") ? L_BOX : str_eq(layout, "band") ? L_BAND : str_eq(layout, "plain-left") ? L_PLAIN_LEFT
               : str_eq(layout, "plain-right") ? L_PLAIN_RIGHT : L_PLAIN_FULL;
    return render_status(u, width, l);
}

/* ---------- standalone bottom bar (pi / borderless / claude / rule / field / rail) ---------- */

/* setHookStatus: the status rows hosts and session features keep under the bar (keyed, in arrival order) */
static strvec_t g_hook_keys, g_hook_texts;

void ui_set_hook_status(ui_t *u, const char *key, const char *text) {
    size_t i = 0;
    while (i < g_hook_keys.n && strcmp(g_hook_keys.v[i], key)) i++;
    if (text && *text) {
        if (i < g_hook_keys.n) {
            free(g_hook_texts.v[i]);
            g_hook_texts.v[i] = xstrdup(text);
        } else {
            strvec_push(&g_hook_keys, key);
            strvec_push(&g_hook_texts, text);
        }
    } else if (i < g_hook_keys.n) {
        free(g_hook_keys.v[i]), free(g_hook_texts.v[i]);
        memmove(&g_hook_keys.v[i], &g_hook_keys.v[i + 1], (g_hook_keys.n - i - 1) * sizeof(char *));
        memmove(&g_hook_texts.v[i], &g_hook_texts.v[i + 1], (g_hook_texts.n - i - 1) * sizeof(char *));
        g_hook_keys.n--, g_hook_texts.n--;
    }
    if (u && u->tui) tui_request_render(u->tui);
}

static void status_render(tui_component_t *c, int width, strvec_t *out) {
    ui_t *u = c->user;
    const tui_composer_style_t *st = tui_composer_style(composer_shape());
    /* omp.status.panel: the bar unless the composer keeps it or the completion menu has its row, then the hook rows */
    if (st->bottom_bar != TUI_BOTTOM_NONE && !tui_editor_autocomplete_open(u->editor)) {
        char *s = render_status(u, width, st->bottom_bar == TUI_BOTTOM_LEFT ? L_PLAIN_LEFT : L_PLAIN_FULL);
        if (*s) {
            if (st->bottom_bar_gap) strvec_push(out, "");
            strvec_push_own(out, s);
        } else {
            free(s);
        }
    }
    if (!settings_bool("statusLine.showHookStatus", true)) return;
    for (size_t i = 0; i < g_hook_texts.n; i++) {
        char *t = sanitize_status(g_hook_texts.v[i]);
        if (*t) strvec_push_own(out, tui_truncate_to_width(t, width, "\xe2\x80\xa6"));
        free(t);
    }
}

static const tui_component_vt STATUS_VT = {"status", status_render, NULL, NULL, NULL};

tui_component_t *ui_status_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof(tui_component_t));
    tui_component_init(c, &STATUS_VT);
    c->user = u;
    return c;
}

/* ---------- working / idle status row and the editor top gap ---------- */

/* band composer: the title docks right-aligned, dim italic, on the working row */
static char *title_only(ui_t *u) {
    if (!str_eq(composer_shape(), "band")) return NULL;
    const char *t = ui_session_title(u);
    if (!t || !*t) return NULL;
    char *s = sanitize_status(t);
    const char *pin = session_pin_cached(session_id(u->app->session)) ? sym("icon.pin") : NULL;
    char *styled = xasprintf("\x1b[2;3m%s\x1b[23;22m", s);
    free(s);
    if (!pin || !*pin) return styled;
    char *p = fg(TUI_TC_ACCENT, pin), *r = xasprintf("%s %s", p, styled);
    free(p);
    free(styled);
    return r;
}

/* #tokenRateLabel: `⚡ 12.3 tok/s` (dim), live while streaming, the last reading between turns */
static char *token_rate_label(ui_t *u) {
    if (!settings_bool("composer.tokenRate", false)) return NULL;
    double rate = tokrate_rate(&u->tokrate, (double)now_ms());
    if (rate < 0) return NULL;
    char *t = xasprintf("%s %.1f tok/s", tui_sym("icon.throughput"), rate);
    char *r = fg(TUI_TC_DIM, t);
    free(t);
    return r;
}

/* #workingRowTrailer: the tok/s readout, then the band-mode title */
char *ui_title_trailer(ui_t *u) {
    char *rate = token_rate_label(u), *title = title_only(u);
    if (rate && title) {
        char *r = xasprintf("%s  %s", rate, title);
        free(rate);
        free(title);
        return r;
    }
    return rate ? rate : title;
}

typedef struct {
    tui_component_t base;
    ui_t *u;
    tui_component_t *inner; /* the loader */
} statusrow_t;

/* shimmerText: a band sweeping at 30 cells/s over low/mid/high tiers: a cosine bump (classic) or a bright head ping-ponging
 * with a quadratic trail behind it (kitt); disabled renders every tier as the mid color */
static char *shimmer(const char *text, const char *low, const char *mid, const char *high) {
    int total = (int)utf8_strlen(text);
    if (!total) return xstrdup("");
    tui_shimmer_mode_t mode = tui_shimmer_mode();
    if (mode == TUI_SHIMMER_DISABLED) return xasprintf("%s%s\x1b[39m", mid, text);
    double travel = (double)now_ms() / 1000.0 * 30.0;
    bool kitt = mode == TUI_SHIMMER_KITT, going_right = true;
    double pos, lo, hi;
    if (kitt) {
        int range = total - 1;
        if (range <= 0) pos = 0;
        else {
            double sweep = fmod(travel, 2.0 * range);
            going_right = sweep < range;
            pos = going_right ? sweep : 2.0 * range - sweep;
        }
        lo = going_right ? pos - 0.6 - 7 : pos - 0.6;
        hi = going_right ? pos + 0.6 : pos + 0.6 + 7;
    } else {
        pos = fmod(travel, total + 20);
        lo = pos - 10 - 6;
        hi = pos - 10 + 6;
    }
    sb_t b = SB_INIT;
    int run = -1, idx = 0;
    const char *p = text;
    while (*p) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        int tier = 0;
        if (idx >= lo && idx <= hi) {
            double in;
            if (kitt) {
                double delta = idx - pos, behind = going_right ? -delta : delta;
                if (fabs(delta) <= 0.6) in = 1;
                else if (behind <= 0.6) in = 0;
                else {
                    double tt = (behind - 0.6) / 7;
                    in = tt >= 1 ? 0 : (1 - tt) * (1 - tt);
                }
            } else {
                double dist = fabs(idx + 10 - pos);
                in = dist >= 6 ? 0 : 0.5 * (1 + cos(M_PI * dist / 6));
            }
            tier = in >= 0.65 ? 2 : in >= 0.22 ? 1 : 0;
        }
        if (tier != run) {
            if (run == 2) sb_append(&b, "\x1b[22m\x1b[39m");
            else if (run >= 0) sb_append(&b, "\x1b[39m");
            if (tier == 2) sb_append(&b, "\x1b[1m");
            sb_append(&b, tier == 0 ? low : tier == 1 ? mid : high);
            run = tier;
        }
        sb_appendn(&b, p, (size_t)k);
        p += k;
        idx++;
    }
    sb_append(&b, run == 2 ? "\x1b[22m\x1b[39m" : "\x1b[39m");
    return sb_detach(&b);
}

/* the working row (omp Loader with the interrupt key as its one-frame spinner): a blank line,
 * then ` ⎋ Working…` with the message shimmering and the title docked right */
static void working_row(ui_t *u, const char *message, int width, strvec_t *out) {
    const char *title = ui_session_title(u);
    bool accent = title && *title && settings_bool("statusLine.sessionAccent", true);
    char mb[32], db[32];
    const char *low = tui_fg_seq(TH(), TUI_TC_DIM), *mid = tui_fg_seq(TH(), TUI_TC_MUTED), *high = tui_fg_seq(TH(), TUI_TC_ACCENT);
    char *key = ui_editor_key("app.interrupt");
    char *frame = xasprintf(" %s", key);
    free(key);
    char *spin;
    if (accent) {
        uint32_t a = tui_session_accent(title, TH());
        tui_rgb_fg(TH(), a, mb, sizeof mb);
        tui_rgb_fg(TH(), tui_adjust_hsv(a, 0, 0.55, 0.65), db, sizeof db);
        spin = xasprintf("%s%s\x1b[39m", db, frame);
        mid = high = mb;
    } else {
        spin = fgw(TUI_TC_MUTED, frame);
    }
    char *msg = shimmer(message, low, mid, high);
    sb_t b = SB_INIT;
    int pad = tui_padding_x(1); /* the Loader's paddingX (tui.tight) */
    tui_sb_spaces(&b, pad);
    sb_append(&b, spin);
    sb_putc(&b, ' ');
    sb_append(&b, msg);
    int body_w = pad + tui_visible_width(frame) + 1 + tui_visible_width(message);
    char *trailer = ui_title_trailer(u);
    if (trailer) {
        int gap = width - body_w - tui_visible_width(trailer);
        if (gap >= 2) {
            tui_sb_spaces(&b, gap);
            sb_append(&b, trailer);
        }
        free(trailer);
    }
    strvec_push(out, "");
    char *line = sb_detach(&b);
    if (tui_visible_width(line) > width) {
        char *t = tui_truncate_to_width(line, width, "");
        free(line);
        line = t;
    }
    strvec_push_own(out, line);
    free(frame), free(spin), free(msg);
}

/* the retry hint, laid out as the working row it replaces: a blank row, then ` <key> to retry` (Text paddingX 1,
 * rawKeyHint: dim key, muted description) */
static void retry_hint_row(int width, strvec_t *out) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.retry");
    char *key = ui_key_hint(keys && keys->n ? keys->v[0] : "f5");
    char *k = fg(TUI_TC_DIM, key), *d = fg(TUI_TC_MUTED, " to retry");
    sb_t b = SB_INIT;
    tui_sb_spaces(&b, tui_padding_x(1) + 1);
    sb_append(&b, k);
    sb_append(&b, d);
    char *line = sb_detach(&b);
    if (tui_visible_width(line) > width) {
        char *t = tui_truncate_to_width(line, width, "");
        free(line);
        line = t;
    }
    strvec_push(out, "");
    strvec_push_own(out, line);
    free(key), free(k), free(d);
}

void ui_sync_retry_hint(ui_t *u) {
    bool show = !u->view && !u->worker_running && app_has_aborted_tool_call_tail(u->app);
    if (u->retry_hint) {
        if (show) return;
        u->retry_hint = false;
        tui_request_render(u->tui);
    }
    /* never contend with a live loader (working / auto-retry / compaction) */
    if (!show || (u->loader && !u->loader->base.hidden) || ui_working_busy(u)) return;
    u->retry_hint = true;
    tui_request_render(u->tui);
}

/* dockRight (ui/styles/dock/status.ts): `left` and `right` on one row, `right` one cell from the edge, two cells kept
 * between them */
char *ui_dock_right(const char *left, const char *right, int width) {
    int rw = tui_visible_width(right) + 1, lw = tui_visible_width(left);
    sb_t b = SB_INIT;
    if (lw == 0) {
        char *shown = rw <= width ? xstrdup(right) : tui_truncate_to_width(right, MAX(4, width - 1), "\xe2\x80\xa6");
        tui_sb_spaces(&b, MAX(0, width - tui_visible_width(shown) - 1));
        sb_appendf(&b, "%s ", shown);
        free(shown);
        return sb_detach(&b);
    }
    if (lw + 2 + rw <= width) {
        sb_append(&b, left);
        tui_sb_spaces(&b, width - lw - rw);
        sb_appendf(&b, "%s ", right);
        return sb_detach(&b);
    }
    char *sr = tui_truncate_to_width(right, MIN(rw, MAX(10, width * 45 / 100)), "\xe2\x80\xa6");
    int srw = tui_visible_width(sr) + 1;
    char *sl = tui_truncate_to_width(left, MAX(4, width - srw - 2), "\xe2\x80\xa6");
    sb_append(&b, sl);
    tui_sb_spaces(&b, MAX(2, width - tui_visible_width(sl) - srw));
    sb_appendf(&b, "%s ", sr);
    free(sr), free(sl);
    return sb_detach(&b);
}

static void statusrow_render(tui_component_t *c, int width, strvec_t *out) {
    statusrow_t *r = (statusrow_t *)c;
    size_t before = out->n;
    if (r->inner && !r->inner->hidden) {
        tui_loader_t *l = (tui_loader_t *)r->inner;
        working_row(r->u, l->message ? l->message : "Working\xe2\x80\xa6", width, out);
    } else if (r->u->retry_hint && !ui_working_busy(r->u)) {
        retry_hint_row(width, out);
    }
    char *todo = ui_todo_compact_line(r->u);
    if (todo) { /* paintActivity: the plan folded into the status row's last line, docked right */
        char *left = out->n > before ? vec_pop(out) : xstrdup("");
        if (out->n == before) strvec_push(out, "");
        strvec_push_own(out, ui_dock_right(left, todo, width));
        free(left);
        free(todo);
    } else if (out->n == before && !ui_working_busy(r->u)) {
        char *t = ui_title_trailer(r->u);
        if (t) {
            strvec_push(out, "");
            sb_t b = SB_INIT;
            tui_sb_spaces(&b, MAX(0, width - tui_visible_width(t)));
            sb_append(&b, t);
            strvec_push_own(out, sb_detach(&b));
            free(t);
        }
    }
    /* a retry countdown / compaction row (chat.c working component) stands in the same slot */
    r->u->status_row_occupied = out->n > before || ui_working_busy(r->u);
}

static void statusrow_invalidate(tui_component_t *c) {
    statusrow_t *r = (statusrow_t *)c;
    if (r->inner) tui_component_invalidate(r->inner);
}

static void statusrow_destroy(tui_component_t *c) {
    statusrow_t *r = (statusrow_t *)c;
    if (r->inner) tui_component_destroy(r->inner);
    free(r);
}

static const tui_component_vt STATUSROW_VT = {"status-row", statusrow_render, NULL, statusrow_invalidate, statusrow_destroy};

tui_component_t *ui_status_row_new(ui_t *u, tui_component_t *loader) {
    statusrow_t *r = xcalloc(1, sizeof *r);
    tui_component_init(&r->base, &STATUSROW_VT);
    r->u = u;
    r->inner = loader;
    return &r->base;
}

/* ---------- job lines (omp ui/dock/jobs.tsx, styles/dock/jobs.ts; 89db7098c3, 14d0aa74c4) ----------
 * The main session's live background jobs, one line each under the working row: one cell in, a dim tree branch while
 * the working row stands above, the running mark in accent, the name, its dim `▸ tail`, the clock dim at the right
 * edge; two lines, then a dim `+N more`. With nothing drawn above, a blank row leads. */

#define JOB_LINES_SHOWN 2
#define JOB_TAIL_MIN 8 /* MIN_TAIL */
#define JOB_CLOCK_GAP 2

typedef struct {
    tui_component_t base;
    ui_t *u;
    int timer;
} joblines_t;

/* rowText: one line of job text, sanitised, flattened and cut to `width` */
static char *job_row_text(const char *value, int width) {
    char *t = tui_replace_tabs(value ? value : "");
    char *s = out_sanitize(t, strlen(t), NULL);
    free(t);
    char *sh = tc_shorten_embedded_paths(s);
    free(s);
    sb_t f = SB_INIT; /* flattenLine */
    bool sp = false;
    for (const char *p = sh; *p; p++) {
        if (isspace((unsigned char)*p)) {
            if (f.len && !sp) sb_putc(&f, ' ');
            sp = true;
        } else {
            sb_putc(&f, *p);
            sp = false;
        }
    }
    while (f.len && f.s[f.len - 1] == ' ') f.s[--f.len] = 0;
    free(sh);
    char *r = tui_truncate_to_width(sb_cstr(&f), width, NULL);
    sb_free(&f);
    return r;
}

/* jobRow */
static char *job_row(const json_t *line, const char *lead, int width, int64_t now) {
    char *mark = fgw(TUI_TC_ACCENT, sym("status.running"));
    char *dur = ai_format_duration(MAX((int64_t)0, now - json_get_int(line, "start", now)));
    char *clock = fgw(TUI_TC_DIM, dur);
    free(dur);
    int room = MAX(0, width - tui_visible_width(clock) - JOB_CLOCK_GAP);
    char *name = job_row_text(json_get_str(line, "name"), 60);
    char *head = xasprintf("%s%s %s", lead, mark, name);
    char *words = tui_truncate_to_width(head, room, NULL);
    free(head), free(name), free(mark);
    char *tail = job_row_text(json_get_str(line, "tail"), 110);
    int tail_room = room - tui_visible_width(words) - 3; /* the tail's arrow and the spaces around it */
    if (*tail && tail_room >= JOB_TAIL_MIN) {
        char *cut = tui_truncate_to_width(tail, tail_room, NULL);
        char *t = xasprintf("%s %s", sym("nav.expand"), cut);
        char *d = fgw(TUI_TC_DIM, t);
        char *w = xasprintf("%s %s", words, d);
        free(words), free(cut), free(t), free(d);
        words = w;
    }
    free(tail);
    int gap = width - tui_visible_width(words) - tui_visible_width(clock);
    char *row;
    if (gap >= JOB_CLOCK_GAP) {
        sb_t b = SB_INIT;
        sb_append(&b, words);
        tui_sb_spaces(&b, gap);
        sb_append(&b, clock);
        row = sb_detach(&b);
    } else row = xstrdup(words);
    free(words), free(clock);
    return row;
}

static void joblines_tick(void *ud) { tui_request_render(((joblines_t *)ud)->u->tui); }

/* jobLinesLayout: over JOB_LINES_SHOWN the jobs the turn waits on win, then the newest; what shows keeps its order */
static int job_keep_cmp(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    int hx = json_get_bool(x, "holds", false), hy = json_get_bool(y, "holds", false);
    if (hx != hy) return hy - hx;
    int64_t sx = json_get_int(x, "start", 0), sy = json_get_int(y, "start", 0);
    return sx < sy ? 1 : sx > sy ? -1 : 0;
}

static void joblines_render(tui_component_t *c, int width, strvec_t *out) {
    joblines_t *j = (joblines_t *)c;
    ui_t *u = j->u;
    /* the main session's jobs hang under its own working row, not under another agent's chat */
    json_t *lines = !u->view && u->app && u->app->env ? jobs_lines(u->app->env->jobs) : json_arr();
    size_t n = json_len(lines);
    u->job_lines_shown = n > 0;
    if (!n) {
        json_free(lines);
        if (j->timer) tui_remove_timer(u->tui, j->timer);
        j->timer = 0;
        return;
    }
    if (!j->timer && u->tui) j->timer = tui_add_clock_timer(u->tui, NULL, joblines_tick, j);
    /* oldest first (stable) */
    const json_t **ord = xcalloc(n, sizeof *ord);
    for (size_t i = 0; i < n; i++) ord[i] = json_at(lines, i);
    for (size_t i = 1; i < n; i++)
        for (size_t k = i; k > 0 && json_get_int(ord[k - 1], "start", 0) > json_get_int(ord[k], "start", 0); k--) {
            const json_t *t = ord[k];
            ord[k] = ord[k - 1];
            ord[k - 1] = t;
        }
    size_t shown_n = n, more = 0;
    bool *keep = xcalloc(n, sizeof *keep);
    if (n <= JOB_LINES_SHOWN) {
        for (size_t i = 0; i < n; i++) keep[i] = true;
    } else {
        const json_t **rank = xcalloc(n, sizeof *rank);
        memcpy(rank, ord, n * sizeof *rank);
        qsort(rank, n, sizeof *rank, job_keep_cmp);
        for (size_t i = 0; i < n; i++)
            for (size_t k = 0; k < JOB_LINES_SHOWN; k++)
                if (ord[i] == rank[k]) keep[i] = true;
        free(rank);
        shown_n = JOB_LINES_SHOWN;
        more = n - JOB_LINES_SHOWN;
    }
    bool working = u->loader && !u->loader->base.hidden;
    bool other = !working && u->status_row_occupied;
    int pad_x = tui_padding_x(1);
    int content = MAX(0, width - 2 * pad_x - 1);
    size_t row_count = shown_n + (more ? 1 : 0), row = 0;
    int64_t now = now_ms();
    if (!working && !other) strvec_push(out, "");
    for (size_t i = 0; i < n; i++) {
        if (!keep[i]) continue;
        char *lead = working ? fgw(TUI_TC_DIM, sym(row == row_count - 1 ? "tree.last" : "tree.branch")) : xstrdup("");
        char *lead_sp = working ? xasprintf("%s ", lead) : xstrdup("");
        char *r = job_row(ord[i], lead_sp, content, now);
        strvec_push_own(out, xasprintf("%*s%s", pad_x + 1, "", r));
        free(lead), free(lead_sp), free(r);
        row++;
    }
    if (more) {
        char *lead = working ? fgw(TUI_TC_DIM, sym("tree.last")) : xstrdup("");
        char *cnt = xasprintf("+%zu more", more), *d = fgw(TUI_TC_DIM, cnt);
        char *l = xasprintf("%s%s%s", lead, working ? " " : "", d), *t = tui_truncate_to_width(l, content, NULL);
        strvec_push_own(out, xasprintf("%*s%s", pad_x + 1, "", t));
        free(lead), free(cnt), free(d), free(l), free(t);
    }
    free(keep);
    free(ord);
    json_free(lines);
}

static void joblines_destroy(tui_component_t *c) {
    joblines_t *j = (joblines_t *)c;
    if (j->timer && j->u->tui) tui_remove_timer(j->u->tui, j->timer);
    free(j);
}

static const tui_component_vt JOBLINES_VT = {"job-lines", joblines_render, NULL, NULL, joblines_destroy};

tui_component_t *ui_job_lines_new(ui_t *u) {
    joblines_t *j = xcalloc(1, sizeof *j);
    tui_component_init(&j->base, &JOBLINES_VT);
    j->u = u;
    return &j->base;
}

static void gap_render(tui_component_t *c, int width, strvec_t *out) {
    ui_t *u = c->user;
    if (str_eq(composer_shape(), "band") && (u->status_row_occupied || u->job_lines_shown)) return;
    strvec_push(out, "");
}

static const tui_component_vt GAP_VT = {"editor-top-gap", gap_render, NULL, NULL, NULL};

tui_component_t *ui_editor_gap_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &GAP_VT);
    c->user = u;
    return c;
}

/* ---------- composer wiring ---------- */

int ui_draft_mode(const char *text, bool *excluded, size_t *sigil_at, size_t *sigil_len) {
    const char *p = text ? text : "";
    while (*p == ' ' || *p == '\t') p++;
    size_t py = p[0] == '$' ? (p[1] == '$' ? 2 : 1) : 0; /* `$ ` / `$$ `: the sigil counts once whitespace follows */
    if (py && !(p[py] == ' ' || p[py] == '\t' || p[py] == '\n' || p[py] == '\r')) py = 0;
    int mode = UI_DRAFT_NONE;
    size_t len = 0;
    if (*p == '!') mode = UI_DRAFT_BASH, len = p[1] == '!' ? 2 : 1;
    else if (py) mode = UI_DRAFT_PYTHON, len = py;
    else if (*p == '?' && p[1] != '?') mode = UI_DRAFT_BTW, len = 1; /* the /btw shortcut: one leading `?` */
    if (excluded) *excluded = len == 2;
    if (sigil_at) *sigil_at = (size_t)(p - (text ? text : ""));
    if (sigil_len) *sigil_len = len;
    return mode;
}

static const tui_tc_t DRAFT_COLOR[] = {TUI_TC_TEXT, TUI_TC_BASH_MODE, TUI_TC_PYTHON_MODE, TUI_TC_BTW_MODE};

/* draftModeView: the draft's mode in its color, in the brand's place: a shell's language icon (dimmed for a `!!` or `$$`
 * run kept from the model), `btw` (omp fb8717af7a); NULL without one */
static char *draft_segment(ui_t *u) {
    if (!u || !u->editor) return NULL;
    char *txt = tui_editor_get_text(u->editor);
    bool excluded = false;
    int mode = ui_draft_mode(txt, &excluded, NULL, NULL);
    free(txt);
    if (mode == UI_DRAFT_NONE) return NULL;
    if (mode == UI_DRAFT_BTW) return fgw(TUI_TC_BTW_MODE, "btw");
    char *g = fgw(DRAFT_COLOR[mode], sym(mode == UI_DRAFT_PYTHON ? "lang.python" : "lang.shell"));
    if (!excluded) return g;
    char *r = xasprintf("\x1b[2m%s\x1b[22m", g);
    free(g);
    return r;
}

char *ui_draft_sigil_deco(tui_editor_t *ed, size_t line, size_t seg_start, const char *row) {
    if (line != 0 || seg_start != 0 || !ed->lines.n) return NULL;
    size_t at = 0, len = 0;
    bool excluded = false;
    int mode = ui_draft_mode(ed->lines.v[0], &excluded, &at, &len);
    if (mode == UI_DRAFT_NONE) return NULL;
    sb_t b = SB_INIT;
    size_t pos = 0;
    const char *p = row;
    bool painted = false;
    while (*p) {
        if (*p == '\x1b') { /* escapes (the caret marker, styles) hold no draft text */
            size_t e = tui_esc_len(p, strlen(p));
            if (!e) e = 1;
            sb_appendn(&b, p, e);
            p += e;
            continue;
        }
        if (!painted && pos == at) {
            size_t k = 0;
            while (k < len && p[k] && p[k] != '\x1b') k++;
            if (k < len) break; /* the caret splits the sigil: leave the row as it is */
            /* a `!!` / `$$` run kept from the model dims its sigil */
            sb_appendf(&b, "%s%s", excluded ? "\x1b[2m" : "", tui_fg_seq(TH(), DRAFT_COLOR[mode]));
            sb_appendn(&b, p, len);
            sb_appendf(&b, "%s%s", excluded ? "\x1b[22m" : "", tui_fg_seq(TH(), TUI_TC_TEXT));
            p += len;
            pos += len;
            painted = true;
            continue;
        }
        sb_putc(&b, *p++);
        pos++;
    }
    if (!painted) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

static char *chrome_border(void *ud, const char *s) {
    ui_t *u = ud;
    char *txt = tui_editor_get_text(u->editor);
    int mode = ui_draft_mode(txt, NULL, NULL, NULL);
    char *r;
    if (mode != UI_DRAFT_NONE) r = fgw(DRAFT_COLOR[mode], s);
    else {
        const char *title = ui_session_title(u);
        if (title && *title && settings_bool("statusLine.sessionAccent", true)) r = fg_rgb(tui_session_accent(title, TH()), s);
        else r = fgw((tui_tc_t)(TUI_TC_THINKING_OFF + (int)effective_effort(ui_view_app(u))), s);
    }
    free(txt);
    if (u->view) { /* focused subagent view: the borrowed session's outline is faint */
        char *d = xasprintf("\x1b[2m%s\x1b[22m", r);
        free(r);
        r = d;
    }
    return r;
}

static char *chrome_accent(void *ud, const char *s) { return fgw(TUI_TC_ACCENT, s); }

static char *chrome_surface(void *ud, const char *s) {
    /* bgFill(userMessageBg, fgOnBg(userMessageText, userMessageBg, s)) */
    const char *bg = tui_bg_seq(TH(), TUI_TC_USER_MESSAGE_BG);
    char fb[32];
    const char *fgs = tui_rgb_fg(TH(), tui_theme_rgb(TH(), TUI_TC_USER_MESSAGE_TEXT), fb, sizeof fb);
    sb_t b = SB_INIT;
    sb_append(&b, bg);
    sb_append(&b, fgs);
    for (const char *p = s; *p;) {
        if (!strncmp(p, "\x1b[0m", 4)) {
            sb_append(&b, "\x1b[0m");
            sb_append(&b, bg);
            sb_append(&b, fgs);
            p += 4;
        } else if (!strncmp(p, "\x1b[39m", 5)) {
            sb_append(&b, "\x1b[39m");
            sb_append(&b, fgs);
            p += 5;
        } else if (!strncmp(p, "\x1b[49m", 5)) {
            sb_append(&b, "\x1b[49m");
            sb_append(&b, bg);
            p += 5;
        } else {
            sb_putc(&b, *p++);
        }
    }
    sb_append(&b, "\x1b[39m\x1b[49m");
    return sb_detach(&b);
}

void ui_chrome_setup(ui_t *u) {
    tui_editor_t *ed = u->editor;
    tui_editor_set_composer(ed, composer_shape());
    tui_editor_set_chrome_colors(ed, chrome_border, chrome_accent, chrome_surface, u);
    tui_editor_set_top_provider(ed, status_top, u);
    tui_editor_set_placeholder_fn(ed, composer_hint, u);
    char b[32];
    snprintf(ed->text_fg, sizeof ed->text_fg, "%s", tui_rgb_fg(TH(), tui_theme_rgb(TH(), TUI_TC_TEXT), b, sizeof b));
    ed->use_terminal_cursor = settings_bool("showHardwareCursor", true);
    ed->ime_safe_cursor = settings_bool("tui.imeSafeCursor", false);
    tui_set_show_hardware_cursor(u->tui, ed->use_terminal_cursor);
    tui_set_resize_scrollback(u->tui, tui_resize_scrollback_parse(settings_str("tui.resizeScrollback", "rebuild"),
                                                                  TUI_RESIZE_REBUILD));
    tui_editor_set_autocomplete_max_visible(ed, settings_num("autocompleteMaxVisible", 10));
}

/* #tickIntervalMs: shimmer drives a 30 Hz repaint; otherwise the glyph's period, or once a second for a static spinner */
static int turn_period(void) {
    if (tui_shimmer_mode() != TUI_SHIMMER_DISABLED) return 33;
    return tui_spinner_animated() ? tui_spinner_interval() : 1000;
}

/* repaint while a turn runs so the brand spinner and timer advance */
static void turn_tick(void *ud) {
    ui_t *u = ud;
    tui_request_render(u->tui);
}

void ui_chrome_turn(ui_t *u, bool active) {
    if (active) {
        if (g_sl.started) return;
        g_sl.started = mono_ms();
        if (!g_sl.tick_timer) g_sl.tick_timer = tui_add_clock_timer(u->tui, turn_period, turn_tick, u);
    } else {
        if (!g_sl.started) return;
        g_sl.active_ms += MAX(0, mono_ms() - g_sl.started);
        g_sl.started = 0;
        if (g_sl.tick_timer) tui_remove_timer(u->tui, g_sl.tick_timer);
        g_sl.tick_timer = 0;
    }
    tui_request_render(u->tui);
}

/* ---------- /session's Prompt Cache rows (status-line/prompt-cache.ts) ---------- */

static void month_day_time(int64_t at, int64_t now, sb_t *b) {
    time_t a = (time_t)(at / 1000), n = (time_t)(now / 1000);
    struct tm ta, tn;
    localtime_r(&a, &ta);
    localtime_r(&n, &tn);
    bool same = ta.tm_year == tn.tm_year && ta.tm_yday == tn.tm_yday;
    int h = ta.tm_hour % 12 ? ta.tm_hour % 12 : 12;
    char mon[8] = "";
    strftime(mon, sizeof mon, "%b", &ta);
    if (!same) sb_appendf(b, "%s %d, ", mon, ta.tm_mday);
    sb_appendf(b, "%d:%02d %s", h, ta.tm_min, ta.tm_hour < 12 ? "AM" : "PM");
}

static bool same_day(int64_t at, int64_t now) {
    time_t a = (time_t)(at / 1000), n = (time_t)(now / 1000);
    struct tm ta, tn;
    localtime_r(&a, &ta);
    localtime_r(&n, &tn);
    return ta.tm_year == tn.tm_year && ta.tm_yday == tn.tm_yday;
}

/* relative: ` (in 41 min)` / ` (3 h ago)` / ` (12 days ago)` */
static void relative_span(int64_t at, int64_t now, sb_t *b) {
    int64_t diff = at >= now ? at - now : now - at;
    int64_t minutes = (diff + 30000) / 60000;
    if (minutes == 0) {
        sb_append(b, at >= now ? " (in under a minute)" : " (just now)");
        return;
    }
    char span[32];
    if (minutes < 60) snprintf(span, sizeof span, "%lld min", (long long)minutes);
    else if (minutes < 48 * 60) snprintf(span, sizeof span, "%lld h", (long long)((minutes + 30) / 60));
    else snprintf(span, sizeof span, "%lld days", (long long)((minutes + 12 * 60) / (24 * 60)));
    if (at >= now) sb_appendf(b, " (in %s)", span);
    else sb_appendf(b, " (%s ago)", span);
}

static char *cold_reason_text(const cache_status_t *st, int64_t now) {
    const char *k = st->reason;
    sb_t b = SB_INIT;
    if (!strcmp(k, "expired")) {
        sb_append(&b, "expired ");
        if (same_day(st->reason_at, now)) sb_append(&b, "at ");
        month_day_time(st->reason_at, now, &b);
        relative_span(st->reason_at, now, &b);
    } else if (!strcmp(k, "refresh-missed")) sb_append(&b, "omp's refresh found the entry gone");
    else if (!strcmp(k, "model") || !strcmp(k, "thinking")) {
        char *f = sanitize_status(st->reason_from ? st->reason_from : ""), *t = sanitize_status(st->reason_to ? st->reason_to : "");
        sb_appendf(&b, "%s changed: %s \xe2\x86\x92 %s", !strcmp(k, "model") ? "model" : "thinking level", f, t);
        free(f);
        free(t);
    } else if (!strcmp(k, "tools")) sb_append(&b, "tool set changed");
    else if (!strcmp(k, "system-prompt")) sb_append(&b, "system prompt changed");
    else if (!strcmp(k, "retention")) sb_append(&b, "cache retention setting changed");
    else if (!strcmp(k, "compaction")) sb_append(&b, "context was compacted");
    return sb_detach(&b);
}

/* resendText: a lapsed entry, a missed refresh, another model or another tool set leaves nothing to read; any other change keeps
 * the cached blocks ahead of it, whose share omp cannot see, so the whole prompt is only the most it re-sends */
static char *resend_text(const cache_status_t *st) {
    char *n = fmt_number((double)st->next_tokens, -1);
    const char *k = st->reason ? st->reason : "";
    bool all = !strcmp(k, "expired") || !strcmp(k, "refresh-missed") || !strcmp(k, "model") || !strcmp(k, "tools");
    char *r = xasprintf("re-sends %s~%s", all ? "" : "up to ", n);
    free(n);
    return r;
}

static char *cache_duration(int64_t ms) {
    sb_t b = SB_INIT;
    int64_t sec = 1000, min = 60 * sec, hour = 60 * min, day = 24 * hour;
    if (ms <= 0) sb_append(&b, "0ms");
    else if (ms < sec) sb_appendf(&b, "%lldms", (long long)ms);
    else if (ms < min) {
        int64_t tenths = (ms + 50) / 100;
        if (tenths < 600) sb_appendf(&b, "%.1fs", (double)tenths / 10);
        else sb_append(&b, "1m");
    } else if (ms < hour) {
        int64_t m = ms / min, s = (ms % min) / sec;
        if (s) sb_appendf(&b, "%lldm%llds", (long long)m, (long long)s);
        else sb_appendf(&b, "%lldm", (long long)m);
    } else if (ms < day) {
        int64_t h = ms / hour, m = (ms % hour) / min;
        if (m) sb_appendf(&b, "%lldh%lldm", (long long)h, (long long)m);
        else sb_appendf(&b, "%lldh", (long long)h);
    } else {
        int64_t d = ms / day, h = (ms % day) / hour;
        if (h) sb_appendf(&b, "%lldd%lldh", (long long)d, (long long)h);
        else sb_appendf(&b, "%lldd", (long long)d);
    }
    return sb_detach(&b);
}

static void push_row(strvec_t *out, const char *label, char *value, bool warning) {
    strvec_push(out, label);
    strvec_push_own(out, value);
    strvec_push(out, warning ? "w" : "");
}

static void push_warming(const cache_status_t *st, int64_t now, strvec_t *out) {
    if (!st->has_warming) return;
    sb_t b = SB_INIT;
    if (str_eq(st->warming_state, "scheduled")) {
        if (st->next_warm_at < 0) sb_append(&b, "refresh scheduled");
        else {
            sb_append(&b, "next refresh ");
            month_day_time(st->next_warm_at, now, &b);
        }
        if (st->stops_at >= 0) {
            sb_append(&b, ", gives up by ");
            month_day_time(st->stops_at, now, &b);
        }
    } else if (str_eq(st->warming_state, "refreshing")) sb_append(&b, "refreshing now");
    else {
        char *r = st->warming_reason ? sanitize_status(st->warming_reason) : xstrdup("");
        if (*r) sb_appendf(&b, "off: %s", r);
        else sb_append(&b, "off");
        free(r);
    }
    push_row(out, "Warming", sb_detach(&b), false);
}

/* promptCacheDetails: label, value, tone triples, in display order */
void ui_prompt_cache_details(const cache_status_t *st, int64_t now, strvec_t *out) {
    char *tier = st->ttl_ms < 0 ? xstrdup("no expiry") : cache_duration(st->ttl_ms);
    if (st->cold) {
        push_row(out, "State", xstrdup("Not cached"), true);
        if (st->reason) push_row(out, "Why not cached", cold_reason_text(st, now), true);
        push_row(out, "Tier", tier, false);
        push_warming(st, now, out);
        char *rs = resend_text(st);
        push_row(out, "Next message", xasprintf("%s uncached", rs), false);
        free(rs);
        return;
    }
    push_row(out, "State", xstrdup(st->inferred ? "Likely cached" : "Cached"), false);
    if (st->ttl_ms < 0) push_row(out, "Expires", xstrdup("never (the provider keeps it)"), false);
    else {
        sb_t b = SB_INIT;
        int64_t at = st->expires_at;
        month_day_time(at, now, &b);
        relative_span(at, now, &b);
        push_row(out, "Expires", sb_detach(&b), false);
    }
    push_row(out, "Tier", tier, false);
    push_warming(st, now, out);
    int64_t reads = MIN(st->cached_tokens, st->next_tokens);
    char *r = fmt_number((double)reads, -1), *n = fmt_number((double)(st->next_tokens - reads), -1);
    push_row(out, "Next message", xasprintf("reads ~%s from cache, sends ~%s new", r, n), false);
    free(r);
    free(n);
}
