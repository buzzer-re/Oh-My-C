/* picker.c - `picker`: a data-first sheet (models, sessions, accounts, ...) (port of omp packages/tui/src/term/painters/picker.ts
 * and widgets/picker.ts).
 *
 * A rounded frame with the title in its top border, an optional search row, the list (a pointer on the selected row, a detail
 * column, a scrollbar when it overflows), the selected item's preview (the children), a key-hint row built from `actions`, and
 * notes. The `term` prop holds what only the terminal draws: `title`, `head`, `search`, `rows`, `labels`, `layout`,
 * `labelWidth`, `maxRows`, `wrap`, `empty`, `hint`, `hintWrap`, `notes`. A screen with a look of its own names it in `term.look`
 * and registers its painter for the kind "picker:<look>".
 *
 * Input. ↑/↓ move the selection (wrapping unless `term.wrap` is false), PgUp/PgDn by a page, Home/End to the ends (`select`); ⏎
 * activates; an action's key runs it. A press on a row selects it, on the selected row activates it; the wheel moves the
 * selection. Typing into the query is the program's: it sees keys first. */
#include "tui/term/kinds.h"

#include <limits.h>

#include "tui/keyhint.h"

#define MAX_ROWS 10     /* visible list rows by default */
#define LABEL_WIDTH 32  /* the label column by default */

/* ---------- entries ---------- */

/* one drawn list entry: an item, or a group header */
typedef struct {
    const json_t *item, *group;
} entry_t;
typedef VEC(entry_t) entries_t;

static const char *entry_id(const entry_t *e) { return json_get_str(e->item, "id"); }

/* What the list shows, in order: `order` (items and group headers), else the catalogue: `items` with the `itemsAdd` upserts and
 * without `itemsDel`. */
static void list_entries(const tui_node_t *n, entries_t *out) {
    const json_t *item, *order = pt_prop(n, "order");
    entries_t items = {0};
    hmap_t at; /* id -> index + 1 */
    hmap_init(&at);
    for (int added = 0; added < 2; added++)
        json_arr_foreach(pt_prop(n, added ? "itemsAdd" : "items"), i, item) {
            const char *id = json_get_str(item, "id");
            size_t held = id ? (size_t)(uintptr_t)hmap_get(&at, id) : 0;
            if (!id) continue;
            if (held) {
                items.v[held - 1].item = item;
                continue;
            }
            vec_push(&items, ((entry_t){item, NULL}));
            hmap_put(&at, id, (void *)(uintptr_t)items.n);
        }
    json_arr_foreach(pt_prop(n, "itemsDel"), i, item) {
        size_t held = json_is_str(item) ? (size_t)(uintptr_t)hmap_del(&at, json_sv(item)) : 0;
        if (held) items.v[held - 1].item = NULL;
    }
    if (json_is_arr(order)) {
        json_arr_foreach(order, i, item) {
            size_t held = json_is_str(item) ? (size_t)(uintptr_t)hmap_get(&at, json_sv(item)) : 0;
            if (held) vec_push(out, items.v[held - 1]);
            else if (json_is_obj(item)) vec_push(out, ((entry_t){NULL, item}));
        }
    } else {
        for (size_t i = 0; i < items.n; i++)
            if (items.v[i].item) vec_push(out, items.v[i]);
    }
    hmap_free(&at, NULL);
    vec_free(&items);
}

static int page_rows_of(const tui_node_t *n) {
    const json_t *max = pt_term(n, "maxRows");
    return json_is_num(max) ? MAX(1, (int)json_d2i(max->u.num.d)) : MAX_ROWS;
}

void pt_scroll_window(int total, int index, int visible, int from, int *start, int *end) {
    *start = 0;
    *end = total;
    if (total <= visible) return;
    int at = MAX(0, MIN(index, total - 1)), first = from;
    if (from < 0) first = at - visible / 2;
    else if (at < from) first = at;
    else if (at >= from + visible) first = at - visible + 1;
    *start = MAX(0, MIN(first, total - visible));
    *end = *start + visible;
}

/* ---------- rows ---------- */

static const char *frame_rule(tui_paint_t *cx, int width, const char *left, const char *right) {
    return pt_style(cx, "border", pt_fmt(cx, "%s%s%s", pt_box(left), pt_repeat(cx, pt_box("horizontal"), MAX(0, width - 2)), pt_box(right)));
}

static const char *frame_top(tui_paint_t *cx, int width, const char *title) {
    if (!title || !*title) return frame_rule(cx, width, "topLeft", "topRight");
    const char *line = pt_box("horizontal"), *label = pt_cut(cx, pt_fmt(cx, " %s ", title), MAX(0, width - 4), NULL);
    return pt_fmt(cx, "%s%s%s", pt_style(cx, "border", pt_fmt(cx, "%s%s", pt_box("topLeft"), line)), pt_style(cx, "strong accent", label),
                  pt_style(cx, "border", pt_fmt(cx, "%s%s", pt_repeat(cx, line, width - 3 - tui_visible_width(label)), pt_box("topRight"))));
}

static const char *pointer(tui_paint_t *cx, bool selected) { return selected ? pt_fmt(cx, "%s ", tui_sym("nav.cursor")) : "  "; }

/* Pointer, the label in a column of its own, the detail after it when the row is wider than 40 and leaves it more than 10
 * cells. The selected row is all accent, other details muted. */
static const char *column_row(tui_paint_t *cx, const char *label, const char *detail, bool selected, int width, int label_width) {
    const char *lead = pointer(cx, selected);
    int lead_width = tui_visible_width(lead);
    detail = pt_one_line(cx, detail);
    label = pt_one_line(cx, label);
    if (*detail && width > 40) {
        int column = MAX(1, MIN(label_width, width - lead_width - 4));
        const char *shown = pt_cut(cx, label, MAX(1, column - 2), "");
        int shown_width = tui_visible_width(shown), gap = MAX(1, column - shown_width), room = width - lead_width - shown_width - gap - 2;
        if (room > 10) {
            const char *cut = pt_cut(cx, detail, room, "");
            if (selected) return pt_style(cx, "accent", pt_fmt(cx, "%s%s%*s%s", lead, shown, gap, "", cut));
            return pt_fmt(cx, "%s%s%s", lead, shown, pt_style(cx, "muted", pt_fmt(cx, "%*s%s", gap, "", cut)));
        }
    }
    const char *row = pt_fmt(cx, "%s%s", lead, pt_cut(cx, label, MAX(1, width - lead_width - 2), ""));
    return selected ? pt_style(cx, "accent", row) : row;
}

/* a text value whose unstyled spans take the selection color */
static const char *selected_text(tui_paint_t *cx, const json_t *text, const char *style) {
    if (json_is_str(text)) return pt_style(cx, style, json_sv(text));
    const json_t *span;
    const char *out = "";
    json_arr_foreach(text, i, span) {
        const char *t = json_get_str(span, "t"), *s = json_get_str(span, "s");
        if (t) out = pt_fmt(cx, "%s%s", out, pt_style(cx, s ? s : style, t));
    }
    return out;
}

static const char *inline_row(tui_paint_t *cx, const char *body, bool selected, int width) {
    return pt_cut(cx, pt_fmt(cx, "%s%s", selected ? pt_style(cx, "accent", pointer(cx, true)) : pointer(cx, false), body), width, NULL);
}

static const char *item_row(tui_node_t *n, tui_paint_t *cx, const json_t *item, bool selected, int width) {
    const char *id = json_get_str(item, "id"), *style = selected ? "accent" : NULL;
    const json_t *text = json_get(pt_term(n, "rows"), id), *own = json_get(pt_term(n, "labels"), id), *used, *width_fact = pt_term(n, "labelWidth");
    if (text) return inline_row(cx, selected_text(cx, text, style), selected, width);
    const char *label = pt_plain(cx, json_get(item, "label")), *detail = pt_plain(cx, json_get(item, "detail"));
    if (str_eq(json_sv(pt_term(n, "layout")), "inline")) {
        const char *body = pt_style(cx, json_truthy(json_get(item, "disabled")) ? "dim" : style, pt_one_line(cx, label));
        json_arr_foreach(pt_prop(n, "current"), i, used)
            if (str_eq(json_sv(used), id)) {
                body = pt_fmt(cx, "%s%s", body, pt_style(cx, "muted", " (current)"));
                break;
            }
        if (*detail) body = pt_fmt(cx, "%s%s", body, pt_style(cx, "dim", pt_fmt(cx, "  %s", pt_one_line(cx, detail))));
        return inline_row(cx, body, selected, width);
    }
    if (own) {
        label = json_get_str(own, "label");
        detail = json_get_str(own, "detail");
    }
    return column_row(cx, label ? label : "", detail ? detail : "", selected, width, json_is_num(width_fact) ? (int)width_fact->u.num.d : LABEL_WIDTH);
}

/* one glyph per row: the thumb in accent, the track muted */
static const char *scrollbar_cell(tui_paint_t *cx, int total, int start, int visible, int row) {
    int thumb = MAX(1, MIN(visible, visible * visible / MAX(1, total))), travel = visible - thumb, range = MAX(1, total - visible);
    int top = MIN(travel, (2 * start * travel + range) / (2 * range));
    return row >= top && row < top + thumb ? pt_style(cx, "accent", "\xe2\x96\x88") : pt_style(cx, "muted", "\xe2\x94\x82");
}

/* ---------- the sheet ---------- */

const char *pt_key_cap(tui_paint_t *cx, const char *key) { return pt_keep(cx, tui_key_hint(key)); }

const char *pt_action_cap(tui_paint_t *cx, const char *action) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    return keys && keys->n ? pt_key_cap(cx, keys->v[0]) : "";
}

static bool is_modifier(const char *key) { return str_ieq(key, "ctrl") || str_ieq(key, "alt") || str_ieq(key, "shift") || str_ieq(key, "super"); }

/* `["alt","enter"]` -> `⌥⏎`, `["left","right"]` -> `←/→`: a bare modifier belongs to the next key, the rest are alternatives */
static const char *key_caps(tui_paint_t *cx, const json_t *keys) {
    const json_t *key;
    const char *out = "", *chord = "";
    json_arr_foreach(keys, i, key) {
        const char *k = json_is_str(key) ? json_sv(key) : "";
        chord = pt_fmt(cx, "%s%s", chord, k);
        if (i + 1 < json_len(keys) && is_modifier(k)) {
            chord = pt_fmt(cx, "%s+", chord);
            continue;
        }
        const char *cap = pt_key_cap(cx, chord);
        if (*cap) out = pt_fmt(cx, "%s%s%s", out, *out ? "/" : "", cap);
        chord = "";
    }
    return out;
}

/* `⏎ open · ⎋ close`: the enabled actions that have keys */
static const char *action_hint(tui_node_t *n, tui_paint_t *cx) {
    const json_t *action;
    const char *out = "";
    json_arr_foreach(pt_prop(n, "actions"), i, action) {
        const char *label = json_get_str(action, "label");
        if (json_len(json_get(action, "keys")) == 0 || json_truthy(json_get(action, "disabled"))) continue;
        const char *caps = key_caps(cx, json_get(action, "keys"));
        out = pt_fmt(cx, "%s%s%s%s%s", out, *out ? " \xc2\xb7 " : "", caps, *caps ? " " : "", pt_keep(cx, str_lower(label ? label : "")));
    }
    return out;
}

static void list_rows(tui_node_t *n, tui_paint_t *cx, tui_block_t *out, const char *side, int width) {
    entries_t entries = {0};
    list_entries(n, &entries);
    int total = (int)entries.n, visible = page_rows_of(n), selected = -1, start, end;
    if (total == 0) {
        const json_t *empty = pt_term(n, "empty") ? pt_term(n, "empty") : pt_prop(n, "empty");
        const char *copy = str_eq(pt_str(n, "state"), "loading") ? "Loading" PT_ELLIPSIS : "No items";
        /* plain copy sits under the labels, spans are drawn as given */
        const char *text = empty && !json_is_str(empty) ? pt_text(cx, empty) : pt_style(cx, "muted", pt_fmt(cx, "  %s", empty ? json_sv(empty) : copy));
        pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_pad(cx, pt_cut(cx, text, width, NULL), width), side));
        return;
    }
    const char *chosen = pt_str(n, "selected");
    for (int i = 0; i < total && selected < 0; i++)
        if (entries.v[i].item && str_eq(entry_id(&entries.v[i]), chosen)) selected = i;
    pt_scroll_window(total, selected, visible, -1, &start, &end);
    int row_width = total > visible ? width - 1 : width;
    for (int i = start; i < end; i++) {
        const entry_t *e = &entries.v[i];
        const char *row = e->item ? item_row(n, cx, e->item, i == selected, row_width)
                                  : pt_cut(cx, pt_style(cx, "muted", pt_plain(cx, json_get(e->group, "label"))), row_width, NULL);
        if (e->item) tui_block_hit(out, (int)out->rows.n, 2, width, 1, n, entry_id(e), NULL);
        row = pt_pad(cx, row, row_width);
        pt_row(out, pt_fmt(cx, "%s %s%s %s", side, row, total > visible ? scrollbar_cell(cx, total, start, visible, i - start) : "", side));
    }
    vec_free(&entries);
}

static void paint_sheet(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), inner = width - 4;
    if (width < 4) return;
    const char *side = pt_style(cx, "border", pt_box("vertical")), *query = pt_str(n, "query");
    const json_t *title = pt_term(n, "title"), *text, *search = pt_term(n, "search"), *hint = pt_term(n, "hint");
    strvec_t body = {0};
    /* the whole sheet first: the pointer off the rows reaches the widget too, which clears the hover */
    tui_block_hit(out, 0, 0, width, 0, n, NULL, NULL);
#define FLUSH()                                                                                                    \
    do {                                                                                                           \
        for (size_t i_ = 0; i_ < body.n; i_++) pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_pad(cx, body.v[i_], inner), side)); \
        strvec_free(&body);                                                                                        \
    } while (0)
    pt_row(out, frame_top(cx, width, title ? json_sv(title) : pt_str(n, "title")));
    json_arr_foreach(pt_term(n, "head"), i, text) pt_wrap(pt_text(cx, text), inner, &body);
    if (query && !(json_is_bool(search) && !search->u.b)) {
        const char *placeholder = pt_str(n, "placeholder");
        const char *shown = *query || !placeholder ? query : pt_style(cx, "muted", placeholder);
        strvec_push(&body, pt_cut(cx, pt_fmt(cx, "> %s", shown), inner, NULL));
    }
    FLUSH();
    list_rows(n, cx, out, side, inner);

    bool gap = false;
    for (size_t i = 0; i < tui_node_count(n); i++) { /* the preview, a blank row above it */
        const tui_block_t *b = tui_paint_child(cx, tui_node_at(n, i), inner, -1);
        if (b->rows.n && !gap) strvec_push(&body, "");
        gap |= b->rows.n > 0;
        for (size_t r = 0; r < b->rows.n; r++) strvec_push(&body, b->rows.v[r]);
    }
    const char *plain = hint ? pt_plain(cx, hint) : action_hint(n, cx);
    if (*plain) { /* a plain hint is muted, spans carry their own styles */
        const char *shown = json_is_arr(hint) ? pt_text(cx, hint) : pt_style(cx, "muted", plain);
        if (json_truthy(pt_term(n, "hintWrap"))) pt_wrap(shown, inner, &body);
        else strvec_push(&body, pt_cut(cx, shown, inner, NULL));
    }
    json_arr_foreach(pt_term(n, "notes"), i, text) {
        const char *note = pt_text(cx, text);
        if (*note) pt_wrap(note, inner, &body);
        else strvec_push(&body, "");
    }
    FLUSH();
#undef FLUSH
    pt_row(out, frame_rule(cx, width, "bottomLeft", "bottomRight"));
    out->hits.v[0].height = (int)out->rows.n;
}

static void paint_picker(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *look = json_sv(pt_term(n, "look"));
    tui_painter_fn own = look ? pt_kind_painter(pt_fmt(cx, "picker:%s", look)) : NULL;
    (own ? own : paint_sheet)(n, cx, out);
}

/* ---------- input ---------- */

/* `delta` steps from the selection: single ones wrap when allowed, larger ones clamp; TO_START and TO_END go to the ends. Always
 * takes the key: a selection already there stays. */
#define TO_START INT_MIN
#define TO_END INT_MAX
static bool select_step(tui_node_t *n, int delta, bool wrap) {
    entries_t entries = {0}, items = {0};
    const char *chosen = pt_str(n, "selected");
    int at = -1;
    list_entries(n, &entries);
    for (size_t i = 0; i < entries.n; i++) {
        if (!entries.v[i].item) continue;
        if (at < 0 && str_eq(entry_id(&entries.v[i]), chosen)) at = (int)items.n;
        vec_push(&items, entries.v[i]);
    }
    int count = (int)items.n, next;
    if (delta == TO_START) next = 0;
    else if (delta == TO_END) next = count - 1;
    else if (at < 0) next = delta < 0 ? count - 1 : 0;
    else if (wrap && abs(delta) == 1) next = (at + delta + count) % count;
    else next = MAX(0, MIN(count - 1, at + delta));
    const char *id = count ? entry_id(&items.v[next]) : NULL;
    vec_free(&entries);
    vec_free(&items);
    if (id && !str_eq(id, chosen)) pt_emit(n, (tui_event_t){.type = TUI_EV_SELECT, .item = id});
    return true;
}

/* The enabled action whose chord is `k`. One bound to a key that cancels or confirms runs on every such key. */
static const char *action_for(const tui_node_t *n, const tui_key_t *k) {
    static const char *const ALIASED[] = {"tui.select.cancel", "tui.select.confirm"};
    const json_t *action, *part;
    json_arr_foreach(pt_prop(n, "actions"), i, action) {
        const json_t *keys = json_get(action, "keys");
        if (json_len(keys) == 0 || json_truthy(json_get(action, "disabled"))) continue;
        sb_t chord = SB_INIT;
        json_arr_foreach(keys, p, part) sb_appendf(&chord, "%s%s", p ? "+" : "", json_is_str(part) ? json_sv(part) : "");
        bool hit = tui_key_matches(k, sb_cstr(&chord));
        for (size_t a = 0; a < ARRAY_LEN(ALIASED) && !hit; a++)
            if (tui_keybindings_key_bound(tui_keybindings_global(), sb_cstr(&chord), ALIASED[a])) {
                hit = tui_kb(k, ALIASED[a]);
                break;
            }
        sb_free(&chord);
        if (hit) return json_get_str(action, "id");
    }
    return NULL;
}

static bool picker_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    const json_t *wrap = pt_term(n, "wrap");
    bool wraps = !json_is_bool(wrap) || wrap->u.b;
    int page = page_rows_of(n);
    if (tui_kb(k, "tui.select.up")) return select_step(n, -1, wraps);
    if (tui_kb(k, "tui.select.down")) return select_step(n, 1, wraps);
    if (tui_kb(k, "tui.select.pageUp")) return select_step(n, -page, wraps);
    if (tui_kb(k, "tui.select.pageDown")) return select_step(n, page, wraps);
    if (tui_key_matches(k, "home")) return select_step(n, TO_START, false);
    if (tui_key_matches(k, "end")) return select_step(n, TO_END, false);
    if (tui_kb(k, "tui.select.confirm") && pt_str(n, "selected")) {
        pt_emit(n, (tui_event_t){.type = TUI_EV_ACTIVATE, .item = pt_str(n, "selected")});
        return true;
    }
    const char *act = action_for(n, k);
    if (act) pt_emit(n, (tui_event_t){.type = TUI_EV_ACTION, .act = act});
    return act != NULL;
}

static bool picker_mouse(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s) {
    pt_mouse_t m = pt_mouse(k);
    if (m.kind == PT_MOVE) pt_state_set(n, &pt_state(n)->hover, hit->item);
    else if (m.kind == PT_WHEEL_UP) select_step(n, -1, false);
    else if (m.kind == PT_WHEEL_DOWN) select_step(n, 1, false);
    else if (m.kind == PT_PRESS && m.button == 0 && hit->item)
        pt_emit(n, (tui_event_t){.type = str_eq(hit->item, pt_str(n, "selected")) ? TUI_EV_ACTIVATE : TUI_EV_SELECT, .item = hit->item});
    else return false;
    return true;
}

void pt_picker_init(void) {
    tui_painter_define("picker", paint_picker);
    tui_widget_define("picker", &(tui_widget_t){.key = picker_key, .mouse = picker_mouse});
}
