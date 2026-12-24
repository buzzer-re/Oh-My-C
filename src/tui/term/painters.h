/* painters.h - what the terminal painters and widgets share: strings that live as long as one paint call, the text
 * helpers of omp's text/width.ts and the pieces one painter lends another. Not for components: they use paint.h.
 */
#ifndef OMC_TUI_TERM_PAINTERS_H
#define OMC_TUI_TERM_PAINTERS_H

#include "tui/ansi.h"
#include "tui/paint.h"
#include "tui/symbols.h"

#define PT_ELLIPSIS "\xe2\x80\xa6"

/* registers every built-in painter and widget (painters/index.ts); paint.c calls it before the first lookup */
void tui_term_painters(void);
tui_painter_fn pt_kind_painter(const char *kind); /* what is registered for a kind, NULL: nothing */

/* ---------- strings of one paint call ---------- */

/* Takes an owned string; it is freed when the painter returns. Everything below returns such strings. */
const char *pt_keep(tui_paint_t *cx, char *owned);
const char *pt_fmt(tui_paint_t *cx, const char *fmt, ...) PRINTF_LIKE(2, 3);
const char *pt_style(tui_paint_t *cx, const char *tokens, const char *s);
const char *pt_fg(tui_paint_t *cx, tui_tc_t slot, const char *s);
const char *pt_bg(tui_paint_t *cx, tui_tc_t slot, const char *s);
/* a TSP text value (a string, or spans of {t, s}) with its styles; "" for anything else */
const char *pt_text(tui_paint_t *cx, const json_t *text);
const char *pt_plain(tui_paint_t *cx, const json_t *text); /* the same without styles */
/* cut to `width` cells with an ellipsis ("" cuts without one) */
const char *pt_cut(tui_paint_t *cx, const char *s, int width, const char *ellipsis);
const char *pt_cut_start(tui_paint_t *cx, const char *s, int width);
const char *pt_cut_middle(tui_paint_t *cx, const char *s, int width);
/* padded, or cut without an ellipsis, to exactly `width` cells */
const char *pt_pad(tui_paint_t *cx, const char *s, int width);
const char *pt_repeat(tui_paint_t *cx, const char *s, int n);
const char *pt_spaces(tui_paint_t *cx, int n);
const char *pt_tabs(tui_paint_t *cx, const char *s);
const char *pt_one_line(tui_paint_t *cx, const char *s); /* flattenLine: line breaks and space runs to one space, trimmed */
/* word wrap; nothing for width <= 0 */
void pt_wrap(const char *s, int width, strvec_t *out);
/* sanitizeText: valid UTF-8 without escape sequences and control characters other than tab and newline (owned) */
char *pt_sanitize(const char *s);
/* the bytes of the character cell cluster at `s`: a code point with the marks, joiners and modifiers drawn with it */
size_t pt_cluster(const char *s, size_t n);
/* offsets on the wire count UTF-16 code units; clamped into the text */
size_t pt_byte_at(const char *s, int64_t utf16);
int64_t pt_utf16_at(const char *s, size_t byte);

/* ---------- widgets ---------- */

/* what the terminal remembers of a node between events (widgets.ts nodeState); -1 and NULL: nothing */
typedef struct {
    int focus;                              /* buttons: the child under the keyboard */
    int scroll;                             /* editor: first row of a windowed field */
    int option_hover;                       /* prefs: option under the pointer in an open editor */
    char *hover, *tab_hover;                /* item under the pointer */
    char *drag_from, *drag_to;              /* prefs: a member of an ordered list being dragged */
    struct pt_field *field;                 /* editor, input (widgets/editor.c) */
} pt_state_t;
pt_state_t *pt_state(tui_node_t *n);
/* sets a name of the state; the node is painted again when it changed */
void pt_state_set(tui_node_t *n, char **slot, const char *value);
void pt_state_set_int(tui_node_t *n, int *slot, int value);

/* bubbles `ev` from `n`, its key filled in unless it has one */
void pt_emit(tui_node_t *n, tui_event_t ev);
typedef enum { PT_PRESS, PT_RELEASE, PT_DRAG, PT_MOVE, PT_WHEEL_UP, PT_WHEEL_DOWN } pt_mouse_kind_t;
typedef struct {
    pt_mouse_kind_t kind;
    int button; /* 0 left, 1 middle, 2 right */
} pt_mouse_t;
pt_mouse_t pt_mouse(const tui_key_t *k); /* an SGR mouse report */

/* ---------- props ---------- */

/* the string prop `key` of a node, NULL when it is no string */
const char *pt_str(const tui_node_t *n, const char *key);
const json_t *pt_prop(const tui_node_t *n, const char *key);
bool pt_flag(const tui_node_t *n, const char *key); /* `true` */
const json_t *pt_term(const tui_node_t *n, const char *key); /* a fact of the `term` prop */

/* ---------- pieces ---------- */

void pt_row(tui_block_t *out, const char *s);  /* one row (copied) */
void pt_line(tui_paint_t *cx, tui_block_t *out, const char *s); /* lineBlock: one row cut to the width; "" draws nothing */
int pt_space_rows(const char *space);          /* blank rows of a spacing step */
const char *pt_box(const char *part);          /* the theme's box glyphs: "topLeft", "horizontal", "teeLeft", ... */

#endif
