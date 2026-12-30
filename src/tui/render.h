/*
 * render.h - component model, differential renderer and event loop (pi-tui design).
 *
 * Components render into an array of lines for a given width. The TUI concatenates the
 * root container's lines, composites overlays, and writes only the lines that changed
 * since the previous frame. Rendering is inline (no alternate screen): content taller
 * than the terminal scrolls into native scrollback; rows up there are never repainted.
 * A terminal resize is a coalesced transaction (omp tui.ts): once the size has been quiet
 * for 120 ms it settles, and `tui_set_resize_scrollback` picks how native history is
 * refreshed (rebuild: erase it and replay every row at the new width; append: write a
 * current-width copy below it; preserve: repaint the screen only).
 *
 * Every rendered line gets "\x1b[0m\x1b]8;;\x07" appended so styles never bleed. Lines
 * wider than the terminal are truncated. A focused component may emit TUI_CURSOR_MARKER
 * (see ansi.h) where the hardware cursor should be parked (for IME); the marker is
 * stripped before output.
 *
 * Threading: everything runs on the UI thread (the one calling tui_run) except
 * tui_request_render(), tui_post() and tui_stop(), which may be called from any thread.
 *
 * Typical use:
 *     tui_t *tui = tui_new(NULL);                    // stdin/stdout
 *     tui_editor_t *ed = tui_editor_new(); ...
 *     tui_container_add(tui_root(tui), &ed->base);
 *     tui_set_focus(tui, &ed->base);
 *     int code = tui_run(tui);                        // until tui_stop()
 *     tui_free(tui);
 */
#ifndef OMC_TUI_RENDER_H
#define OMC_TUI_RENDER_H

#include "core/core.h"
#include "tui/ansi.h"
#include "tui/host.h"
#include "tui/keys.h"
#include "tui/node.h"
#include "tui/term.h"
#include "tui/theme.h"

typedef struct tui tui_t;
typedef struct tui_component tui_component_t;

typedef struct {
    const char *name;
    /* Append owned lines (no '\n') for `width` columns to `out`. Required. */
    void (*render)(tui_component_t *c, int width, strvec_t *out);
    /* Handle a key while focused. Return true if consumed. Optional. */
    bool (*handle_key)(tui_component_t *c, const tui_key_t *k);
    /* Drop render caches (theme change, resize). Optional. */
    void (*invalidate)(tui_component_t *c);
    /* Free the component (including the struct itself). Optional (default: free(c)). */
    void (*destroy)(tui_component_t *c);
} tui_component_vt;

struct tui_component {
    const tui_component_vt *vt;
    tui_t *tui;    /* set by tui_set_focus / when attached through containers with a tui */
    bool focused;  /* maintained by tui_set_focus */
    bool hidden;   /* hidden components render nothing */
    void *user;    /* free for application use */
    bool wants_mouse; /* receives SGR mouse reports (TUI_KEY_MOUSE) while it is the top overlay */
    tui_node_t *node; /* the canvas it is mounted as (borrowed); NULL while another component draws it */
    /* Optional: a number for the rows it keeps for `width`, 0 when it has to render them again. A mounted component is
     * not rendered while the number stays the same; one without it is rendered every frame. */
    uint64_t (*version)(tui_component_t *c, int width);
    /* Optional: the component as a node (an owned reference) instead of rows. Both renderers draw it: the terminal with the
     * painter of its role or kind (paint.h), Tern itself. Called again whenever `version` does not hold (the number then
     * stands for the description, at any width) and folded into the node it has (tui_node_patch). NULL: not described now,
     * the rows of `render` stand. Handlers may use the component: its node goes with it. */
    tui_node_t *(*describe)(tui_component_t *c);
    /* Optional: the node below its own that has the keys while the component does (a composer's `editor`), borrowed; NULL: its
     * own. Asked again after every description. */
    tui_node_t *(*focus_node)(tui_component_t *c);
    /* Optional: natively it rises over the composer in a box of its own with this name (static), as it can stand there together
     * with the dialogs; NULL: in theirs. */
    const char *box;
    /* Optional, in cells: the rows a component of the dock may take, before it is drawn. INT_MAX first; when the dock then outgrows
     * the terminal, what the rest of it leaves, and the component is drawn again if it returns true (omp's `fittable`). */
    bool (*fit)(tui_component_t *c, int rows);
};

void tui_component_init(tui_component_t *c, const tui_component_vt *vt);
void tui_component_render(tui_component_t *c, int width, strvec_t *out);
bool tui_component_handle_key(tui_component_t *c, const tui_key_t *k);
void tui_component_invalidate(tui_component_t *c);
void tui_component_destroy(tui_component_t *c);
/* The rows from the top of a described component that its painter said can no longer change (tui_block_t.stable), as it was
 * last drawn; 0 when it draws rows or was not drawn. */
int tui_component_stable(const tui_component_t *c);
/* Ask the owning TUI (if any) to re-render. */
void tui_component_request_render(tui_component_t *c);

/* ---------- container (vertical stack; owns its children) ---------- */
typedef struct {
    tui_component_t base;
    VEC(tui_component_t *) children;
} tui_container_t;

tui_container_t *tui_container_new(void);
void tui_container_init(tui_container_t *c); /* for embedding in derived components */
void tui_container_add(tui_container_t *c, tui_component_t *child);
void tui_container_insert(tui_container_t *c, size_t index, tui_component_t *child);
/* Remove without destroying; returns false if not a child. */
bool tui_container_remove(tui_container_t *c, tui_component_t *child);
void tui_container_clear(tui_container_t *c); /* destroys children */
size_t tui_container_count(const tui_container_t *c);
void tui_container_render_children(tui_container_t *c, int width, strvec_t *out);
void tui_container_destroy_children(tui_container_t *c);

/* ---------- overlays ---------- */
typedef enum { TUI_ANCHOR_BOTTOM, TUI_ANCHOR_CENTER, TUI_ANCHOR_TOP } tui_anchor_t;

typedef struct {
    tui_anchor_t anchor;
    int width;          /* columns; 0 = full width; negative = percent of terminal (e.g. -60) */
    int max_height;     /* rows; 0 = terminal height */
    int margin_x;       /* left/right margin when width==0 */
    int offset_y;       /* rows from the anchored edge */
} tui_overlay_opts_t;

/* blockUnderlyingFocus for a shown overlay: a component under it that asks for the keys (an ask, an approval) gets
 * them when the overlay closes, not while it hides that component */
void tui_overlay_block_under(tui_t *t, tui_component_t *c);
/* Show `c` over the viewport and give it focus; the previous focus is restored on hide.
 * The TUI does not take ownership. */
void tui_overlay_show(tui_t *t, tui_component_t *c, const tui_overlay_opts_t *opts);
/* Natively a component that describes itself is in the layer as it says: a `picker`, or an `overlay` with its role, size, anchor and
 * (a page) `page`. `opts` place only what draws rows. */
void tui_overlay_hide(tui_t *t, tui_component_t *c);
/* anchor overlay `c` against the full terminal height (content shorter than the screen is padded first), like
 * omp's overlays over a short transcript */
void tui_overlay_fill_screen(tui_t *t, tui_component_t *c);
/* A key as an overlay without nodes gets it: the global hook, then the top component. For a described one, whose node would else
 * hand it to the widget of its kind first (ov_handle in ui/overlays/common.h). */
bool tui_component_key(tui_t *t, const tui_key_t *k);
bool tui_overlay_visible(const tui_t *t); /* an overlay has the keys */
/* Overlay `c` stands beside the session in a Tern terminal (docked prefs), which stays usable: another component that takes the focus
 * gets the keys while `c` stays open. */
void tui_overlay_aside(tui_t *t, tui_component_t *c);
bool tui_overlay_modal(const tui_t *t); /* one is open that keeps the keys */
/* `c` is going away: an overlay that would hand it the keys on closing hands none (omp: a disposed previous falls
 * back to the home node) */
void tui_focus_forget(tui_t *t, tui_component_t *c);

/* ---------- TUI ---------- */
/* `term` NULL => stdin/stdout. The TUI owns the terminal. */
tui_t *tui_new(tui_term_t *term);
void tui_free(tui_t *t); /* restores terminal, destroys root tree */
tui_term_t *tui_term(tui_t *t);
/* frame row shown on 1-based screen row `screen_row` (mouse reports), or -1 outside the frame */
int tui_frame_row_at(tui_t *t, int screen_row);
tui_container_t *tui_root(tui_t *t);
/* The UI as nodes. Every frame the components are mounted as canvas nodes: the root's children up to and including the
 * transcript in `main` (the transcript's one node per block, settled once final), those after it in `dock`, the overlays
 * in `layer`, each the only child of an `overlay` node. The frame is drawn from these nodes. */
tui_surface_t *tui_surface(tui_t *t);
/* Names the transcript, a child of the root: its children are mounted one by one instead of as one block. `lay` appends
 * the rows of `child` (none when it draws nothing) below what the frame has, with the separators, holds and marks that
 * belong to them; `child` NULL starts a frame. */
typedef void (*tui_lay_fn)(tui_container_t *c, tui_component_t *child, const strvec_t *rows, strvec_t *out);
void tui_set_transcript(tui_t *t, tui_container_t *c, tui_lay_fn lay);
/* Which of its blocks are one compact row: natively a run of two or more stands in one gapless `col`, role `omp.compact`
 * (what `lay` does with its separators in cells). */
void tui_set_transcript_compact(tui_t *t, bool (*compact)(tui_component_t *c));
/* Where a Tern terminal shows what stands after the transcript (omp ui/shell/dock.ts NATIVE_DOCK and NATIVE_TAIL) */
typedef enum {
    TUI_SLOT_NONE,     /* nowhere: something else shows it there */
    TUI_SLOT_TAIL,     /* at the end of `main`, below the last block */
    TUI_SLOT_DOCK,
    TUI_SLOT_COMPOSER, /* in the dock's last node, `col {transition: "layout"}`; it stays while a dialog hides it in cells */
} tui_slot_at_t;
typedef struct {
    tui_component_t *comp;
    tui_slot_at_t at;
} tui_slot_t;
/* The native order of the root's children after the transcript (copied); in cells they stack as they were added. One that shows
 * nothing has no node. Those no slot names are dialogs in the composer's place: natively they rise over it (`omp.dock.dialog`, one for
 * each tui_component_t.box: an ask, an approval and a dialog can stand there together, and each moves on its own key), and one
 * that is a sheet (tui_component_floats()) stands over the pane instead. */
void tui_set_native_slots(tui_t *t, const tui_slot_t *slots, size_t n);
/* natively: the mounted component is a sheet over the pane, and nothing where it stands */
bool tui_component_floats(const tui_component_t *c);
/* what `describe` returns when nothing shows now: no rows, and no node in a native slot */
tui_node_t *tui_describe_nothing(void);
/* Lets a Tern terminal draw the UI (host.h); call before tui_start(). Without it no byte of the protocol is ever written.
 * While the UI is native nothing is painted: tui.screen's fullscreen mode, scrollback, tui_alt_screen()'s screen switch,
 * resize replays and the paint listener do nothing, and overlays and pages are nodes of the `layer` region. */
void tui_set_host(tui_t *t, const tui_host_opts_t *opts);
/* the resumed session is drawn: a held first frame may go out (tui_host_opts_t.hold_first_frame) */
void tui_release_first_frame(tui_t *t);
/* the transcript shows another session from the next frame on (omp Host.renew): Tern starts at its end */
void tui_renew(tui_t *t);
/* the transcript was cut short enough to fit (omp Host.restoreEvicted): Tern gets the blocks it evicted again */
void tui_restore_evicted(tui_t *t);
/* `to` replaces the component `from` in the place it has on the surface: its description is diffed against what `from` showed */
void tui_component_take_place(tui_component_t *to, tui_component_t *from);
/* Hand the terminal to another program and take it back (an external editor): the surface or page closes, the terminal is
 * restored, and everything is drawn again afterwards. */
void tui_handoff(tui_t *t);
void tui_take_back(tui_t *t);
/* the frame row a component being rendered starts at: its `out` holds its own rows only */
size_t tui_frame_base(const tui_t *t);

void tui_set_focus(tui_t *t, tui_component_t *c);
tui_component_t *tui_focus(tui_t *t);
void tui_attach(tui_t *t, tui_component_t *c); /* set c->tui without focusing */

/* Global key hook, called before the focused component. Return true to consume. */
typedef bool (*tui_key_hook_fn)(tui_t *t, const tui_key_t *k, void *ud);
void tui_set_key_hook(tui_t *t, tui_key_hook_fn fn, void *ud);
/* the terminal's responses nothing here asked for: `fn` returns whether it took one */
void tui_set_response_hook(tui_t *t, bool (*fn)(const char *seq, size_t n));
/* Signal hook for SIGINT/SIGTERM/SIGHUP/SIGQUIT received while running. Return true if
 * handled; otherwise the loop stops with exit code 128+sig. */
typedef bool (*tui_signal_hook_fn)(tui_t *t, int sig, void *ud);
void tui_set_signal_hook(tui_t *t, tui_signal_hook_fn fn, void *ud);

void tui_set_show_hardware_cursor(tui_t *t, bool show);
bool tui_has_rendered(const tui_t *t); /* a frame was painted */
void tui_set_min_render_interval(tui_t *t, int ms); /* throttle, default 33 (omp: 30 fps) */

/* How a settled resize refreshes native scrollback (omp ResizeScrollbackMode, setting tui.resizeScrollback).
 * The TUI starts in PI_TUI_RESIZE_SCROLLBACK's mode, else preserve; the coding agent applies the setting
 * (default rebuild). */
typedef enum { TUI_RESIZE_PRESERVE, TUI_RESIZE_REBUILD, TUI_RESIZE_APPEND } tui_resize_scrollback_t;
void tui_set_resize_scrollback(tui_t *t, tui_resize_scrollback_t mode);
tui_resize_scrollback_t tui_resize_scrollback(const tui_t *t);
/* "append" / "rebuild" / "preserve" -> mode; anything else -> `dflt` */
tui_resize_scrollback_t tui_resize_scrollback_parse(const char *s, tui_resize_scrollback_t dflt);
/* The terminal's size changed (SIGWINCH does this; tests call it after tui_term_set_size): start or extend
 * the resize burst. In tmux (rebuild mode) and Warp paints wait in place for the settle; elsewhere the
 * burst borrows the alternate screen and paints the frame's tail there until it settles. */
void tui_handle_resize(tui_t *t);

/* Thread-safe. Coalesced and throttled (min interval). The _full variant clears screen and
 * scrollback and repaints everything. */
void tui_request_render(tui_t *t);
void tui_request_full_render(tui_t *t);
/* Thread-safe: run fn(ud) on the UI thread at the next loop iteration. */
void tui_post(tui_t *t, void (*fn)(void *ud), void *ud);
/* Thread-safe: make tui_run return `code`. */
void tui_stop(tui_t *t, int code);

/* Timers (UI thread only). Returns id > 0. Repeating timers re-arm every interval_ms. */
int tui_add_timer(tui_t *t, int interval_ms, bool repeat, void (*fn)(void *ud), void *ud);
/* A repeating timer on the shared spinner clock: each tick lands on the next boundary of `period()` (NULL: the spinner period,
 * or once a second for a static spinner's dynamic label), so N spinners cost one frame per period and a setting change
 * applies from the next tick. */
int tui_add_clock_timer(tui_t *t, int (*period)(void), void (*fn)(void *ud), void *ud);
void tui_remove_timer(tui_t *t, int id);

/* Start terminal (raw mode, protocols) without running the loop. tui_run calls it. */
void tui_start(tui_t *t);
/* Stop terminal: move cursor below content, restore modes. tui_free calls it. */
void tui_shutdown(tui_t *t);
/* Run the event loop until tui_stop. Returns the stop code. */
int tui_run(tui_t *t);
/* One loop iteration with timeout_ms (-1 = block). Returns false once stopped. */
bool tui_run_once(tui_t *t, int timeout_ms);
/* Render immediately (UI thread). */
void tui_render_now(tui_t *t);
/* Called by a component while it renders: frame rows from `row` on (absolute, i.e. the output's
 * length when the component starts) may still change, so they are kept out of native scrollback.
 * When they would scroll off the screen they are clipped instead (the screen shows the frame's tail)
 * and written to scrollback once no hold covers them. omp: unfinalized transcript blocks never retire
 * into history. */
void tui_hold_history(tui_t *t, size_t row);
/* the lowest row a component held in the frame being rendered (INT_MAX: none; for tests) */
int tui_history_hold(const tui_t *t);
/* frame rows [0, n) of the last paint that are in native scrollback (immutable history; 0 on the alternate screen) */
int tui_committed_rows(const tui_t *t);
/* Called while rendering: frame rows from `row` on (absolute) are the dock under the transcript (composer chrome). */
void tui_mark_dock(tui_t *t, size_t row);
/* Called while rendering: a transcript block (`key`: the same pointer every frame, also while it draws no rows) starts
 * at frame row `row`. Rows in native scrollback are kept by block, like omp's history ledger: a block wholly in
 * scrollback that changes leaves scrollback alone and only moves the rows after it; a change to the rows of the
 * block scrollback ends in that are already there, or a block inserted or removed above them, replays the history
 * (screen and scrollback rewritten). Without marks the renderer follows the rows on screen. */
void tui_mark_block(tui_t *t, size_t row, const void *key);
/* screen rows above the last frame's dock: what a live transcript block can show (0: unknown) */
int tui_screen_rows_above_dock(const tui_t *t);
/* tui.screen: fullscreen: the alternate screen for the session, the dock (tui_mark_dock) pinned to the bottom and the
 * transcript in a window above it with a scrollbar (`scrollbar`) or a `↓ N lines below` row; on exit the last frame
 * is written to the normal screen unless `exit_transcript` is off */
void tui_set_fullscreen(tui_t *t, bool on, bool scrollbar, bool exit_transcript);
bool tui_fullscreen(const tui_t *t);
/* host.ts `clear`: the first inline frame erases the screen and scrollback in its own write (\e[H\e[2J\e[3J) and paints
 * from the top row; a fullscreen session (alternate screen) never clears */
void tui_set_clear_on_start(tui_t *t, bool on);
/* called once when the TUI shuts down, before the last frame is rendered again and left on the terminal (fullscreen:
 * written as the exit transcript) */
void tui_set_before_stop(tui_t *t, void (*fn)(void *ud), void *ud);
/* the width the transcript lays out at: fullscreen reserves the scrollbar's column */
int tui_main_width(const tui_t *t, int width);
/* Scroll the fullscreen window by `n` pages / half pages / lines (negative: up), to the top or to the end (following
 * new output). False when no window is on screen (inline, a page up): the key goes elsewhere. */
enum { TUI_FS_PAGE, TUI_FS_HALF, TUI_FS_LINE, TUI_FS_TOP, TUI_FS_END, TUI_FS_PROMPT /* n: -1 previous, 1 next */ };
/* the fullscreen transcript pointer (omp transcript-pointer.ts): drag selection (double-click word, triple-click line),
 * copy on release (`copy_on_select`, through `copy`, OSC 52 when NULL), scrollbar drags and clicks, the indicator
 * click, wheel scrolling (`wheel` gives the rows per report) */
void tui_set_fullscreen_pointer(tui_t *t, bool copy_on_select, int (*wheel)(int direction), void (*copy)(void *ud, const char *text),
                                void *ud);
bool tui_fullscreen_mouse(tui_t *t, const tui_key_t *k);   /* an SGR mouse report; true when the transcript took it */
bool tui_fullscreen_copy_selection(tui_t *t);              /* app.transcript.copySelection */
bool tui_fullscreen_select(tui_t *t, int motion);          /* app.transcript.select*: FSV_* of tui/fsview.h */
void tui_fullscreen_blur(tui_t *t);                        /* focus lost: no drag waits for its release */
/* the find bar (omp transcript-search.ts, app.transcript.search): opens over the dock; while open it takes every key */
bool tui_fullscreen_search(tui_t *t);
bool tui_fullscreen_search_open(const tui_t *t);
bool tui_fullscreen_search_key(tui_t *t, const tui_key_t *k);
/* Called while rendering: a user prompt's block starts at frame row `row` (fullscreen prompt navigation). */
void tui_mark_prompt(tui_t *t, size_t row);
bool tui_fullscreen_scroll(tui_t *t, int kind, int n);
/* omp holdDock: while `held` returns false, an inline dock at the screen bottom rises under content that shrank (the
 * viewport keeps its top, the rows below go blank) instead of holding its rows over blank rows; NULL: always held */
void tui_set_dock_hold(tui_t *t, bool (*held)(void *ud), void *ud);
/* A full render that replays the transcript (a compaction) and keeps a dock that had reached the screen bottom there,
 * blank rows above it while the frame is shorter than the screen (omp replayHistory({preserveDock: true})). */
void tui_request_replay_keep_dock(tui_t *t);
/* A dock panel the user is done with closed (omp Shell.dismissDock, replayHistory({ifHeld: true})): when the next
 * inline frame would hold its rows blank over a dock at the screen bottom, that frame replays the transcript instead and
 * the dock moves up against it. Not inside a multiplexer. */
void tui_release_dock(tui_t *t);
/* Enter/leave the alternate screen for a fullscreen page (omp: fullscreen overlays borrow it). The
 * normal screen's frame is parked and resumes untouched on exit (the terminal restores that screen);
 * a full render requested meanwhile is applied to the normal screen when the page closes. */
void tui_alt_screen(tui_t *t, bool on);
bool tui_alt_screen_active(const tui_t *t);
/* Feed raw input bytes as if read from the terminal (tests / embedding). */
void tui_feed_input(tui_t *t, const char *data, size_t n);
/* Dispatch one decoded key (global hook -> focused component). */
void tui_dispatch_key(tui_t *t, const tui_key_t *k);
/* Suspend (ctrl+z): restore the terminal, SIGSTOP the foreground process group, then resume and
 * redraw. Returns 0, or -errno when the stop signal was refused (the TUI is back either way). */
int tui_suspend(tui_t *t);

/* Paint observer (omp TUI.addPaintListener / TuiPaint), called on the UI thread after each written frame:
 * `history` the rows this paint committed above the viewport (native scrollback; empty on the alternate
 * screen), `viewport` the rows on screen, `reset` when the paint erased scrollback and repainted from row
 * zero, `alt` for an alternate-screen page. Pointers are valid for the call only. NULL fn removes it. */
typedef struct {
    const char *const *history;
    size_t nhistory;
    const char *const *viewport;
    size_t nviewport;
    bool reset, alt;
    int columns, rows;
} tui_painted_t;
typedef void (*tui_paint_fn)(void *ud, const tui_painted_t *p);
void tui_set_paint_listener(tui_t *t, tui_paint_fn fn, void *ud);

/* Introspection (tests): previous frame lines and the hardware cursor row. */
const strvec_t *tui_prev_lines(const tui_t *t);
int tui_render_count(const tui_t *t);
int tui_full_redraw_count(const tui_t *t);

#endif
