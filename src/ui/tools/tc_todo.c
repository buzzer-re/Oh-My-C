/* tc_todo.c - todo (port of omp ui/tools/todo.tsx and ui/styles/tools/todo.ts): a call names its operations (`done 2 tasks`,
 * `append Ship 2 items`); the result is the phased list as one `checklist`, always open. The checklist's `term` carries what
 * only the terminal's collapsed view uses: the phases this update touched. */
#include "tools/tools.h"
#include "tui/ansi.h"
#include "tui/term/kinds.h"
#include "ui/tools/tc_common.h"

/* open items a collapsed phase shows */
#define COLLAPSED_ITEMS 8

static bool todo_closed(const char *st) { return str_eq(st, "completed") || str_eq(st, "abandoned"); }

/* `verb [task | N tasks] [phase] [N items]` (tasks that are no strings do not count) */
static char *describe_op(const json_t *e) {
    sb_t b = SB_INIT;
    const json_t *task = json_get(e, "task"), *x;
    const char *one = json_sv(task), *phase = json_get_str(e, "phase");
    size_t n = one && *one, items = json_len(json_get_arr(e, "items"));
    json_arr_foreach(task, i, x) {
        if (!json_is_str(x) || !*json_sv(x)) continue;
        if (!n++) one = json_sv(x);
    }
    sb_append(&b, json_get_str(e, "op") ? json_get_str(e, "op") : "update");
    if (n == 1) sb_appendf(&b, " %s", one);
    else if (n) sb_appendf(&b, " %zu tasks", n);
    if (phase && *phase) sb_appendf(&b, " %s", phase);
    if (items) sb_appendf(&b, " %zu item%s", items, items == 1 ? "" : "s");
    char *r = tc_clean_text(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static void todo_call(const json_t *args, tc_view_t *v) {
    strvec_t ops = {0};
    const json_t *list = json_get_arr(args, "ops"), *e;
    json_arr_foreach(list, i, e) if (json_is_obj(e)) strvec_push_own(&ops, describe_op(e));
    if (!list && json_get_str(args, "op")) strvec_push_own(&ops, describe_op(args));
    if (!ops.n) strvec_push(&ops, "update");
    char *target = strvec_join(&ops, ", ");
    tc_head_str(v, "target", target);
    tc_head_str(v, "targetKind", "text");
    json_set(tc_view_term(v), "ops", tc_lines_json(&ops));
    free(target);
    strvec_free(&ops);
}

/* NULL: a status the list does not know */
static const char *item_status(const char *st) {
    if (str_eq(st, "pending")) return "pending";
    if (str_eq(st, "in_progress")) return "active";
    if (str_eq(st, "completed")) return "done";
    return str_eq(st, "abandoned") ? "dropped" : NULL;
}

static bool todo_present(const tc_call_t *c, tc_view_t *v) {
    tc_head_str(v, "title", "Todo");
    if (!c->has_result) {
        todo_call(c->args, v);
        return true;
    }
    if (c->is_error) {
        char *t = tc_text_of(c->content);
        v->tone = "error";
        tc_view_add(v, tc_error_node(*t ? t : "Todo operation failed"));
        free(t);
        return true;
    }
    json_t *phases = json_arr();
    const json_t *p, *task;
    size_t total = 0, closed = 0;
    json_arr_foreach(json_get_arr(c->details, "phases"), i, p) if (json_len(json_get_arr(p, "tasks"))) json_push(phases, json_clone(p));
    if (!json_len(phases)) {
        char *t = tc_text_of(c->content);
        tc_view_add(v, tc_note_node(*t ? t : "No todos", "muted"));
        free(t);
        json_free(phases);
        return true;
    }
    /* the phases this update touched: with an active task, named by the op, or holding a task it names */
    strvec_t targeted = {0};
    todo_task_targets(phases, json_get(c->args, "task"), &targeted);
    bool init = str_eq(json_get_str(c->args, "op"), "init");
    json_t *list = json_arr(), *touched = json_arr();
    json_arr_foreach(phases, i, p) {
        const char *name = json_get_str(p, "name");
        json_t *phase = json_obj(), *items = json_arr();
        char *id = xasprintf("p%zu", i), *title = tc_clean_text(name);
        size_t done = 0;
        bool hit = init || str_eq(json_get_str(c->args, "phase"), name);
        json_arr_foreach(json_get_arr(p, "tasks"), k, task) {
            const char *st = json_get_str(task, "status"), *text = json_get_str(task, "content");
            json_t *item = json_obj();
            json_set(item, "id", json_str_own(xasprintf("p%zu.%zu", i, k)));
            json_set(item, "text", json_str_own(tc_clean_text(text)));
            tc_set_str(item, "status", item_status(st));
            json_push(items, item);
            done += todo_closed(st);
            hit |= str_eq(st, "in_progress") || strvec_contains(&targeted, text ? text : "");
        }
        total += json_len(items);
        closed += done;
        json_set_str(phase, "id", id);
        json_set_str(phase, "title", title);
        json_set_bool(phase, "collapsed", done == json_len(items));
        json_set(phase, "items", items);
        json_push(list, phase);
        if (hit) json_push_str(touched, id);
        free(title), free(id);
    }
    strvec_free(&targeted);
    json_free(phases);
    char *tally = xasprintf("%zu/%zu", closed, total);
    tc_head_str(v, "target", tally);
    tc_head_str(v, "targetKind", "text");
    free(tally);
    tui_node_t *n = tui_node_new("checklist");
    json_t *term = json_obj();
    json_set(term, "touched", touched);
    tui_node_set_key(n, "checklist");
    tui_node_set_str(n, "mode", "full");
    tui_node_set(n, "phases", list);
    tui_node_set(n, "term", term);
    tc_view_add(v, n);
    v->preview = json_str("none");
    v->open = true;
    return true;
}

/* ---------- the look ---------- */

typedef VEC(const json_t *) jvec_t;

static bool item_closed(const json_t *it) {
    const char *st = json_get_str(it, "status");
    return str_eq(st, "done") || str_eq(st, "dropped");
}
static bool item_active(const json_t *it) { return str_eq(json_get_str(it, "status"), "active"); }

/* the rows a collapsed phase shows: its last closed item, the active items and the open ones after the first of them, a
 * summary of the rest */
static void collapsed_select(const json_t *items, jvec_t *out, char **summary) {
    jvec_t open = {0}, active = {0};
    const json_t *it, *last_closed = NULL;
    json_arr_foreach(items, i, it) {
        if (item_closed(it)) last_closed = it;
        else vec_push(&open, it);
    }
    if (!open.n) json_arr_foreach(items, i, it) vec_push(&open, it);
    else if (last_closed) vec_push(out, last_closed);
    if (open.n <= COLLAPSED_ITEMS + 1) {
        for (size_t i = 0; i < open.n; i++) vec_push(out, open.v[i]);
        vec_free(&open);
        return;
    }
    size_t first = 0;
    for (size_t i = 0; i < open.n; i++) {
        if (!item_active(open.v[i])) continue;
        if (!active.n) first = i;
        vec_push(&active, open.v[i]);
    }
    if (active.n > COLLAPSED_ITEMS) {
        size_t hidden = active.n - COLLAPSED_ITEMS;
        for (size_t i = 0; i < COLLAPSED_ITEMS; i++) vec_push(out, active.v[i]);
        *summary = xasprintf(PT_ELLIPSIS " %zu more active todo%s", hidden, hidden == 1 ? "" : "s");
    } else {
        size_t shown = active.n;
        for (size_t i = 0; i < active.n; i++) vec_push(out, active.v[i]);
        for (size_t i = first; i < open.n && shown < COLLAPSED_ITEMS; i++) {
            if (item_active(open.v[i])) continue;
            vec_push(out, open.v[i]);
            shown++;
        }
        if (open.n > shown) *summary = tc_more_items((int64_t)(open.n - shown), "todo");
    }
    vec_free(&active);
    vec_free(&open);
}

static const char *item_row(tui_paint_t *cx, const json_t *it) {
    const char *st = json_get_str(it, "status"), *text = json_get_str(it, "text");
    tui_tc_t color = str_eq(st, "done") ? TUI_TC_SUCCESS : str_eq(st, "active") ? TUI_TC_ACCENT : str_eq(st, "dropped") ? TUI_TC_ERROR : TUI_TC_DIM;
    const char *box = tc_sym(str_eq(st, "done") ? "checkbox.checked" : "checkbox.unchecked");
    return pt_fg(cx, color, pt_fmt(cx, item_closed(it) ? "%s \x1b[9m%s\x1b[29m" : "%s %s", box, text));
}

static void phase_rows(const tc_facts_t *p, const json_t *phase, const char *indent, int width, strvec_t *out) {
    const json_t *items = json_get(phase, "items"), *it;
    jvec_t sel = {0};
    char *summary = NULL;
    if (p->expanded) json_arr_foreach(items, i, it) vec_push(&sel, it);
    else collapsed_select(items, &sel, &summary);
    strvec_t rows = {0}, tree = {0};
    for (size_t i = 0; i < sel.n; i++) strvec_push(&rows, item_row(p->cx, sel.v[i]));
    if (summary) strvec_push(&rows, pt_fg(p->cx, TUI_TC_MUTED, summary));
    tc_tree_list(&rows, true, 0, "todo", &tree);
    for (size_t i = 0; i < tree.n; i++) tc_push_wrapped(out, pt_fmt(p->cx, "%s%s", indent, tree.v[i]), width);
    strvec_free(&tree);
    strvec_free(&rows);
    free(summary);
    vec_free(&sel);
}

static void todo_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    tui_node_t *body = tc_look_count(n) ? tc_look_at(n, 0) : NULL;
    const json_t *ops = tc_look_term(n, "ops");
    tc_status_line_t sl = {.spinner = -1, .title = "Todo", .title_slot = -1};
    if (ops) {
        strvec_t meta = {0};
        tc_json_lines(ops, &meta);
        sl.icon = TC_ST_PENDING;
        sl.meta = (const char *const *)meta.v;
        sl.nmeta = meta.n;
        char *h = tc_status_line(&sl);
        tc_push_wrapped(&out->rows, h, p.width);
        free(h);
        strvec_free(&meta);
        return;
    }
    if (str_eq(tc_look_str(n, "tone"), "error")) {
        char *text = body ? tc_node_plain(body) : xstrdup(""), *detail = tc_error_detail(text);
        tc_section_t sec = {0};
        sl.icon = TC_ST_ERROR;
        char *h = tc_status_line(&sl);
        tc_split_lines(detail, &sec.lines);
        tc_block_t blk = {.header = h, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = p.width, .pad_left = -1,
                          .pad_right = -1, .border_slot = TUI_TC_ERROR};
        tc_output_block(&blk, &out->rows);
        strvec_free(&sec.lines);
        free(h), free(detail), free(text);
        return;
    }
    const json_t *phases = body && str_eq(tui_node_kind(body), "checklist") ? pt_prop(body, "phases") : NULL, *phase, *id;
    size_t total = 0;
    json_arr_foreach(phases, i, phase) total += json_len(json_get(phase, "items"));
    const char *meta[1] = {pt_fmt(cx, "%zu tasks", total)};
    sl.icon_override = pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.todo"));
    sl.meta = meta;
    sl.nmeta = 1;
    char *h = tc_status_line(&sl);
    if (!phases) {
        char *note = body ? tc_node_plain(body) : xstrdup("");
        tc_push_wrapped(&out->rows, h, p.width);
        tc_push_wrapped(&out->rows, pt_fmt(cx, "  %s", pt_fg(cx, TUI_TC_DIM, note)), p.width);
        free(note), free(h);
        return;
    }
    tc_section_t sec = {0};
    int inner = tc_block_content_width(p.width, -1, -1);
    bool multi = json_len(phases) > 1;
    json_arr_foreach(phases, i, phase) {
        bool shown = !multi || p.expanded;
        json_arr_foreach(pt_term(body, "touched"), k, id) shown |= str_eq(json_sv(id), json_get_str(phase, "id"));
        if (multi) strvec_push(&sec.lines, pt_phase_title(cx, phase, i, !shown));
        if (shown) phase_rows(&p, phase, multi ? "  " : "", inner, &sec.lines);
    }
    tc_block_t blk = {.header = h, .state = p.active ? TC_STATE_PENDING : TC_STATE_SUCCESS, .sections = &sec, .nsections = 1, .width = p.width,
                      .no_bg = true, .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, &out->rows);
    strvec_free(&sec.lines);
    free(h);
}

void tc_todo_init(void) {
    static const tc_presenter_t TODO = {.present = todo_present};
    static const tc_look_t LOOK = {.paint = todo_paint, .margin = true};
    tc_presenter_define("todo", &TODO);
    tc_look_define("todo", &LOOK);
}
