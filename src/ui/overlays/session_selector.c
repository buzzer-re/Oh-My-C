/* session_selector.c - the session picker in a Tern terminal (the native half of omp ui/overlays/pickers/session-selector.tsx): a
 * large `picker` of the sessions, a window of it at a time, the fork graph of a family as a popover over it, and the rename form
 * as a page in its place. State and acts are sessions.c's. */
#include "ui/overlays/select_sheet.h"
#include "ui/overlays/session_graph.h"
#include "ui/sessions.h"
#include "ui/tools/tc.h"

#include <sys/stat.h>

#define FUZZY_DEBOUNCE_MS 150  /* HISTORY_MERGE_DEBOUNCE_MS: guesses wait for typing to pause */
#define WINDOW_STEP 200        /* NATIVE_WINDOW_STEP: rows sent at a time */
#define WINDOW_LOOKAHEAD 40    /* the window moves before the selection reaches its edge */
#define LABEL_COLUMNS 110      /* TRUNCATE_LENGTHS.LINE */

typedef struct {
    tui_component_t base;
    sess_view_t *v;
} forks_t;

struct sess_native {
    size_t at, count;             /* the window: the rows that are sent */
    json_t *items, *order, *hits; /* of the rows from `from` on, NULL: to be made again */
    size_t from;
    bool graph_open;       /* the fork graph of the selected session's family shows */
    char *pick_root, *pick; /* the graph's row that was picked, and its family */
    forks_t *forks;        /* the popover */
    graph_rows_t graph;    /* its rows, of the family `graph_of`; NULL: to be made again */
    char *graph_of;
};
typedef struct sess_native nat_t;

static nat_t *nat(sess_view_t *v) {
    if (!v->native) {
        v->native = xcalloc(1, sizeof *v->native);
        v->native->count = WINDOW_STEP;
    }
    return v->native;
}

/* ---------- the window ---------- */

static bool windowed(void) { return tui_native_feature("window"); }

/* the window centred on the rows from..to-1, holding all of them */
static void window_around(sess_view_t *v, size_t from, size_t to) {
    nat_t *n = nat(v);
    size_t count = MAX((size_t)WINDOW_STEP, to - from);
    long at = ((long)(from + to) - (long)count) / 2;
    n->count = count;
    n->at = (size_t)MAX(0L, MIN((long)v->vis.n - (long)count, at));
}

/* a terminal without the feature takes what it gets for the whole list: there the window is a head that grows */
static void window_reset(sess_view_t *v, size_t row) {
    nat_t *n = nat(v);
    if (windowed()) {
        window_around(v, row, row + 1);
    } else {
        n->at = 0;
        n->count = MAX((size_t)WINDOW_STEP, row + WINDOW_LOOKAHEAD + 1);
    }
}

/* keeps the selected row clear of the window's edges, unless an edge is the list's */
static void window_ensure(sess_view_t *v, size_t row) {
    nat_t *n = nat(v);
    if (!windowed()) {
        if (row + WINDOW_LOOKAHEAD >= n->count) n->count = MAX(n->count + WINDOW_STEP, row + WINDOW_LOOKAHEAD + 1);
        return;
    }
    if ((n->at > 0 && row < n->at + WINDOW_LOOKAHEAD) || (n->at + n->count < v->vis.n && row + WINDOW_LOOKAHEAD >= n->at + n->count))
        window_around(v, row, row + 1);
}

/* ---------- selecting and searching ---------- */

static void settle_stop(sess_view_t *v) {
    if (v->settle_timer) tui_remove_timer(v->u->tui, v->settle_timer);
    v->settle_timer = 0;
}

/* the guesses join a list its literal matches do not fill */
static void settle(void *ud) {
    sess_view_t *v = ud;
    v->settle_timer = 0;
    if (v->fuzzy || v->vis.n >= nat(v)->at + nat(v)->count) return;
    v->fuzzy = true;
    sess_refilter(v);
    tui_component_request_render(&v->base);
}

static void settle_soon(sess_view_t *v) {
    settle_stop(v);
    if (v->tokens.n) v->settle_timer = tui_add_timer(v->u->tui, FUZZY_DEBOUNCE_MS, false, settle, v);
}

/* the row of the session at `path`, SESS_NONE: not shown */
static size_t row_of(const sess_view_t *v, const char *path) {
    for (size_t i = 0; path && i < v->vis.n; i++)
        if (str_eq(v->all.v[v->vis.v[i]].path, path)) return i;
    return SESS_NONE;
}

static const char *current_path(const sess_view_t *v) { return v->u->app->session ? v->u->app->session->file : NULL; }

static void pick_current(sess_view_t *v) {
    size_t row = row_of(v, current_path(v));
    v->sel = row == SESS_NONE ? 0 : row;
    v->best = false;
    window_reset(v, v->sel);
}

void sess_native_open(sess_view_t *v) { pick_current(v); }

static void select_row(sess_view_t *v, size_t row) {
    if (row >= v->vis.n || (row == v->sel && !v->best)) return;
    v->picked = true;
    settle_stop(v); /* later matches must not reorder the list under it */
    window_ensure(v, row);
    v->best = false;
    v->sel = row;
}

static void move(sess_view_t *v, long by) {
    if (v->vis.n) select_row(v, (size_t)MAX(0L, MIN((long)v->vis.n - 1, (long)v->sel + by)));
}

static void query_changed(sess_view_t *v, bool had) {
    const session_info_t *s = sess_selected(v);
    char *was = s ? xstrdup(s->path) : NULL;
    v->picked = v->fuzzy = false;
    sess_refilter(v);
    window_reset(v, 0);
    if (v->tokens.n) {
        v->best = true;
    } else if (had) {
        pick_current(v);
    } else {
        size_t row = row_of(v, was);
        v->sel = row == SESS_NONE ? 0 : row;
    }
    settle_soon(v);
    free(was);
}

static void clear_query(sess_view_t *v) {
    bool had = v->tokens.n > 0;
    if (!*ui_input_value(&v->search)) return;
    ui_input_set(&v->search, "");
    query_changed(v, had);
}

static void switch_scope(sess_view_t *v) {
    if (v->switch_mode) return;
    const session_info_t *s = sess_selected(v);
    char *was = s ? xstrdup(s->path) : NULL;
    settle_stop(v);
    v->picked = v->fuzzy = false;
    sess_toggle_scope(v);
    size_t row = row_of(v, was);
    if (row != SESS_NONE) {
        window_reset(v, row);
        v->sel = row;
        v->best = false;
        v->picked = true;
    } else if (v->tokens.n) {
        window_reset(v, 0);
        v->best = true;
    } else pick_current(v);
    settle_soon(v);
    free(was);
}

/* ---------- the fork graph ---------- */

/* a family opens as a graph over the picker; a terminal without the means unfolds it in the list */
static bool graph_mode(void) { return session_graph_shown(); }

/* the root of the family whose graph shows, SESS_NONE: none does */
static size_t graph_root(const sess_view_t *v) {
    if (!v->native || !v->native->graph_open || !graph_mode() || !v->vis.n) return SESS_NONE;
    return sess_family(v, v->vis.v[v->sel]);
}

/* forkBadges: what made a session of its parent */
static const char *fork_badge(const char *trigger) {
    static const char *const BADGES[][2] = {{"rewind", "Rewind"}, {"edit", "Edit"}, {"retry", "Retry"}, {"btw", "/btw"}, {"tan", "Tan"},
                                            {"transfer", "Transfer"}, {"collab", "Collab"}, {"task", "Task"}, {"linked", "Linked"}};
    for (size_t i = 0; trigger && i < ARRAY_LEN(BADGES); i++)
        if (!strcmp(BADGES[i][0], trigger)) return BADGES[i][1];
    return "Fork";
}

static char *row_text(const char *s) { return tui_truncate_to_width(s, LABEL_COLUMNS, PT_ELLIPSIS); }

/* graphRows: the whole family unfolded, pinned members in it, with the splits its branches part at */
static const graph_rows_t *graph_rows(sess_view_t *v) {
    nat_t *n = nat(v);
    size_t root = graph_root(v);
    if (root == SESS_NONE) {
        graph_rows_free(&n->graph);
        return &n->graph;
    }
    if (str_eq(n->graph_of, v->all.v[root].path)) return &n->graph;
    graph_rows_free(&n->graph);
    free(n->graph_of);
    n->graph_of = xstrdup(v->all.v[root].path);
    sess_rows_t listed = {0};
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < v->all.n; i++)
            if (sess_pinned(v, i) == (pass == 0)) vec_push(&listed, i);
    strvec_t open = {0};
    strvec_push(&open, n->graph_of);
    families_t f = {0};
    families_fold(v, &listed, &open, false, &f);
    for (size_t k = 0; k < f.rows.n; k++) {
        size_t i = f.rows.v[k];
        const session_info_t *s = &v->all.v[i];
        if (f.root[i] != root || !f.shape[i].cells) continue;
        const fleaf_t *leaf = f.leaf[i];
        for (size_t j = 0; leaf && j < leaf->splits.n; j++) {
            const fsplit_t *sp = &leaf->splits.v[j];
            graph_row_t r = {.id = xasprintf("%s:split%zu", s->id, j), .path = xasprintf("%s#split%zu", s->path, j), .split = true,
                             .title = xstrdup(sp->label), .detail = sp->detail ? xstrdup(sp->detail) : NULL};
            ct_shape_copy(&r.shape, &sp->shape);
            vec_push(&n->graph, r);
        }
        char age[16];
        ui_picker_age(s->mtime_ms, age, sizeof age);
        graph_row_t r = {.id = xstrdup(s->id), .path = xstrdup(s->path), .current = str_eq(s->path, current_path(v)), .age = xstrdup(age),
                         .badge = s->fork_trigger && s->parent ? fork_badge(s->fork_trigger) : NULL};
        ct_shape_copy(&r.shape, &f.shape[i]);
        if (leaf) {
            r.title = row_text(leaf->name);
            r.detail = leaf->detail ? xstrdup(leaf->detail) : NULL;
        } else {
            const char *prompt = NULL, *reply = NULL;
            char *label = sess_label(s);
            r.title = row_text(label);
            if (sess_exchange(v, i, &prompt, &reply))
                r.detail = xasprintf("%s%s%s%s", prompt ? prompt : "", prompt && reply ? " " : "", reply ? "\xe2\x86\x92 " : "", reply ? reply : "");
            free(label);
        }
        vec_push(&n->graph, r);
    }
    families_free(&f);
    strvec_free(&open);
    vec_free(&listed);
    return &n->graph;
}

/* the graph's selected row: the one last picked in this family, else the family's row in the list */
static const char *graph_selected(sess_view_t *v) {
    nat_t *n = nat(v);
    size_t root = graph_root(v);
    if (root != SESS_NONE && n->pick && str_eq(n->pick_root, v->all.v[root].path)) return n->pick;
    return v->vis.n ? sess_selected(v)->path : NULL;
}

static void graph_pick(sess_view_t *v, const char *path) {
    nat_t *n = nat(v);
    size_t root = graph_root(v);
    char *picked = path && root != SESS_NONE ? xstrdup(path) : NULL, *of = picked ? xstrdup(v->all.v[root].path) : NULL;
    free(n->pick), free(n->pick_root);
    n->pick = picked;
    n->pick_root = of;
}

/* resume: the graph's row while it shows, else the list's */
static void resume(sess_view_t *v) {
    size_t root = graph_root(v), i = root == SESS_NONE ? SESS_NONE : sess_index_of(v, graph_selected(v));
    if (i != SESS_NONE) sess_pick(v, v->all.v[i].path);
    else if (v->vis.n) sess_pick(v, sess_selected(v)->path);
}

static void graph_close(sess_view_t *v) {
    nat(v)->graph_open = false;
    graph_pick(v, NULL);
}

static bool forks_event(tui_node_t *n, const tui_event_t *ev, void *ud);

static tui_node_t *forks_describe(tui_component_t *c) {
    sess_view_t *v = ((forks_t *)c)->v;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *sheet = ov_sheet("omp.overlay.sessions.graph", NULL);
    tui_node_set_key(sheet, "session-forks");
    ov_handle(sheet, c, forks_event);
    tui_node_set_str(sheet, "size", "lg");
    json_t *acts = json_obj();
    json_set_str(acts, "outside", "back");
    tui_node_set(sheet, "actions", acts);
    const session_info_t *s = sess_selected(v);
    char *label = s ? sess_label(s) : NULL, *head = label ? xasprintf("Forks of \xe2\x80\x9c%s\xe2\x80\x9d", label) : xstrdup("Forks");
    tui_node_set(sheet, "head", msg_str(head));
    free(label), free(head);
    session_graph(sheet, graph_rows(v), graph_selected(v), false);
    tui_node_t *row = msg_node(sheet, "row", "graph-actions", NULL);
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "justify", "end");
    ov_button(row, "back", "Back", &(ov_button_t){.keycap = dock_key("app.session.family", "alt+e")});
    ov_button(row, "resume", "Resume", &(ov_button_t){.keycap = dock_key("tui.select.confirm", "enter"), .tone = "accent"});
    return sheet;
}

/* the picker keeps the keys while the popover stands over it */
static bool forks_key(tui_component_t *c, const tui_key_t *k) { return tui_component_handle_key(&((forks_t *)c)->v->base, k); }
static void forks_render(tui_component_t *c, int width, strvec_t *out) { UNUSED(c), UNUSED(width), UNUSED(out); }
static const tui_component_vt FORKS_VT = {"session-forks", forks_render, forks_key, NULL, NULL};

static void forks_drop(sess_view_t *v) {
    forks_t *f = v->native ? v->native->forks : NULL;
    if (!f) return;
    v->native->forks = NULL;
    tui_overlay_hide(v->u->tui, &f->base);
    tui_component_destroy(&f->base);
}

/* the popover comes and goes as the graph shows */
static void forks_sync(sess_view_t *v) {
    nat_t *n = nat(v);
    if (graph_root(v) == SESS_NONE) {
        forks_drop(v);
        return;
    }
    if (n->forks) {
        tui_component_request_render(&n->forks->base);
        return;
    }
    forks_t *f = n->forks = xcalloc(1, sizeof *f);
    tui_component_init(&f->base, &FORKS_VT);
    f->base.describe = forks_describe;
    f->v = v;
    tui_overlay_show(v->u->tui, &f->base, &(tui_overlay_opts_t){.anchor = TUI_ANCHOR_CENTER});
    tui_set_focus(v->u->tui, &v->base);
}

static void toggle_family(sess_view_t *v) {
    if (!v->vis.n || sess_family(v, v->vis.v[v->sel]) == SESS_NONE) return;
    if (graph_mode()) {
        nat(v)->graph_open = !nat(v)->graph_open;
        graph_pick(v, NULL);
    } else {
        sess_toggle_family(v);
        v->best = false;
        window_ensure(v, v->sel);
    }
}

static bool forks_event(tui_node_t *node, const tui_event_t *ev, void *ud) {
    UNUSED(node);
    sess_view_t *v = ((forks_t *)ud)->v;
    bool activate;
    const graph_row_t *r = session_graph_event(&nat(v)->graph, ev, &activate);
    if (r) {
        graph_pick(v, r->path);
        if (activate) {
            resume(v);
            return true;
        }
    } else if (dock_click(ev, "resume")) {
        resume(v);
        return true;
    } else if (dock_click(ev, "back")) graph_close(v);
    else return false;
    forks_sync(v);
    return true;
}

/* ↑ and ↓ walk the family's sessions, Enter resumes one, Escape or the toggle goes back; true: the picker is gone */
static bool graph_key(sess_view_t *v, const tui_key_t *k) {
    bool up = tui_kb(k, "tui.select.up"), down = tui_kb(k, "tui.select.down");
    if (tui_kb(k, "app.session.family") || tui_kb(k, "app.interrupt")) {
        graph_close(v);
    } else if (tui_kb(k, "tui.select.confirm")) {
        resume(v);
        return true;
    } else if (tui_key_matches(k, "ctrl+c")) {
        sess_cancel(v);
        return true;
    } else if (up || down) {
        const graph_rows_t *g = graph_rows(v);
        const char *at = graph_selected(v), *before = NULL, *after = NULL;
        for (size_t i = 0, seen = 0; i < g->n && !after; i++) {
            if (g->v[i].split) continue;
            if (seen) after = g->v[i].path;
            else if (str_eq(g->v[i].path, at)) seen = 1;
            else before = g->v[i].path;
        }
        if (up ? before : after) graph_pick(v, up ? before : after);
    }
    return false;
}

/* ---------- keys ---------- */

static bool deletes_back(const tui_key_t *k) {
    return tui_kb(k, "tui.editor.deleteCharBackward") || tui_kb(k, "tui.editor.deleteWordBackward") || tui_kb(k, "tui.editor.deleteToLineStart");
}

static void clear_error(sess_view_t *v) {
    free(v->error);
    v->error = NULL;
}

/* after an act that may have failed: it says so until the next key or click */
static void acted(sess_view_t *v) {
    v->error_open = v->error != NULL;
    v->picked = true;
    v->best = false;
    if (v->vis.n) window_ensure(v, v->sel);
}

static void submit_rename(sess_view_t *v) {
    char *title = str_trim(ui_input_value(&v->rename));
    if (*title) {
        clear_error(v);
        sess_rename(v);
        acted(v);
    }
    free(title);
}

static void confirm_delete(sess_view_t *v) {
    v->mode = 0;
    clear_error(v);
    sess_delete(v);
    acted(v);
}

static void set_pinned(sess_view_t *v, bool pin) {
    sess_set_pinned(v, pin);
    acted(v);
}

static void list_key(sess_view_t *v, const tui_key_t *k) {
    int page = MAX(2, MAX(8, tui_term(v->u->tui)->rows - 8) / 4);
    if (v->vis.n && tui_kb(k, "app.session.delete") && (!*ui_input_value(&v->search) || !deletes_back(k))) sess_ask_delete(v);
    else if (tui_kb(k, "app.session.pin")) set_pinned(v, true);
    else if (tui_kb(k, "app.session.unpin")) set_pinned(v, false);
    else if (tui_kb(k, "app.session.family")) toggle_family(v);
    else if (tui_key_matches(k, "f2")) {
        if (v->vis.n) sess_ask_rename(v);
    } else if (tui_kb(k, "tui.select.up")) move(v, -1);
    else if (tui_kb(k, "tui.select.down")) move(v, 1);
    else if (tui_kb(k, "tui.select.pageUp")) move(v, -page);
    else if (tui_kb(k, "tui.select.pageDown")) move(v, page);
    else if (tui_key_matches(k, "home")) {
        window_reset(v, 0); /* back at the top: drop the rows a long way down grew it to */
        select_row(v, 0);
    } else if (tui_key_matches(k, "end")) move(v, (long)v->vis.n);
    else if (tui_key_matches(k, "tab")) switch_scope(v);
    else {
        char *before = xstrdup(ui_input_value(&v->search));
        bool had = v->tokens.n > 0;
        if (sheet_line_key(&v->search, k) && strcmp(before, ui_input_value(&v->search)) != 0) query_changed(v, had);
        free(before);
    }
}

bool sess_native_key(sess_view_t *v, const tui_key_t *k) {
    v->error_open = false;
    if (graph_root(v) != SESS_NONE) {
        if (graph_key(v, k)) return true;
    } else if (v->mode == 2) {
        if (tui_kb(k, "tui.select.cancel")) v->mode = 0;
        else if (tui_kb(k, "tui.input.submit")) submit_rename(v);
        else sheet_line_key(&v->rename, k);
    } else if (v->mode == 1) {
        if (tui_kb(k, "tui.select.cancel")) v->mode = 0;
        else if (tui_kb(k, "tui.select.confirm")) {
            if (v->choice == 0) confirm_delete(v);
            else v->mode = 0;
        } else if (tui_kb(k, "tui.select.up") || tui_kb(k, "tui.select.down")) v->choice = 1 - v->choice;
    } else if (tui_kb(k, "app.interrupt") || tui_key_matches(k, "ctrl+c")) {
        sess_cancel(v);
        return true;
    } else if (tui_kb(k, "tui.select.confirm")) {
        resume(v);
        return true;
    } else list_key(v, k);
    forks_sync(v);
    tui_component_request_render(&v->base);
    return true;
}

/* ---------- events ---------- */

static bool act(sess_view_t *v, const char *a) {
    v->error_open = false;
    if (!strcmp(a, "delete-confirm")) {
        if (v->mode == 1) confirm_delete(v);
    } else if (!strcmp(a, "cancel") || (!strcmp(a, "close") && v->mode)) v->mode = 0;
    else if (!strcmp(a, "close")) {
        sess_cancel(v);
        return true;
    } else if (v->mode) return true;
    else if (!strcmp(a, "resume")) {
        resume(v);
        return true;
    } else if (!strcmp(a, "delete")) {
        if (v->vis.n) sess_ask_delete(v);
    } else if (!strcmp(a, "rename")) {
        if (v->vis.n) sess_ask_rename(v);
    } else if (!strcmp(a, "pin")) {
        if (v->vis.n) set_pinned(v, !sess_pinned(v, v->vis.v[v->sel]));
    } else if (!strcmp(a, "family")) toggle_family(v);
    else if (!strcmp(a, "scope")) switch_scope(v);
    else if (!strcmp(a, "clear")) clear_query(v);
    else return false;
    forks_sync(v);
    return true;
}

static bool sess_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    sess_view_t *v = ud;
    tui_component_request_render(&v->base);
    if (ev->type == TUI_EV_ACTION && ev->act) return act(v, ev->act);
    if (v->mode == 2) return ov_input_event(&v->rename, ev, false);
    if (ev->type == TUI_EV_RANGE) {
        if (ev->from < 0 || ev->to <= ev->from || ev->to > (int64_t)v->vis.n + WINDOW_STEP) return true;
        window_around(v, (size_t)ev->from, (size_t)ev->to);
        return true;
    }
    if (ev->type != TUI_EV_SELECT && ev->type != TUI_EV_ACTIVATE) return false;
    size_t row = v->mode ? SESS_NONE : row_of(v, ev->item);
    if (row == SESS_NONE) return true;
    v->error_open = false;
    select_row(v, row);
    if (ev->type == TUI_EV_ACTIVATE) resume(v);
    else forks_sync(v);
    return true;
}

/* ---------- the rows ---------- */

void sess_native_listed(sess_view_t *v) {
    nat_t *n = v->native;
    if (!n) return;
    json_free(n->items), json_free(n->order), json_free(n->hits);
    n->items = n->order = n->hits = NULL;
    free(n->graph_of);
    n->graph_of = NULL;
}

void sess_native_free(sess_view_t *v) {
    if (!v->native) return;
    settle_stop(v);
    forks_drop(v);
    sess_native_listed(v);
    graph_pick(v, NULL);
    graph_rows_free(&v->native->graph);
    free(v->native);
    v->native = NULL;
}

/* folderSpans: a dim parent, a plain last segment */
static json_t *folder_spans(const session_info_t *s, bool linked) {
    char *raw = s->cwd && *s->cwd ? xstrdup(s->cwd) : path_dirname(s->path ? s->path : ""), *f = tc_shorten_path(raw);
    json_t *spans = linked ? msg_span(NULL, "linked from ", "dim") : NULL;
    size_t cut = 0;
    for (size_t i = 0; f[i]; i++)
        if (f[i] == '/' || f[i] == '\\') cut = i + 1;
    if (cut && f[cut]) {
        char *parent = xstrndup(f, cut);
        spans = msg_span(spans, parent, "path dim");
        free(parent);
    } else cut = 0;
    spans = msg_span(spans, f + cut, "path");
    free(raw), free(f);
    return spans;
}

/* appends the detail's passage to `spans` (NULL: starts the list), as sess_list_lines() tells which */
static json_t *passage_spans(const sess_view_t *v, size_t i, const char *label, json_t *spans) {
    const char *dim = spans ? " \xc2\xb7 " : NULL, *prompt, *reply;
    const fleaf_t *leaf = i < v->fam.n ? v->fam.leaf[i] : NULL;
    size_t hidden = i < v->fam.n ? v->fam.folded[i] : 0;
    sess_hits_t hits = {0};
    char *text = sess_passage(v, i, label, &hits);
    if (!text && leaf) text = leaf->detail ? xstrdup(leaf->detail) : NULL;
    else if (!text && hidden) text = sess_family_passage(v, i, hidden);
    else if (!text && sess_exchange(v, i, &prompt, &reply)) {
        if (dim) spans = msg_span(spans, dim, "dim");
        if (prompt) spans = msg_span(spans, prompt, NULL);
        if (reply) spans = msg_span(msg_span(spans, prompt ? " \xe2\x86\x92 " : "\xe2\x86\x92 ", "dim"), reply, prompt ? "dim" : NULL);
    }
    if (text) {
        size_t at = 0;
        if (dim) spans = msg_span(spans, dim, "dim");
        for (size_t h = 0; h + 1 <= hits.n; h += 2) {
            char *plain = xstrndup(text + at, (size_t)hits.v[h] - at), *hit = xstrndup(text + hits.v[h], (size_t)(hits.v[h + 1] - hits.v[h]));
            if (*plain) spans = msg_span(spans, plain, NULL);
            spans = msg_span(spans, hit, "accent strong");
            free(plain), free(hit);
            at = (size_t)hits.v[h + 1];
        }
        if (text[at]) spans = msg_span(spans, text + at, NULL);
    }
    vec_free(&hits);
    free(text);
    return spans;
}

static void badge(json_t **badges, const char *text, const char *tone, const char *title) {
    json_t *b = json_obj();
    json_set_str(b, "text", text);
    if (tone) json_set_str(b, "tone", tone);
    if (title) json_set(b, "title", msg_str(title));
    if (!*badges) *badges = json_arr();
    json_push(*badges, b);
}

/* `Forked from “…”`: its parent's name, else that of its file */
static char *forked_from(const sess_view_t *v, const char *parent) {
    size_t i = 0;
    while (i < v->all.n && !str_eq(v->all.v[i].path, parent) && !str_eq(v->all.v[i].id, parent)) i++;
    char *name;
    if (i < v->all.n) {
        name = sess_label(&v->all.v[i]);
    } else {
        const char *base = strrchr(parent, '/');
        base = base ? base + 1 : parent;
        name = xstrndup(base, strlen(base) - (str_ends(base, ".jsonl") ? strlen(".jsonl") : 0));
    }
    char *title = xasprintf("Forked from \xe2\x80\x9c%s\xe2\x80\x9d", name);
    free(name);
    return title;
}

static json_t *item_badges(const sess_view_t *v, size_t i) {
    const session_info_t *s = &v->all.v[i];
    json_t *badges = NULL;
    int status = v->meta[i].status;
    if (str_eq(s->path, current_path(v))) badge(&badges, "Current", "accent", NULL);
    if (sess_pinned(v, i)) badge(&badges, "Pinned", NULL, NULL);
    if (status == ST_INTERRUPTED) badge(&badges, "Interrupted", "warning", NULL);
    if (status == ST_ERROR) badge(&badges, "Error", "error", NULL);
    if (status == ST_ABORTED) badge(&badges, "Aborted", "muted", NULL);
    if (s->parent && !(i < v->fam.n && v->fam.folded[i])) { /* a folded family's row stands for the family */
        char *title = forked_from(v, s->parent);
        badge(&badges, fork_badge(s->fork_trigger), NULL, title);
        free(title);
    }
    return badges;
}

static void add_item(sess_view_t *v, size_t i) {
    nat_t *n = nat(v);
    const session_info_t *s = &v->all.v[i];
    const fleaf_t *leaf = i < v->fam.n ? v->fam.leaf[i] : NULL;
    const ct_shape_t *shape = i < v->fam.n && v->fam.shape[i].cells ? &v->fam.shape[i] : NULL;
    char *full = leaf ? NULL : sess_label(s), *label = row_text(leaf ? leaf->name : full);
    json_t *it = sheet_item(n->items, s->path, label, NULL), *badges = item_badges(v, i), *facts = json_obj();
    json_t *spans = passage_spans(v, i, label, v->all_projects || s->link ? folder_spans(s, s->link && !v->all_projects) : NULL);
    if (spans) json_set(it, "detail", spans);
    if (badges) json_set(it, "badges", badges);
    if (shape) {
        json_set_int(it, "depth", shape->depth);
        if (shape->parent) json_set_bool(it, "open", true);
    } else if (i < v->fam.n && v->fam.folded[i]) json_set_bool(it, "open", false);
    smeta_t *m = &v->meta[i];
    struct stat st;
    if (!m->size && s->path && stat(s->path, &st) == 0) m->size = (int64_t)st.st_size;
    char age[16], *size = m->size > 0 ? fmt_bytes(m->size) : NULL;
    ui_picker_age(s->mtime_ms, age, sizeof age);
    json_set_str(facts, "when", age);
    if (size) json_set_str(facts, "size", size);
    if (m->model) json_set(facts, "model", msg_str(m->model));
    json_set(it, "facts", facts);
    char *cwd = s->cwd && *s->cwd ? tc_shorten_path(s->cwd) : NULL, *date = ui_picker_date(s->mtime_ms);
    char *title = xasprintf("%s%s%s%s%s", cwd ? cwd : "", cwd ? " \xc2\xb7 " : "", date, size ? " \xc2\xb7 " : "", size ? size : "");
    json_set(it, "title", msg_str(title));
    json_t *hits = v->tokens.n ? sheet_token_hits(label, &v->tokens) : NULL;
    if (hits) {
        if (!n->hits) n->hits = json_obj();
        json_set(n->hits, s->path, hits);
    }
    json_push_str(n->order, s->path);
    free(cwd), free(date), free(title), free(size), free(full), free(label);
}

static void make_items(sess_view_t *v) {
    nat_t *n = nat(v);
    size_t from = MIN(n->at, v->vis.n - MIN(v->vis.n, n->count)), to = MIN(v->vis.n, from + n->count);
    if (n->items && n->from == from && json_len(n->items) == to - from) return;
    json_free(n->items), json_free(n->order), json_free(n->hits);
    n->items = json_arr();
    n->order = json_arr();
    n->hits = NULL;
    n->from = from;
    for (size_t i = from; i < to; i++) add_item(v, v->vis.v[i]);
}

/* ---------- the picker ---------- */

static json_t *actions(const sess_view_t *v) {
    json_t *bar = json_arr();
    const session_info_t *s = sess_selected(v);
    const char *del = dock_key("app.session.delete", NULL);
    json_push(bar, ov_action("resume", v->switch_mode ? "Switch here" : "Resume", dock_key("tui.select.confirm", "enter")));
    json_set_bool(json_at(bar, 0), "primary", true);
    if (del) json_push(bar, ov_action("delete", s && s->link ? "Remove" : "Delete", del));
    json_push(bar, ov_action("rename", "Rename", "f2"));
    if (s) {
        bool pinned = sess_pinned(v, v->vis.v[v->sel]);
        json_push(bar, ov_action("pin", pinned ? "Unpin" : "Pin", pinned ? dock_key("app.session.unpin", "alt+shift+k") : dock_key("app.session.pin", "alt+k")));
    }
    size_t root = s ? sess_family(v, v->vis.v[v->sel]) : SESS_NONE;
    if (root != SESS_NONE) {
        bool shown = graph_mode() ? v->native && v->native->graph_open : strvec_contains(&v->open, v->all.v[root].path);
        json_push(bar, ov_action("family", graph_mode() ? (shown ? "Hide graph" : "Show graph") : shown ? "Fold forks" : "Show forks",
                                 dock_key("app.session.family", "alt+e")));
    }
    if (!v->switch_mode) json_push(bar, ov_action("scope", v->all_projects ? "This folder" : "All projects", "tab"));
    json_t *close = ov_action("close", "Close", dock_key("app.interrupt", "escape"));
    json_set_bool(close, "end", true);
    json_push(bar, close);
    return bar;
}

static json_t *confirm(const sess_view_t *v) {
    const session_info_t *s = &v->all.v[sess_asked(v)];
    char *label = sess_label(s);
    char *text = xasprintf(s->link ? "Remove \xe2\x80\x9c%s\xe2\x80\x9d from this folder? The session stays in its own."
                                   : "Delete \xe2\x80\x9c%s\xe2\x80\x9d? This removes the session file.", label);
    json_t *c = json_obj();
    json_set(c, "text", msg_str(text));
    json_set_str(c, "act", "delete-confirm");
    json_set_str(c, "label", s->link ? "Remove" : "Delete");
    free(label), free(text);
    return c;
}

static tui_node_t *picker(sess_view_t *v) {
    static const char *const FIXED[][2] = {{"icon", "history"}, {"noun", "sessions"}, {"density", "snug"}, {"preview", "none"}};
    nat_t *n = nat(v);
    tui_node_t *p = msg_node(NULL, "picker", NULL, "omp.picker.sessions");
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(p, FIXED[i][0], FIXED[i][1]);
    tui_node_set_str(p, "size", v->standalone ? "screen" : "lg");
    if (v->switch_mode) tui_node_set_str(p, "title", "Switch Session Folder");
    ov_input_props(p, "query", &v->search);
    char *in = xasprintf("Search sessions in %s\xe2\x80\xa6", path_basename(v->u->app->cwd));
    tui_node_set(p, "placeholder", msg_str(v->all_projects ? "Search all sessions\xe2\x80\xa6" : in));
    free(in);
    json_t *columns = json_arr();
    sheet_column(columns, "when", NULL, "time", 80);
    sheet_column(columns, "size", NULL, "dim", 0);
    sheet_column(columns, "model", NULL, "dim", 0);
    tui_node_set(p, "columns", columns);
    make_items(v);
    bool tree = false;
    for (size_t i = 0; i < v->fam.n && !tree; i++) tree = v->fam.shape[i].cells != NULL;
    tui_node_set_str(p, "layout", tree ? "tree" : "cards");
    tui_node_set(p, "items", json_ref(n->items));
    tui_node_set(p, "order", json_ref(n->order));
    if (n->hits) tui_node_set(p, "hits", json_ref(n->hits));
    if (v->vis.n) tui_node_set_str(p, "selected", sess_selected(v)->path);
    tui_node_set_int(p, "total", (int64_t)v->all.n);
    if (windowed()) {
        json_t *w = json_obj();
        json_set_int(w, "at", (int64_t)n->from);
        json_set_int(w, "size", (int64_t)v->vis.n);
        tui_node_set(p, "window", w);
    }
    tui_node_set(p, "actions", actions(v));
    bool failed = v->error && v->error_open;
    tui_node_set_str(p, "state", failed ? "error" : "ready");
    if (failed) {
        char *m = xasprintf("Error: %s", v->error);
        tui_node_set(p, "message", msg_str(m));
        free(m);
    }
    tui_node_set_str(p, "empty", v->all_projects ? "No sessions yet" : "No sessions in this folder yet");
    if (v->mode == 1) tui_node_set(p, "confirm", confirm(v));
    return p;
}

/* renameCard: the sheet gives way to the session card with the form */
static tui_node_t *rename_card(sess_view_t *v) {
    tui_node_t *card = msg_node(NULL, "card", NULL, "omp.overlay.sessions");
    tui_node_set_str(card, "head", v->switch_mode ? "Switch Session Folder" : "Resume Session");
    if (!v->switch_mode) {
        tui_node_t *tabs = msg_node(card, "tabs", "scope", NULL);
        json_t *items = json_arr();
        static const char *const TABS[][2] = {{"folder", "Current folder"}, {"all", "All projects"}};
        for (size_t i = 0; i < ARRAY_LEN(TABS); i++) {
            json_t *t = json_obj();
            json_set_str(t, "id", TABS[i][0]);
            json_set_str(t, "label", TABS[i][1]);
            json_push(items, t);
        }
        tui_node_set(tabs, "items", items);
        tui_node_set_str(tabs, "active", v->all_projects ? "all" : "folder");
    }
    tui_node_t *form = msg_node(card, "card", NULL, "omp.overlay"), *col = msg_node(form, "col", NULL, "omp.form.field");
    tui_node_set_str(form, "head", "Rename Session");
    tui_node_set_str(col, "gap", "sm");
    msg_spans(col, NULL, NULL, msg_span(NULL, "Rename session", "strong"));
    tui_node_t *in = ov_input(col, NULL, &v->rename, NULL, false);
    tui_node_set_str(in, "prompt", "> ");
    tui_node_set_bool(in, "sendable", false);
    tui_node_t *none = msg_node(col, "text", NULL, NULL);
    tui_node_set_bool(none, "hidden", true);
    tui_node_set_str(none, "text", "");
    tui_node_t *hints = ov_hints(card, NULL);
    const strvec_t *del = tui_keybindings_get(tui_keybindings_global(), "app.session.delete");
    tui_node_t *row = msg_node(hints, "row", NULL, NULL);
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    for (size_t i = 0; del && i < del->n; i++) dock_kbd(row, NULL, del->v[i]);
    msg_spans(row, NULL, NULL, msg_span(NULL, "delete", "muted"));
    ov_hint(hints, "f2", "rename");
    ov_hint(hints, dock_key("app.session.pin", "alt+k"), "pin");
    ov_hint(hints, dock_key("tui.select.confirm", "enter"), "select");
    if (!v->switch_mode) ov_hint(hints, "tab", "all projects");
    ov_hint(hints, dock_key("app.interrupt", "escape"), "cancel");
    return card;
}

tui_node_t *sess_describe(tui_component_t *c) {
    sess_view_t *v = (sess_view_t *)c;
    if (!tui_native_rendering()) return NULL;
    /* fullscreenMenuView: a page for the form and for a picker that fills the screen; of another it leaves the bare sheet */
    tui_node_t *page = msg_node(NULL, "overlay", NULL, "omp.app.screen");
    tui_node_set_str(page, "size", "full");
    tui_node_set(page, "page", json_obj());
    tui_node_add(page, v->mode == 2 ? rename_card(v) : picker(v));
    ov_handle(page, c, sess_event);
    return page;
}

/* the picker, or the field of the form in its place */
tui_node_t *sess_focus(tui_component_t *c) {
    tui_node_t *n = tui_node_at(c->node, 0);
    if (!n || !strcmp(tui_node_kind(n), "picker")) return n;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *form = tui_node_at(n, i);
        if (!strcmp(tui_node_kind(form), "card")) return tui_node_at(tui_node_at(form, 0), 1);
    }
    return n;
}
