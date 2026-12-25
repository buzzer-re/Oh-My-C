/* look.c - a segment's look as styled text (port of LookPainter in omp ui/styles/status/status-line.ts; the pieces are
 * ui/status/look.ts). */
#include "ui/status/status.h"

#include "tui/color.h"
#include "tui/motion.h"

#include <math.h>

#define BRAND_FADE_MS 450

status_pen_t status_pen(ui_t *u, const status_facts_t *f, const status_settings_t *s) {
    status_pen_t pen = {.u = u, .turn_started = f->turn_started, .awaiting_answer = f->awaiting_answer};
    pen.accent = s->session_accent && f->session_name;
    if (pen.accent) pen.rgb = tui_session_accent(f->session_name, TH());
    return pen;
}

/* ---------- the brand ---------- */

static struct {
    bool working;
    uint32_t from, to;
    int64_t start; /* 0: no fade */
    int timer;
} g_fade;

static uint32_t mix_rgb(uint32_t a, uint32_t b, double t) {
    int r = (int)floor(((a >> 16) & 255) + ((((b >> 16) & 255) - (double)((a >> 16) & 255)) * t) + 0.5);
    int g = (int)floor(((a >> 8) & 255) + ((((b >> 8) & 255) - (double)((a >> 8) & 255)) * t) + 0.5);
    int bl = (int)floor((a & 255) + (((b & 255) - (double)(a & 255)) * t) + 0.5);
    return (uint32_t)(r << 16 | g << 8 | bl);
}

static uint32_t brand_sample(uint32_t settled, int64_t now) {
    if (!g_fade.start) return settled;
    double t = (double)(now - g_fade.start) / BRAND_FADE_MS;
    if (t >= 1) {
        g_fade.start = 0;
        return settled;
    }
    double e = t < 0.5 ? 4 * t * t * t : 1 - pow(-2 * t + 2, 3) / 2;
    return mix_rgb(g_fade.from, g_fade.to, e);
}

static void fade_tick(void *ud) {
    ui_t *u = ud;
    if (!g_fade.start || mono_ms() - g_fade.start >= BRAND_FADE_MS) {
        if (g_fade.timer) tui_remove_timer(u->tui, g_fade.timer);
        g_fade.timer = 0;
    }
    tui_request_render(u->tui);
}

/* the brand's color eases across a working-state edge */
static uint32_t brand_rgb(const status_pen_t *pen) {
    bool working = pen->turn_started != 0;
    uint32_t idle = tui_theme_rgb(TH(), TUI_TC_DIM);
    uint32_t work = pen->accent ? pen->rgb : tui_theme_rgb(TH(), TUI_TC_ACCENT);
    int64_t now = mono_ms();
    if (working != g_fade.working) {
        uint32_t prev = g_fade.working ? work : idle;
        g_fade.from = brand_sample(prev, now);
        g_fade.to = working ? work : idle;
        /* with decorative motion off the brand snaps to its settled color; otherwise it eases over */
        g_fade.start = tui_motion_effects_enabled() ? now : 0;
        g_fade.working = working;
        if (g_fade.start && !g_fade.timer && pen->u && pen->u->tui) g_fade.timer = tui_add_timer(pen->u->tui, 40, true, fade_tick, pen->u);
    }
    return brand_sample(working ? work : idle, now);
}

/* the `omp` glyph while idle; while a turn runs a spinner frame, a question mark while an answer is awaited, and its timer */
static void brand(sb_t *b, const status_pen_t *pen) {
    char seq[32];
    sb_append(b, tui_rgb_fg(TH(), brand_rgb(pen), seq, sizeof seq));
    if (pen->turn_started) {
        const char *const *frames;
        size_t nf = tui_sym_spinner("activity", &frames);
        const char *fr = nf ? frames[tui_shared_spinner_frame((int)nf)] : "";
        if (pen->awaiting_answer) fr = *tui_sym("cmd.question") ? tui_sym("cmd.question") : "?";
        long long s = MAX(0, mono_ms() - pen->turn_started) / 1000;
        if (s < 60) sb_appendf(b, "%s %llds", fr, s);
        else if (s < 3600) sb_appendf(b, "%s %lldm", fr, s / 60);
        else sb_appendf(b, "%s %lldh", fr, MIN(99, s / 3600));
    } else {
        sb_append(b, tui_sym("icon.omp"));
    }
    sb_append(b, "\x1b[39m");
}

/* ---------- pieces ---------- */

typedef struct {
    sb_t b;
    const status_pen_t *pen;
    const char *base, *open; /* the segment's color; the run being written, NULL: none */
} ink_t;

static void ink_close(ink_t *k) {
    if (!k->open) return;
    sb_append(&k->b, "\x1b[39m");
    if (str_ends(k->open, " faint")) sb_append(&k->b, "\x1b[22m");
    k->open = NULL;
}

static void ink_color(ink_t *k, const char *s) {
    char name[48], seq[32];
    size_t n = strcspn(s, " ");
    snprintf(name, sizeof name, "%.*s", (int)n, s);
    if (s[n]) sb_append(&k->b, "\x1b[2m");
    if (!strcmp(name, "sessionAccent")) {
        sb_append(&k->b, tui_rgb_fg(TH(), k->pen->rgb, seq, sizeof seq));
        return;
    }
    int slot = tui_theme_slot_from_name(name);
    if (slot >= 0) sb_append(&k->b, tui_fg_seq(TH(), (tui_tc_t)slot));
}

/* `s`: a style token or NULL; text of the run's style continues it unless `apart` */
static void ink(ink_t *k, const char *s, const char *t, size_t len, bool apart) {
    if (!len) return;
    if (s && k->base && !strcmp(s, k->base)) s = NULL;
    if (k->open && (!s || apart || strcmp(s, k->open))) ink_close(k);
    if (s && !k->open) ink_color(k, s), k->open = s;
    sb_appendn(&k->b, t, len);
}

char *status_look(const status_pen_t *pen, const status_view_t *v) {
    ink_t k = {.b = SB_INIT, .pen = pen, .base = v->base};
    if (v->base) ink_color(&k, v->base);
    for (size_t i = 0; i < v->pieces.n; i++) {
        const status_piece_t *p = &v->pieces.v[i];
        if (p->kind == STATUS_BRAND) {
            ink_close(&k);
            brand(&k.b, pen);
            continue;
        }
        if (p->kind == STATUS_TEXT) {
            ink(&k, p->s, p->t, strlen(p->t), p->own_run);
            continue;
        }
        const char *glyph = tui_sym(p->icon);
        size_t n = p->lead ? strcspn(glyph, " ") : strlen(glyph);
        if (!*glyph) {
            if (p->t) ink(&k, p->s, p->t, strlen(p->t), p->own_run);
            continue;
        }
        const char *space = p->bare ? NULL : p->s;
        if (p->space == STATUS_BEFORE) ink(&k, space, " ", 1, p->own_run);
        ink(&k, p->s, glyph, n, p->own_run && p->space != STATUS_BEFORE);
        if (p->space == STATUS_AFTER) ink(&k, space, " ", 1, false);
    }
    ink_close(&k);
    if (v->base) sb_append(&k.b, "\x1b[39m");
    return sb_detach(&k.b);
}
