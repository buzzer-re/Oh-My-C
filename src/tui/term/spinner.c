/* spinner.c - `spinner`: a frame picked from the terminal clock at the spinner cadence, then its label; a still cadence (0)
 * draws the first frame (port of omp packages/tui/src/term/painters/spinner.ts). */
#include "tui/term/kinds.h"

/* `orbit` is a ring with a dot circling it natively; here an arc travelling around the cell */
static const struct {
    const char *name;
    int count;
    const char *frames[8];
} STYLES[] = {
    {"braille", 8, {"\xe2\xa3\xbe", "\xe2\xa3\xbd", "\xe2\xa3\xbb", "\xe2\xa2\xbf", "\xe2\xa1\xbf", "\xe2\xa3\x9f", "\xe2\xa3\xaf", "\xe2\xa3\xb7"}},
    {"starburst", 6, {"\xe2\x9c\xb6", "\xe2\x9c\xb8", "\xe2\x9c\xb9", "\xe2\x9c\xba", "\xe2\x9c\xb9", "\xe2\x9c\xb8"}},
    {"orbit", 6, {"\xe2\x97\x9c", "\xe2\x97\xa0", "\xe2\x97\x9d", "\xe2\x97\x9e", "\xe2\x97\xa1", "\xe2\x97\x9f"}},
};

/* Still spinners show frame 0 without reading the clock, so they never ask for animation ticks. */
static int spinner_index(tui_paint_t *cx, int count) {
    int interval = tui_paint_spinner_interval(cx);
    return interval <= 0 || count <= 0 ? 0 : (int)(tui_paint_now(cx, false) / interval % count);
}

/* the theme's status frames */
static const char *const *status_frames(tui_paint_t *cx, int *count) {
    const tui_theme_t *th = tui_paint_theme(cx);
    const char *const *frames;
    *count = th->spinner_custom ? th->nspinner : (int)tui_sym_spinner("status", &frames);
    return th->spinner_custom ? (const char *const *)th->spinner : frames;
}

const char *pt_spinner_frame(tui_paint_t *cx, const char *style) {
    for (size_t i = 0; style && i < ARRAY_LEN(STYLES); i++)
        if (!strcmp(style, STYLES[i].name)) return STYLES[i].frames[spinner_index(cx, STYLES[i].count)];
    int count;
    const char *const *frames = status_frames(cx, &count);
    return count ? frames[spinner_index(cx, count)] : "";
}

const char *pt_spinner_still(tui_paint_t *cx) {
    int count;
    const char *const *frames = status_frames(cx, &count);
    return count ? frames[0] : "";
}

static void paint_spinner(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *tone = pt_str(n, "tone"), *label = pt_text(cx, pt_prop(n, "label"));
    const char *frame = pt_style(cx, tone ? tone : "accent", pt_spinner_frame(cx, pt_str(n, "style")));
    pt_line(cx, out, *label ? pt_fmt(cx, "%s %s", frame, label) : frame);
}

void pt_spinner_init(void) { tui_painter_define("spinner", paint_spinner); }
