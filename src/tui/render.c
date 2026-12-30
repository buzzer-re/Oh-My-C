/* render.c - component model, differential renderer, overlays, event loop. */
#include "tui/render.h"
#include "tui/fsview.h"
#include "tui/motion.h"
#include "tui/native/backend.h"
#include "tui/native/rows.h"
#include "tui/notify.h"
#include "tui/paint.h"
#include "tui/termcaps.h"
#include "tui/wtcell.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#define LINE_TERMINATOR "\x1b[0m\x1b]8;;\x07"

/* ---------- component basics ---------- */

void tui_component_init(tui_component_t *c, const tui_component_vt *vt) {
    memset(c, 0, sizeof *c);
    c->vt = vt;
}

static void component_rows(tui_component_t *c, int width, strvec_t *out) {
    if (c && !c->hidden && c->vt && c->vt->render) c->vt->render(c, width < 1 ? 1 : width, out);
}

static bool described_rows(tui_component_t *c, int width, strvec_t *out);

void tui_component_render(tui_component_t *c, int width, strvec_t *out) {
    if (c && c->describe && !c->hidden && described_rows(c, MAX(1, width), out)) return;
    component_rows(c, width, out);
}

bool tui_component_handle_key(tui_component_t *c, const tui_key_t *k) {
    if (!c || !c->vt || !c->vt->handle_key) return false;
    return c->vt->handle_key(c, k);
}

static void mount_leave(tui_component_t *c);

void tui_component_destroy(tui_component_t *c) {
    if (!c) return;
    if (c->node && tui_node_parent(c->node)) tui_node_remove(tui_node_parent(c->node), c->node);
    else if (c->node) tui_node_unref(c->node);
    mount_leave(c);
    if (c->tui && tui_focus(c->tui) == c) tui_set_focus(c->tui, NULL);
    if (c->vt && c->vt->destroy) c->vt->destroy(c);
    else free(c);
}

void tui_component_request_render(tui_component_t *c) {
    if (c && c->tui) tui_request_render(c->tui);
}

/* ---------- container ---------- */

static void container_render(tui_component_t *c, int width, strvec_t *out) {
    tui_container_render_children((tui_container_t *)c, width, out);
}

static void container_invalidate(tui_component_t *c) {
    tui_container_t *ct = (tui_container_t *)c;
    for (size_t i = 0; i < ct->children.n; i++) tui_component_invalidate(ct->children.v[i]);
}

static void container_destroy(tui_component_t *c) {
    tui_container_destroy_children((tui_container_t *)c);
    free(c);
}

static const tui_component_vt CONTAINER_VT = {"container", container_render, NULL, container_invalidate,
                                              container_destroy};

void tui_container_init(tui_container_t *c) {
    memset(c, 0, sizeof *c);
    tui_component_init(&c->base, &CONTAINER_VT);
}

tui_container_t *tui_container_new(void) {
    tui_container_t *c = xmalloc(sizeof *c);
    tui_container_init(c);
    return c;
}

void tui_container_render_children(tui_container_t *c, int width, strvec_t *out) {
    for (size_t i = 0; i < c->children.n; i++) tui_component_render(c->children.v[i], width, out);
}

void tui_container_destroy_children(tui_container_t *c) {
    for (size_t i = 0; i < c->children.n; i++) tui_component_destroy(c->children.v[i]);
    vec_free(&c->children);
}

void tui_container_add(tui_container_t *c, tui_component_t *child) {
    if (!child) return;
    if (!child->tui) child->tui = c->base.tui;
    vec_push(&c->children, child);
    tui_component_request_render(&c->base);
}

void tui_container_insert(tui_container_t *c, size_t index, tui_component_t *child) {
    if (!child) return;
    if (index > c->children.n) index = c->children.n;
    vec_push(&c->children, child);
    memmove(c->children.v + index + 1, c->children.v + index, (c->children.n - 1 - index) * sizeof(child));
    c->children.v[index] = child;
    if (!child->tui) child->tui = c->base.tui;
    tui_component_request_render(&c->base);
}

bool tui_container_remove(tui_container_t *c, tui_component_t *child) {
    for (size_t i = 0; i < c->children.n; i++) {
        if (c->children.v[i] == child) {
            memmove(c->children.v + i, c->children.v + i + 1, (c->children.n - i - 1) * sizeof(child));
            c->children.n--;
            tui_component_request_render(&c->base);
            return true;
        }
    }
    return false;
}

void tui_container_clear(tui_container_t *c) {
    tui_container_destroy_children(c);
    tui_component_request_render(&c->base);
}

size_t tui_container_count(const tui_container_t *c) { return c->children.n; }

/* ---------- TUI state ---------- */

typedef struct {
    tui_component_t *comp;
    tui_node_t *node; /* the `overlay` in the surface's layer, holding comp's canvas */
    tui_overlay_opts_t opts;
    tui_component_t *prev_focus;
    bool fill;
    bool block_under; /* tui_overlay_block_under */
    bool aside;       /* tui_overlay_aside */
} overlay_t;

typedef struct {
    int id;
    int interval;
    int64_t due;
    bool repeat;
    bool removed;
    void (*fn)(void *);
    void *ud;
    int (*period)(void); /* on the shared spinner clock */
} timer_t_;

typedef struct {
    void (*fn)(void *);
    void *ud;
} posted_t;

/* a transcript block's first frame row (tui_mark_block); the dock's start is marked with the tui as its key */
typedef struct {
    int row;
    const void *key;
} block_mark_t;
typedef VEC(block_mark_t) block_marks_t;

struct tui {
    tui_term_t *term;
    bool (*on_response)(const char *seq, size_t n);
    tui_container_t *root;
    tui_component_t *focus;
    VEC(overlay_t) overlays;
    tui_surface_t *surface;  /* the components as nodes (tui_surface) */
    tui_paint_env_t *paint;
    tui_container_t *flow;   /* the transcript (tui_set_transcript), NULL without one */
    tui_lay_fn lay;
    bool (*compact)(tui_component_t *c); /* tui_set_transcript_compact */
    VEC(tui_slot_t) slots;   /* tui_set_native_slots */
    tui_node_t *composer, *boxes[3]; /* natively: the column of the composer and the boxes of what stands over it, NULL: none yet */
    size_t base;             /* tui_frame_base */
    struct mount *mounting;  /* the component being drawn: a hold keeps its node unsettled */
    unsigned mount_pass;
    tui_host_t *host;        /* tui_set_host, NULL: always cells */
    bool native;             /* a Tern terminal draws the surface; nothing below about cells applies */
    int64_t host_due;        /* mono ms the host is needed again; 0: when something changes */
    int tick_timer;          /* the next frame an animated painter asked for; 0: none */
    int reflow_timer;        /* the width changed and settled blocks wait for it to stay; 0: none */
    bool handed_page;        /* tui_handoff() closed a page's alternate screen */
    bool stopped_self;       /* tui_suspend()'s own SIGCONT is still to be read */
    VEC(tui_key_t) early;    /* keys typed while the renderer was chosen */

    /* renderer state */
    strvec_t prev;
    int prev_width, prev_height;
    int hw_row;       /* content row the terminal cursor is on */
    int viewport_top; /* content row shown on screen row 0 (may be negative) */
    int committed;    /* rows [0, committed) are in native scrollback; [committed, viewport_top) are held off
                         screen (an unsettled block's head, omp's live-tail clipping) */
    int hold;         /* this frame's first row that may still change (tui_hold_history), INT_MAX: none */
    int dock;         /* this frame's first dock row (tui_mark_dock), -1: none */
    int dock_rows;    /* rows of the last frame's dock (0: unknown) */
    block_marks_t blocks, prev_blocks; /* this frame's block starts and those of `prev` (omp's history ledger) */
    /* tui.screen: fullscreen (omp FramePlan.fullscreen): the alternate screen for the whole session, the dock pinned
     * to the bottom rows, the transcript (rows above the dock mark) in a window over them */
    struct {
        bool on, entered, scrollbar, exit_transcript;
        int top;           /* window's first transcript row while anchored; -1 follows the tail */
        int rows, total;   /* the last frame's window rows and transcript rows */
        int offset, dock_first; /* the last frame's first window row and first dock row shown under the window */
        strvec_t screen;   /* the composed screen last written */
        int cur_row, cur_col; /* where the last frame left the cursor (cur_row -1: not positioned) */
        strvec_t frame;    /* the last logical frame (transcript + dock), for the exit transcript */
        VEC(int) prompts;  /* this frame's user-prompt block starts (tui_mark_prompt) */
        VEC(int) shown;    /* the last fullscreen frame's prompt starts */
        bool repaint;      /* the next frame rewrites every row */
        tui_fsview_t *view; /* the pointer (selection, scrollbar drags) and the find bar (tui/fsview.c) */
        bool copy_on_select;
        int (*wheel)(int direction);
        void (*copy)(void *ud, const char *text);
        void *copy_ud;
    } fs;
    bool clear_first; /* the first inline frame erases the screen and scrollback (omp clearInitialTerminalHistory) */
    void (*before_stop)(void *ud); /* settles the last frame before the terminal is handed back */
    void *before_stop_ud;
    bool at_bottom;   /* a frame of this display at this size reached the screen's last row */
    int dock_span;    /* rows the bottom-reached viewport spans from its commit point (omp pin.rows; INT_MAX: the screen) */
    bool (*dock_held)(void *ud); /* whether a bottom dock keeps its rows when content shrinks (omp holdDock; NULL: yes) */
    void *dock_held_ud;
    bool keep_dock;   /* the pending full render is a replay that keeps a bottom dock (omp preserveDock) */
    bool release_dock; /* a dismissed dock panel: the next inline frame replays rather than hold blank rows */
    bool have_frame;
    /* fullscreen pages on the alternate screen (tui_alt_screen): the normal screen's renderer state is
     * parked meanwhile and restored on exit, so leaving repaints nothing (the terminal restores it) */
    bool alt, alt_full;
    struct {
        strvec_t prev;
        block_marks_t prev_blocks;
        int viewport_top, committed, hw_row, width, height;
        bool have_frame;
    } normal;
    /* settled-resize transaction (omp tui.ts resize burst, tui.resizeScrollback) */
    tui_resize_scrollback_t resize_mode;
    struct {
        bool width_changed, resized, shrank, grew; /* any step of the burst, not the net change */
        int last_height;                           /* 0: no step yet */
        int pull;                                  /* sum of the burst's height grows */
    } burst;
    int settle_timer;           /* the quiet-window timer, 0: none */
    bool wt_cell;               /* a local Windows Terminal: its settings give the displayed cell aspect */
    int wt_cell_timer;          /* the re-read after a resize burst, 0: none */
    bool resize_alt;            /* the burst borrowed the alternate screen; its frames paint there */
    bool resize_inplace;        /* an in-place burst: normal paints wait for the settle */
    bool resize_alt_exit_fused; /* pending_alt_exit is the borrow's own exit, fused into the latched rebuild */
    char *pending_alt_enter;    /* the borrow's entry, carried by its first frame (or the exit write) */
    char *pending_alt_exit;     /* written inside the rebuild frame's synchronized update */
    int replay_w, replay_h;     /* #resizeReplaySize: the size whose history refresh is already latched */
    bool append_replay;         /* the next normal frame writes every row below retained history */
    bool force_repaint;         /* the next normal frame repaints the screen at resize_top */
    int resize_top;             /* settled anchor: screen row of the viewport's top row, -1: unknown */
    int64_t suppress_resize_until;
    strvec_t probe_window;      /* rows on screen when the burst began */
    int probe_top, probe_offset; /* their first screen row; the parked cursor's row among them */
    bool probe_hidden;          /* held rows were hidden above the screen when the burst began */
    int probe_committed;
    bool renew_sync;            /* tmux rebuild replay: renew DEC 2026 every SYNC_RENEW_BYTES */
    size_t sync_mark;
    bool show_hw_cursor;
    int min_interval;
    int64_t last_render; /* start of the last frame */
    int last_cost;       /* wall-clock ms the last frame took */
    int render_count, full_count;
    /* OMC_TUI_DEBUG=<file>: one line per frame (kind, trigger, rows, bytes) */
    FILE *dbg;
    const char *frame_kind; /* "diff", "none", "first", "full:<trigger>" */
    tui_paint_fn paint_fn;  /* tui_set_paint_listener */
    void *paint_ud;
    int paint_committed;    /* committed rows already reported to the paint listener */
    int dbg_first;
    char *dbg_old, *dbg_new;

    /* cross-thread */
    pthread_mutex_t mu;
    pthread_t ui_thread;
    bool ui_thread_set;
    bool render_pending, full_pending;
    bool stop_requested;
    int stop_code;
    VEC(posted_t) posted;
    int wake[2];

    VEC(timer_t_) timers;
    int next_timer_id;

    tui_keydec_t dec;
    tui_key_hook_fn key_hook;
    void *key_hook_ud;
    tui_signal_hook_fn sig_hook;
    void *sig_hook_ud;
    bool started;
    bool input_eof;
    bool input_render_pending; /* the pending frame was requested by terminal input */
    int start_screen_row; /* 0-based screen row where content row 0 starts */
};

void tui_component_invalidate(tui_component_t *c) {
    if (!c) return;
    if (c->tui && c == &c->tui->root->base) tui_paint_env_bump(c->tui->paint);
    if (c->vt && c->vt->invalidate) c->vt->invalidate(c);
}

static bool on_ui_thread(tui_t *t) { return t->ui_thread_set && pthread_equal(pthread_self(), t->ui_thread); }

static void wake(tui_t *t) {
    if (t->wake[1] < 0) return;
    char b = 1;
    ssize_t r = write(t->wake[1], &b, 1);
    (void)r;
}

tui_t *tui_new(tui_term_t *term) {
    tui_t *t = xcalloc(1, sizeof *t);
    t->term = term ? term : tui_term_new(STDIN_FILENO, STDOUT_FILENO);
    t->root = tui_container_new();
    t->root->base.tui = t;
    t->surface = tui_surface_new();
    t->paint = tui_paint_env_new();
    t->hold = INT_MAX;
    t->dock = -1;
    t->dock_span = INT_MAX;
    t->resize_top = -1;
    t->resize_mode = tui_resize_scrollback_parse(getenv("PI_TUI_RESIZE_SCROLLBACK"), TUI_RESIZE_PRESERVE);
    t->min_interval = -1; /* the tui.maxFps ceiling */
    pthread_mutex_init(&t->mu, NULL);
    t->wake[0] = t->wake[1] = -1;
    if (pipe(t->wake) == 0) {
        for (int i = 0; i < 2; i++) {
            fcntl(t->wake[i], F_SETFD, FD_CLOEXEC);
            fcntl(t->wake[i], F_SETFL, fcntl(t->wake[i], F_GETFL) | O_NONBLOCK);
        }
    }
    tui_keydec_init(&t->dec);
    t->next_timer_id = 1;
    t->ui_thread = pthread_self();
    t->ui_thread_set = true;
    const char *dbg = getenv("OMC_TUI_DEBUG");
    if (dbg && *dbg) {
        t->dbg = fopen(dbg, "a");
        if (t->dbg) setvbuf(t->dbg, NULL, _IOLBF, 0);
    }
    return t;
}

/* what can stand over the composer, top to bottom; the last takes every dialog without a box of its own */
static const char *const BOXES[] = {"ask", "approval", "dialog"};
_Static_assert(ARRAY_LEN(BOXES) == ARRAY_LEN(((tui_t *)0)->boxes), "a node for each");

static void composer_free(tui_t *t) {
    if (!t->composer) return;
    for (size_t b = 0; b < ARRAY_LEN(BOXES); b++) {
        tui_node_clear(t->boxes[b]);
        tui_node_unref(t->boxes[b]);
        t->boxes[b] = NULL;
    }
    tui_node_clear(t->composer);
    tui_node_unref(t->composer);
    t->composer = NULL;
}

void tui_free(tui_t *t) {
    if (!t) return;
    tui_shutdown(t);
    t->focus = NULL;
    for (size_t i = 0; i < t->overlays.n; i++) tui_node_unref(t->overlays.v[i].node);
    vec_free(&t->overlays);
    tui_host_free(t->host);
    for (size_t i = 0; i < t->early.n; i++) tui_key_free(&t->early.v[i]);
    vec_free(&t->early);
    tui_surface_free(t->surface);
    tui_component_destroy(&t->root->base);
    tui_paint_env_free(t->paint);
    composer_free(t);
    vec_free(&t->slots);
    strvec_free(&t->prev);
    strvec_free(&t->normal.prev);
    vec_free(&t->blocks);
    vec_free(&t->prev_blocks);
    vec_free(&t->normal.prev_blocks);
    strvec_free(&t->probe_window);
    free(t->pending_alt_enter);
    free(t->pending_alt_exit);
    tui_keydec_free(&t->dec);
    fsv_free(t->fs.view);
    strvec_free(&t->fs.screen);
    strvec_free(&t->fs.frame);
    vec_free(&t->fs.prompts);
    vec_free(&t->fs.shown);
    vec_free(&t->timers);
    vec_free(&t->posted);
    if (t->wake[0] >= 0) close(t->wake[0]);
    if (t->wake[1] >= 0) close(t->wake[1]);
    pthread_mutex_destroy(&t->mu);
    if (t->dbg) fclose(t->dbg);
    free(t->dbg_old);
    free(t->dbg_new);
    tui_term_free(t->term);
    free(t);
}

tui_term_t *tui_term(tui_t *t) { return t->term; }
tui_container_t *tui_root(tui_t *t) { return t->root; }
tui_component_t *tui_focus(tui_t *t) { return t->focus; }
void tui_attach(tui_t *t, tui_component_t *c) {
    if (c) c->tui = t;
}

void tui_set_focus(tui_t *t, tui_component_t *c) {
    if (t->focus == c) return;
    /* a blocking overlay at or above which `c` does not sit keeps the keys: `c` gets them when it closes */
    for (size_t i = t->overlays.n; i-- > 0;) {
        if (t->overlays.v[i].comp == c) break;
        if (t->overlays.v[i].block_under) {
            t->overlays.v[i].prev_focus = c;
            return;
        }
    }
    if (t->focus) t->focus->focused = false;
    t->focus = c;
    if (c) {
        c->focused = true;
        c->tui = t;
    }
    tui_request_render(t);
}

void tui_set_key_hook(tui_t *t, tui_key_hook_fn fn, void *ud) {
    t->key_hook = fn;
    t->key_hook_ud = ud;
}

void tui_set_signal_hook(tui_t *t, tui_signal_hook_fn fn, void *ud) {
    t->sig_hook = fn;
    t->sig_hook_ud = ud;
}

void tui_set_show_hardware_cursor(tui_t *t, bool show) {
    t->show_hw_cursor = show;
    tui_request_render(t);
}

bool tui_has_rendered(const tui_t *t) { return t->last_render != 0; }

void tui_set_min_render_interval(tui_t *t, int ms) { t->min_interval = ms < 0 ? 0 : ms; }

/* Gap between frame starts (omp #scheduleRender): the 30 fps cadence, stretched to twice the last
 * frame's cost (~50% render duty cycle, capped at 200 ms) so heavy frames cannot busy-loop. */
/* Animation and content frames land no closer than the tui.maxFps ceiling allows; a frame a keystroke is waiting on keeps the
 * fixed 30 fps input cadence, so the pane being typed in echoes within a frame */
static int frame_interval(const tui_t *t) {
    if (t->min_interval >= 0) return t->min_interval;
    double ms = tui_min_frame_interval_ms();
    if (t->input_render_pending && ms > 1000.0 / 30) ms = 1000.0 / 30;
    return (int)ms;
}

/* a hidden pane keeps up with the session, but omc's own animations need not run in it */
#define HIDDEN_FRAME_MS 1000

static int render_gap(const tui_t *t) {
    if (t->native && t->input_render_pending) return 0; /* the terminal's credits pace native frames */
    if (t->native && !tui_host_visible(t->host)) return HIDDEN_FRAME_MS;
    return MAX(frame_interval(t), MIN(200, 2 * t->last_cost));
}

const strvec_t *tui_prev_lines(const tui_t *t) { return &t->prev; }
int tui_render_count(const tui_t *t) { return t->render_count; }
int tui_full_redraw_count(const tui_t *t) { return t->full_count; }

/* ---------- the surface: components mounted as canvas nodes ---------- */

/* A mounted component; its node owns this. The node is a canvas; natively one that shows images is a `col` of canvases and
 * `image` nodes (native/rows.h). */
typedef struct mount {
    tui_t *tui;
    tui_component_t *comp;
    strvec_t rows;    /* what a component without versions drew last, at `width`; natively what any drew, while `kept` */
    int width;        /* -1: not drawn yet */
    uint64_t version; /* of the rows a paint took last, 0: none */
    unsigned pass;    /* the last frame that found it among the components */
    bool held;        /* the frame being drawn may still change it (tui_hold_history) */
    bool flow;        /* a transcript block */
    bool blank;       /* natively: nothing shows in its rows, the node is hidden */
    bool kept;        /* natively: `rows` are those of `width` */
    bool moving;      /* its node is being replaced */
    bool described;   /* the node is the component's own description */
    bool stripped;    /* in cells: a final block whose node has only its drawn rows left (tui_paint_strip) */
    bool nothing;     /* its description says that nothing shows (tui_describe_nothing) */
    bool stays;       /* natively: shown although hidden, since what replaces it in cells stands over it (TUI_SLOT_COMPOSER) */
    int stable;       /* rows of its block that can no longer change, as last drawn */
    tui_node_t *run;  /* natively: the column of the compact run this block heads (a reference), NULL: none */
} mount_t;

static const char MOUNT_SLOT;

static mount_t *mount_of(const tui_node_t *n) { return tui_node_slot(n, &MOUNT_SLOT); }

static void mount_free(void *ud) {
    mount_t *m = ud;
    if (m->moving) return;
    if (m->comp) m->comp->node = NULL;
    if (m->run) tui_node_unref(m->run);
    strvec_free(&m->rows);
    free(m);
}

/* The component is off the surface. An event on its node may be what took it off: the node then lives until the event is
 * done with it, and is no longer the component's. */
static void mount_leave(tui_component_t *c) {
    if (!c->node) return;
    mount_of(c->node)->comp = NULL;
    c->node = NULL;
}

static bool native_rows(tui_t *t, mount_t *m, int width, strvec_t *out);

/* what the native backend sends for a component without images. A settled block's rows are not kept once they are sent:
 * the component has them. */
static void native_paint(tui_node_t *n, mount_t *m, int width, strvec_t *out) {
    if (!m->kept || m->width != width) native_rows(m->tui, m, width, out);
    else if (m->comp->version && tui_node_settled(n)) {
        *out = m->rows;
        m->rows = (strvec_t){0};
        m->kept = false;
    } else {
        for (size_t i = 0; i < m->rows.n; i++) strvec_push(out, m->rows.v[i]);
    }
}

static void mount_paint(tui_node_t *n, int width, strvec_t *out, void *ud) {
    mount_t *m = ud;
    if (m->tui->native) {
        native_paint(n, m, width, out);
        return;
    }
    if (!m->comp->version && m->width == width) {
        for (size_t i = 0; i < m->rows.n; i++) strvec_push(out, m->rows.v[i]);
        return;
    }
    component_rows(m->comp, width, out);
    if (m->comp->version && m->width == width) m->version = m->comp->version(m->comp, width);
}

static tui_node_t *mount_node(tui_t *t, tui_component_t *c) {
    if (!c->node) {
        mount_t *m = xcalloc(1, sizeof *m);
        m->tui = t;
        m->comp = c;
        m->width = -1;
        c->node = tui_node_canvas(&(tui_canvas_t){.paint = mount_paint, .ud = m});
        tui_node_set_slot(c->node, &MOUNT_SLOT, m, mount_free);
    }
    return c->node;
}

/* `node` takes the place of the component's node */
static void mount_replace(mount_t *m, tui_node_t *node) {
    tui_node_t *old = m->comp->node, *parent = tui_node_parent(old);
    m->moving = true;
    tui_node_set_slot(node, &MOUNT_SLOT, m, mount_free);
    m->comp->node = node;
    if (parent) {
        size_t at = 0;
        while (tui_node_at(parent, at) != old) at++;
        tui_node_insert(parent, at, node);
        tui_node_remove(parent, old);
    } else {
        tui_node_unref(old);
    }
    m->moving = false;
}

tui_node_t *tui_describe_nothing(void) {
    static tui_node_t *nothing;
    if (!nothing) nothing = tui_node_new("col");
    return tui_node_ref(nothing);
}

/* a description to draw; consumes tui_describe_nothing(), for which it is NULL and `*nothing` set */
static tui_node_t *description(tui_component_t *c, bool *nothing) {
    tui_node_t *fresh = c->describe ? c->describe(c) : NULL, *none = tui_describe_nothing();
    *nothing = fresh == none;
    tui_node_unref(none);
    if (!*nothing) return fresh;
    tui_node_unref(fresh);
    return NULL;
}

/* the component's own description is on its node, or `m->nothing` shows; false: it has none now, and its node takes rows */
static bool mount_describe(mount_t *m) {
    tui_component_t *c = m->comp;
    bool was = m->described || m->nothing;
    tui_node_t *fresh = description(c, &m->nothing);
    if (!fresh) {
        if (m->described) mount_replace(m, tui_node_canvas(&(tui_canvas_t){.paint = mount_paint, .ud = m}));
        if (was) {
            m->described = m->kept = false;
            m->width = -1;
            m->version = 0;
        }
        if (was || m->nothing) m->blank = m->nothing;
        return m->nothing;
    }
    m->blank = tui_node_hidden(fresh);
    if (m->described && strcmp(tui_node_kind(c->node), tui_node_kind(fresh)) == 0) tui_node_patch(c->node, fresh);
    else mount_replace(m, fresh);
    m->described = true;
    return true;
}

typedef VEC(tui_node_t *) nodes_t;

/* the node that has the keys: the focused component's, or the one below it that the component names */
static tui_node_t *focused_node(const tui_t *t) {
    tui_component_t *c = t->focus;
    if (!c) return NULL;
    if (!c->node) return c->focus_node ? c->focus_node(c) : NULL; /* one that shows inside another component names a node of that */
    tui_node_t *n = c->focus_node && mount_of(c->node)->described ? c->focus_node(c) : NULL;
    return n ? n : c->node;
}

/* `region`'s nodes from `at` on are those of `comps` */
static void mount_place(tui_node_t *region, size_t at, tui_component_t *const *comps, size_t n) {
    for (size_t i = 0; i < n; i++) {
        tui_node_t *node = comps[i]->node;
        if (tui_node_at(region, at + i) != node) {
            if (tui_node_parent(node)) tui_node_ref(node); /* it moves: its place now drops one */
            tui_node_insert(region, at + i, node);
        }
        const mount_t *m = mount_of(node);
        bool hidden = comps[i]->hidden || (m->blank && !m->nothing); /* of the latter no row is asked for */
        if (tui_node_hidden(node) != hidden) tui_node_set(node, "hidden", hidden ? json_bool(true) : NULL);
    }
}

static void mount_stamp(tui_t *t, tui_component_t *const *comps, size_t n, bool flow) {
    for (size_t i = 0; i < n; i++) {
        mount_t *m = mount_of(mount_node(t, comps[i]));
        m->pass = t->mount_pass;
        m->flow = flow;
    }
}

static bool in_run(const tui_t *t, size_t i) {
    const tui_container_t *f = t->flow;
    return t->native && t->compact && t->compact(f->children.v[i]) &&
           ((i > 0 && t->compact(f->children.v[i - 1])) || (i + 1 < f->children.n && t->compact(f->children.v[i + 1])));
}

/* The nodes that stand for the transcript in the main region: its blocks', a run of compact ones in the column its first
 * block keeps. A settled column whose run grew is replaced: the terminal then follows the new member instead of getting
 * the whole run again on each of its changes. */
static void mount_runs(tui_t *t, nodes_t *out) {
    const tui_container_t *f = t->flow;
    for (size_t i = 0; i < f->children.n;) {
        mount_t *m = mount_of(f->children.v[i]->node);
        size_t n = 0;
        while (i + n < f->children.n && in_run(t, i + n)) n++;
        if (m->run && (!n || (tui_node_settled(m->run) && tui_node_count(m->run) != n))) {
            tui_node_unref(m->run);
            m->run = NULL;
        }
        if (!n) {
            tui_node_t *node = f->children.v[i++]->node, *parent = tui_node_parent(node);
            if (parent && parent != tui_surface_region(t->surface, TUI_REGION_MAIN)) { /* its run is over */
                tui_node_ref(node);
                tui_node_remove(parent, node);
            }
            vec_push(out, node);
            continue;
        }
        if (!m->run) {
            m->run = tui_node_new("col");
            tui_node_set_str(m->run, "role", "omp.compact");
            tui_node_set_str(m->run, "gap", "none");
        }
        mount_place(m->run, 0, f->children.v + i, n);
        while (tui_node_count(m->run) > n) tui_node_remove(m->run, tui_node_at(m->run, n));
        vec_push(out, m->run);
        i += n;
    }
}

/* a run is final once all of its blocks are */
static void settle_runs(tui_t *t) {
    for (size_t i = 0; t->flow && i < t->flow->children.n; i++) {
        const mount_t *m = mount_of(t->flow->children.v[i]->node);
        if (!m->run || tui_node_settled(m->run)) continue;
        bool final = true;
        for (size_t k = 0; k < tui_node_count(m->run) && final; k++) final = tui_node_settled(tui_node_at(m->run, k));
        if (final) tui_node_settle(m->run);
    }
}

/* ---------- the native slots ---------- */

void tui_set_native_slots(tui_t *t, const tui_slot_t *slots, size_t n) {
    t->slots.n = 0;
    for (size_t i = 0; i < n; i++) vec_push(&t->slots, slots[i]);
}

static tui_slot_at_t slot_of(const tui_t *t, const tui_component_t *c, bool *dialog) {
    for (size_t i = 0; i < t->slots.n; i++)
        if (t->slots.v[i].comp == c) return t->slots.v[i].at;
    *dialog = true;
    return TUI_SLOT_COMPOSER;
}

bool tui_component_floats(const tui_component_t *c) {
    return c->node && mount_of(c->node) && mount_of(c->node)->described && tui_native_floats(c->node);
}

static bool has_child(const tui_container_t *c, const tui_component_t *child) {
    for (size_t i = 0; i < c->children.n; i++)
        if (c->children.v[i] == child) return true;
    return false;
}

static void node_put(tui_node_t *parent, size_t at, tui_node_t *node, bool own) {
    if (tui_node_at(parent, at) == node) return;
    if (own || tui_node_parent(node)) tui_node_ref(node); /* its place now drops one */
    tui_node_insert(parent, at, node);
}

/* the component's node at `at` of `parent`, or in no place while nothing shows; returns the next place */
static size_t slot_put(tui_node_t *parent, size_t at, tui_component_t *c, bool stays) {
    if (!stays && (c->hidden || (mount_of(c->node)->blank && !mount_of(c->node)->described))) {
        if (!tui_node_parent(c->node)) return at;
        tui_node_ref(c->node);
        tui_node_remove(tui_node_parent(c->node), c->node);
        return at;
    }
    node_put(parent, at, c->node, false);
    return at + 1;
}

/* takes what is left of `parent` from `at` on away; the nodes of components stay with them */
static void slots_cut(tui_node_t *parent, size_t at) {
    while (tui_node_count(parent) > at) {
        tui_node_t *n = tui_node_at(parent, tui_node_count(parent) - 1);
        if (mount_of(n)) tui_node_ref(n);
        tui_node_remove(parent, n);
    }
}

static tui_node_t *slot_box(const char *key) {
    tui_node_t *n = tui_node_new("col");
    tui_node_set_key(n, key);
    return n;
}

/* the dock and the end of `main` as the slots order them, once every node is up to date */
static void slots_place(tui_t *t, tui_component_t *const *after, size_t n, size_t main_at) {
    tui_node_t *main_ = tui_surface_region(t->surface, TUI_REGION_MAIN), *dock = tui_surface_region(t->surface, TUI_REGION_DOCK);
    size_t dock_at = 0, at = 0;
    if (!t->composer) {
        t->composer = slot_box("composer");
        tui_node_set_str(t->composer, "transition", "layout");
        for (size_t b = 0; b < ARRAY_LEN(BOXES); b++) {
            t->boxes[b] = slot_box(BOXES[b]);
            tui_node_set_str(t->boxes[b], "role", "omp.dock.dialog");
            tui_node_set_str(t->boxes[b], "motionKey", BOXES[b]);
        }
    }
    size_t over[ARRAY_LEN(BOXES)] = {0};
    for (size_t i = 0; i < n; i++) {
        bool dialog = false;
        slot_of(t, after[i], &dialog);
        if (!dialog) continue;
        size_t b = 0;
        while (b + 1 < ARRAY_LEN(BOXES) && !str_eq(BOXES[b], after[i]->box)) b++;
        if (tui_component_floats(after[i])) at = slot_put(t->composer, at, after[i], false);
        else over[b] = slot_put(t->boxes[b], over[b], after[i], false);
    }
    for (size_t b = 0; b < ARRAY_LEN(BOXES); b++) {
        slots_cut(t->boxes[b], over[b]);
        if (over[b]) node_put(t->composer, at++, t->boxes[b], true);
    }
    for (size_t i = 0; i < t->slots.n; i++) {
        tui_component_t *c = t->slots.v[i].comp;
        if (t->slots.v[i].at == TUI_SLOT_NONE || !has_child(t->root, c)) continue;
        if (t->slots.v[i].at == TUI_SLOT_TAIL) main_at = slot_put(main_, main_at, c, false);
        else if (t->slots.v[i].at == TUI_SLOT_DOCK) dock_at = slot_put(dock, dock_at, c, false);
        else at = slot_put(t->composer, at, c, true);
    }
    slots_cut(t->composer, at);
    if (at) node_put(dock, dock_at++, t->composer, true);
    slots_cut(dock, dock_at);
}

/* The main and dock regions follow the component tree: the root's children up to the transcript, whose own children
 * stand for it, then the dock (natively in slots_place()). Without a transcript everything is main. */
static void mount_sync(tui_t *t) {
    tui_component_t *const *root = t->root->children.v;
    size_t n = t->root->children.n, at = 0;
    while (at < n && !(t->flow && root[at] == &t->flow->base)) at++;
    const tui_container_t *flow = at < n ? t->flow : NULL;
    size_t after = flow ? at + 1 : at;
    t->mount_pass++;
    mount_stamp(t, root, at, false);
    if (flow) mount_stamp(t, flow->children.v, flow->children.n, true);
    mount_stamp(t, root + after, n - after, false);
    nodes_t blocks = {0};
    if (flow) mount_runs(t, &blocks);
    bool slots = t->native && t->slots.n;
    for (int r = TUI_REGION_MAIN; r <= (slots ? TUI_REGION_MAIN : TUI_REGION_DOCK); r++) {
        tui_node_t *region = tui_surface_region(t->surface, (tui_region_t)r);
        for (size_t i = tui_node_count(region); i-- > 0;) {
            tui_node_t *node = tui_node_at(region, i);
            const mount_t *m = mount_of(node);
            /* a run's column has no mount: its first block's says whether it still stands */
            if (!m && tui_node_count(node)) m = mount_of(tui_node_at(node, 0));
            if (!m || m->pass != t->mount_pass || (mount_of(node) != m && m->run != node)) tui_node_remove(region, node);
        }
    }
    tui_node_t *main_ = tui_surface_region(t->surface, TUI_REGION_MAIN);
    mount_place(main_, 0, root, at);
    for (size_t i = 0; i < blocks.n; i++) {
        tui_node_t *node = blocks.v[i];
        if (tui_node_at(main_, at + i) != node) {
            if (!mount_of(node) || tui_node_parent(node)) tui_node_ref(node); /* it moves, or its first block keeps the column too */
            tui_node_insert(main_, at + i, node);
        }
        const mount_t *m = mount_of(node);
        bool hidden = m && (m->comp->hidden || m->blank);
        if (m && tui_node_hidden(node) != hidden) tui_node_set(node, "hidden", hidden ? json_bool(true) : NULL);
    }
    vec_free(&blocks);
    if (!slots) mount_place(tui_surface_region(t->surface, TUI_REGION_DOCK), 0, root + after, n - after);
    tui_surface_focus(t->surface, focused_node(t));
}

/* The component's rows at `width` are on its node: rendered again unless its version says they hold, and the node touched
 * when they differ. */
static void mount_refresh(tui_component_t *c, int width) {
    mount_t *m = mount_of(c->node);
    if (c->hidden) return;
    width = MAX(1, width);
    uint64_t v = c->version ? c->version(c, width) : 0;
    bool gone = m->stripped && !tui_paint_holds(m->tui->paint, c->node, width, -1); /* another width or theme */
    if (v && v == m->version && (m->described || m->width == width) && !gone) return;
    m->stripped = false;
    if (mount_describe(m)) {
        m->version = c->version ? c->version(c, width) : 0;
        return;
    }
    if (c->version) {
        m->width = width;
        tui_node_touch(c->node);
        return;
    }
    strvec_t rows = {0};
    component_rows(c, width, &rows);
    bool same = m->width == width && m->rows.n == rows.n;
    for (size_t i = 0; same && i < rows.n; i++) same = strcmp(m->rows.v[i], rows.v[i]) == 0;
    m->width = width;
    strvec_t old = same ? rows : m->rows;
    if (!same) {
        m->rows = rows;
        tui_node_touch(c->node);
    }
    strvec_free(&old);
}

/* the rows of a component that is drawn inside another one from its description; false when it has none */
static bool described_rows(tui_component_t *c, int width, strvec_t *out) {
    static tui_paint_env_t *plain; /* for components without a TUI */
    const tui_block_t *b;
    tui_node_t *own = NULL;
    if (c->tui) {
        mount_node(c->tui, c);
        mount_refresh(c, width);
        if (mount_of(c->node)->nothing) return true;
        if (!mount_of(c->node)->described) return false;
        b = tui_paint_node(c->tui->paint, c->node, width, -1);
        mount_of(c->node)->stable = b->stable;
    } else {
        bool nothing;
        if (!(own = description(c, &nothing))) return nothing;
        if (!plain) plain = tui_paint_env_new();
        tui_paint_env_set_now(plain, now_ms());
        tui_paint_env_set_motion(plain, !tui_motion_effects_enabled(), tui_spinner_interval());
        b = tui_paint_node(plain, own, width, -1);
    }
    for (size_t i = 0; i < b->rows.n; i++) strvec_push(out, b->rows.v[i]);
    if (own) tui_node_unref(own);
    return true;
}

/* the rows of a mounted component; they start at frame row `base` */
static const strvec_t *mount_rows(tui_t *t, tui_component_t *c, int width, size_t base) {
    static const strvec_t NO_ROWS;
    mount_t *m = mount_of(c->node);
    m->held = false;
    t->mounting = m;
    t->base = base;
    mount_refresh(c, width);
    const tui_block_t *b = mount_of(c->node)->nothing ? NULL : tui_paint_node(t->paint, c->node, MAX(1, width), -1);
    t->base = 0;
    t->mounting = NULL;
    m = mount_of(c->node);
    m->stable = b && m->described ? b->stable : 0;
    return b ? &b->rows : &NO_ROWS;
}

int tui_component_stable(const tui_component_t *c) { return c->node && mount_of(c->node) ? mount_of(c->node)->stable : 0; }

static void tick_render(void *ud) {
    tui_t *t = ud;
    t->tick_timer = 0;
    tui_request_render(t);
}

/* painters of the frame just drawn read the clock: it is drawn again on the next tick */
static void tick_schedule(tui_t *t) {
    int tick = tui_paint_env_tick(t->paint);
    if (tick && !t->tick_timer) t->tick_timer = tui_add_timer(t, tui_spinner_tick_delay(tick), false, tick_render, t);
}

/* blocks stripped in one frame that are worth giving memory back for */
#define TRIM_AFTER_BLOCKS 200

/* appends every row of the main and dock regions */
static void draw_regions(tui_t *t, int width, strvec_t *out) {
    tui_node_t *main_ = tui_surface_region(t->surface, TUI_REGION_MAIN), *dock = tui_surface_region(t->surface, TUI_REGION_DOCK);
    size_t n = tui_node_count(main_), flow_n = t->flow ? t->flow->children.n : 0, stripped = 0;
    for (size_t i = 0; i < n; i++) {
        tui_node_t *node = tui_node_at(main_, i);
        mount_t *m = mount_of(node);
        size_t from = out->n;
        if (i + flow_n >= n) { /* a transcript block */
            if (i + flow_n == n) t->lay(t->flow, NULL, NULL, out);
            const strvec_t *rows = mount_rows(t, m->comp, tui_main_width(t, width), out->n);
            t->mounting = m;
            t->lay(t->flow, m->comp, rows, out);
            t->mounting = NULL;
        } else {
            const strvec_t *rows = mount_rows(t, m->comp, width, out->n);
            for (size_t r = 0; r < rows->n; r++) strvec_push(out, rows->v[r]);
        }
        if (!m->held && out->n > from) tui_node_settle(m->comp->node); /* a description may have replaced `node` */
        /* a long session is mostly blocks nobody will change: their rows are enough */
        if (m->flow && m->described && !m->stripped && !m->held && tui_node_settled(m->comp->node)) {
            m->stripped = tui_paint_strip(t->paint, m->comp->node, MAX(1, tui_main_width(t, width)), -1);
            stripped += m->stripped;
        }
    }
#ifdef __GLIBC__
    if (stripped >= TRIM_AFTER_BLOCKS) malloc_trim(0); /* a long session was just drawn: its descriptions lie between what stays */
#endif
    if (t->flow) tui_mark_dock(t, out->n);
    size_t dock_at = out->n, fit_at = 0, fit_n = 0;
    tui_component_t *fits = NULL;
    for (size_t i = 0; i < tui_node_count(dock); i++) {
        tui_component_t *c = mount_of(tui_node_at(dock, i))->comp;
        if (c->fit) c->fit(c, INT_MAX);
        const strvec_t *rows = mount_rows(t, c, width, out->n);
        if (c->fit) fits = c, fit_at = out->n, fit_n = rows->n;
        for (size_t r = 0; r < rows->n; r++) strvec_push(out, rows->v[r]);
    }
    size_t dock_n = out->n - dock_at, height = (size_t)MAX(1, t->term->rows);
    if (!fits || dock_n <= height || !fits->fit(fits, (int)(height - MIN(height, dock_n - fit_n)))) return;
    strvec_t tail = {0};
    for (size_t r = fit_at + fit_n; r < out->n; r++) vec_push(&tail, out->v[r]);
    for (size_t r = fit_at; r < fit_at + fit_n; r++) free(out->v[r]);
    out->n = fit_at;
    const strvec_t *rows = mount_rows(t, fits, width, fit_at);
    for (size_t r = 0; r < rows->n; r++) strvec_push(out, rows->v[r]);
    for (size_t r = 0; r < tail.n; r++) strvec_push_own(out, tail.v[r]);
    vec_free(&tail);
}

/* ---------- the surface as a Tern terminal gets it ---------- */

/* the component's rows for the terminal: a transcript block without its blank edges, which Tern's own spacing replaces.
 * Tells `m->held`; false when nothing shows in them. */
static bool native_rows(tui_t *t, mount_t *m, int width, strvec_t *out) {
    strvec_t drawn = {0};
    m->held = false;
    t->mounting = m;
    component_rows(m->comp, width, &drawn);
    if (m->flow) {
        t->lay(t->flow, NULL, NULL, out);
        t->lay(t->flow, m->comp, &drawn, out);
        strvec_free(&drawn);
    } else {
        *out = drawn;
    }
    t->mounting = NULL;
    return tsp_rows_clean(out, width);
}

/* the same for a component that describes itself; false: it does not now */
static bool native_describe(tui_t *t, tui_component_t *c, int width) {
    static const strvec_t NO_ROWS;
    mount_t *m = mount_of(c->node);
    uint64_t v = c->version ? c->version(c, width) : 0;
    if ((!m->described && !m->nothing) || !v || v != m->version) {
        if (!mount_describe(m)) return false;
        m->version = c->version ? c->version(c, width) : 0;
    }
    if (m->flow && !tui_node_settled(c->node)) { /* `lay` tells whether it may still change */
        strvec_t none = {0};
        m->held = false;
        t->mounting = m;
        t->lay(t->flow, NULL, NULL, &none);
        t->lay(t->flow, c, &NO_ROWS, &none);
        t->mounting = NULL;
        strvec_free(&none);
        if (!m->held) tui_node_settle(c->node);
    }
    return true;
}

/* brings a mounted component's node up to date at `width`. A transcript block settles once it is final; what stands above
 * the transcript (the welcome) is final from the start: Tern animates its mark itself. */
static void native_mount(tui_t *t, tui_component_t *c, int width) {
    mount_t *m = mount_of(c->node);
    bool transcript = m->flow, settled = tui_node_settled(c->node), stale = m->width != width, off = c->hidden && !(m->stays && c->describe);
    uint64_t v = !off && c->version ? c->version(c, width) : 0;
    if (!off && c->describe && native_describe(t, c, width)) {
        /* it is what the terminal gets */
    } else if (off || (settled && stale && t->reflow_timer)) {
        /* nothing to describe, or not at this width yet */
    } else if (!v || v != m->version || stale || (transcript && !settled)) {
        strvec_t rows = {0};
        m->blank = !native_rows(t, m, width, &rows);
        if (c->version) v = c->version(c, width); /* the number of the rows just drawn */
        bool same = !stale && m->kept ? m->rows.n == rows.n : !stale && v && v == m->version;
        for (size_t i = 0; same && m->kept && i < rows.n; i++) same = strcmp(m->rows.v[i], rows.v[i]) == 0;
        m->version = v;
        if (same) {
            strvec_free(&rows);
        } else {
            strvec_free(&m->rows);
            m->rows = rows;
            m->kept = true;
            m->width = width;
            if (!tui_node_canvas_of(c->node) || tsp_rows_have_images(&rows)) {
                if (tui_node_canvas_of(c->node)) mount_replace(m, tui_node_new("col"));
                tsp_rows_describe(c->node, &m->rows, width);
            } else {
                tui_node_set_int(c->node, "cols", width);
                tui_node_touch(c->node);
            }
        }
        if (transcript && !m->held) tui_node_settle(c->node);
    }
    bool hidden = off || m->blank;
    if (tui_node_hidden(c->node) != hidden) tui_node_set(c->node, "hidden", hidden ? json_bool(true) : NULL);
}

/* The layer holds what the overlays describe as it is (a `picker`, or an `overlay` with its own size and anchor, as omp's
 * screens return them), and the sheet made for it around one that only draws rows. */
static void layer_place(tui_t *t) {
    tui_node_t *layer = tui_surface_region(t->surface, TUI_REGION_LAYER);
    for (size_t i = 0; i < t->overlays.n; i++) {
        const overlay_t *o = &t->overlays.v[i];
        tui_node_t *own = o->comp->node, *want = mount_of(own)->described ? own : o->node, *at = tui_node_at(layer, i);
        if (want == o->node && tui_node_parent(own) != o->node) {
            tui_node_ref(own);
            tui_node_clear(o->node);
            tui_node_add(o->node, own);
        }
        if (at == want) continue;
        tui_node_insert(layer, i, tui_node_ref(want));
        if (at == own || at == o->node) tui_node_remove(layer, at);
    }
}

static void native_sync(tui_t *t) {
    /* marks for the cell renderer: components leave them wherever they are drawn */
    t->hold = INT_MAX;
    t->dock = -1;
    t->blocks.n = t->fs.prompts.n = 0;
    mount_sync(t);
    tui_component_t *const *root = t->root->children.v;
    int main_cols = tui_host_cols(t->host, TUI_PLACE_MAIN), dock_cols = tui_host_cols(t->host, TUI_PLACE_DOCK);
    size_t n = t->root->children.n, at = 0;
    for (; at < n && !(t->flow && root[at] == &t->flow->base); at++) {
        native_mount(t, root[at], main_cols);
        if (t->flow) tui_node_settle(root[at]->node);
    }
    for (size_t i = 0; t->flow && i < t->flow->children.n; i++) native_mount(t, t->flow->children.v[i], main_cols);
    size_t after = at < n ? at + 1 : n;
    for (int dialogs = 1; dialogs >= 0; dialogs--) /* the dialogs first: the composer folds under one that is no sheet */
        for (size_t i = after; i < n; i++) {
            bool dialog = false;
            tui_slot_at_t slot = t->slots.n ? slot_of(t, root[i], &dialog) : TUI_SLOT_DOCK;
            if (slot == TUI_SLOT_NONE || dialog != dialogs) continue;
            mount_of(root[i]->node)->stays = slot == TUI_SLOT_COMPOSER && !dialog;
            native_mount(t, root[i], slot == TUI_SLOT_TAIL ? main_cols : dock_cols);
        }
    if (t->slots.n) {
        size_t main_at = tui_node_count(tui_surface_region(t->surface, TUI_REGION_MAIN));
        for (size_t i = after; i < n; i++) /* what the tail holds already is placed again */
            if (root[i]->node && tui_node_parent(root[i]->node) == tui_surface_region(t->surface, TUI_REGION_MAIN)) main_at--;
        slots_place(t, root + after, n - after, main_at);
    }
    settle_runs(t);
    for (size_t i = 0; i < t->overlays.n; i++) {
        const overlay_t *o = &t->overlays.v[i];
        bool page = json_get(tui_node_props(o->node), "page") != NULL;
        native_mount(t, o->comp, tui_host_cols(t->host, page ? TUI_PLACE_PAGE : TUI_PLACE_SHEET));
    }
    layer_place(t);
    tui_surface_focus(t->surface, focused_node(t)); /* a node may have been replaced */
}

/* the other renderer takes over: nodes and what is kept of their rows start afresh */
static void surface_remount(tui_t *t) {
    for (size_t i = 0; t->flow && i < t->flow->children.n; i++) {
        const tui_component_t *c = t->flow->children.v[i];
        mount_t *m = c->node ? mount_of(c->node) : NULL;
        tui_node_t *run = m ? m->run : NULL;
        if (run) m->run = NULL, tui_node_unref(run); /* with it go the nodes of its blocks once the region lets go */
    }
    tui_node_clear(tui_surface_region(t->surface, TUI_REGION_MAIN));
    tui_node_clear(tui_surface_region(t->surface, TUI_REGION_DOCK));
    composer_free(t);
    for (size_t i = 0; i < t->root->children.n; i++) { /* a slot that showed nothing had a node all the same */
        tui_component_t *c = t->root->children.v[i];
        if (c->node && !tui_node_parent(c->node)) tui_node_unref(c->node);
    }
    tui_node_t *layer = tui_surface_region(t->surface, TUI_REGION_LAYER);
    tui_node_clear(layer);
    for (size_t i = 0; i < t->overlays.n; i++) {
        tui_node_t *sheet = t->overlays.v[i].node;
        tui_node_clear(sheet);
        tui_node_add(sheet, mount_node(t, t->overlays.v[i].comp));
        tui_node_add(layer, tui_node_ref(sheet));
    }
}

tui_surface_t *tui_surface(tui_t *t) { return t->surface; }
size_t tui_frame_base(const tui_t *t) { return t ? t->base : 0; }

void tui_set_transcript(tui_t *t, tui_container_t *c, tui_lay_fn lay) {
    t->flow = c;
    t->lay = lay;
}

void tui_set_transcript_compact(tui_t *t, bool (*compact)(tui_component_t *c)) { t->compact = compact; }

/* ---------- overlays ---------- */

static int overlay_width(const tui_overlay_opts_t *o, int width) {
    if (o->width > 0) return MIN(width, o->width);
    if (o->width < 0) return MAX(1, width * MIN(100, -o->width) / 100);
    return MAX(1, width - 2 * MAX(0, o->margin_x));
}

void tui_overlay_show(tui_t *t, tui_component_t *c, const tui_overlay_opts_t *opts) {
    overlay_t o;
    memset(&o, 0, sizeof o);
    o.comp = c;
    if (opts) o.opts = *opts;
    o.prev_focus = t->focus;
    /* omp selector-views.tsx: a page on the alternate screen (fullscreenMenuView), or a sheet (bottomSheetView), here also
     * one over a page */
    o.node = tui_node_new("overlay");
    tui_node_set_str(o.node, "role", "omp.app.screen");
    if (t->alt && o.opts.anchor == TUI_ANCHOR_TOP && !o.opts.width && !o.opts.max_height) {
        tui_node_set_str(o.node, "size", "full");
        tui_node_set(o.node, "page", json_obj());
    } else {
        tui_node_set_str(o.node, "anchor",
                         o.opts.anchor == TUI_ANCHOR_TOP ? "top" : o.opts.anchor == TUI_ANCHOR_CENTER ? "center" : "bottom");
        tui_node_set_str(o.node, "size", "lg");
        tui_node_set_bool(o.node, "modal", true);
    }
    tui_node_add(o.node, mount_node(t, c));
    tui_node_add(tui_surface_region(t->surface, TUI_REGION_LAYER), tui_node_ref(o.node));
    c->tui = t;
    vec_push(&t->overlays, o);
    tui_set_focus(t, c);
    tui_request_render(t);
}

void tui_overlay_block_under(tui_t *t, tui_component_t *c) {
    for (size_t i = 0; i < t->overlays.n; i++)
        if (t->overlays.v[i].comp == c) t->overlays.v[i].block_under = true;
}

void tui_overlay_fill_screen(tui_t *t, tui_component_t *c) {
    for (size_t i = 0; i < t->overlays.n; i++)
        if (t->overlays.v[i].comp == c) t->overlays.v[i].fill = true;
    tui_request_render(t);
}

void tui_overlay_hide(tui_t *t, tui_component_t *c) {
    for (size_t i = 0; i < t->overlays.n; i++) {
        if (t->overlays.v[i].comp != c) continue;
        tui_component_t *pf = t->overlays.v[i].prev_focus;
        tui_node_t *layer = tui_surface_region(t->surface, TUI_REGION_LAYER), *sheet = t->overlays.v[i].node;
        tui_node_remove(layer, tui_node_parent(sheet) == layer ? sheet : c->node);
        tui_node_unref(sheet);
        mount_leave(c);
        memmove(t->overlays.v + i, t->overlays.v + i + 1, (t->overlays.n - i - 1) * sizeof(overlay_t));
        t->overlays.n--;
        /* fix up later overlays that remembered c as their previous focus */
        for (size_t j = 0; j < t->overlays.n; j++)
            if (t->overlays.v[j].prev_focus == c) t->overlays.v[j].prev_focus = pf;
        if (t->focus == c) tui_set_focus(t, t->overlays.n ? t->overlays.v[t->overlays.n - 1].comp : pf);
        tui_request_render(t);
        return;
    }
}

void tui_overlay_aside(tui_t *t, tui_component_t *c) {
    for (size_t i = 0; i < t->overlays.n; i++)
        if (t->overlays.v[i].comp == c) t->overlays.v[i].aside = true;
}

bool tui_overlay_modal(const tui_t *t) { return t->overlays.n && !(t->native && t->overlays.v[t->overlays.n - 1].aside); }

bool tui_overlay_visible(const tui_t *t) {
    return tui_overlay_modal(t) || (t->overlays.n && t->overlays.v[t->overlays.n - 1].comp == t->focus);
}

void tui_focus_forget(tui_t *t, tui_component_t *c) {
    for (size_t i = 0; i < t->overlays.n; i++)
        if (t->overlays.v[i].prev_focus == c) t->overlays.v[i].prev_focus = NULL;
}

static char *composite_line(const char *base, const char *ol, int col, int ow, int width) {
    sb_t b = SB_INIT;
    char *before = tui_slice_cols(base, 0, col);
    sb_append(&b, before);
    tui_sb_spaces(&b, col - tui_visible_width(before));
    free(before);
    sb_append(&b, TUI_RESET);
    char *mid = tui_truncate_to_width(ol, ow, "");
    sb_append(&b, mid);
    sb_append(&b, TUI_RESET);
    sb_append(&b, TUI_LINK_CLOSE);
    tui_sb_spaces(&b, ow - tui_visible_width(mid));
    free(mid);
    int rest = width - col - ow;
    if (rest > 0) {
        char *after = tui_slice_cols(base, col + ow, rest);
        sb_append(&b, after);
        free(after);
    }
    return sb_detach(&b);
}

static void composite_overlays(tui_t *t, strvec_t *lines, int width, int height) {
    for (size_t oi = 0; oi < t->overlays.n; oi++) {
        overlay_t *o = &t->overlays.v[oi];
        int ow = overlay_width(&o->opts, width);
        int col = o->opts.width != 0 ? (width - ow) / 2 : MIN(MAX(0, o->opts.margin_x), width - 1);
        const strvec_t *ol = mount_rows(t, o->comp, ow, 0);
        int maxh = o->opts.max_height > 0 ? MIN(o->opts.max_height, height) : height;
        int oh = MIN((int)ol->n, maxh);
        if (oh <= 0) continue;
        int off = MAX(0, o->opts.offset_y);
        /* region: last `vh` rows of content (padding content when shorter than the overlay) */
        int need = o->fill ? height : oh + off;
        while ((int)lines->n < need && (int)lines->n < height) strvec_push(lines, "");
        int vh = MIN(height, (int)lines->n);
        int vstart = (int)lines->n - vh;
        int row;
        if (o->opts.anchor == TUI_ANCHOR_TOP) row = off;
        else if (o->opts.anchor == TUI_ANCHOR_CENTER) row = (vh - oh) / 2;
        else row = vh - off - oh;
        if (row < 0) row = 0;
        for (int i = 0; i < oh && row + i < vh; i++) {
            size_t idx = (size_t)(vstart + row + i);
            char *nl = composite_line(lines->v[idx], ol->v[i], col, ow, width);
            free(lines->v[idx]);
            lines->v[idx] = nl;
        }
    }
}

/* ---------- renderer ---------- */

typedef struct {
    int row, col;
    bool found;
} cursor_pos_t;

static void strip_markers(char *s) {
    static const char M[] = TUI_CURSOR_MARKER;
    size_t ml = sizeof M - 1;
    char *p;
    while ((p = strstr(s, M))) memmove(p, p + ml, strlen(p + ml) + 1);
}

static cursor_pos_t extract_cursor(strvec_t *lines, int height) {
    cursor_pos_t cp = {0, 0, false};
    int top = MAX(0, (int)lines->n - height);
    for (int i = (int)lines->n - 1; i >= 0; i--) {
        char *s = lines->v[i];
        char *m = strstr(s, TUI_CURSOR_MARKER);
        if (!m) continue;
        if (!cp.found && i >= top) {
            cp.found = true;
            cp.row = i;
            cp.col = tui_visible_width_n(s, (size_t)(m - s));
        }
        strip_markers(s);
    }
    return cp;
}

/* omp dropCutImages(rows, 0): a direct-placement image row whose block starts above row 0 (its rows were cut away)
 * keeps its row reserved instead of drawing over the rows above */
static void drop_cut_images(strvec_t *lines) {
    for (size_t i = 0; i < lines->n; i++) {
        if (!tui_is_image_line(lines->v[i]) || tui_image_lift(lines->v[i]) <= (int)i) continue;
        free(lines->v[i]);
        lines->v[i] = xstrdup("\x1b[0m");
    }
}

static void normalize_lines(strvec_t *lines, int width) {
    for (size_t i = 0; i < lines->n; i++) {
        char *s = lines->v[i];
        if (tui_is_image_line(s)) continue; /* image rows are written verbatim (no fitting, no terminator) */
        size_t n = 0;
        bool tab = false;
        for (; s[n]; n++) {
            if (s[n] == '\n' || s[n] == '\r') s[n] = ' ';
            tab |= s[n] == '\t';
        }
        /* only a tab takes more cells than bytes */
        if ((tab || n > (size_t)width) && tui_visible_width_n(s, n) > width) {
            char *tr = tui_truncate_to_width(s, width, "");
            free(s);
            s = tr;
            n = strlen(s);
        }
        s = xrealloc(s, n + sizeof LINE_TERMINATOR);
        memcpy(s + n, LINE_TERMINATOR, sizeof LINE_TERMINATOR);
        lines->v[i] = s;
    }
}

static void move_rows(tui_term_t *tm, int delta) {
    if (delta > 0) tui_term_printf(tm, "\x1b[%dB", delta);
    else if (delta < 0) tui_term_printf(tm, "\x1b[%dA", -delta);
}

static void position_cursor(tui_t *t, const cursor_pos_t *cp, int total) {
    tui_term_t *tm = t->term;
    if (!cp->found || total <= 0) {
        if (!tm->cursor_hidden) tui_term_cursor_show(tm, false);
        return;
    }
    int row = MIN(MAX(cp->row, 0), total - 1);
    move_rows(tm, row - t->hw_row);
    tui_term_printf(tm, "\x1b[%dG", cp->col + 1);
    t->hw_row = row;
    if (t->show_hw_cursor) {
        if (tm->cursor_hidden) tui_term_cursor_show(tm, true);
    } else if (!tm->cursor_hidden) {
        tui_term_cursor_show(tm, false);
    }
}

/* plain-text excerpt of a frame line for the debug log */
static char *dbg_excerpt(const char *s) {
    if (!s) return xstrdup("");
    char *p = tui_strip_ansi(s);
    if (strlen(p) > 60) p[60] = 0;
    return p;
}

static void dbg_note(tui_t *t, const char *kind, int first, const char *old_line, const char *new_line) {
    t->frame_kind = kind;
    if (!t->dbg) return;
    t->dbg_first = first;
    free(t->dbg_old);
    free(t->dbg_new);
    t->dbg_old = old_line ? dbg_excerpt(old_line) : NULL;
    t->dbg_new = new_line ? dbg_excerpt(new_line) : NULL;
}

/* omp PAINT_BEGIN / PAINT_END: hide the cursor, open the synchronized update and disable autowrap
 * while a frame is written (a full-width row never leaves a pending wrap behind). */
/* one-time Kitty transmits precede the placements that use them */
static void write_transmits(tui_term_t *tm) {
    char *tx = tui_image_take_pending();
    if (tx) {
        tui_term_puts(tm, tx);
        free(tx);
    }
}

static void paint_begin(tui_t *t) {
    tui_term_t *tm = t->term;
    /* the hide goes inside the synchronized update: kitty snapshots cursor visibility at ?2026h, so a hide written
     * before it flashes a visible cursor on every animation tick (omp 4e8887a0ce) */
    tui_term_sync_begin(tm);
    if (!tm->cursor_hidden) tui_term_cursor_show(tm, false);
    write_transmits(tm);
    tui_term_puts(tm, "\x1b[?7l");
}

/* One row rewrite at column 0 (omp #lineRewriteSequence): an ASCII row is written, then erased to
 * the end of the line (no EL when it fills the row: EL there would eat the last cell), so the row
 * never shows blank on terminals without synchronized output. A row with non-ASCII text is erased
 * first (the width model can over-count it and leave stale cells). */
static void write_row(tui_term_t *tm, const char *line, int width) {
    if (tui_is_image_line(line)) {
        /* an image row: erase it, then for a direct placement painting rows above (SIXEL / iTerm2 have no
         * delete command and composite over old pixels) erase those rows too before the image is drawn */
        tui_term_puts(tm, "\x1b[2K");
        int lift = tui_image_lift(line);
        if (lift > 0 && tui_image_protocol() != TUI_IMG_KITTY) {
            tui_term_printf(tm, "\x1b[%dA", lift);
            for (int i = 0; i < lift; i++) tui_term_puts(tm, "\x1b[2K\x1b[B");
        }
        tui_term_puts(tm, line);
        return;
    }
    for (const unsigned char *p = (const unsigned char *)line; *p; p++) {
        if (*p >= 0x80) {
            tui_term_puts(tm, "\x1b[0m\x1b[K");
            tui_term_puts(tm, line);
#ifdef _WIN32
            tui_term_puts(tm, "\r"); /* see below */
#endif
            return;
        }
    }
    tui_term_puts(tm, line);
    if (tui_visible_width(line) < width) tui_term_puts(tm, "\x1b[K");
#ifdef _WIN32
    /* omp #lineRewriteSequence (#9783): every rewrite ends at column zero. ConPTY materializes a full row's pending
     * wrap before the next cursor move even with autowrap off; on the bottom row that is an untracked scroll that
     * leaks the status line and borders into the transcript. */
    tui_term_puts(tm, "\r");
#endif
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* the TuiPaint of the frame just written */
static void emit_paint(tui_t *t, const strvec_t *lines, int width, int height) {
    tui_painted_t p = {.columns = width, .rows = height, .alt = t->alt};
    int n = (int)lines->n;
    if (t->alt) {
        p.viewport = (const char *const *)lines->v;
        p.nviewport = (size_t)MIN(n, height);
    } else {
        p.reset = str_eq(t->frame_kind, "full:request") || str_eq(t->frame_kind, "full:resize");
        int com = clampi(t->committed, 0, n);
        int from = p.reset ? 0 : clampi(t->paint_committed, 0, com);
        p.history = (const char *const *)lines->v + from;
        p.nhistory = (size_t)(com - from);
        t->paint_committed = com;
        int top = clampi(t->viewport_top, 0, n), end = MIN(n, top + height);
        p.viewport = (const char *const *)lines->v + top;
        p.nviewport = (size_t)(end - top);
    }
    t->paint_fn(t->paint_ud, &p);
}

void tui_set_paint_listener(tui_t *t, tui_paint_fn fn, void *ud) {
    t->paint_fn = fn;
    t->paint_ud = ud;
    t->paint_committed = t->committed > 0 ? t->committed : 0;
}

static void finish_frame(tui_t *t, strvec_t *lines, const cursor_pos_t *cp, int width, int height) {
    if (t->paint_fn) emit_paint(t, lines, width, height);
    position_cursor(t, cp, (int)lines->n);
    tui_term_puts(t->term, "\x1b[?7h");
    tui_term_sync_end(t->term);
    if (t->dbg) {
        fprintf(t->dbg, "%lld frame=%d kind=%s bytes=%zu prev=%zu new=%zu vtop=%d committed=%d hold=%d first=%d",
                (long long)mono_ms(), t->render_count, t->frame_kind ? t->frame_kind : "?", t->term->out.len, t->prev.n,
                lines->n, t->viewport_top, t->committed, t->hold == INT_MAX ? -1 : t->hold, t->dbg_first);
        if (t->dbg_old || t->dbg_new)
            fprintf(t->dbg, " old=\"%s\" new=\"%s\"", t->dbg_old ? t->dbg_old : "", t->dbg_new ? t->dbg_new : "");
        fputc('\n', t->dbg);
        free(t->dbg_old);
        free(t->dbg_new);
        t->dbg_old = t->dbg_new = NULL;
        t->dbg_first = -1;
    }
    t->frame_kind = NULL;
    tui_term_flush(t->term);
    t->last_cost = (int)(mono_ms() - t->last_render);
    strvec_free(&t->prev);
    t->prev = *lines;
    memset(lines, 0, sizeof *lines);
    block_marks_t marks = t->prev_blocks;
    t->prev_blocks = t->blocks;
    t->blocks = marks;
    t->blocks.n = 0;
    t->prev_width = width;
    t->prev_height = height;
    t->have_frame = true;
    t->render_count++;
    if (!t->alt && t->prev.n > 0 && (int)t->prev.n - t->viewport_top >= height) {
        t->at_bottom = true;
        t->dock_span = INT_MAX;
    }
    if (!t->alt) { /* a normal-screen frame commits the geometry: the burst is over */
        memset(&t->burst, 0, sizeof t->burst);
        t->replay_w = t->replay_h = 0;
        t->append_replay = t->force_repaint = false;
        t->resize_top = -1;
        t->probe_hidden = false;
    }
}

/* erase the rows below the cursor's (the cursor may sit in the last column of a full row, where ED 0
 * would also erase that cell); only used when a row below exists */
#define ERASE_BELOW "\x1b[1B\r\x1b[J\x1b[1A"

/* Write rows [from, to) one per screen row starting at the cursor's row (column 0 after the first).
 * Rows past the bottom scroll the screen, pushing its top rows into native scrollback. */
/* tmux expires a synchronized update after a second: a large rebuild replay renews it as it streams */
#define SYNC_RENEW_BYTES (16 * 1024)

static void write_run(tui_t *t, const strvec_t *lines, int from, int to, bool *any, int width) {
    for (int i = from; i < to; i++) {
        if (*any) tui_term_puts(t->term, "\r\n");
        write_row(t->term, lines->v[i], width);
        *any = true;
        if (t->renew_sync && t->term->out.len - t->sync_mark >= SYNC_RENEW_BYTES) {
            tui_term_puts(t->term, "\x1b[?2026h");
            t->sync_mark = t->term->out.len;
        }
    }
}

/* The frame rows to write so held rows (tui_hold_history) never reach scrollback: [0, h) and the
 * screen's worth of tail when the rows between would scroll out, else everything. Starts at screen row
 * `r0`, updates viewport_top / committed / hw_row. */
static void write_from_top(tui_t *t, const strvec_t *lines, int c, int r0, int width, int height) {
    int nn = (int)lines->n, h = MIN(MAX(t->hold, c), nn);
    int cs = MAX(c, 0);
    bool any = false;
    int written;
    if (nn - height > h) { /* held rows would scroll out: skip them, show the tail */
        write_run(t, lines, cs, h, &any, width);
        write_run(t, lines, nn - height, nn, &any, width);
        written = (h - cs) + height;
        t->viewport_top = nn - height;
        t->committed = h;
    } else {
        write_run(t, lines, cs, nn, &any, width);
        written = nn - cs;
        int scrolled = MAX(0, r0 + written - height);
        t->viewport_top = cs - r0 + scrolled;
        t->committed = t->viewport_top;
    }
    if (r0 + written < height) tui_term_puts(t->term, ERASE_BELOW);
    t->hw_row = MAX(t->viewport_top, nn - 1);
}

/* Write every row: the first frame from where the cursor is, or (clear) after erasing the screen and
 * scrollback. Clearing is reserved for explicit full requests (session replace, transcript
 * rebuild): omp's destructive reset (`clearScrollback`). */
/* Smallest settled tmux rebuild replay preceded by the `Rebuilding…` notice (omp
 * #RESIZE_REBUILD_NOTICE_MIN_BYTES): tmux holds the replay's synchronized update until it ends, so the
 * notice stays up exactly as long as tmux takes to ingest it; a smaller replay would only flash it. */
#define RESIZE_REBUILD_NOTICE_MIN_BYTES ((size_t)7 * 1024 * 1024)

/* omp #rebuildNoticeSequence: the bottom-row notice, closed as its own synchronized update so tmux forwards
 * it before the replay starts a new hold; cursor save/restore and no newline keep it out of scrollback, and
 * the replay's ED2 erases it */
static char *rebuild_notice(const tui_term_t *tm, int width, int height) {
    char *label = tui_truncate_to_width("\u21bb Rebuilding\u2026", width, "");
    char *s = xasprintf("%s\x1b[?25l\x1b[?7l\x1b" "7\x1b[%d;1H\x1b[0m\x1b[2K%s" LINE_TERMINATOR "\x1b" "8\x1b[?7h%s",
                        tm->sync_output ? "\x1b[?2026h" : "", height, label, tm->sync_output ? "\x1b[?2026l" : "");
    free(label);
    return s;
}

/* Write every row: the first frame from where the cursor is, or (clear) after erasing the screen and
 * scrollback. Clearing is reserved for explicit full requests (session replace, transcript
 * rebuild) and a settled resize in rebuild mode: omp's destructive reset (`clearScrollback`). */
static void full_render(tui_t *t, strvec_t *lines, const cursor_pos_t *cp, int width, int height, bool clear) {
    tui_term_t *tm = t->term;
    size_t mark = tm->out.len;
    paint_begin(t);
    int r0;
    bool fused_exit = false;
    if (clear) {
        /* a settled resize borrow's exit rides in this update: the terminal goes from the resize frame
         * straight to the rebuilt screen (an entry no frame carried yet goes first) */
        if (t->pending_alt_exit) {
            if (t->pending_alt_enter) tui_term_puts(tm, t->pending_alt_enter);
            tui_term_puts(tm, t->pending_alt_exit);
            free(t->pending_alt_enter);
            free(t->pending_alt_exit);
            t->pending_alt_enter = t->pending_alt_exit = NULL;
            t->resize_alt_exit_fused = false;
            fused_exit = true;
        }
        tui_term_puts(tm, LINE_TERMINATOR);
        tui_term_clear_screen(tm, true);
        /* a destructive reset purges every Kitty image (text erases leave placements painted), after the erases: d=A
         * removes only on-screen placements, and a terminal that keeps a scrollback-anchored one moves it to the
         * top-left when ED3 erases its row (omp 9eaf37275e); the live ones are transmitted again */
        /* the first frame's clear (clearInitialTerminalHistory) finds no image of ours on the terminal: the ones queued
         * so far have not been written yet, and re-queuing them would transmit each twice */
        char *purge = t->have_frame ? tui_image_reset_display() : NULL;
        if (purge) tui_term_puts(tm, purge);
        free(purge);
        write_transmits(tm);
        t->full_count++;
        r0 = 0;
        t->renew_sync = t->resize_mode == TUI_RESIZE_REBUILD && tm->sync_output && tui_inside_tmux();
        t->sync_mark = mark;
    } else {
        tui_term_puts(tm, "\r");
        r0 = t->start_screen_row;
    }
    write_from_top(t, lines, -r0, r0, width, height);
    if (t->renew_sync && !fused_exit && t->replay_w && tm->out.len - mark >= RESIZE_REBUILD_NOTICE_MIN_BYTES) {
        char *notice = rebuild_notice(tm, width, height);
        sb_t b = SB_INIT;
        sb_appendn(&b, tm->out.s, mark);
        sb_append(&b, notice);
        sb_appendn(&b, tm->out.s + mark, tm->out.len - mark);
        sb_free(&tm->out);
        tm->out = b;
        free(notice);
    }
    t->renew_sync = false;
    finish_frame(t, lines, cp, width, height);
}

/* ---------- settled resize (omp tui.ts resize transaction, tui.resizeScrollback) ---------- */

/* quiet window before a resize burst settles, and the longest wait for its anchor's CPR reply */
#define RESIZE_SETTLE_MS 120
#define RESIZE_PROBE_TIMEOUT_MS 200

static int query_cursor_row_ms(tui_t *t, int timeout_ms);

void tui_set_resize_scrollback(tui_t *t, tui_resize_scrollback_t mode) { t->resize_mode = mode; }
tui_resize_scrollback_t tui_resize_scrollback(const tui_t *t) { return t->resize_mode; }

tui_resize_scrollback_t tui_resize_scrollback_parse(const char *s, tui_resize_scrollback_t dflt) {
    if (str_eq(s, "append")) return TUI_RESIZE_APPEND;
    if (str_eq(s, "rebuild")) return TUI_RESIZE_REBUILD;
    if (str_eq(s, "preserve")) return TUI_RESIZE_PRESERVE;
    return dflt;
}

/* PI_TUI_RESIZE_IN_PLACE=1|true forces the in-place resize, 0|false the alternate-screen borrow; -1: unset */
static int resize_in_place_override(void) {
    const char *o = getenv("PI_TUI_RESIZE_IN_PLACE");
    if (!o) return -1;
    if (!strcmp(o, "1") || !strcmp(o, "true")) return 1;
    if (!strcmp(o, "0") || !strcmp(o, "false")) return 0;
    return -1;
}

/* omp #resizeRepaintsInPlace: Warp re-reports its size on alt-buffer toggles (a borrow would loop on its
 * own echo), so it repaints the settled screen in place with no history refresh; a multiplexer owns the grid
 * and consumes the toggles itself */
static bool resize_repaints_in_place(void) {
    int o = resize_in_place_override();
    if (o >= 0) return o == 1;
    /* Herdr: an alt-screen switch toggles its scrollbar gutter, changing the pane width by one column and looping
     * resize -> ?1049h/l -> SIGWINCH (omp 6c4ac09bd7) */
    if (tui_inside_herdr()) return true;
    if (tui_inside_multiplexer()) return false;
#ifndef _WIN32
    /* a Herdr desktop (herdr-core) pane sets HC_TERMINAL_ID: the core keeps the history and an ED3 replay erases it,
     * so it repaints in place outside a multiplexer (Orca is an outer app, not one) and outside native Windows ConPTY
     * (omp 8451265d2f, 675bc8c981, 67374e2a85; under WSL the core's own Linux pty owns the grid) */
    const char *hc = env_get("HC_TERMINAL_ID");
    if (hc && *hc) return true;
#endif
    return str_ieq(env_get("TERM_PROGRAM"), "warpterminal");
}

/* omp #resizeAvoidsAltBuffer: tmux ends a synchronized update early when the alternate buffer is restored,
 * so a synchronized rebuild there stays on the main buffer */
static bool resize_avoids_alt(const tui_t *t) {
    if (resize_repaints_in_place()) return true;
    return !t->resize_alt && !t->pending_alt_exit && resize_in_place_override() != 0 &&
           t->resize_mode == TUI_RESIZE_REBUILD && t->term->sync_output && tui_inside_tmux();
}

/* rows [start, end) of a painted window re-measured at `width` (every terminal rewraps on a width change) */
static int reflowed_rows(const strvec_t *w, int start, int end, int width) {
    int rows = 0;
    for (int i = MAX(0, start); i < MIN(end, (int)w->n); i++)
        rows += MAX(1, (tui_visible_width(w->v[i]) + MAX(1, width) - 1) / MAX(1, width));
    return rows;
}

/* keyboard enhancement and alternate scroll around the borrowed buffer (omp #keyboardEnhancementEnter /
 * #altScreenExit, switchScreen: DEC 1007 is set only while the alternate screen is up) */
static char *alt_enter_seq(tui_term_t *tm) {
    const char *scroll = tui_term_alt_scroll_switch(tm, true);
    if (tm->kitty_active) return xasprintf("\x1b[?1049h\x1b[>%du%s", tm->kitty_flags, scroll);
    return xasprintf("\x1b[?1049h%s%s", tm->modify_other_keys ? "\x1b[>4;2m" : "", scroll);
}

static char *alt_exit_seq(tui_term_t *tm) {
    const char *scroll = tui_term_alt_scroll_switch(tm, false);
    if (tm->kitty_active) return xasprintf("\x1b[<u%s\x1b[?1049l\x1b[=%d;1u", scroll, tm->kitty_flags);
    return xasprintf("%s\x1b[?1049l", scroll);
}

static void latch_full(tui_t *t) {
    pthread_mutex_lock(&t->mu);
    t->full_pending = true;
    t->render_pending = true;
    pthread_mutex_unlock(&t->mu);
}

/* One SIGWINCH step of the coalesced burst (omp #trackResizeBurst) */
static void track_burst(tui_t *t) {
    int cols = t->term->cols, rows = t->term->rows;
    int last = t->burst.last_height ? t->burst.last_height : t->prev_height;
    if (rows > last) t->burst.grew = true;
    if (rows < last) t->burst.shrank = true;
    t->burst.last_height = rows;
    t->burst.pull += MAX(0, rows - last);
    if (cols != t->prev_width) t->burst.width_changed = true;
    if (cols != t->prev_width || rows != t->prev_height) t->burst.resized = true;
}

/* the rows on screen when the burst began, for the live-viewport erase and the settled anchor */
static void stash_window(tui_t *t) {
    strvec_free(&t->probe_window);
    int vt = t->viewport_top, pn = (int)t->prev.n;
    int from = MAX(vt, 0), to = MIN(pn, vt + t->prev_height);
    for (int i = from; i < to; i++) strvec_push(&t->probe_window, t->prev.v[i]);
    t->probe_top = MAX(0, -vt);
    t->probe_offset = MAX(0, t->hw_row - from);
    t->probe_hidden = t->committed >= 0 && t->committed < vt;
    t->probe_committed = t->committed;
}

/* omp #eraseBelowRow: erase `row` and below, absolute, never a full-screen clear (tmux archives those) */
static char *erase_below_row(int row, int height) {
    int top = MAX(0, MIN(row, MAX(0, height - 1)));
    if (top > 0) return xasprintf("\x1b[%d;1H\x1b[J", top + 1);
    if (height <= 1) return xstrdup("\x1b[1;1H\x1b[2K");
    return xstrdup("\x1b[1;1H\x1b[2K\x1b[2;1H\x1b[J\x1b[1;1H");
}

/* omp #eraseBelowCursorRow: the cursor's row and below, cursor-relative, never from the first cell */
static const char *erase_below_cursor_row(int width, int height) {
    if (height <= 1) return "\r\x1b[2K";
    if (width > 1) return "\r\x1b[2K\x1b[C\x1b[J\r";
    return "\r\x1b[2K\x1b" "7\x1b[B\x1b[J\x1b" "8";
}

/* omp #liveViewportResizeErase: blank the live rows on the normal screen before the burst waits out the drag,
 * so a reflow-driven scroll can only push committed rows (or blanks) into scrollback; the cursor ends on the
 * viewport's top row. Multiplexers skip it (an immediate erase races the pane re-layout). */
static char *live_viewport_erase(tui_t *t) {
    if (!t->have_frame || t->probe_window.n == 0 || tui_inside_multiplexer()) return xstrdup("");
    int cols = MAX(1, t->term->cols), rows = MAX(1, t->term->rows);
    if (rows < t->prev_height) {
        int stale = reflowed_rows(&t->probe_window, 0, (int)t->probe_window.n, cols);
        char *e = erase_below_row(MAX(0, MIN(t->probe_top, rows - stale)), rows);
        char *r = xasprintf("\x1b[?25l%s", e);
        free(e);
        return r;
    }
    int up = reflowed_rows(&t->probe_window, 0, t->probe_offset, cols);
    if (up > 0) return xasprintf("\x1b[?25l\x1b[%dA%s", up, erase_below_cursor_row(cols, rows));
    return xasprintf("\x1b[?25l%s", erase_below_cursor_row(cols, rows));
}

/* omp #prepareResizeReplay: latch the settled history refresh, keyed on the whole burst (a drag that ends
 * where it started has still rewrapped retained history). rebuild: the destructive reset, when the width
 * moved or a step shrank the height; append: a current-width replay below retained history, on a width
 * change only (a height change reflows nothing); preserve and Warp: nothing. */
static void prepare_resize_replay(tui_t *t, int width, int height) {
    bool wc = t->burst.width_changed || width != t->prev_width;
    bool resized = t->burst.resized || wc || height != t->prev_height;
    if (!t->have_frame || !resized || (t->replay_w == width && t->replay_h == height) ||
        t->resize_mode == TUI_RESIZE_PRESERVE || resize_repaints_in_place())
        return;
    t->replay_w = width;
    t->replay_h = height;
    if (t->full_pending) {
        t->force_repaint = true;
        return;
    }
    if (t->resize_mode == TUI_RESIZE_REBUILD) {
        if (!wc && !t->burst.shrank) return;
        latch_full(t);
        t->force_repaint = true;
        return;
    }
    if (!wc) return;
    t->append_replay = true;
    t->force_repaint = true;
}

/* omp #resolveResizeAnchor: where the viewport's top row landed after the terminal reflowed the normal
 * buffer. `reported` is the parked cursor's 0-based CPR row, -1 when the probe timed out. */
static void resolve_resize_anchor(tui_t *t, int reported) {
    t->resize_inplace = false;
    int w = MAX(1, t->term->cols), h = MAX(1, t->term->rows);
    const strvec_t *win = &t->probe_window;
    int stale = reflowed_rows(win, 0, (int)win->n, w);
    int above = reflowed_rows(win, 0, t->probe_offset, w);
    int reported_top = reported < 0 ? t->probe_top : reported - above;
    int top;
    if (tui_inside_multiplexer()) {
        if (reported >= 0) {
            /* tmux can grow its grid before SIGWINCH arrives; a previously full viewport that no longer
             * reaches the bottom may have been damaged, so rebuild-mode replays its history instead */
            if (t->resize_mode == TUI_RESIZE_REBUILD && tui_inside_tmux() && !resize_repaints_in_place() &&
                t->burst.grew && t->probe_top + (int)win->n >= t->prev_height && reported_top + stale < h)
                latch_full(t);
            top = MAX(0, reported_top);
        } else if (h < t->prev_height && !t->burst.grew) {
            /* clip model: rows below the cursor are discarded first, the rest of the shrink pushes top rows */
            int parked = t->probe_top + above, shrink = t->prev_height - h;
            int discarded = MIN(shrink, MAX(0, t->prev_height - 1 - parked));
            top = MAX(0, t->probe_top - MAX(0, shrink - discarded));
        } else {
            top = MAX(0, t->probe_top + t->burst.pull);
        }
    } else {
        /* direct terminals rewrap bottom-preserving: the top cannot exceed `height - staleRows` */
        int fallback = reported < 0 && t->burst.grew ? t->probe_top + t->burst.pull : reported_top;
        top = MAX(0, MIN(fallback, h - stale));
    }
    t->resize_top = MIN(top, MAX(0, h - 1));
    t->force_repaint = true;
    tui_request_render(t);
}

/* omp #beginResizeAnchorProbe: ask the parked cursor's row (CSI 6n), once more on a multiplexer or after a
 * grow when no reply came, then anchor the settled repaint */
static void resize_anchor_probe(tui_t *t) {
    int reported = -1;
    if (t->term->is_tty && t->started) {
        int row = query_cursor_row_ms(t, RESIZE_PROBE_TIMEOUT_MS);
        if (row <= 0 && (tui_inside_multiplexer() || t->burst.grew)) row = query_cursor_row_ms(t, RESIZE_PROBE_TIMEOUT_MS);
        if (row > 0) reported = row - 1;
    }
    resolve_resize_anchor(t, reported); /* input read around the reply waits in the decoder for the loop */
}

/* omp #settleResizeAltPaint: end the borrow. A settle that rebuilds history fuses the exit into the
 * destructive reset's write; every other settle restores the normal screen and probes its anchor. */
static void settle_resize_alt(tui_t *t) {
    t->resize_alt = false;
    t->suppress_resize_until = mono_ms() + 100;
    char *exit = alt_exit_seq(t->term);
    if (!t->pending_alt_exit) {
        if (t->resize_mode == TUI_RESIZE_REBUILD) prepare_resize_replay(t, t->term->cols, t->term->rows);
        if (t->full_pending) {
            t->pending_alt_exit = exit;
            t->resize_alt_exit_fused = true;
            tui_request_render(t);
            return;
        }
    }
    if (t->pending_alt_enter) tui_term_puts(t->term, t->pending_alt_enter);
    free(t->pending_alt_enter);
    t->pending_alt_enter = NULL;
    tui_term_puts(t->term, exit);
    free(exit);
    tui_term_flush(t->term);
    resize_anchor_probe(t);
}

static void resize_settle(void *ud) {
    tui_t *t = ud;
    t->settle_timer = 0;
    if (t->resize_alt) {
        settle_resize_alt(t);
    } else if (t->resize_inplace) {
        prepare_resize_replay(t, t->term->cols, t->term->rows);
        if (t->full_pending) {
            t->resize_inplace = false;
            tui_request_render(t);
            return;
        }
        resize_anchor_probe(t);
    }
}

static void arm_settle(tui_t *t) {
    if (t->settle_timer) tui_remove_timer(t, t->settle_timer);
    t->settle_timer = tui_add_timer(t, RESIZE_SETTLE_MS, false, resize_settle, t);
}

/* omp #beginResizeInPlacePaint: wait out the drag with the old screen visible (no paints), then rebuild
 * under synchronized output (tmux) or repaint at the probed anchor (Warp) */
static void begin_resize_inplace(tui_t *t) {
    track_burst(t);
    if (!t->resize_inplace) {
        stash_window(t);
        char *erase = live_viewport_erase(t);
        if (*erase) {
            tui_term_puts(t->term, erase);
            tui_term_flush(t->term);
            t->term->cursor_hidden = true;
            t->probe_offset = 0; /* the erase parked the cursor on the viewport's top row */
        }
        free(erase);
    }
    t->resize_inplace = true;
    arm_settle(t);
}

/* omp #beginResizeAltPaint: borrow the alternate screen for history-free resize frames. The live-viewport
 * erase and the buffer switch ride in the first resize frame's synchronized update. */
static void begin_resize_alt(tui_t *t) {
    track_burst(t);
    if (!t->resize_alt && t->resize_alt_exit_fused) {
        /* the settled rebuild has not been written yet, so the terminal never left the borrowed buffer */
        t->resize_alt = true;
        free(t->pending_alt_exit);
        t->pending_alt_exit = NULL;
        t->resize_alt_exit_fused = false;
    } else if (!t->resize_alt) {
        t->resize_alt = true;
        stash_window(t);
        char *erase = live_viewport_erase(t);
        if (*erase) t->probe_offset = 0;
        char *enter = alt_enter_seq(t->term);
        free(t->pending_alt_enter);
        t->pending_alt_enter = xasprintf("%s%s", erase, enter);
        free(erase);
        free(enter);
    }
    arm_settle(t);
    tui_request_render(t);
}

/* Windows Terminal applies font and cell size settings live, which resizes the grid: its settings are re-read once a
 * burst of resizes settles (WT_CELL_REREAD_MS) */
#define WT_CELL_REREAD_MS 250

static void wt_cell_reread(void *ud) {
    tui_t *t = ud;
    t->wt_cell_timer = 0;
    if (!t->started || !tui_set_cell_aspect(tui_wt_cell_aspect())) return;
    tui_component_invalidate(&t->root->base); /* images lay out again in the new cell */
    tui_request_full_render(t);
}

static void reflow_settled(void *ud) {
    tui_t *t = ud;
    t->reflow_timer = 0;
    tui_request_render(t);
}

/* The width may have changed: what is live follows at once, the settled transcript when the size has been quiet, since it is
 * sent whole again. */
static void native_resize(tui_t *t) {
    if (t->reflow_timer) tui_remove_timer(t, t->reflow_timer);
    t->reflow_timer = tui_add_timer(t, RESIZE_SETTLE_MS, false, reflow_settled, t);
    tui_request_render(t);
}

void tui_handle_resize(tui_t *t) {
    if (t->native) {
        tui_host_resized(t->host);
        native_resize(t);
        return;
    }
    if (t->wt_cell && t->started) {
        if (t->wt_cell_timer) tui_remove_timer(t, t->wt_cell_timer);
        t->wt_cell_timer = tui_add_timer(t, WT_CELL_REREAD_MS, false, wt_cell_reread, t);
    }
    tui_component_invalidate(&t->root->base);
    if (t->fs.on && !t->alt) { /* the alternate screen repaints whole at the new size */
        t->fs.repaint = true;
        tui_request_render(t);
        return;
    }
    if (!t->have_frame || t->alt) { /* a fullscreen page just repaints at the new size */
        tui_request_render(t);
        return;
    }
    if (mono_ms() < t->suppress_resize_until) { /* right after a borrow settled: no new borrow */
        tui_request_render(t);
        return;
    }
    if (resize_avoids_alt(t)) begin_resize_inplace(t);
    else begin_resize_alt(t);
}

/* drop a resize transaction (suspend, shutdown): leave a borrowed buffer whose entry was written */
static void resize_abort(tui_t *t) {
    if (t->settle_timer) tui_remove_timer(t, t->settle_timer);
    t->settle_timer = 0;
    if ((t->resize_alt || t->resize_alt_exit_fused) && !t->pending_alt_enter) {
        char *exit = alt_exit_seq(t->term);
        tui_term_puts(t->term, exit);
        free(exit);
    }
    free(t->pending_alt_enter);
    free(t->pending_alt_exit);
    t->pending_alt_enter = t->pending_alt_exit = NULL;
    t->resize_alt = t->resize_alt_exit_fused = t->resize_inplace = false;
    memset(&t->burst, 0, sizeof t->burst);
    t->replay_w = t->replay_h = 0;
    t->append_replay = t->force_repaint = false;
    t->resize_top = -1;
}

/* One frame on the borrowed resize screen: the frame's tail, repainted whole. The normal screen's
 * accounting is untouched (omp #renderResizeAltFrame: a transient buffer, not a session paint). */
static void paint_resize_alt(tui_t *t, strvec_t *lines, const cursor_pos_t *cp, int width, int height) {
    tui_term_t *tm = t->term;
    paint_begin(t);
    if (t->pending_alt_enter) {
        tui_term_puts(tm, t->pending_alt_enter);
        free(t->pending_alt_enter);
        t->pending_alt_enter = NULL;
    }
    /* the viewport paints at the row it held when the burst began, so a short session does not jump to the bottom
     * mid-drag; one that reached the bottom stays there, its tail moving up only as far as a shrink needs (omp
     * 301474336f) */
    int nn = (int)lines->n, rows = MIN(nn, height);
    int top = MAX(0, MIN(MAX(0, -t->viewport_top), height - rows)), first = nn - rows;
    tui_term_puts(tm, "\x1b[H");
    if (top > 0) tui_term_puts(tm, "\x1b[J");
    tui_term_printf(tm, "\x1b[%d;1H", top + 1);
    bool any = false;
    write_run(t, lines, first, nn, &any, width);
    if (top + rows < height) tui_term_puts(tm, rows ? ERASE_BELOW : "\x1b[J");
    if (cp->found && lines->n) {
        int crow = top + MIN(cp->row, nn - 1) - first;
        tui_term_printf(tm, "\x1b[%d;%dH", MAX(0, MIN(crow, height - 1)) + 1, cp->col + 1);
        if (t->show_hw_cursor) tui_term_cursor_show(tm, true);
    }
    tui_term_puts(tm, "\x1b[?7h");
    tui_term_sync_end(tm);
    if (t->dbg)
        fprintf(t->dbg, "%lld frame=- kind=resize:alt bytes=%zu new=%zu\n", (long long)mono_ms(), tm->out.len, lines->n);
    tui_term_flush(tm);
    strvec_free(lines);
    t->last_cost = (int)(mono_ms() - t->last_render);
}

/* The settled non-destructive repaint at the anchor (omp: the forced provider frame after
 * #resolveResizeAnchor). append writes every row from the anchor down, a current-width copy below retained
 * history; otherwise the frame's tail is repainted on screen, starting at the anchor when it is short, and
 * scrollback keeps what it holds. */
static void resize_repaint(tui_t *t, strvec_t *lines, const cursor_pos_t *cp, int width, int height) {
    tui_term_t *tm = t->term;
    int nn = (int)lines->n;
    int top = t->resize_top >= 0 ? t->resize_top : MAX(0, -t->viewport_top);
    top = MAX(0, MIN(top, height - 1));
    paint_begin(t);
    if (t->append_replay) {
        tui_term_printf(tm, "\x1b[%d;1H", top + 1);
        write_from_top(t, lines, -top, top, width, height);
    } else {
        int rows = MIN(nn, height), new_top = MAX(0, MIN(top, height - rows)), first = nn - rows;
        tui_term_printf(tm, "\x1b[%d;1H", new_top + 1);
        bool any = false;
        write_run(t, lines, first, nn, &any, width);
        if (new_top + rows < height) tui_term_puts(tm, rows ? ERASE_BELOW : "\x1b[J");
        t->viewport_top = first - new_top;
        /* rows above the screen count as history (they are in scrollback at the old width), except held
         * rows, which were never written there */
        int c = t->viewport_top;
        if (c > 0 && t->hold < c) c = MAX(0, t->hold);
        else if (c > 0 && t->probe_hidden) c = MIN(c, MAX(0, t->probe_committed));
        t->committed = c;
        t->paint_committed = MAX(t->paint_committed, c); /* not newly written: no paint history */
        t->hw_row = MAX(t->viewport_top, nn - 1);
    }
    t->probe_hidden = false;
    finish_frame(t, lines, cp, width, height);
}

/* Rows above the viewport are committed to native scrollback: they are never repainted (omp's
 * history rows). When the frame changes up there, find where the rows on screen moved to: the shift
 * k (new index = old index + k) with the longest run of identical rows from the top of the
 * viewport, smallest |k| first. 0 when no shift lines up min(3, visible) rows: the visible rows are
 * then repainted in place. */
static int align_viewport(const tui_t *t, const strvec_t *lines, int height) {
    int pn = (int)t->prev.n, nn = (int)lines->n, vt = t->viewport_top;
    int vis = MIN(height, pn - vt);
    if (vis <= 0 || vt < 0) return 0;
    int range = height + abs(nn - pn);
    int best_k = 0, best_len = -1;
    for (int d = 0; d <= range && best_len < vis; d++) {
        for (int sgn = 0; sgn < (d ? 2 : 1); sgn++) {
            int k = sgn ? -d : d, len = 0;
            while (len < vis) {
                int ni = vt + k + len;
                if (ni < 0 || ni >= nn || strcmp(lines->v[ni], t->prev.v[vt + len])) break;
                len++;
            }
            if (len > best_len) {
                best_len = len;
                best_k = k;
            }
        }
    }
    return best_len >= MIN(3, vis) ? best_k : 0;
}

/* The commit point of a frame whose rows in scrollback changed, kept by block like omp's history ledger
 * (#checkFrontier, #checkEmitted): `c` lies in the last frame's block B at offset o, and the new commit point is o rows
 * into B's new rows. A block wholly in scrollback that changed (a card settling, a retry note) leaves scrollback as it
 * is and only moves the rows after it; B's own rows in scrollback that changed after all, or a block inserted or
 * removed above them, mean scrollback no longer holds what the screen continues: LEDGER_REPLAY (`check_head` off: B's
 * rows are not compared). -1 when no block holds `c` (no transcript marks, rows above the first block, or inside the
 * dock): the caller aligns by the screen. */
#define LEDGER_REPLAY (-2)
static int ledger_commit(const tui_t *t, const strvec_t *lines, int c, bool check_head) {
    const block_marks_t *o = &t->prev_blocks, *n = &t->blocks;
    if (!o->n || !n->n || c < o->v[0].row) return -1;
    size_t b = 0;
    while (b + 1 < o->n && o->v[b + 1].row <= c) b++;
    int off = c - o->v[b].row;
    bool dock = o->v[b].key == (const void *)t; /* everything above the dock was committed */
    if (dock && off > 0) return -1;
    for (size_t i = 0; i <= b; i++)
        if (i >= n->n || n->v[i].key != o->v[i].key) return dock ? -1 : LEDGER_REPLAY;
    int at = n->v[b].row;
    if (at + off > (int)lines->n) return LEDGER_REPLAY;
    for (int r = 0; check_head && r < off; r++)
        if (strcmp(t->prev.v[o->v[b].row + r], lines->v[at + r])) return LEDGER_REPLAY;
    return at + off;
}

/* the scrollbar's thumb over `room` window rows of `total` transcript rows with the window at `top` (omp transcript-
 * pointer.ts thumb: at least one travel cell when a track of two or more rows overflows) */

static void fs_paint(tui_t *t, strvec_t *lines, int width, int height) {
    tui_term_t *tm = t->term;
    int nn = (int)lines->n;
    int dock = t->dock >= 0 && t->dock <= nn ? t->dock : nn;
    int dock_h = nn - dock, skip = 0;
    /* inline dock painters include breathing room between the transcript and the controls: on the fixed screen the
     * leading blank rows go back to the transcript */
    while (dock_h > 0 && !*lines->v[dock + skip]) skip++, dock_h--;
    if (dock_h > height) skip += dock_h - height, dock_h = height; /* a dock taller than the screen keeps its bottom */
    bool search = t->fs.view && fsv_search_open(t->fs.view);
    if (search) dock_h = 1; /* the find bar takes the dock's place */
    t->dock_rows = dock_h;
    int room = MAX(0, height - dock_h), total = dock;
    if (search) t->fs.top = fsv_search_reveal(t->fs.view, lines, total, t->fs.top, room);
    bool lane = width > 1 && t->fs.scrollbar;
    int tw = lane ? width - 1 : width;
    int max_top = MAX(0, total - room);
    if (t->fs.top >= max_top) t->fs.top = -1; /* an anchor whose rows from there on fit follows the tail again */
    int offset = t->fs.top < 0 ? max_top : t->fs.top;
    int below = offset < max_top ? max_top - offset + 1 : 0; /* the indicator replaces the last content row */
    bool indicator = below > 0 && !lane && room > 1;
    int content = indicator ? room - 1 : room;
    strvec_t screen = {0};
    for (int i = offset; i < total && (int)screen.n < content; i++)
        strvec_push_own(&screen, search ? fsv_search_highlight(t->fs.view, i, lines->v[i]) : xstrdup(lines->v[i]));
    if (indicator) {
        char *txt = xasprintf("\xe2\x86\x93 %d %s below", below, below == 1 ? "line" : "lines");
        char *d = tui_fgs(NULL, TUI_TC_DIM, txt), *c = tui_truncate_to_width(d, tw, "");
        strvec_push_own(&screen, c);
        free(d), free(txt);
    }
    while ((int)screen.n < room) strvec_push(&screen, "");
    /* the pointer: the selection over the window rows, the scrollbar lane (its thumb accent while dragged) */
    if (t->fs.view) {
        fsv_window(t->fs.view, lines, total, offset, room, MIN(content, total - offset), tw, lane && room > 0 && total > room,
                   t->fs.top >= 0);
        fsv_paint(t->fs.view, &screen);
    }
    if (search) strvec_push_own(&screen, fsv_search_bar(t->fs.view, width, room));
    else
        for (int i = dock + skip; i < nn; i++) strvec_push(&screen, lines->v[i]);
    t->fs.rows = room;
    t->fs.total = total;
    t->fs.offset = offset;
    t->fs.dock_first = search ? -1 : dock + skip;
    t->fs.shown.n = 0;
    for (size_t i = 0; i < t->fs.prompts.n; i++) vec_push(&t->fs.shown, t->fs.prompts.v[i]);
    if (t->overlays.n) composite_overlays(t, &screen, width, height);
    tick_schedule(t);
    cursor_pos_t cp = extract_cursor(&screen, height);
    normalize_lines(&screen, width);
    /* the logical frame, kept for the exit transcript (markers stripped) */
    for (size_t i = 0; i < lines->n; i++) strip_markers(lines->v[i]);
    normalize_lines(lines, width);
    strvec_free(&t->fs.frame);
    t->fs.frame = *lines;
    memset(lines, 0, sizeof *lines);
    if (t->fs.view) /* between frames the pointer reads the kept frame */
        fsv_window(t->fs.view, &t->fs.frame, total, offset, room, MIN(content, total - offset), tw,
                   lane && room > 0 && total > room, t->fs.top >= 0);
    bool all = t->fs.repaint || !t->fs.entered || (int)t->fs.screen.n != (int)screen.n;
    /* an unchanged frame with its cursor where it was writes nothing: an idle window stays quiet, so tmux raises no
     * activity alert when the user switches away (omp 9acd00ae41) */
    bool body = all;
    for (int r = 0; !body && r < (int)screen.n && r < height; r++) body = strcmp(t->fs.screen.v[r], screen.v[r]) != 0;
    bool show = cp.found && screen.n > 0;
    int crow = show ? MIN(MAX(cp.row, 0), (int)screen.n - 1) : -1, ccol = show ? cp.col : 0;
    bool want_hidden = !(show && t->show_hw_cursor);
    if (!body && !tui_image_pending() && crow == t->fs.cur_row && ccol == t->fs.cur_col &&
        want_hidden == tm->cursor_hidden) {
        strvec_free(&t->fs.screen);
        t->fs.screen = screen;
        t->render_count++;
        t->last_cost = (int)(mono_ms() - t->last_render);
        return;
    }
    t->fs.cur_row = crow;
    t->fs.cur_col = ccol;
    paint_begin(t);
    if (!t->fs.entered) {
        char *enter = alt_enter_seq(tm);
        tui_term_puts(tm, enter);
        free(enter);
        tui_term_puts(tm, "\x1b[H\x1b[2J");
        t->fs.entered = true;
    }
    for (int r = 0; r < (int)screen.n && r < height; r++) {
        if (!all && r < (int)t->fs.screen.n && !strcmp(t->fs.screen.v[r], screen.v[r])) continue;
        tui_term_printf(tm, "\x1b[%d;1H", r + 1);
        write_row(tm, screen.v[r], width);
    }
    t->fs.repaint = false;
    t->hw_row = (int)screen.n - 1;
    tui_term_printf(tm, "\x1b[%d;1H", t->hw_row + 1);
    t->viewport_top = 0;
    position_cursor(t, &cp, (int)screen.n);
    tui_term_puts(tm, "\x1b[?7h");
    tui_term_sync_end(tm);
    tui_term_flush(tm);
    strvec_free(&t->fs.screen);
    t->fs.screen = screen;
    t->prev_width = width;
    t->prev_height = height;
    t->have_frame = true;
    t->render_count++;
    t->last_cost = (int)(mono_ms() - t->last_render);
}

/* leave the fullscreen alternate screen; with the exit transcript, write the last frame below where the session
 * started (omp's shutdown flush) */
static void fs_leave(tui_t *t, bool transcript) {
    if (!t->fs.entered) return;
    t->fs.cur_row = -1;
    tui_term_t *tm = t->term;
    if (t->alt) { /* a page holds the alternate screen: its close leaves it */
        t->fs.entered = false;
        return;
    }
    char *exit = alt_exit_seq(tm);
    tui_term_puts(tm, exit);
    free(exit);
    t->fs.entered = false;
    if (transcript && t->fs.exit_transcript && !t->alt) {
        tui_term_puts(tm, "\r");
        for (size_t i = 0; i < t->fs.frame.n; i++) {
            write_row(tm, t->fs.frame.v[i], MAX(1, tm->cols));
            tui_term_puts(tm, "\r\n");
        }
    }
    tui_term_flush(tm);
}

void tui_set_fullscreen(tui_t *t, bool on, bool scrollbar, bool exit_transcript) {
    t->fs.scrollbar = scrollbar;
    t->fs.exit_transcript = exit_transcript;
    if (on == t->fs.on) {
        t->fs.repaint = true;
        tui_request_render(t);
        return;
    }
    t->fs.on = on;
    t->fs.top = -1;
    if (on) {
        t->fs.repaint = true;
    } else {
        fs_leave(t, false); /* back inline: a fresh frame on the normal screen */
        t->full_pending = true;
    }
    tui_component_invalidate(&t->root->base);
    tui_request_render(t);
}

bool tui_fullscreen(const tui_t *t) { return t && t->fs.on && !t->native; }

void tui_set_before_stop(tui_t *t, void (*fn)(void *ud), void *ud) {
    t->before_stop = fn;
    t->before_stop_ud = ud;
}

void tui_set_clear_on_start(tui_t *t, bool on) {
    if (t) t->clear_first = on;
}

int tui_main_width(const tui_t *t, int width) { return tui_fullscreen(t) && t->fs.scrollbar && width > 1 ? width - 1 : width; }

bool tui_fullscreen_scroll(tui_t *t, int kind, int n) {
    if (!tui_fullscreen(t) || t->alt) return false;
    int room = MAX(1, t->fs.rows), max_top = MAX(0, t->fs.total - t->fs.rows);
    int cur = t->fs.top < 0 ? max_top : t->fs.top, next = cur;
    switch (kind) {
    case TUI_FS_PAGE: next = cur + n * MAX(1, room - 1); break; /* a page is the window less one row */
    case TUI_FS_HALF: next = cur + n * MAX(1, room / 2); break;
    case TUI_FS_LINE: next = cur + n; break;
    case TUI_FS_TOP: next = 0; break;
    case TUI_FS_PROMPT: { /* the previous / next user prompt's first row (omp scroll previous-prompt / next-prompt) */
        int found = -1;
        for (size_t i = 0; i < t->fs.shown.n; i++) {
            int p = t->fs.shown.v[i];
            if (n < 0 && p < cur) found = p;
            if (n > 0 && p > cur) {
                found = p;
                break;
            }
        }
        if (found < 0) return true;
        next = found;
        break;
    }
    case TUI_FS_END: next = max_top; break;
    default: return false;
    }
    next = MAX(0, MIN(next, max_top));
    t->fs.top = next >= max_top ? -1 : next;
    tui_request_render(t);
    return true;
}

/* ---------- the fullscreen pointer and find bar (tui/fsview.c) ---------- */

static void fsh_scroll(void *ud, int delta) { tui_fullscreen_scroll(ud, TUI_FS_LINE, delta); }

static void fsh_scroll_to(void *ud, int top) {
    tui_t *t = ud;
    int max_top = MAX(0, t->fs.total - t->fs.rows);
    top = MAX(0, MIN(top, max_top));
    t->fs.top = top >= max_top ? -1 : top;
    tui_request_render(t);
}

static void fsh_copy(void *ud, const char *text) {
    tui_t *t = ud;
    if (t->fs.copy) t->fs.copy(t->fs.copy_ud, text);
    else tui_term_copy_osc52(t->term, text, strlen(text));
}

static void fsh_render(void *ud) { tui_request_render(ud); }
static int fsh_add_timer(void *ud, int ms, void (*fn)(void *), void *arg) { return tui_add_timer(ud, ms, true, fn, arg); }
static void fsh_remove_timer(void *ud, int id) { tui_remove_timer(ud, id); }
static int fsh_wheel(void *ud, int dir) {
    tui_t *t = ud;
    return t->fs.wheel ? t->fs.wheel(dir) : 1;
}
static bool fsh_copy_on_select(void *ud) { return ((tui_t *)ud)->fs.copy_on_select; }

static tui_fsview_t *fs_view(tui_t *t) {
    if (!t->fs.view) {
        tui_fsview_host_t h = {fsh_scroll, fsh_scroll_to, fsh_copy, fsh_render, fsh_add_timer, fsh_remove_timer, fsh_wheel,
                               fsh_copy_on_select, t};
        t->fs.view = fsv_new(&h);
    }
    return t->fs.view;
}

void tui_set_fullscreen_pointer(tui_t *t, bool copy_on_select, int (*wheel)(int direction), void (*copy)(void *ud, const char *text),
                                void *ud) {
    t->fs.copy_on_select = copy_on_select;
    t->fs.wheel = wheel;
    t->fs.copy = copy;
    t->fs.copy_ud = ud;
    fs_view(t);
}

static bool fs_live(const tui_t *t) { return t && t->fs.on && t->fs.entered && !t->alt; }

bool tui_fullscreen_mouse(tui_t *t, const tui_key_t *k) {
    if (!fs_live(t) || !k->text) return false;
    int b, x, y;
    char fin = 0;
    if (sscanf(k->text, "\x1b[<%d;%d;%d%c", &b, &x, &y, &fin) != 4) return false;
    tui_fsview_t *v = fs_view(t);
    if (fsv_search_open(v)) return false;
    return fsv_mouse(v, b, x - 1, y - 1, fin == 'm', !t->overlays.n);
}

bool tui_fullscreen_copy_selection(tui_t *t) { return fs_live(t) && t->fs.view && fsv_copy(t->fs.view); }

bool tui_fullscreen_select(tui_t *t, int motion) { return fs_live(t) && t->fs.view && fsv_adjust(t->fs.view, motion); }

bool tui_fullscreen_search(tui_t *t) {
    if (!fs_live(t) || t->overlays.n) return false;
    fsv_search_begin(fs_view(t), t->fs.top);
    tui_request_render(t);
    return true;
}

bool tui_fullscreen_search_open(const tui_t *t) { return t && t->fs.view && fsv_search_open(t->fs.view); }

bool tui_fullscreen_search_key(tui_t *t, const tui_key_t *k) {
    if (!t->fs.view || !fsv_search_open(t->fs.view)) return false;
    if (!fs_live(t) || t->overlays.n) { /* no longer searchable: the bar closes */
        int top;
        tui_key_t esc = {.kind = TUI_KEY_ESCAPE};
        fsv_search_key(t->fs.view, &esc, &top);
        t->fs.top = top;
        tui_request_render(t);
        return false;
    }
    int top = t->fs.top;
    int r = fsv_search_key(t->fs.view, k, &top);
    if (r == 2) {
        int max_top = MAX(0, t->fs.total - t->fs.rows);
        t->fs.top = top >= max_top ? -1 : top;
    }
    if (r) tui_request_render(t);
    return r != 0;
}

void tui_fullscreen_blur(tui_t *t) {
    if (t && t->fs.view && fsv_blur(t->fs.view)) tui_request_render(t);
}

static void do_render(tui_t *t) {
    tui_term_t *tm = t->term;
    int width = MAX(1, tm->cols), height = MAX(1, tm->rows);
    strvec_t lines = {0};
    t->last_render = mono_ms();
    t->input_render_pending = false;
    if (t->native) { /* host_round() sends what changed */
        native_sync(t);
        t->full_pending = t->keep_dock = t->release_dock = false;
        t->render_count++;
        t->last_cost = (int)(mono_ms() - t->last_render);
        return;
    }
    /* an in-place resize burst: the normal-screen anchor is stale until the settle, which paints */
    if (t->resize_inplace && !t->alt) return;
    t->hold = INT_MAX;
    t->dock = -1;
    t->blocks.n = 0;
    t->fs.prompts.n = 0;
    tui_paint_env_set_now(t->paint, now_ms());
    tui_paint_env_set_motion(t->paint, !tui_motion_effects_enabled(), tui_spinner_interval());
    mount_sync(t);
    tui_paint_env_set_focus(t->paint, tui_surface_focused(t->surface));
    if (!t->root->base.hidden) draw_regions(t, width, &lines);
    if (t->fs.on && !t->alt) {
        fs_paint(t, &lines, width, height);
        return;
    }
    if (t->overlays.n) composite_overlays(t, &lines, width, height);
    tick_schedule(t);
    bool borrowed = t->resize_alt && !t->alt;
    if ((t->alt || borrowed) && (int)lines.n > height) { /* the alternate screen shows the frame's last screenful */
        size_t drop = lines.n - (size_t)height;
        t->blocks.n = 0; /* the rows no longer start where the blocks were marked */
        for (size_t i = 0; i < drop; i++) free(lines.v[i]);
        memmove(lines.v, lines.v + drop, (size_t)height * sizeof *lines.v);
        lines.n = (size_t)height;
        /* the borrowed screen has no history and the cut has no rows above: an image whose top was cut away would
         * lift over other rows (omp 5a28faa8e0, e5ee8cb32a dropCutImages) */
        drop_cut_images(&lines);
    }
    /* omp's pinned dock: once a viewport reached the screen bottom it keeps the dock there when its content shrinks or
     * an internal replay (a compaction) writes a shorter transcript: blank rows between the transcript and the dock
     * (omp c1b4efa086, f70a1973ef) */
    bool size_same = width == t->prev_width && height == t->prev_height;
    if (!t->alt && !borrowed && t->dock >= 0 && t->dock <= (int)lines.n) t->dock_rows = (int)lines.n - t->dock;
    /* a dock panel was dismissed (tui_release_dock): decided by the first inline frame */
    bool release = !t->alt && !borrowed && t->release_dock;
    if (release) t->release_dock = false;
    bool keep_top = false; /* a risen dock: the viewport keeps its top, the rows below it go blank */
    if (!t->alt && !borrowed && t->have_frame && !t->overlays.n) {
        if (release && t->full_pending) t->keep_dock = false; /* a replay this frame already owes releases the dock */
        /* rows the screen holds of this frame from its commit point: after a replay (cleared screen) all of them */
        int live = -1;
        if (t->full_pending && (!size_same || t->keep_dock)) live = (int)lines.n; /* a resize rebuild / dock replay */
        else if (t->full_pending) t->at_bottom = false; /* a display reset: a fresh viewport */
        else if (size_same) { /* committed rows that changed above move the commit point with their block */
            int c = ledger_commit(t, &lines, t->committed, false);
            live = (int)lines.n - (c >= 0 ? c : MAX(0, t->committed));
        }
        /* once the viewport reached the screen bottom it keeps its height there when its content shrinks: blank rows
         * between the transcript and the dock, never rows pulled back out of scrollback (omp's pinned viewport). A dock
         * the app stops holding (tui_set_dock_hold) rises under the content instead; once held again it keeps the rows
         * it spans then (omp d9940e8351) */
        if (live >= 0 && t->at_bottom && t->dock >= 0 && t->dock <= (int)lines.n) {
            int target = t->full_pending ? height : MIN(height, t->dock_span);
            if (live < target && !t->full_pending && t->dock_held && !t->dock_held(t->dock_held_ud)) {
                target = live; /* not held: no padding */
            } else if (live < target && release && !t->full_pending) {
                /* rows a dismissed panel vacated would stay blank until something grows into them: the frame replays
                 * history instead, moving the dock up against the transcript (omp 2e2cb6c3c8) */
                t->full_pending = true;
                t->at_bottom = false;
            } else if (live < target) {
                size_t add = (size_t)(target - live), at = (size_t)t->dock, old_n = lines.n;
                for (size_t i = 0; i < add; i++) vec_push(&lines, (char *)NULL);
                memmove(lines.v + at + add, lines.v + at, (old_n - at) * sizeof *lines.v);
                for (size_t i = 0; i < add; i++) lines.v[at + i] = xstrdup("");
                if (t->hold != INT_MAX && (size_t)t->hold >= at) t->hold += (int)add;
                for (size_t i = 0; i < t->blocks.n; i++)
                    if ((size_t)t->blocks.v[i].row >= at) t->blocks.v[i].row += (int)add;
            }
            t->dock_span = MAX(live, target);
            keep_top = t->at_bottom && t->dock_span < height;
        }
    }
    t->keep_dock = false;
    cursor_pos_t cp = extract_cursor(&lines, height);
    normalize_lines(&lines, width);
    if (borrowed) {
        paint_resize_alt(t, &lines, &cp, width, height);
        return;
    }
    /* a settled rebuild-mode resize latches this frame's reset itself */
    if (!t->alt) prepare_resize_replay(t, width, height);

    bool full = t->full_pending;
    t->full_pending = false;
    if (!t->have_frame) {
        /* resetDisplay before the first frame: CLEAR_ALL in the same write, so the session never shows below what the
         * terminal held */
        bool clear = t->clear_first && !t->alt;
        if (clear) t->clear_first = false;
        dbg_note(t, clear ? "first:clear" : "first", 0, NULL, NULL);
        full_render(t, &lines, &cp, width, height, clear);
        return;
    }
    if (full && t->alt) {
        /* never erase scrollback from the alternate screen: repaint it, and reset the normal screen
         * when the page closes (an appearance change must reach the transcript too) */
        t->alt_full = true;
        tui_term_puts(tm, "\x1b[H\x1b[2J");
        strvec_free(&t->prev);
        t->viewport_top = t->committed = t->hw_row = 0;
        full = false;
    }
    if (full) {
        dbg_note(t, t->replay_w ? "full:resize" : "full:request", 0, NULL, NULL);
        full_render(t, &lines, &cp, width, height, true);
        return;
    }
    if (width != t->prev_width || height != t->prev_height || t->force_repaint) {
        dbg_note(t, t->append_replay ? "resize:append" : width != t->prev_width ? "resize:width" : "resize:height", 0,
                 NULL, NULL);
        resize_repaint(t, &lines, &cp, width, height);
        return;
    }

    int nn = (int)lines.n, pn = (int)t->prev.n, vt = t->viewport_top, c = t->committed;
    int first = -1;
    for (int i = 0; i < MAX(nn, pn); i++) {
        if (i >= nn || i >= pn || strcmp(t->prev.v[i], lines.v[i])) {
            first = i;
            break;
        }
    }
    int k = 0, ledger = -1;
    if (first >= 0 && first < vt) {
        k = align_viewport(t, &lines, height);
        bool in_committed = first < c;
        if (in_committed) {
            /* rows already in scrollback changed: the commit point follows its block, not the rows on screen */
            ledger = ledger_commit(t, &lines, c, true);
            if (ledger == LEDGER_REPLAY) {
                dbg_note(t, "full:replay", first, first < pn ? t->prev.v[first] : NULL, first < nn ? lines.v[first] : NULL);
                full_render(t, &lines, &cp, width, height, true);
                return;
            }
            c = ledger >= 0 ? ledger : MAX(0, c + k);
        }
        dbg_note(t, in_committed ? (k ? "above:committed:shift" : "above:committed") : k ? "above:shift" : "above", first,
                 first < pn ? t->prev.v[first] : NULL, first < nn ? lines.v[first] : NULL);
    } else {
        dbg_note(t, first >= 0 ? "diff" : "none", first, NULL, NULL);
    }
    /* base: the new row that belongs on screen row 0 (old rows on screen stay put). Content that now
     * ends above the screen bottom (a collapse, an autocomplete list or picker closing under a scrolled
     * frame) is pulled back down so the frame's tail sits on the last row, as omp's viewport does. */
    int base = vt + k;
    if (ledger >= 0 && base < c) base = c; /* the rows on screen moved differently: committed ones stay off it */
    if (nn > 0 && base > 0 && nn - base < height && !keep_top) base = MAX(0, nn - height);
    if (base < c) c = base; /* rows pulled back on screen are live again */
    /* screen top s1 and commit point c1: rows above s1 leave the screen; only rows above the hold
     * may enter scrollback, held ones in between stay hidden until they settle (omp: unfinalized
     * transcript blocks never retire; the viewport shows their tail) */
    int s1 = nn - base > height ? nn - height : base;
    if (c >= 0 && c < s1 && nn - c <= height) s1 = c;
    int c1 = MAX(c, MIN(s1, MAX(t->hold, c)));
    if (c1 < s1) s1 = MAX(c1, nn - height);
    paint_begin(t);
    int cr = MIN(MAX(t->hw_row - vt, 0), height - 1); /* cursor's screen row */
    /* held rows hidden between the commit point and the screen, unchanged by this frame (nothing commits,
     * the screen top stays): diff the screen in place, like omp's live viewport over a pinned frontier */
    bool hidden_steady = c != base && s1 == base && c1 == c && nn - base <= height;
    if (!hidden_steady && (c != base || c1 != s1)) {
        /* hidden rows before or after this frame: rewrite from the screen's top row (no clear) */
        int r0 = c < 0 ? MIN(-c, height - 1) : 0;
        move_rows(tm, r0 - cr);
        tui_term_puts(tm, "\r");
        write_from_top(t, &lines, c, r0, width, height);
        finish_frame(t, &lines, &cp, width, height);
        return;
    }
    int sc = 0; /* rows scrolled into scrollback */
    for (int j = MAX(0, base); j < nn; j++) {
        int r = j - base - sc;
        if (r < height) {
            int oi = vt + r; /* old row on screen row r */
            if (oi >= 0 && oi < pn && !strcmp(t->prev.v[oi], lines.v[j])) continue;
            move_rows(tm, r - cr);
            tui_term_puts(tm, "\r");
            cr = r;
            write_row(tm, lines.v[j], width);
            continue;
        }
        /* below the screen: append at the bottom row, scrolling the top row into scrollback */
        move_rows(tm, height - 1 - cr);
        tui_term_puts(tm, "\r\n");
        sc++;
        cr = height - 1;
        write_row(tm, lines.v[j], width);
    }
    /* old rows left on screen below the new frame's end */
    for (int r = MAX(0, nn - base - sc); sc == 0 && r < height; r++) {
        int oi = vt + r;
        if (oi < 0 || oi >= pn) continue;
        move_rows(tm, r - cr);
        tui_term_puts(tm, "\r\x1b[2K");
        cr = r;
    }
    t->viewport_top = base + sc;
    t->committed = hidden_steady ? c : t->viewport_top;
    t->hw_row = t->viewport_top + cr;
    finish_frame(t, &lines, &cp, width, height);
}

void tui_alt_screen(tui_t *t, bool on) {
    if (on == t->alt) return;
    t->alt = on;
    if (t->native) { /* the page is an overlay of the surface */
        tui_request_render(t);
        return;
    }
    if (on) {
        if (t->resize_alt || t->resize_alt_exit_fused) {
            /* a fullscreen page opening while a resize borrow holds the alternate screen takes it over; the
             * resize settles against the normal screen when the page closes */
            if (t->settle_timer) tui_remove_timer(t, t->settle_timer);
            t->settle_timer = 0;
            if (t->pending_alt_enter) tui_term_puts(t->term, t->pending_alt_enter);
            free(t->pending_alt_enter);
            free(t->pending_alt_exit);
            t->pending_alt_enter = t->pending_alt_exit = NULL;
            t->resize_alt = t->resize_alt_exit_fused = false;
            tui_term_puts(t->term, "\x1b[H\x1b[2J");
        } else if (t->fs.entered) {
            tui_term_puts(t->term, "\x1b[H\x1b[2J"); /* fullscreen already holds the alternate screen */
        } else {
            tui_term_printf(t->term, "\x1b[?1049h%s\x1b[H\x1b[2J", tui_term_alt_scroll_switch(t->term, true));
        }
        t->normal.prev = t->prev;
        memset(&t->prev, 0, sizeof t->prev);
        t->normal.prev_blocks = t->prev_blocks;
        memset(&t->prev_blocks, 0, sizeof t->prev_blocks);
        t->normal.viewport_top = t->viewport_top;
        t->normal.committed = t->committed;
        t->normal.hw_row = t->hw_row;
        t->normal.width = t->prev_width;
        t->normal.height = t->prev_height;
        t->normal.have_frame = t->have_frame;
        t->viewport_top = t->committed = t->hw_row = 0;
        t->prev_width = MAX(1, t->term->cols);
        t->prev_height = MAX(1, t->term->rows);
        t->have_frame = true;
        t->alt_full = false;
    } else {
        if (t->fs.entered) t->fs.repaint = true; /* the page leaves the fullscreen frame to repaint */
        else tui_term_printf(t->term, "%s\x1b[?1049l", tui_term_alt_scroll_switch(t->term, false));
        strvec_free(&t->prev);
        t->prev = t->normal.prev;
        memset(&t->normal.prev, 0, sizeof t->normal.prev);
        vec_free(&t->prev_blocks);
        t->prev_blocks = t->normal.prev_blocks;
        memset(&t->normal.prev_blocks, 0, sizeof t->normal.prev_blocks);
        t->viewport_top = t->normal.viewport_top;
        t->committed = t->normal.committed;
        t->hw_row = t->normal.hw_row;
        t->prev_width = t->normal.width;
        t->prev_height = t->normal.height;
        t->have_frame = t->normal.have_frame;
        if (t->alt_full) t->full_pending = true;
        t->alt_full = false;
        if (t->have_frame && !t->full_pending && (t->term->cols != t->prev_width || t->term->rows != t->prev_height)) {
            /* the normal screen resized while covered: refresh history per the mode, else recover the
             * reflowed anchor before anything repaints at the stale one */
            stash_window(t);
            prepare_resize_replay(t, t->term->cols, t->term->rows);
            if (!t->full_pending) resize_anchor_probe(t);
        }
    }
    tui_request_render(t);
}

bool tui_alt_screen_active(const tui_t *t) { return t->alt; }

void tui_hold_history(tui_t *t, size_t row) {
    if (!t) return;
    row += t->base;
    if (row < (size_t)t->hold) t->hold = (int)row;
    if (t->mounting) t->mounting->held = true;
}

int tui_history_hold(const tui_t *t) { return t ? t->hold : INT_MAX; }

int tui_committed_rows(const tui_t *t) { return t && !t->alt && !t->native ? t->committed : 0; }

int tui_screen_rows_above_dock(const tui_t *t) {
    if (!t || t->alt || t->native) return 0;
    int h = t->term ? t->term->rows : 0;
    return h > 0 ? MAX(0, h - t->dock_rows) : 0;
}

static void host_round(tui_t *t);

void tui_render_now(tui_t *t) {
    pthread_mutex_lock(&t->mu);
    t->render_pending = false;
    pthread_mutex_unlock(&t->mu);
    do_render(t);
    host_round(t);
}

void tui_request_render(tui_t *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    bool was = t->render_pending;
    t->render_pending = true;
    pthread_mutex_unlock(&t->mu);
    if (!was && !on_ui_thread(t)) wake(t);
}

void tui_mark_prompt(tui_t *t, size_t row) {
    if (t && t->fs.on) vec_push(&t->fs.prompts, (int)(t->base + row));
}

void tui_mark_dock(tui_t *t, size_t row) {
    if (!t || t->dock >= 0) return;
    row += t->base;
    t->dock = (int)row;
    if (t->blocks.n) vec_push(&t->blocks, ((block_mark_t){(int)row, t}));
}

void tui_mark_block(tui_t *t, size_t row, const void *key) {
    if (t) vec_push(&t->blocks, ((block_mark_t){(int)(t->base + row), key}));
}

void tui_set_dock_hold(tui_t *t, bool (*held)(void *ud), void *ud) {
    t->dock_held = held;
    t->dock_held_ud = ud;
}

void tui_request_replay_keep_dock(tui_t *t) {
    pthread_mutex_lock(&t->mu);
    t->keep_dock = true;
    pthread_mutex_unlock(&t->mu);
    tui_request_full_render(t);
}

void tui_release_dock(tui_t *t) {
    /* a multiplexer's history survives the clear, so a replay there would duplicate it */
    if (!tui_inside_multiplexer()) {
        pthread_mutex_lock(&t->mu);
        t->release_dock = true;
        pthread_mutex_unlock(&t->mu);
    }
    tui_request_render(t);
}

void tui_request_full_render(tui_t *t) {
    pthread_mutex_lock(&t->mu);
    t->full_pending = true;
    t->render_pending = true;
    pthread_mutex_unlock(&t->mu);
    if (!on_ui_thread(t)) wake(t);
}

void tui_post(tui_t *t, void (*fn)(void *ud), void *ud) {
    posted_t p = {fn, ud};
    pthread_mutex_lock(&t->mu);
    vec_push(&t->posted, p);
    pthread_mutex_unlock(&t->mu);
    wake(t);
}

void tui_stop(tui_t *t, int code) {
    pthread_mutex_lock(&t->mu);
    if (!t->stop_requested) t->stop_code = code;
    t->stop_requested = true;
    pthread_mutex_unlock(&t->mu);
    wake(t);
}

/* ---------- timers ---------- */

int tui_add_timer(tui_t *t, int interval_ms, bool repeat, void (*fn)(void *ud), void *ud) {
    timer_t_ tm;
    memset(&tm, 0, sizeof tm);
    tm.id = t->next_timer_id++;
    tm.interval = interval_ms < 1 ? 1 : interval_ms;
    tm.due = mono_ms() + tm.interval;
    tm.repeat = repeat;
    tm.fn = fn;
    tm.ud = ud;
    vec_push(&t->timers, tm);
    return tm.id;
}

static int default_clock_period(void) { return tui_spinner_animated() ? tui_spinner_interval() : 1000; }

int tui_add_clock_timer(tui_t *t, int (*period)(void), void (*fn)(void *ud), void *ud) {
    timer_t_ tm;
    memset(&tm, 0, sizeof tm);
    tm.id = t->next_timer_id++;
    tm.period = period ? period : default_clock_period;
    tm.due = mono_ms() + tui_spinner_tick_delay(tm.period());
    tm.repeat = true;
    tm.fn = fn;
    tm.ud = ud;
    vec_push(&t->timers, tm);
    return tm.id;
}

void tui_remove_timer(tui_t *t, int id) {
    for (size_t i = 0; i < t->timers.n; i++)
        if (t->timers.v[i].id == id) t->timers.v[i].removed = true;
}

static void run_timers(tui_t *t, int64_t now) {
    size_t n = t->timers.n;
    for (size_t i = 0; i < n && i < t->timers.n; i++) {
        timer_t_ *tm = &t->timers.v[i];
        if (tm->removed || tm->due > now) continue;
        void (*fn)(void *) = tm->fn;
        void *ud = tm->ud;
        if (tm->period) {
            tm->due = now + tui_spinner_tick_delay(tm->period());
        } else if (tm->repeat) {
            tm->due += tm->interval;
            if (tm->due <= now) tm->due = now + tm->interval;
        } else {
            tm->removed = true;
        }
        fn(ud); /* may add/remove timers (vector may move) */
    }
    size_t w = 0;
    for (size_t i = 0; i < t->timers.n; i++)
        if (!t->timers.v[i].removed) t->timers.v[w++] = t->timers.v[i];
    t->timers.n = w;
}

/* ---------- input & lifecycle ---------- */

int tui_frame_row_at(tui_t *t, int screen_row) {
    if (t->native) return -1; /* Tern lays the rows out */
    if (screen_row < 1 || screen_row > t->term->rows) return -1;
    if (fs_live(t)) { /* the window over the transcript, then the dock pinned under it */
        int r = screen_row - 1, row = r < t->fs.rows ? t->fs.offset + r : t->fs.dock_first < 0 ? -1 : t->fs.dock_first + r - t->fs.rows;
        if (r < t->fs.rows && row >= t->fs.total) return -1;
        return row >= 0 && row < (int)t->fs.frame.n ? row : -1;
    }
    int row = t->viewport_top + screen_row - 1;
    return row >= 0 && row < (int)t->prev.n ? row : -1;
}

/* a key no node takes: the global hook, then the focused component; false when neither did */
static bool component_key(tui_t *t, const tui_key_t *k) {
    if (t->key_hook && t->key_hook(t, k, t->key_hook_ud)) {
        tui_request_render(t);
        return true;
    }
    tui_component_t *target = tui_overlay_visible(t) ? t->overlays.v[t->overlays.n - 1].comp : t->focus;
    if (k->kind == TUI_KEY_MOUSE && target && target->wants_mouse && t->overlays.n) {
        tui_component_handle_key(target, k);
        tui_request_render(t);
        return true;
    }
    if (k->kind == TUI_KEY_FOCUS_IN || k->kind == TUI_KEY_FOCUS_OUT || k->kind == TUI_KEY_MOUSE) return false;
    bool taken = target && tui_component_handle_key(target, k);
    tui_request_render(t);
    return taken;
}

bool tui_component_key(tui_t *t, const tui_key_t *k) { return component_key(t, k); }
void tui_set_response_hook(tui_t *t, bool (*fn)(const char *seq, size_t n)) { t->on_response = fn; }

void tui_dispatch_key(tui_t *t, const tui_key_t *k) {
    if (k->kind == TUI_KEY_RESPONSE) {
        bool changed = false;
        if (k->text && !tui_termcaps_response(k->text, k->text_len, &changed) && !(t->on_response && t->on_response(k->text, k->text_len)))
            tui_term_handle_response(t->term, k->text, k->text_len);
        if (changed) { /* a new image protocol or cell size: images re-render (onSixelSupport / cell size) */
            if (tui_image_protocol() == TUI_IMG_SIXEL) {
                char *pr = tui_termcaps_probes();
                tui_term_puts(t->term, pr);
                free(pr);
            }
            tui_component_invalidate(&t->root->base);
            tui_request_full_render(t);
        }
        return;
    }
    if (!t->native) {
        component_key(t, k);
        return;
    }
    t->input_render_pending = true;
    if (k->kind == TUI_KEY_PASTE ? !tui_host_paste(t->host, k->text ? k->text : "", k->text_len) : k->kind == TUI_KEY_MOUSE)
        component_key(t, k);
    else if (k->kind != TUI_KEY_PASTE) tui_host_key(t->host, k); /* comes back to component_key() */
}

static void process_keys(tui_t *t, int64_t now) {
    tui_key_t k;
    for (size_t i = 0; i < t->early.n; i++) {
        k = t->early.v[i];
        if (!t->stop_requested) tui_dispatch_key(t, &k);
        tui_key_free(&k);
    }
    vec_free(&t->early);
    t->dec.inband = tui_termcaps_inband();
    while (!t->stop_requested && tui_keydec_next(&t->dec, &k, now)) {
        tui_dispatch_key(t, &k);
        tui_key_free(&k);
    }
}

void tui_feed_input(tui_t *t, const char *data, size_t n) {
    tui_keydec_feed(&t->dec, data, n);
    process_keys(t, mono_ms());
}

/* The first read after raw input attached over a cooked tty starts with the typeahead (#17820). */
static void take_typeahead(tui_term_t *tm, char *buf, size_t n) {
    if (!tm->cooked_typeahead || n == 0) return;
    tm->cooked_typeahead = false;
    tui_term_restore_cooked_enter(buf, n);
}

/* the row of a cursor report `ESC [ row ; col R` at s[0..n), its length in *len; 0: none. *partial: it may still become one */
static int cursor_report(const char *s, size_t n, size_t *len, bool *partial) {
    int v[2] = {0, 0}, k = 0;
    size_t i = 2, from = 2;
    *partial = n < 2 || (s[1] == '[' && n == 2);
    if (n < 3 || s[1] != '[') return 0;
    for (; i < n; i++) {
        if (s[i] >= '0' && s[i] <= '9' && v[k] <= 100000) v[k] = v[k] * 10 + (s[i] - '0');
        else if (s[i] == ';' && k == 0 && i > from) k = 1, from = i + 1;
        else break;
    }
    *partial = i == n;
    if (i == n || s[i] != 'R' || k != 1 || i == from) return 0;
    *len = i + 1;
    return v[0];
}

/* Ask the terminal where the cursor is (CPR) so inline content starting mid-screen is
 * tracked correctly. Other bytes received meanwhile are kept as input, however many: a Tern terminal's hello reply, over
 * 1 KB, comes ahead of the report. */
static int query_cursor_row_ms(tui_t *t, int timeout_ms) {
    tui_term_t *tm = t->term;
    if (!tm->is_tty) return 0;
    tui_term_puts(tm, "\x1b[6n");
    tui_term_flush(tm);
    sb_t got = SB_INIT;
    size_t at = 0; /* everything before it was searched */
    int64_t deadline = mono_ms() + timeout_ms;
    int row = 0;
    while (!row) {
        int left = (int)(deadline - mono_ms());
        if (left <= 0) break;
        struct pollfd p = {tm->in_fd, POLLIN, 0};
        if (poll(&p, 1, left) <= 0) break;
        char buf[4096];
        ssize_t r = read(tm->in_fd, buf, sizeof buf);
        if (r <= 0) break;
        take_typeahead(tm, buf, (size_t)r);
        sb_appendn(&got, buf, (size_t)r);
        const char *esc;
        while ((esc = memchr(got.s + at, '\x1b', got.len - at))) {
            at = (size_t)(esc - got.s);
            size_t len = 0;
            bool partial;
            row = cursor_report(esc, got.len - at, &len, &partial);
            if (row) { /* what came before and after it is input */
                tui_keydec_feed(&t->dec, got.s, at);
                tui_keydec_feed(&t->dec, got.s + at + len, got.len - at - len);
                break;
            }
            if (partial) break;
            at++;
        }
        if (!esc) at = got.len;
    }
    if (!row && got.len) tui_keydec_feed(&t->dec, got.s, got.len);
    sb_free(&got);
    return row;
}

static int query_cursor_row(tui_t *t) { return query_cursor_row_ms(t, 200); }

/* ---------- the host ---------- */

static bool host_key(void *ud, const tui_key_t *k) { return component_key(ud, k); }
static void host_env(void *ud) { native_resize(ud); }

void tui_set_host(tui_t *t, const tui_host_opts_t *opts) {
    tui_host_free(t->host);
    t->host = tui_host_new(t->term, t->surface, opts, &(tui_host_ui_t){.key = host_key, .env = host_env, .ud = t});
}

void tui_release_first_frame(tui_t *t) {
    if (t->native) tui_host_release(t->host);
}

void tui_restore_evicted(tui_t *t) {
    if (t->native) tui_host_restore_evicted(t->host);
}

void tui_component_take_place(tui_component_t *to, tui_component_t *from) {
    if (to->node || !from->node) return;
    mount_t *m = mount_of(from->node);
    to->node = from->node;
    from->node = NULL;
    m->comp = to;
    m->version = 0;
}

void tui_renew(tui_t *t) {
    if (t->native) tui_host_renew(t->host);
}

/* Reads until the terminal said whether it takes a surface, or for as long as the host waits. Its replies count at once;
 * keys typed meanwhile are kept for the renderer. */
static void host_wait(tui_t *t) {
    for (;;) {
        tui_key_t k;
        t->dec.inband = tui_termcaps_inband();
        while (tui_keydec_next(&t->dec, &k, mono_ms())) {
            if (k.kind != TUI_KEY_RESPONSE) {
                vec_push(&t->early, k);
                continue;
            }
            tui_dispatch_key(t, &k);
            tui_key_free(&k);
        }
        int left = tui_host_wait_ms(t->host);
        if (left <= 0) return;
        int held = tui_keydec_timeout_ms(&t->dec, mono_ms());
        struct pollfd p = {t->term->in_fd, POLLIN, 0};
        int r = poll(&p, 1, held >= 0 ? MIN(left, MAX(held, 1)) : left);
        if (r < 0 && errno != EINTR) return;
        if (r <= 0) continue;
        char buf[4096];
        ssize_t n = read(t->term->in_fd, buf, sizeof buf);
        if (n <= 0) return; /* the loop meets it again */
        take_typeahead(t->term, buf, (size_t)n);
        tui_keydec_feed(&t->dec, buf, (size_t)n);
    }
}

/* the renderer of this run, before its first frame */
static void host_open(tui_t *t) {
    bool tern = tui_tern_pane();
    host_wait(t);
    t->native = tui_host_open(t->host);
    if (!t->native) {
        if (tern) tui_host_changed(t->host); /* not what the environment promised */
        return;
    }
    surface_remount(t);
    tui_host_changed(t->host);
    native_sync(t);
    tui_host_opened(t->host);
}

/* omp fallBack: cells from here on, in a frame of their own at the cursor */
static void host_fall_back(tui_t *t) {
    t->native = false;
    t->host_due = 0;
    if (t->reflow_timer) tui_remove_timer(t, t->reflow_timer);
    t->reflow_timer = 0;
    surface_remount(t);
    strvec_free(&t->prev);
    t->have_frame = t->clear_first = false;
    int row = query_cursor_row(t);
    t->start_screen_row = row > 0 ? MIN(row - 1, t->term->rows - 1) : 0;
    tui_host_changed(t->host);
    if (t->alt) { /* a page is up */
        t->alt = false;
        tui_alt_screen(t, true);
    }
    tui_component_invalidate(&t->root->base);
    tui_request_render(t);
}

static void host_round(tui_t *t) {
    if (!t->native || !t->started) return;
    write_transmits(t->term); /* mode switches the image layer queued */
    bool lost;
    int wait = tui_host_tick(t->host, &lost);
    t->host_due = wait < 0 ? 0 : mono_ms() + wait;
    if (lost) host_fall_back(t);
}

void tui_handoff(tui_t *t) {
    if (t->native) tui_host_suspend(t->host);
    /* a fullscreen page gives the alternate screen back and takes it again after: only that page is repainted, the parked
     * transcript is untouched */
    t->handed_page = t->alt && !t->native;
    if (t->handed_page) tui_alt_screen(t, false);
    tui_term_stop(t->term);
    tui_term_set_loop_active(false);
}

void tui_take_back(tui_t *t) {
    tui_term_set_loop_active(true);
    tui_term_start(t->term);
    tui_term_query_size(t->term);
    if (t->native) {
        tui_host_resized(t->host);
        native_sync(t);
        tui_host_resume(t->host);
    } else if (t->handed_page) {
        tui_alt_screen(t, true);
    } else {
        tui_request_full_render(t);
    }
    t->handed_page = false;
}

void tui_start(tui_t *t) {
    if (t->started) return;
    t->ui_thread = pthread_self();
    t->ui_thread_set = true;
    if (t->host) tui_host_starting(t->host);
    tui_term_install_signals(t->term);
    tui_term_start(t->term);
    tui_term_query_size(t->term);
    if (!t->have_frame) {
        int row = query_cursor_row(t);
        t->start_screen_row = row > 0 ? MIN(row - 1, t->term->rows - 1) : 0;
    }
    if (t->term->is_tty) { /* querySixelSupport (XTSMGRAPHICS) / queryCellSize (CSI 16 t) */
        char *pr = tui_termcaps_probes();
        tui_term_puts(t->term, pr);
        tui_term_flush(t->term);
        free(pr);
        /* read with the probes: the first frame (a resumed transcript's images included) lays images out with it */
        t->wt_cell = str_eq(tui_terminal_id(), "windowsTerminal");
        if (t->wt_cell) tui_set_cell_aspect(tui_wt_cell_aspect());
    }
    t->started = true;
    if (t->host) host_open(t);
    tui_request_render(t);
}

static void move_below_content(tui_t *t) {
    if (!t->have_frame) return;
    tui_term_t *tm = t->term;
    int last = MAX(0, (int)t->prev.n - 1);
    move_rows(tm, last - t->hw_row);
    t->hw_row = last;
    if (t->prev.n) tui_term_puts(tm, "\r\n");
    else tui_term_puts(tm, "\r");
    tui_term_flush(tm);
}

void tui_shutdown(tui_t *t) {
    if (!t->started) return;
    if (t->native) { /* the surface goes with the program, nothing is left on the screen */
        tui_host_stop(t->host);
        tui_term_stop(t->term);
        t->started = t->native = false;
        surface_remount(t);
        return;
    }
    resize_abort(t);
    if (t->before_stop && t->have_frame) { /* the frame left on the terminal (and the exit transcript) is this one */
        void (*fn)(void *) = t->before_stop;
        t->before_stop = NULL;
        fn(t->before_stop_ud);
        if (!t->alt) tui_render_now(t);
    }
    if (t->fs.entered) fs_leave(t, true);
    else move_below_content(t);
    tui_term_stop(t->term);
    t->started = false;
}

int tui_suspend(tui_t *t) {
    if (!t->started) return 0;
    if (t->native) {
        tui_handoff(t);
        int err = kill(0, SIGSTOP) == 0 ? 0 : -errno;
        t->stopped_self = !err;
        tui_take_back(t);
        return err;
    }
    resize_abort(t);
    if (t->fs.entered) fs_leave(t, false); /* the next frame enters the alternate screen again */
    else move_below_content(t);
    tui_term_stop(t->term);
    tui_term_set_loop_active(false);
    /* SIGSTOP to the whole foreground process group (omp handleCtrlZ): launcher shims and pipeline
     * peers sharing the group stop too, so the shell sees the job as stopped */
    int rc = kill(0, SIGSTOP) == 0 ? 0 : -errno;
    /* resumed (or the signal was refused) */
    tui_term_set_loop_active(true);
    tui_term_start(t->term);
    tui_term_query_size(t->term);
    /* start a fresh inline frame below whatever the shell printed */
    strvec_free(&t->prev);
    t->have_frame = false;
    int row = query_cursor_row(t);
    t->start_screen_row = row > 0 ? MIN(row - 1, t->term->rows - 1) : 0;
    tui_request_render(t);
    return rc;
}

static void handle_signal(tui_t *t, int sig) {
    if (sig == SIGWINCH) {
        int oc = t->term->cols, orows = t->term->rows;
        tui_term_query_size(t->term);
        if (oc != t->term->cols || orows != t->term->rows) tui_handle_resize(t);
        return;
    }
    if (sig == SIGTSTP) {
        tui_suspend(t);
        return;
    }
    if (sig == SIGCONT && t->native) {
        /* stopped from outside: the shell's prompt discarded the surface; after tui_suspend() it is open again already */
        if (!t->stopped_self) {
            tui_host_suspend(t->host);
            tui_host_resume(t->host);
        }
        t->stopped_self = false;
        return;
    }
    if (sig == SIGCONT) {
        if (t->started && !t->term->raw) tui_term_enter_raw(t->term);
        tui_request_full_render(t);
        return;
    }
    if (t->sig_hook && t->sig_hook(t, sig, t->sig_hook_ud)) return;
    tui_stop(t, 128 + sig);
}

static void drain(int fd) {
    char buf[256];
    while (read(fd, buf, sizeof buf) > 0) {
    }
}

bool tui_run_once(tui_t *t, int timeout_ms) {
    int64_t now = mono_ms();
    int to = timeout_ms;
#define CLAMP_TO(v)                            \
    do {                                       \
        int v_ = (int)(v);                     \
        if (v_ < 0) v_ = 0;                    \
        if (to < 0 || v_ < to) to = v_;        \
    } while (0)
    for (size_t i = 0; i < t->timers.n; i++)
        if (!t->timers.v[i].removed) CLAMP_TO(t->timers.v[i].due - now);
    int kt = tui_keydec_timeout_ms(&t->dec, now);
    if (kt >= 0) CLAMP_TO(kt);
    if (t->early.n) to = 0;
    if (t->native && t->host_due) CLAMP_TO(t->host_due - now);
    pthread_mutex_lock(&t->mu);
    bool rp = t->render_pending, stop = t->stop_requested;
    size_t npost = t->posted.n;
    pthread_mutex_unlock(&t->mu);
    if (stop) return false;
    if (npost) to = 0;
    if (rp) CLAMP_TO(t->last_render + render_gap(t) - now);
#undef CLAMP_TO

    struct pollfd fds[3];
    int nf = 0, in_i = -1, sig_i = -1, wake_i = -1;
    if (t->started && !t->input_eof && t->term->in_fd >= 0) {
        in_i = nf;
        fds[nf++] = (struct pollfd){t->term->in_fd, POLLIN, 0};
    }
    if (tui_term_signal_fd() >= 0) {
        sig_i = nf;
        fds[nf++] = (struct pollfd){tui_term_signal_fd(), POLLIN, 0};
    }
    if (t->wake[0] >= 0) {
        wake_i = nf;
        fds[nf++] = (struct pollfd){t->wake[0], POLLIN, 0};
    }
    int pr = poll(fds, (nfds_t)nf, to);
    if (pr < 0 && errno != EINTR) return false;
    if (pr > 0) {
        if (wake_i >= 0 && (fds[wake_i].revents & POLLIN)) drain(t->wake[0]);
        if (sig_i >= 0 && (fds[sig_i].revents & POLLIN)) {
            int sig;
            while ((sig = tui_term_read_signal()) > 0) handle_signal(t, sig);
        }
        if (in_i >= 0 && (fds[in_i].revents & POLLNVAL)) { /* input fd gone: poll would return at once forever */
            t->input_eof = true;
            tui_stop(t, 0);
        } else if (in_i >= 0 && (fds[in_i].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[65536];
            ssize_t r = read(t->term->in_fd, buf, sizeof buf);
            if (r > 0) {
                take_typeahead(t->term, buf, (size_t)r);
                if (!t->native) t->input_render_pending = true; /* natively most input is acknowledgements: see tui_dispatch_key() */
                tui_keydec_feed(&t->dec, buf, (size_t)r);
            } else if (r == 0 || (errno != EINTR && errno != EAGAIN)) {
                t->input_eof = true;
                tui_stop(t, 0);
            }
        }
    }
    now = mono_ms();
    process_keys(t, now);

    /* posted callbacks */
    pthread_mutex_lock(&t->mu);
    posted_t *pv = t->posted.v;
    size_t pn = t->posted.n;
    t->posted.v = NULL;
    t->posted.n = t->posted.cap = 0;
    pthread_mutex_unlock(&t->mu);
    for (size_t i = 0; i < pn; i++) pv[i].fn(pv[i].ud);
    free(pv);

    run_timers(t, mono_ms());

    now = mono_ms();
    pthread_mutex_lock(&t->mu);
    bool do_it = t->render_pending && (now - t->last_render >= render_gap(t) || t->stop_requested);
    if (do_it) t->render_pending = false;
    stop = t->stop_requested;
    pthread_mutex_unlock(&t->mu);
    if (do_it && t->started) do_render(t);
    host_round(t);
    return !stop;
}

int tui_run(tui_t *t) {
    tui_start(t);
    tui_term_set_loop_active(true);
    pthread_mutex_lock(&t->mu);
    t->stop_requested = false;
    t->stop_code = 0;
    pthread_mutex_unlock(&t->mu);
    while (tui_run_once(t, -1)) {
    }
    tui_term_set_loop_active(false);
    /* final frame so the last state is visible in scrollback */
    if (t->render_pending && !t->native) tui_render_now(t);
    tui_shutdown(t);
    return t->stop_code;
}
