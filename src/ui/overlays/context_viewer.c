/* context_viewer.c - `/context` as a sheet of a Tern terminal (port of the native tree of omp coding-agent/src/ui/overlays/panels/
 * context-viewer.tsx): the Overview (usage and a meter stacked by category, then the legend), a category's previews, one entry whole. The
 * snapshot, the navigation both renderers share and the terminal's page are in ui/context.c. */
#include "ui/overlays/context.h"

#define SEP " \xc2\xb7 "

static const char *color_of(int id) { return tui_theme_slot_name(CONTEXT_LOOKS[id].color); }

/* two styles as one token list (static) */
static const char *strong(const char *color) {
    static char buf[48];
    snprintf(buf, sizeof buf, "%s strong", color);
    return buf;
}

static json_t *dim(const char *t) { return msg_span(NULL, t, "dim"); }

static tui_node_t *words(tui_node_t *n) {
    tui_node_set_str(n, "wrap", "word");
    return n;
}

/* takes the room of its column and no more */
static void fill(tui_node_t *n) {
    json_t *min = json_obj();
    json_set_int(min, "h", 0);
    tui_node_set_int(n, "grow", 1);
    tui_node_set(n, "min", min);
}

static void limit(tui_node_t *n, int rows) {
    json_t *max = json_obj();
    json_set_int(max, "lines", MAX(1, rows));
    tui_node_set(n, "max", max);
}

/* rows of the terminal's page under its summary: how long lists and previews are natively, too */
static int body_rows(const cview_t *v) {
    int rows = MAX(1, tui_term(v->u->tui)->rows), summary = v->state == 0 ? MIN(2, MAX(0, rows - 5)) : 0;
    return MAX(0, rows - summary - 4);
}

/* ---------- the overview ---------- */

static void meter_part(json_t *parts, const char *what, int64_t tokens, int64_t window, const char *token, bool hatch) {
    char *n = fmt_number((double)tokens, -1), *share = context_percent(tokens, window, 1), *label = xasprintf("%s" SEP "%s tokens (%s)", what, n, share);
    json_t *p = json_obj();
    json_set_num(p, "value", (double)tokens / (double)window);
    json_set_str(p, "token", token);
    json_set(p, "label", msg_str(label));
    if (hatch) json_set_bool(p, "hatch", true);
    json_push(parts, p);
    free(n), free(share), free(label);
}

static void usage(tui_node_t *col, const cview_t *v) {
    const cdata_t *d = &v->d;
    char *used, *detail, *room;
    context_summary(d, &used, &detail, &room);
    if (!v->drawable) {
        char *line = xasprintf("Used %s%s", used, detail);
        words(msg_spans(col, NULL, NULL, dim(line)));
        words(msg_spans(col, NULL, NULL, dim(room)));
        free(line), free(used), free(detail), free(room);
        return;
    }
    tui_node_t *row = msg_node(col, "row", "summary", "omp.context.summary"), *t;
    tui_node_set_str(row, "align", "baseline");
    tui_node_set_bool(row, "wrap", true);
    t = msg_spans(row, NULL, "omp.context.used", msg_span(msg_span(NULL, used, "strong"), detail, "dim"));
    tui_node_set_int(t, "grow", 1);
    tui_node_set_str(t, "wrap", "none");
    tui_node_set_str(msg_text(row, NULL, "omp.context.room", room), "wrap", "none");
    free(used), free(detail), free(room);

    json_t *parts = json_arr();
    for (int i = 0; i < C_N; i++) {
        if (v->alloc[i] <= 0) continue;
        char *label = context_text(d->cats[i].label);
        meter_part(parts, label, v->alloc[i], d->window, color_of(i), false);
        free(label);
    }
    meter_part(parts, "Free space", d->free_, d->window, "track", false);
    if (d->buffer > 0) meter_part(parts, "Autocompact buffer", d->buffer, d->window, "warning", true);
    tui_node_t *meter = msg_node(col, "meter", "bar", NULL);
    tui_node_set(meter, "value", json_num(MIN(1.0, (double)d->used / (double)d->window)));
    tui_node_set_str(meter, "style", "bar");
    tui_node_set_str(meter, "size", "lg");
    tui_node_set(meter, "parts", parts);
    if (d->threshold >= 0) {
        char *at = context_percent(d->threshold, d->window, 0), *n = fmt_number((double)d->threshold, -1);
        json_t *marks = json_arr(), *m = json_obj();
        json_set_num(m, "at", (double)d->threshold / (double)d->window);
        json_set_str(m, "tone", "warning");
        json_set(m, "title", json_str_own(xasprintf("Auto-compaction at %s" SEP "%s tokens", at, n)));
        json_push(marks, m);
        tui_node_set(meter, "marks", marks);
        free(at), free(n);
    }
    tui_node_set_str(meter, "aria", "Context usage by category");
}

static void overview(tui_node_t *root, const cview_t *v) {
    usage(root, v);
    tui_node_t *col = msg_node(root, "col", "overview", NULL), *list = msg_node(col, "list", "categories", NULL);
    json_t *actions = json_obj();
    json_set_str(actions, "click", "select");
    json_set_str(actions, "dblclick", "activate");
    fill(col);
    fill(list);
    tui_node_set(list, "actions", actions);
    limit(list, body_rows(v));
    for (size_t i = 0; i < v->rows.n; i++) {
        const orow_t *r = &v->rows.v[i];
        bool selected = (int)i == v->osel && r->cat;
        const char *color = color_of(r->pid), *glyph = r->pid == P_BUFFER ? "\xe2\x96\xa8" : r->pid == P_FREE ? "\xe2\x96\xa1" : "\xe2\x96\xa0";
        if (!v->drawable) glyph = tui_sym(CONTEXT_LOOKS[r->pid].symbol);
        char *lead = xasprintf("%s%s ", r->child ? "  " : "", glyph), *name = context_text(r->label), *value;
        if (r->tokens < 0) {
            value = xstrdup("\xe2\x80\x94");
        } else {
            char *n = fmt_number((double)r->tokens, -1), *share = context_share(r->tokens, v->d.window);
            value = xasprintf("%s" SEP "%s", n, share);
            free(n), free(share);
        }
        tui_node_t *item = msg_node(list, "item", r->key, NULL);
        tui_node_set(item, "label", msg_span(msg_span(NULL, lead, color), name, selected ? strong(color) : NULL));
        tui_node_set(item, "value", selected ? msg_span(NULL, value, color) : msg_str(value));
        if (selected) tui_node_set_str(list, "selected", r->key);
        if (v->edge.n && i == (v->edge.at == TUI_REVEAL_END ? v->rows.n - 1 : 0)) tui_node_set_reveal(item, v->edge);
        free(lead), free(name), free(value);
    }
    for (size_t i = 0; i < v->notes.n; i++) words(msg_spans(col, NULL, NULL, dim(v->notes.v[i])));
}

/* ---------- a category ---------- */

static json_t *header(const centry_t *e, int cat, json_t *spans) {
    char *label = context_line(e->label), *tokens = context_tokens(e, NULL), *tail = xasprintf("] %s", tokens);
    spans = msg_span(msg_span(msg_span(spans, "[", "dim"), label, strong(color_of(cat))), tail, "dim");
    free(label), free(tokens), free(tail);
    return spans;
}

static tui_node_t *one_line(tui_node_t *n) {
    tui_node_set_int(words(n), "lines", 1);
    return n;
}

static void category(tui_node_t *root, const cview_t *v) {
    int rows = body_rows(v), width = MAX(1, tui_term(v->u->tui)->cols - 4), cat = v->cat->id;
    tui_node_t *list = msg_node(root, "list", "entries", NULL), *content = msg_node(list, "row", "content", NULL), *col;
    fill(list);
    limit(list, rows);
    if (!rows) tui_node_set_bool(list, "hidden", true);
    tui_node_set_str(content, "gap", "none");
    tui_node_set_str(content, "align", "start");
    tui_node_t *gutter = msg_node(content, "spacer", "gutter", NULL);
    tui_node_set_int(gutter, "grow", 0);
    tui_node_set_int(gutter, "shrink", 0);
    for (int i = 0; i < 2; i++) {
        json_t *w = json_obj();
        json_set_str(w, "w", "2ch");
        tui_node_set(gutter, i ? "max" : "min", w);
    }
    col = msg_node(content, "col", "list", NULL);
    json_t *min = json_obj();
    json_set_int(min, "w", 0);
    tui_node_set_int(col, "grow", 1);
    tui_node_set(col, "min", min);
    tui_node_set_str(col, "gap", "none");
    const cgroup_t *group = NULL; /* the blocks of a message stand together */
    for (size_t i = 0; i < v->cat->entries.n; i++) {
        const centry_t *e = v->cat->entries.v[i];
        bool selected = (int)i == v->esel;
        tui_node_t *entry = msg_node(col, "col", e->id, NULL), *head;
        json_t *actions = json_obj();
        json_set_str(actions, "click", "select-entry");
        json_set_str(actions, "dblclick", "open-entry");
        tui_node_set_str(entry, "gap", "none");
        if (selected) tui_node_set_str(entry, "mark", "pick");
        tui_node_set(entry, "actions", actions);
        if (selected) tui_node_set_reveal(entry, (tui_reveal_t){TUI_REVEAL_NEAREST, 0});
        if (e->group && e->group != group) {
            char *label = context_line(e->group->label), *tokens = context_tokens(NULL, e->group), *tail = xasprintf(SEP "%s", tokens);
            one_line(msg_spans(entry, "group", NULL, msg_span(msg_span(NULL, label, strong(color_of(cat))), tail, "dim")));
            free(label), free(tokens), free(tail);
        }
        group = e->group;
        head = one_line(msg_spans(entry, "head", NULL, header(e, cat, e->group ? msg_span(NULL, "  ", NULL) : NULL)));
        if (selected) tui_node_set_reveal(head, (tui_reveal_t){v->from_entry ? TUI_REVEAL_START : TUI_REVEAL_NEAREST, 0});
        strvec_t lines = {0};
        bool complete = context_preview(e, MAX(1, width - 3 - (e->group ? 2 : 0)), context_preview_rows(e, rows), width, &lines);
        if (lines.n) {
            char *text = strvec_join(&lines, "\n");
            words(msg_spans(entry, "preview", NULL, ov_styled_spans(text)));
            free(text);
        }
        strvec_free(&lines);
        if (!complete) {
            char *key = selected ? ui_editor_key("tui.select.confirm") : xstrdup("");
            json_t *hint = dim(*key ? "  \xe2\x80\xa6 more" SEP : "  \xe2\x80\xa6 more");
            if (*key) {
                char *open = xasprintf("%s View Content", key);
                hint = msg_span(hint, open, "accent");
                free(open);
            }
            one_line(msg_spans(entry, "hint", NULL, hint));
            free(key);
        }
        char id[40];
        snprintf(id, sizeof id, "separator-%zu", i);
        tui_node_set_str(msg_text(col, id, NULL, " "), "wrap", "none");
    }
}

/* ---------- an entry ---------- */

static void entry(tui_node_t *root, const cview_t *v) {
    const centry_t *e = v->entry;
    char *key = xasprintf("entry-%s", e->id), *body = context_body(e);
    msg_spans(root, NULL, NULL, header(e, v->cat->id, NULL));
    tui_node_t *col = msg_node(root, "col", key, NULL);
    tui_node_set_scroll(col, v->scrolled);
    strvec_t meta = {0};
    context_metadata(e, true, &meta);
    for (size_t i = 0; i < meta.n; i++) msg_spans(col, NULL, NULL, dim(meta.v[i]));
    strvec_free(&meta);
    words(msg_spans(col, NULL, NULL, ov_styled_spans(body)));
    free(key), free(body);
}

/* ---------- the sheet ---------- */

static void changed(cview_t *v) {
    v->rev++;
    tui_component_request_render(&v->base);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    cview_t *v = ud;
    if (dock_click(ev, "close")) {
        ui_close_sheet(v->u);
        return true;
    }
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        for (size_t i = 0; v->state == 0 && i < v->rows.n; i++) {
            if (!v->rows.v[i].cat || !str_eq(v->rows.v[i].key, ev->item)) continue;
            v->osel = (int)i;
            if (ev->type == TUI_EV_ACTIVATE) context_activate(v);
            break;
        }
    } else if (dock_click(ev, "back")) {
        context_back(v);
    } else if (v->state == 1 && (dock_click(ev, "select-entry") || dock_click(ev, "open-entry"))) {
        for (size_t i = 0; i < v->cat->entries.n; i++) { /* the entry's own id ends its keypath */
            size_t path = strlen(ev->key), id = strlen(v->cat->entries.v[i]->id);
            if (path > id && !strcmp(ev->key + path - id, v->cat->entries.v[i]->id) && ev->key[path - id - 1] == '/') v->esel = (int)i;
        }
        if (dock_click(ev, "open-entry")) context_activate(v);
    } else {
        return false;
    }
    changed(v);
    return true;
}

void context_native_key(cview_t *v, const tui_key_t *k) {
    int by = tui_kb(k, "tui.select.up") ? -1 : tui_kb(k, "tui.select.down") ? 1 : 0;
    if (tui_kb(k, "tui.select.confirm")) {
        context_activate(v);
    } else if (v->state == 2) {
        ov_scroll_key(&v->scrolled, k);
    } else if (!by) {
        return;
    } else if (v->state == 1) {
        int to = v->esel + by;
        if (to >= 0 && to < (int)v->cat->entries.n) v->esel = to;
    } else {
        int to = v->osel + by;
        while (to >= 0 && to < (int)v->rows.n && !v->rows.v[to].cat) to += by;
        if (to >= 0 && to < (int)v->rows.n) v->osel = to;
        else v->edge = (tui_reveal_t){by > 0 ? TUI_REVEAL_END : TUI_REVEAL_START, v->edge.n + 1}; /* the rest cannot be selected: show it */
    }
    changed(v);
}

static tui_node_t *describe(tui_component_t *c) {
    cview_t *v = (cview_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *sheet = ov_sheet("omp.overlay.report", NULL), *root = msg_node(sheet, "col", NULL, "omp.context");
    char *name = context_text(v->state == 0 ? v->d.model_label : v->cat->label), *what = xasprintf(SEP "%s", name);
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set(sheet, "head", msg_span(msg_span(NULL, "Context", "strong"), what, "muted"));
    free(name), free(what);
    ov_handle(sheet, c, on_event);
    if (v->state == 2) entry(root, v);
    else fill(root);
    if (v->state == 0) overview(root, v);
    if (v->state == 1) category(root, v);
    tui_node_t *actions = ov_actions(root);
    if (v->state) ov_button(actions, "back", "Back", NULL);
    ov_button(actions, "close", "Close", NULL);
    return sheet;
}

/* previews are wrapped for the terminal's size */
static uint64_t version(tui_component_t *c, int width) {
    UNUSED(width);
    const cview_t *v = (const cview_t *)c;
    const tui_term_t *t = tui_term(v->u->tui);
    return tui_native_rendering() ? ((uint64_t)v->rev + 1) << 32 | (uint64_t)(uint16_t)t->cols << 16 | (uint16_t)t->rows : 0;
}

void context_native(cview_t *v) {
    v->base.describe = describe;
    v->base.version = version;
}
