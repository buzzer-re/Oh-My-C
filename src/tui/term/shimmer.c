/* shimmer.c - `shimmer`: text lit by a band of light on the terminal clock (port of omp packages/tui/src/term/painters/
 * shimmer.ts and text/shimmer.ts). `classic` sweeps the band left to right, 20 cells a second, entering and leaving through
 * a margin; `kitt` bounces a scanner head with a fading trail. Each character falls in one of three tiers by the light
 * over it; the palette's theme keys color them (default dim, muted, accent), the high tier bold. */
#include "tui/term/kinds.h"

#include <math.h>

#define SPEED 20.0  /* cells per second, whatever the text's length */
#define PADDING 10  /* cells the classic band travels beyond each end of the text */
#define BAND 6.0    /* half-width of its cosine profile */
#define HEAD 0.6    /* half-width of the scanner's head */
#define TRAIL 7.0   /* the length of its trail */
#define HIGH 0.65   /* intensity from which a character is high, else mid */
#define MID 0.22

enum { TIER_LOW, TIER_MID, TIER_HIGH, TIERS };

static double classic(int index, double position) {
    double distance = fabs(index + PADDING - position);
    return distance >= BAND ? 0 : 0.5 * (1 + cos(M_PI * distance / BAND));
}

static double kitt(int index, double head, bool right) {
    double delta = index - head;
    if (fabs(delta) <= HEAD) return 1;
    double behind = right ? -delta : delta; /* only cells behind the head trail light */
    if (behind <= HEAD) return 0;
    double t = (behind - HEAD) / TRAIL;
    return t >= 1 ? 0 : (1 - t) * (1 - t);
}

static const char *shimmer_text(tui_paint_t *cx, const char *text, const char *mode, const char *const colors[TIERS]) {
    char *plain = tui_strip_ansi(text);
    size_t n = strlen(plain);
    int total = 0;
    for (size_t i = 0; i < n; i += pt_cluster(plain + i, n - i)) total++;
    double travel = (double)tui_paint_now(cx, true) / 1000 * SPEED, head = 0;
    bool scan = str_eq(mode, "kitt"), right = true;
    int range = total - 1;
    if (scan && range > 0) {
        double sweep = fmod(travel, 2.0 * range);
        right = sweep < range;
        head = right ? sweep : 2.0 * range - sweep;
    }
    sb_t out = SB_INIT, run = SB_INIT;
    int tier = -1, index = 0;
    for (size_t i = 0; i <= n; index++) {
        double lit = i == n ? 0 : scan ? kitt(index, head, right) : classic(index, fmod(travel, total + PADDING * 2));
        int next = lit >= HIGH ? TIER_HIGH : lit >= MID ? TIER_MID : TIER_LOW;
        if (run.len && (i == n || next != tier)) {
            /* the colors first, the bold around them */
            char *c = tui_style(tui_paint_theme(cx), colors[tier], sb_cstr(&run));
            char *b = tier == TIER_HIGH ? tui_style(tui_paint_theme(cx), "strong", c) : NULL;
            sb_append(&out, b ? b : c);
            free(b);
            free(c);
            sb_clear(&run);
        }
        if (i == n) break;
        tier = next;
        size_t len = pt_cluster(plain + i, n - i);
        sb_appendn(&run, plain + i, len);
        i += len;
    }
    sb_free(&run);
    free(plain);
    return pt_keep(cx, sb_detach(&out));
}

/* a palette key the theme paints with a real color, else the tier's own */
static const char *tier_color(const json_t *palette, const char *key, const char *fallback) {
    const char *name = json_get_str(palette, key);
    int slot = name ? tui_theme_slot_from_name(name) : -1;
    return slot >= 0 && strcmp(tui_fg_seq(NULL, (tui_tc_t)slot), "\x1b[39m") ? name : fallback;
}

static void paint_shimmer(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *spans = pt_prop(n, "spans"), *text = spans ? spans : pt_prop(n, "text"), *palette = pt_prop(n, "palette");
    if (tui_paint_reduce_motion(cx)) {
        pt_line(cx, out, pt_text(cx, text));
        return;
    }
    const char *const colors[TIERS] = {tier_color(palette, "low", "dim"), tier_color(palette, "mid", "muted"),
                                       tier_color(palette, "high", "accent")};
    pt_line(cx, out, shimmer_text(cx, pt_plain(cx, text), pt_str(n, "mode"), colors));
}

void pt_shimmer_init(void) { tui_painter_define("shimmer", paint_shimmer); }
