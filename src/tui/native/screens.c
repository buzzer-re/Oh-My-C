/* screens.c - the surfaces of a native program (omp packages/tui/src/native/screens.ts): its inline surface and, while a
 * page is open, the screen surface that covers it.
 *
 * A page is a full-size `overlay` with a `page` prop (`{role?, dock?}`: a fullscreen app, the rewind screen, the setup
 * wizard). It is no sheet in the session's layer: it gets a surface of its own with the page's role, whose main is the
 * overlay's children, whose dock is the last `page.dock` of them, and whose layer holds whatever opened above the page.
 * Meanwhile the inline surface sends nothing and takes no input; it catches up when the page closes. Two pages in a row
 * share one screen surface when they have the same role. A parked transcript (tui_surface_set_cover_inline) uses a screen
 * surface too, with the current regions as its content, drawn in place of the inline one (terminal feature `inline`; without
 * it the inline surface shows the current regions itself).
 *
 * A page whose only child is a `picker` or `prefs` node is no page: those are sheets of their own, so the child goes into
 * the layer bare. A `picker` of size "screen" (a program that is only the picker) is the exception. Neither a page nor the
 * wrapper of a bare sheet is described, but both stay on the key and event paths of what they hold. */
#include "tui/native/backend_surface.h"

struct tui_native {
    tsp_conn_t *conn;
    tui_surface_t *surface;
    tui_native_opts_t opts;
    char *title, *role;
    tsp_backend_t *inline_;
    tsp_backend_t *screen; /* NULL while nothing covers the inline surface */
    bool screen_page;      /* it shows a page, else the parked transcript's replacement */
    bool started, held;
    unsigned rev; /* tui_native_surfaces_rev */
};

/* the one drawing right now */
static tui_native_t *g_drawing;

typedef struct {
    tui_node_t *node;
    size_t index; /* in the layer */
    const char *role;
    size_t dock;
} page_t;

/* the `page` prop of a shown overlay, else NULL */
static const json_t *page_prop(const tui_node_t *n) {
    if (strcmp(tui_node_kind(n), "overlay") != 0 || tui_node_hidden(n)) return NULL;
    return json_get_obj(tui_node_props(n), "page");
}

/* the sheet a page overlay stands for in the layer (its lone `picker` or `prefs` child), else NULL */
static tui_node_t *sheet_of(const tui_node_t *n) {
    if (!page_prop(n) || tui_node_count(n) != 1) return NULL;
    tui_node_t *only = tui_node_at(n, 0);
    if (strcmp(tui_node_kind(only), "picker") != 0 && strcmp(tui_node_kind(only), "prefs") != 0) return NULL;
    /* a picker sized to the screen is the page's content, not a sheet over the session */
    return str_eq(json_get_str(tui_node_props(only), "size"), "screen") ? NULL : only;
}

static tui_node_t *bare(tui_node_t *n) {
    tui_node_t *sheet = sheet_of(n);
    return sheet ? sheet : n;
}

/* the topmost page */
static bool top_page(const tui_native_t *n, page_t *out) {
    const tui_node_t *layer = tui_surface_region(n->surface, TUI_REGION_LAYER);
    for (size_t i = tui_node_count(layer); i-- > 0;) {
        tui_node_t *node = tui_node_at(layer, i);
        const json_t *page = page_prop(node);
        if (!page || sheet_of(node)) continue;
        *out = (page_t){node, i, json_get_str(page, "role"), (size_t)MAX(json_get_int(page, "dock", 0), 0)};
        return true;
    }
    return false;
}

static bool covered(const tui_native_t *n) {
    return tui_surface_cover_inline(n->surface) && tsp_conn_feature(n->conn, "inline");
}

/* the session's regions, the layer up to the topmost page */
static void session_views(void *ud, tsp_view_t out[TUI_REGIONS]) {
    const tui_native_t *n = ud;
    page_t page;
    for (int r = 0; r < TUI_REGIONS; r++) out[r] = (tsp_view_t){tui_surface_region(n->surface, r), 0, SIZE_MAX, NULL};
    out[TUI_REGION_LAYER].map = bare;
    if (top_page(n, &page)) out[TUI_REGION_LAYER].to = page.index;
}

static void screen_views(void *ud, tsp_view_t out[TUI_REGIONS]) {
    const tui_native_t *n = ud;
    page_t page;
    session_views(ud, out);
    if (!top_page(n, &page)) return;
    size_t count = tui_node_count(page.node), at = count - MIN(page.dock, count);
    out[TUI_REGION_MAIN] = (tsp_view_t){page.node, 0, at, NULL};
    out[TUI_REGION_DOCK] = (tsp_view_t){page.node, at, count, NULL};
    out[TUI_REGION_LAYER].from = page.index + 1;
    out[TUI_REGION_LAYER].to = SIZE_MAX;
}

static bool inline_active(void *ud) {
    page_t page;
    return !top_page(ud, &page) && !covered(ud);
}

/* whether the open screen surface is the one the tree asks for */
static bool screen_active(void *ud) {
    const tui_native_t *n = ud;
    page_t page;
    bool paged = top_page(n, &page);
    if (!n->screen || paged != n->screen_page || (!paged && !covered(n))) return false;
    return str_eq(tsp_backend_role(n->screen), paged && page.role ? page.role : n->role);
}

static tui_node_t *no_keys(void *ud) { return NULL; }

/* with nothing focused the page has the keys */
static tui_node_t *page_keys(void *ud) {
    page_t page;
    return top_page(ud, &page) ? page.node : NULL;
}

/* close the screen surface when nothing covers the session any more or another page does, open the one it takes */
static void sync_screen(tui_native_t *n) {
    if (!n->started) return;
    if (n->screen && !screen_active(n)) {
        /* a page with another role is another surface: the terminal styles it by the role it opened with */
        tsp_backend_stop(n->screen, false);
        tsp_backend_free(n->screen);
        n->screen = NULL;
        n->rev++;
    }
    page_t page = {0};
    bool paged = top_page(n, &page);
    if (n->screen || (!paged && !covered(n))) return;
    /* a page the terminal never shows leaves the session frozen: say when one takes over */
    LOGD("TSP: a page covers the inline surface; it takes no input until the page closes role=%s", page.role ? page.role : "-");
    n->screen_page = paged;
    n->screen = tsp_backend_new(n->conn, n->surface, &n->opts,
                                &(tsp_backend_cfg_t){.role = page.role, .screen = true, .in_place = !paged, .views = screen_views,
                                                     .active = screen_active, .keys = page_keys, .ud = n});
    tsp_backend_start(n->screen, n->held);
    n->rev++;
}

/* ---------- the program's side ---------- */

tui_native_t *tui_native_new(tsp_conn_t *conn, tui_surface_t *s, const tui_native_opts_t *opts) {
    tui_native_t *n = xcalloc(1, sizeof *n);
    n->conn = conn;
    n->surface = s;
    n->opts = *opts;
    n->opts.title = n->title = opts->title ? xstrdup(opts->title) : NULL;
    n->opts.role = n->role = opts->role ? xstrdup(opts->role) : NULL;
    n->inline_ = tsp_backend_new(conn, s, &n->opts,
                                 &(tsp_backend_cfg_t){.views = session_views, .active = inline_active, .keys = no_keys, .ud = n});
    return n;
}

void tui_native_free(tui_native_t *n) {
    if (!n) return;
    if (g_drawing == n) g_drawing = NULL;
    tsp_backend_free(n->screen);
    tsp_backend_free(n->inline_);
    free(n->title);
    free(n->role);
    free(n);
}

void tui_native_start(tui_native_t *n, bool held) {
    if (n->started) return;
    n->started = true;
    n->held = held;
    n->rev++;
    g_drawing = n;
    tsp_backend_start(n->inline_, held);
    sync_screen(n);
}

void tui_native_release(tui_native_t *n) {
    n->held = false;
    tsp_backend_release(n->inline_);
    if (n->screen) tsp_backend_release(n->screen);
}

void tui_native_stop(tui_native_t *n) {
    if (!n->started) return;
    n->started = false;
    n->rev++;
    if (g_drawing == n) g_drawing = NULL;
    if (n->screen) {
        tsp_backend_stop(n->screen, false);
        tsp_backend_free(n->screen);
        n->screen = NULL;
    }
    tsp_backend_stop(n->inline_, false);
}

unsigned tui_native_surfaces_rev(const tui_native_t *n) { return n->rev; }

void tui_native_closing(const tui_native_t *n, sb_t *out) {
    if (!n->started) return;
    const tsp_backend_t *open[] = {n->screen, n->inline_};
    for (size_t i = 0; i < ARRAY_LEN(open); i++)
        if (open[i]) sb_appendf(out, "\x1b_tsp;x;{\"id\":\"%s\",\"keep\":false}\x1b\\", tsp_backend_id(open[i]));
}

int tui_native_flush(tui_native_t *n) {
    if (!n->started) return -1;
    tui_surface_clear_changed(n->surface);
    sync_screen(n);
    int wait = tsp_backend_flush(n->inline_), screen = n->screen ? tsp_backend_flush(n->screen) : -1;
    return wait < 0 ? screen : screen < 0 ? wait : MIN(wait, screen);
}

/* the surface the user sees and types into */
static tsp_backend_t *on_top(tui_native_t *n) {
    sync_screen(n);
    return n->screen ? n->screen : n->inline_;
}

bool tui_native_key(tui_native_t *n, const tui_key_t *k) {
    if (!n->started) return false;
    if (n->opts.intercept && n->opts.intercept(n->opts.ud, k)) return true;
    return tsp_backend_key(on_top(n), k);
}

bool tui_native_paste(tui_native_t *n, const char *text, size_t len) {
    return n->started && tsp_backend_paste(on_top(n), text, len);
}

void tui_native_renew(tui_native_t *n) {
    tsp_backend_renew(n->inline_);
    if (n->screen && !n->screen_page) tsp_backend_renew(n->screen);
}

void tui_native_restore_evicted(tui_native_t *n) { tsp_backend_restore_evicted(n->inline_); }

void tui_native_redescribe(tui_native_t *n, tui_node_t *node) {
    tsp_backend_redescribe(n->inline_, node);
    if (n->screen) tsp_backend_redescribe(n->screen, node);
}

bool tui_native_rendering(void) { return g_drawing != NULL; }
bool tui_native_supports(const char *kind) { return g_drawing && tsp_conn_kind(g_drawing->conn, kind); }
bool tui_native_feature(const char *feature) { return g_drawing && tsp_conn_feature(g_drawing->conn, feature); }
bool tui_native_checkout_shown(void) { return g_drawing && tsp_conn_checkout_shown(g_drawing->conn); }
int tui_native_hour12(void) { return g_drawing ? tsp_conn_hour12(g_drawing->conn) : -1; }
