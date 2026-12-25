/* statusline.c - status band and composer chrome (port of omp ui/status/status-line.tsx, ui/styles/status/{status-line,top}.ts,
 * prompt/composer-hints.ts and the composer wiring of interactive-mode.ts). What the segments show comes from ui/status/.
 *
 * The status line renders in one of five layouts: `box` (powerline groups joined by the
 * context gauge, embedded in the box composer's top border), `band` (box opened by a soft cap,
 * the band composer's top row; omp's default), `plain-full` / `plain-left` (standalone bottom
 * bar) and `plain-right` (the chip on the claude/rule composers' top rule). A Tern terminal gets none of them: there the
 * facts stand in the composer (ui/status/composer_facts.c). */
#include "ui/status/status.h"

#include "coding/agents.h"
#include "config/settings.h"
#include "tools/jobs.h"
#include "tools/outsink.h"
#include "tui/color.h"
#include "tui/composer.h"
#include "tui/motion.h"
#include "tui/native/backend.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <math.h>

/* ---------- small helpers ---------- */

static const char *sym(const char *k) { return tui_sym(k); }

static char *fgw(tui_tc_t slot, const char *s) { return xasprintf("%s%s\x1b[39m", tui_fg_seq(TH(), slot), s); }

static char *fg_rgb(uint32_t rgb, const char *s) {
    char b[32];
    return xasprintf("%s%s\x1b[39m", tui_rgb_fg(TH(), rgb, b, sizeof b), s);
}

static char *sanitize_status(const char *s) { return status_text(s); }

static const char *composer_shape(void) {
    const char *s = settings_str("composer.shape", "band");
    return s && *s ? s : "band";
}

const char *ui_composer_shape(void) { return composer_shape(); }

/* ---------- key hints (upstream key-hint-format.ts) ---------- */

/* keyLabel in setup: spelled out in words (Enter, Esc, Up) whatever the preset, since setup runs before the user picks
 * glyphs their font can draw (omp 7eae353369, 9815419650) */
char *ui_key_hint_ascii(const char *key) {
    return tui_key_hint_in(key, "ascii", omc_platform_darwin());
}

char *ui_editor_key_ascii(const char *action) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    return keys && keys->n ? ui_key_hint_ascii(keys->v[0]) : xstrdup("");
}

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
    return tui_key_hint_in(key, NULL, ui_terminal_is_mac());
}

char *ui_double_tap_hint(const char *key) {
    char *l = tui_key_hint(key);
    if (!*l) return l; /* a blanked key draws nothing */
    bool letter = false;
    for (const char *c = l; *c; c++)
        if (isalnum((unsigned char)*c)) letter = true;
    char *r = xasprintf("%s%s%s", l, letter ? " " : sym("key.joiner"), l);
    free(l);
    return r;
}

/* ---------- composer hint usage (persisted like omp's agent.db usage counters) ---------- */

static json_t *g_hint_uses;

static char *hint_path(void) { return omc_agent_path("usage.json"); }

static void hints_load(void) {
    if (g_hint_uses) return;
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
    g_hint_uses = j;
}

static int hint_uses(const char *id) {
    hints_load();
    return (int)json_get_int(json_get(g_hint_uses, "hint"), id, 0);
}

void ui_hint_record(const char *id) {
    hints_load();
    json_t *h = json_get(g_hint_uses, "hint");
    if (!json_is_obj(h)) {
        json_set(g_hint_uses, "hint", json_obj());
        h = json_get(g_hint_uses, "hint");
    }
    json_set_int(h, id, json_get_int(h, id, 0) + 1);
    char *s = json_dump(g_hint_uses, 0);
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
    char *key = tui_key_hint("shift+tab");
    char *k = fgw(TUI_TC_ACCENT, key);
    char *r = xasprintf("%s %s%sto change thinking effort%s\x1b[39m", k, tui_fg_seq(TH(), TUI_TC_DIM), tui_em_on(),
                        tui_em_off());
    free(k);
    free(key);
    return r;
}

/* ---------- the context gauge (styles/status/top.ts) ---------- */

static ai_effort_t effective_effort(const app_t *a) {
    return a->model && a->model->reasoning ? a->thinking : EFFORT_OFF;
}

static char *fmt_embedded_pct(double p) {
    return p > 0 && p < 1 ? xasprintf("%.1f%%", p) : xasprintf("%.0f%%", floor(p + 0.5));
}

static int embedded_min_width(const status_facts_t *f) {
    int w = 0;
    if (f->context.percent >= 0) {
        char *s = fmt_embedded_pct(f->context.percent);
        w = (int)strlen(s) + 2;
        free(s);
    }
    char *n = status_window_label(f);
    w += tui_visible_width(n) + 2;
    free(n);
    return w;
}

static char *repeat(const char *g, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) sb_append(&b, g);
    return sb_detach(&b);
}

static char *gauge_fill(int gap, const status_facts_t *f, const status_pen_t *pen, bool embed) {
    char ub[32], tb[32];
    const char *used = pen->accent ? tui_rgb_fg(TH(), pen->rgb, ub, sizeof ub) : tui_fg_seq(TH(), TUI_TC_BORDER_ACCENT);
    const char *H = sym("boxRound.horizontal");
    const char *mode = settings_str("statusLine.contextLine", "embedded");
    double pct = f->context.percent;
    if (str_eq(mode, "off") || (pct < 0 && f->context.window <= 0)) {
        char *r = repeat(H, gap);
        char *o = xasprintf("\x1b[49m%s%s\x1b[39m", used, r);
        free(r);
        return o;
    }
    double clamped = pct < 0 ? 0 : MIN(100.0, MAX(0.0, pct));
    char *plabel = xstrdup(""), *wlabel = xstrdup("");
    int pstart = -1, wstart = -1, scale = gap;
    bool overflow = pct > 100;
    if (embed && gap >= embedded_min_width(f)) {
        free(plabel), free(wlabel);
        plabel = pct < 0 ? xstrdup("") : fmt_embedded_pct(overflow ? pct : clamped);
        wlabel = status_window_label(f);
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
    if ((str_eq(mode, "annotated") || str_eq(mode, "embedded")) && f->auto_compact && gap >= 8) {
        if (f->threshold >= 0) {
#define CELL(p) MIN(scale - 1, MAX(0, (int)floor((p) / 100 * scale + 0.5)))
            thr_i = CELL(f->threshold);
            if (f->speculate_at >= 0) spec_i = CELL(f->speculate_at);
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
    uint32_t raw = pen->accent ? pen->rgb : tui_theme_rgb(TH(), TUI_TC_BORDER_ACCENT);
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

/* a segment's look and its id; frees the view */
static void push_view(strvec_t *texts, strvec_t *ids, const char *id, const status_pen_t *pen, status_view_t *v) {
    char *t = status_look(pen, v);
    status_view_free(v);
    if (*t) strvec_push_own(texts, t), strvec_push(ids, id);
    else free(t);
}

static void push_segments(strvec_t *texts, strvec_t *ids, const strvec_t *want, layout_t layout, const status_facts_t *f,
                          const status_settings_t *set, const status_pen_t *pen) {
    for (size_t i = 0; i < want->n; i++) {
        status_view_t v;
        if (layout == L_BAND && str_eq(want->v[i], "session_name")) continue; /* the working row carries it */
        if (status_segment(want->v[i], f, set, false, &v)) push_view(texts, ids, want->v[i], pen, &v);
    }
}

/* the path at `max` characters (owned) */
static char *path_look(const status_facts_t *f, status_settings_t *set, const status_pen_t *pen, int max) {
    status_view_t v;
    set->path_max = max;
    bool shows = status_segment("path", f, set, false, &v);
    set->path_max = -1;
    char *t = shows ? status_look(pen, &v) : NULL;
    if (shows) status_view_free(&v);
    return t;
}

static void unshift_badge(strvec_t *texts, strvec_t *ids, const char *id, const char *icon, size_t n, const status_pen_t *pen) {
    status_view_t v = {0};
    status_badge(&v, icon, n);
    sv_unshift(texts, status_look(pen, &v));
    sv_unshift(ids, xstrdup(id));
    status_view_free(&v);
}

static char *render_status(ui_t *u, int width, layout_t layout) {
    status_settings_t set;
    status_settings(&set);
    status_clock_sync(u, &set);
    status_facts_t facts;
    status_facts(u, &set, &facts);
    status_pen_t pen = status_pen(u, &facts, &set);
    bool plain = layout != L_BOX && layout != L_BAND;
    g_focus_render = u->focus_id != NULL;
    sepdef_t sd = get_sep(set.separator, plain);
    bool transparent_layout = layout == L_PLAIN_FULL || layout == L_PLAIN_LEFT;
    const char *bg = transparent_layout || settings_bool("statusLine.transparent", false) ? "\x1b[49m" : tui_bg_seq(TH(), TUI_TC_STATUS_LINE_BG);
    bool transparent = !strcmp(bg, "\x1b[49m");
    const char *fgt = tui_fg_seq(TH(), TUI_TC_TEXT), *sepc = tui_fg_seq(TH(), TUI_TC_STATUS_LINE_SEP);

    strvec_t left = {0}, right = {0}, lids = {0}, rids = {0};
    status_view_t draft = {0};
    if (layout != L_PLAIN_RIGHT && !status_shows(&set, "pi") && status_draft(&facts, &draft)) /* without the brand the draft's mode leads */
        push_view(&left, &lids, "draft", &pen, &draft);
    if (layout != L_PLAIN_RIGHT) push_segments(&left, &lids, &set.left, layout, &facts, &set, &pen);
    if (layout != L_PLAIN_LEFT) push_segments(&right, &rids, &set.right, layout, &facts, &set, &pen);
    bool has_ctx = false, has_non = false;
    for (size_t i = 0; i < lids.n; i++) is_ctx_seg(lids.v[i]) ? (has_ctx = true) : (has_non = true);
    for (size_t i = 0; i < rids.n; i++) is_ctx_seg(rids.v[i]) ? (has_ctx = true) : (has_non = true);
    bool embed = !plain && str_eq(settings_str("statusLine.contextLine", "embedded"), "embedded") && facts.context.window > 0 && has_ctx && has_non;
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
        if (jobs) unshift_badge(&right, &rids, "jobs", "icon.job", jobs, &pen);
        if (agents) unshift_badge(&right, &rids, "subagent-badge", "icon.agents", agents, &pen);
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
    int emb_w = embed ? embedded_min_width(&facts) : 0;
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
                char *rr = path_look(&facts, &set, &pen, nm);
                if (rr) {
                    int pw = tui_visible_width(rr);
                    for (int k = 0; k < 8; k++) {
                        int saved = cur - pw;
                        if (saved >= by) break;
                        int next = MAX(4, nm - (by - saved));
                        if (next >= nm) break;
                        nm = next;
                        char *adj = path_look(&facts, &set, &pen, nm);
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
            char *g = gauge_fill(gap, &facts, &pen, embed);
            res = xasprintf("%s%s%s", lg, g, rg);
            free(g);
        }
    }
    free(lg), free(rg);
    strvec_free(&left), strvec_free(&right), strvec_free(&lids), strvec_free(&rids);
    status_facts_free(&facts);
    status_settings_free(&set);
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

const strvec_t *ui_hook_statuses(void) { return &g_hook_texts; }

static void status_render(tui_component_t *c, int width, strvec_t *out) {
    ui_t *u = c->user;
    if (tui_native_rendering()) return; /* Tern draws omp's composer with its own bar: this one is the terminal's */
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
