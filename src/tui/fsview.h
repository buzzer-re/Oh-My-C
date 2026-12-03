/* fsview.h - the fullscreen transcript's pointer and search (ports of omp packages/tui/src/term/transcript-pointer.ts,
 * transcript-search.ts and transcript-cells.ts): drag selection (double-click a word, triple-click a line), copy on
 * release, keyboard selection motions, scrollbar dragging and clicks, the indicator click, wheel scrolling, and the
 * Alt+/ find bar. The renderer (render.c fs_paint) owns the window and calls in every frame. */
#ifndef OMC_TUI_FSVIEW_H
#define OMC_TUI_FSVIEW_H

#include "core/core.h"
#include "tui/keys.h"

typedef struct tui_fsview tui_fsview_t;

typedef struct {
    void (*scroll)(void *ud, int delta);   /* rows, negative up */
    void (*scroll_to)(void *ud, int top);  /* the window's first row */
    void (*copy)(void *ud, const char *text);
    void (*render)(void *ud);              /* request a frame */
    int (*add_timer)(void *ud, int ms, void (*fn)(void *), void *arg); /* repeating; id */
    void (*remove_timer)(void *ud, int id);
    int (*wheel_lines)(void *ud, int direction); /* TranscriptWheel.lines */
    bool (*copy_on_select)(void *ud);
    void *ud;
} tui_fsview_host_t;

tui_fsview_t *fsv_new(const tui_fsview_host_t *host);
void fsv_free(tui_fsview_t *v);

/* the window of this frame: `doc` holds the transcript rows [0, total) (borrowed until the next frame), the window
 * starts at row `top` with `rows` rows of which `content` show document rows, `width` cells wide (the scrollbar lane
 * right of it when `scrollbar`); `anchored`: the window does not follow the tail */
void fsv_window(tui_fsview_t *v, const strvec_t *doc, int total, int top, int rows, int content, int width, bool scrollbar,
                bool anchored);
/* the selection over the window rows and the scrollbar lane (`window`: `rows` rows) */
void fsv_paint(tui_fsview_t *v, strvec_t *window);
void fsv_reset(tui_fsview_t *v);
/* focus or mouse reporting lost: no drag waits for a release */
bool fsv_blur(tui_fsview_t *v);
/* an SGR mouse report on screen row `row` (0-based); `available`: the transcript owns the pointer (no overlay, no
 * search). true when consumed */
bool fsv_mouse(tui_fsview_t *v, int button, int col, int row, bool release, bool available);
bool fsv_copy(tui_fsview_t *v); /* app.transcript.copySelection */
enum { FSV_LEFT, FSV_RIGHT, FSV_UP, FSV_DOWN, FSV_LINE_START, FSV_LINE_END, FSV_CLEAR };
bool fsv_adjust(tui_fsview_t *v, int motion); /* app.transcript.select* */

/* ---------- search ---------- */
bool fsv_search_open(const tui_fsview_t *v);
/* open the find bar (the window's anchor saved: -1 follows the tail) */
void fsv_search_begin(tui_fsview_t *v, int saved_top);
/* a key or mouse report while the bar is open; *top receives the anchor to restore (cancel) or keep (accept) when the
 * bar closes. Returns 0 not handled, 1 handled, 2 closed */
int fsv_search_key(tui_fsview_t *v, const tui_key_t *k, int *top);
/* this frame's anchor (-1 tail) for the current result, given the window's anchor `top` and its `room` rows */
int fsv_search_reveal(tui_fsview_t *v, const strvec_t *doc, int total, int top, int room);
/* row `r` of the document with the matches marked (owned) */
char *fsv_search_highlight(tui_fsview_t *v, int r, const char *raw);
/* the bar replacing the dock: owned text with TUI_CURSOR_MARKER at the field's caret */
char *fsv_search_bar(tui_fsview_t *v, int width, int row);
void fsv_search_browse(tui_fsview_t *v);

#endif
