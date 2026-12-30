/* host.c - see host.h (omp packages/tui/src/host.ts 230-688) */
#include "tui/host.h"

#include "tui/native/backend.h"
#include "tui/notify.h"
#include "tui/termcaps.h"

/* how long startup waits for the probe batch in a Tern pane (omp driver probeTimeoutMs); elsewhere the connection's own
 * 300 ms count */
#define PROBE_TIMEOUT_MS 250
/* well inside the 30 s Tern gives a woken program to draw before it puts the pane back to sleep */
#define FIRST_FRAME_HOLD_MS 10000
/* output is handed to the terminal in pieces of about this size */
#define FLUSH_BYTES (64 * 1024)

struct tui_host {
    tui_term_t *term;
    tui_surface_t *surface;
    tui_host_opts_t opts;
    tui_host_ui_t ui;
    char *hello;
    tsp_conn_t *conn;     /* NULL before the first start and once the cells took over */
    tui_native_t *native; /* NULL: cells */
    int64_t started_at;
    int64_t hold_until;   /* the first frame is held; 0: not */
    bool settled;         /* the probe batch was answered */
    bool suspended;
    unsigned closing_rev; /* of the surfaces tui_term_set_closing() knows */
};

/* ---------- hibernation ---------- */

static bool g_woke;

void tui_capture_hibernation_wake(void) {
    const char *raw = getenv("TERN_HIBERNATE_RESUME");
    if (!raw) return;
    g_woke = strcmp(raw, "1") == 0;
    unsetenv("TERN_HIBERNATE_RESUME");
}

bool tui_take_hibernation_wake(void) {
    bool taken = g_woke;
    g_woke = false;
    return taken;
}

/* ---------- the connection's ends ---------- */

static void io_write(void *ud, const char *s, size_t n) {
    tui_host_t *h = ud;
    tui_term_write(h->term, s, n);
    if (h->term->out.len >= FLUSH_BYTES) tui_term_flush(h->term);
}

static void on_message(void *ud, const char *s, size_t n) {
    tui_host_t *h = ud;
    if (h->conn) tsp_conn_feed(h->conn, s, n);
}

static void on_settled(void *ud) {
    tui_host_t *h = ud;
    h->settled = true;
    if (h->conn) tsp_conn_probe_settled(h->conn);
}

static void on_env(void *ud) {
    tui_host_t *h = ud;
    if (h->native && !h->suspended) h->ui.env(h->ui.ud);
}

static bool on_key(void *ud, const tui_key_t *k) {
    tui_host_t *h = ud;
    return h->ui.key(h->ui.ud, k);
}

static int pane_rows(void *ud) { return ((const tui_host_t *)ud)->term->rows; }

static void flush_output(tui_host_t *h) {
    if (h->term->out.len) tui_term_flush(h->term);
}

/* what a signal handler closes follows the open surfaces */
static void note_surfaces(tui_host_t *h) {
    unsigned rev = tui_native_surfaces_rev(h->native);
    if (rev == h->closing_rev) return;
    h->closing_rev = rev;
    sb_t s = SB_INIT;
    tui_native_closing(h->native, &s);
    tui_term_set_closing(s.s);
    sb_free(&s);
}

/* ---------- lifecycle ---------- */

tui_host_t *tui_host_new(tui_term_t *term, tui_surface_t *s, const tui_host_opts_t *opts, const tui_host_ui_t *ui) {
    tui_host_t *h = xcalloc(1, sizeof *h);
    h->term = term;
    h->surface = s;
    h->opts = *opts;
    h->ui = *ui;
    h->hello = tsp_hello_query();
    tui_term_set_tsp(term, &(tui_term_tsp_t){.hello = h->hello, .message = on_message, .settled = on_settled, .ud = h});
    return h;
}

void tui_host_free(tui_host_t *h) {
    if (!h) return;
    tui_host_stop(h);
    tui_term_set_tsp(h->term, NULL);
    free(h->hello);
    free(h);
}

static void drop_connection(tui_host_t *h) {
    if (h->native) {
        tui_native_stop(h->native);
        tui_native_free(h->native);
        h->native = NULL;
        tui_image_set_native(false);
        tui_term_set_closing(NULL);
        flush_output(h);
    }
    tsp_conn_free(h->conn);
    h->conn = NULL;
    h->hold_until = 0;
}

void tui_host_stop(tui_host_t *h) { drop_connection(h); }

void tui_host_starting(tui_host_t *h) {
    if (h->started_at) return;
    h->started_at = mono_ms();
    h->conn = tsp_conn_new(&(tsp_io_t){.write = io_write, .ud = h}, tui_tern_pane(), h->term->cols, h->opts.dark);
    tsp_conn_on_env(h->conn, on_env, h);
}

int tui_host_wait_ms(tui_host_t *h) {
    if (!h->conn || !tui_term_hello_sent(h->term)) return 0;
    int left = tsp_conn_tick(h->conn);
    switch (tsp_conn_state(h->conn)) {
    case TSP_WAITING: return MAX(left, 0);
    case TSP_ASSUMED: return h->settled ? 0 : (int)MAX(h->started_at + PROBE_TIMEOUT_MS - mono_ms(), 0);
    default: return 0;
    }
}

bool tui_host_open(tui_host_t *h) {
    tsp_state_t state = h->conn ? tsp_conn_state(h->conn) : TSP_UNSUPPORTED;
    /* an assumed hello counts only where one went out and was not declined */
    if (state != TSP_CONFIRMED && !(state == TSP_ASSUMED && tui_term_tsp_expected(h->term))) {
        drop_connection(h);
        return false;
    }
    h->native = tui_native_new(h->conn, h->surface,
                               &(tui_native_opts_t){.title = h->opts.title, .role = h->opts.role, .on_key = on_key, .rows = pane_rows, .ud = h});
    tui_image_set_native(true);
    tui_native_start(h->native, true);
    note_surfaces(h);
    flush_output(h);
    return true;
}

void tui_host_opened(tui_host_t *h) {
    if (h->opts.hold_first_frame) h->hold_until = mono_ms() + FIRST_FRAME_HOLD_MS;
    else tui_native_release(h->native);
}

void tui_host_changed(tui_host_t *h) {
    if (h->opts.on_change) h->opts.on_change(h->opts.ud);
}

bool tui_host_native(const tui_host_t *h) { return h && h->native; }

void tui_host_release(tui_host_t *h) {
    if (!h->hold_until) return;
    h->hold_until = 0;
    tui_native_release(h->native);
}

int tui_host_tick(tui_host_t *h, bool *lost) {
    *lost = false;
    if (!h->native || h->suspended) return -1;
    int wait = tsp_conn_tick(h->conn);
    if (tsp_conn_state(h->conn) == TSP_UNSUPPORTED) {
        LOGW("TSP: terminal did not confirm the surface; falling back to rows");
        drop_connection(h);
        *lost = true;
        return -1;
    }
    if (h->hold_until) {
        int64_t left = h->hold_until - mono_ms();
        if (left <= 0) tui_host_release(h);
        else wait = wait < 0 ? (int)left : MIN(wait, (int)left);
    }
    int frame = tui_native_flush(h->native);
    note_surfaces(h);
    flush_output(h);
    return wait < 0 ? frame : frame < 0 ? wait : MIN(wait, frame);
}

/* ---------- input and state ---------- */

bool tui_host_key(tui_host_t *h, const tui_key_t *k) { return tui_native_key(h->native, k); }
bool tui_host_paste(tui_host_t *h, const char *text, size_t len) { return tui_native_paste(h->native, text, len); }

void tui_host_resized(tui_host_t *h) {
    if (h->conn) tsp_conn_set_size(h->conn, h->term->cols);
}

void tui_host_restore_evicted(tui_host_t *h) {
    if (h->native) tui_native_restore_evicted(h->native);
}

void tui_host_renew(tui_host_t *h) {
    if (h->native) tui_native_renew(h->native);
}

bool tui_host_visible(const tui_host_t *h) { return tsp_conn_visible(h->conn); }

void tui_host_suspend(tui_host_t *h) {
    h->suspended = true;
    tui_native_stop(h->native);
    note_surfaces(h);
    flush_output(h);
}

void tui_host_resume(tui_host_t *h) {
    h->suspended = false;
    h->hold_until = 0;
    tui_native_start(h->native, false);
    note_surfaces(h);
    flush_output(h);
}

/* The widths Tern's styles leave (app/tern-surface/styles: omp-chat-{reader,spine,console}.css, input.css), whose chat style
 * the program is not told: the transcript is a column of 880, 920 or 1040 px, less the page's padding and Spine's rail
 * gutter, so 800 px show in each of them; a large sheet is a card of 720 px with 6 px of padding. Dock and pages have the
 * pane. */
#define MAIN_PX 800
#define MAIN_GUTTER_PX 40
#define SHEET_PX 704

int tui_host_cols(const tui_host_t *h, tui_place_t place) {
    int cols = tsp_conn_cols(h->conn), w, height;
    if (place == TUI_PLACE_DOCK || place == TUI_PLACE_PAGE) return cols;
    tsp_conn_cell(h->conn, &w, &height);
    if (w <= 0) tui_cell_dims(&w, &height);
    int pane = cols * w, room;
    if (place == TUI_PLACE_SHEET) room = MIN(SHEET_PX, pane - 16);
    else room = MIN(MAIN_PX, pane - MAIN_GUTTER_PX - 2 * MAX(16, MIN(40, pane / 25)));
    return MAX(1, MAX(MIN(cols, 20), room / w));
}
