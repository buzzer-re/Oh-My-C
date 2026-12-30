/* copy_selector.c - the copy picker in a Tern terminal (the native half of omp ui/overlays/pickers/copy-selector.tsx): a
 * `timeline` of the branch's turns whose preview holds the selected one's text and its inner blocks, each a section a click
 * picks. State and acts are copysel.c's. */
#include "ui/copysel.h"

#include "session/trace.h"
#include "ui/overlays/select_sheet.h"

#include <ctype.h>
#include <time.h>

#define PREVIEW_BLOCK_LINES 400 /* of a block in the preview; what is picked is whole */
#define DETAIL_COLUMNS 80       /* TRUNCATE_LENGTHS.CONTENT */

static bool blank(const char *s) { return !s || !s[strspn(s, " \t\r\n\v\f")]; }

/* `s` on one line: whitespace runs to a blank, trimmed (owned) */
static char *flat(const char *s, size_t len) {
    sb_t b = SB_INIT;
    bool space = false;
    for (size_t i = 0; i < len; i++) {
        if (isspace((unsigned char)s[i])) {
            space = b.len > 0;
            continue;
        }
        if (space) sb_putc(&b, ' ');
        space = false;
        sb_putc(&b, s[i]);
    }
    return sb_detach(&b);
}

static char *first_line(const char *s) {
    for (;; s++) {
        size_t n = strcspn(s, "\n");
        char *line = flat(s, n);
        if (*line || !s[n]) return line;
        free(line);
        s += n;
    }
}

static size_t line_count(const char *s) {
    size_t n = 1;
    for (; *s; s++) n += *s == '\n';
    return n;
}

/* ---------- a turn's text ---------- */

static tui_node_t *code(tui_node_t *parent, const char *text, const char *lang) {
    tui_node_t *n = msg_node(parent, "code", NULL, NULL);
    tui_node_set(n, "text", msg_str(text));
    tui_node_set_str(n, "lang", lang);
    tui_node_set_bool(n, "wrap", true);
    return n;
}

tui_node_t *copy_turn_preview(tui_node_t *parent, const json_t *entry, const char *content) {
    static const char *const PROSE[] = {"user", "custom", "hookMessage", "compactionSummary", "branchSummary"};
    if (blank(content)) return msg_spans(parent, NULL, NULL, msg_span(NULL, "(no text)", "muted"));
    const char *role = copy_entry_role(entry);
    bool prose = false;
    for (size_t i = 0; i < ARRAY_LEN(PROSE); i++) prose |= str_eq(role, PROSE[i]);
    if (str_eq(role, "assistant")) { /* a turn of tool calls alone previews their commands and results */
        char *said = copy_prose(copy_entry_message(entry));
        prose = *said != 0;
        free(said);
    }
    return prose ? msg_md(parent, NULL, content) : code(parent, content, NULL);
}

/* ---------- the turns ---------- */

/* `21:59`, NULL without a time (owned) */
static char *entry_time(const json_t *entry) {
    double ms;
    const char *iso = json_get_str(entry, "timestamp");
    if (!iso || !trace_parse_iso_ms(iso, &ms)) return NULL;
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    return xasprintf("%02d:%02d", tm.tm_hour, tm.tm_min);
}

static void set_node(json_t *item, const char *kind, const char *tool) {
    json_set_str(item, "node", kind);
    if (tool) json_set(item, "role", json_str_own(xasprintf("omp.tool.%s", tool)));
}

/* toolCallLabel: the tool and what it works on */
static void add_call(sb_t *b, const json_t *call) {
    static const char *const KEYS[] = {"command", "pattern", "path", "file_path", "query", "url", "code"};
    const char *name = json_get_str(call, "name");
    sb_appendf(b, "%s%s", b->len ? " \xc2\xb7 " : "", name ? name : "");
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++) {
        const char *v = json_get_str(json_get(call, "arguments"), KEYS[i]);
        if (blank(v)) continue;
        char *line = first_line(v);
        sb_appendf(b, " %s", line);
        free(line);
        return;
    }
}

static void add_turn(json_t *items, const json_t *entries, const ui_tx_target_t *t) {
    const json_t *entry = json_at(entries, t->ents.v[0]), *m = copy_entry_message(entry);
    const char *role = copy_entry_role(entry);
    if (t->user) {
        char *text = NULL, *label = NULL, *at = entry_time(entry);
        if (str_eq(role, "user")) {
            json_t *content = json_get(m, "content");
            sb_t b = SB_INIT;
            const json_t *part;
            if (json_is_str(content)) sb_append(&b, json_sv(content));
            json_arr_foreach(json_is_arr(content) ? content : NULL, i, part)
                if (str_eq(json_get_str(part, "type"), "text")) sb_appendf(&b, "%s%s", b.len ? " " : "", json_get_str(part, "text") ? json_get_str(part, "text") : "");
            text = sb_detach(&b);
            label = flat(text, strlen(text));
        } else label = xstrdup(t->turn_id);
        json_t *it = sheet_item(items, t->turn_id, *label ? label : "(empty)", NULL);
        set_node(it, "user", NULL);
        if (at) {
            json_t *facts = json_obj();
            json_set_str(facts, "at", at);
            json_set(it, "facts", facts);
        }
        free(text), free(label), free(at);
    } else if (str_eq(role, "assistant")) {
        char *said = copy_prose(m);
        if (*said) {
            char *label = first_line(said);
            set_node(sheet_item(items, t->turn_id, label, NULL), "assistant", NULL);
            free(label);
        } else {
            sb_t b = SB_INIT;
            const char *tool = NULL;
            const json_t *part;
            json_arr_foreach(json_get_arr(m, "content"), i, part) {
                if (!str_eq(json_get_str(part, "type"), "toolCall")) continue;
                if (!tool) tool = json_get_str(part, "name");
                add_call(&b, part);
            }
            set_node(sheet_item(items, t->turn_id, sb_cstr(&b), NULL), "tool", tool);
            sb_free(&b);
        }
        free(said);
    } else if (str_eq(role, "toolResult")) {
        const char *tool = json_get_str(m, "toolName");
        char *label = xasprintf("%s result", tool ? tool : "");
        set_node(sheet_item(items, t->turn_id, label, NULL), "tool", tool);
        free(label);
    } else set_node(sheet_item(items, t->turn_id, t->turn_id, NULL), "marker", NULL);
}

/* ---------- a turn's blocks ---------- */

/* blockCaption: `c · 3 lines` */
static char *caption(const copy_block_t *b) {
    if (b->href || str_eq(b->kind, "quote")) return xstrdup(b->label);
    size_t n = line_count(b->content);
    return xasprintf("%s \xc2\xb7 %zu line%s", str_eq(b->kind, "code") ? (b->lang ? b->lang : "code") : b->label, n, n == 1 ? "" : "s");
}

static char *block_id(const copysel_t *c, size_t block) {
    return xasprintf("copy-block:%s:%zu", c->targets.v[c->selected].turn_id, block);
}

static json_t *block_items(copysel_t *c) {
    const copy_blocks_t *blocks = copysel_blocks(c, c->selected);
    json_t *items = json_arr();
    for (size_t i = 0; i < blocks->n; i++) {
        char *id = block_id(c, i), *head = caption(&blocks->v[i]), *line = first_line(blocks->v[i].content);
        char *detail = tui_truncate_to_width(line, DETAIL_COLUMNS, PT_ELLIPSIS);
        sheet_item(items, id, head, *detail ? detail : "(empty)");
        free(id), free(head), free(line), free(detail);
    }
    return items;
}

static void block_body(tui_node_t *parent, const copy_block_t *b) {
    if (b->href) {
        tui_node_t *n = msg_spans(parent, NULL, NULL, msg_span(NULL, b->href, "link"));
        tui_node_set_str(n, "wrap", "char");
        tui_node_set(n, "href", msg_str(b->href));
        return;
    }
    if (str_eq(b->kind, "quote")) {
        msg_md(parent, NULL, b->content);
        return;
    }
    size_t n = line_count(b->content);
    if (n <= PREVIEW_BLOCK_LINES) {
        code(parent, b->content, b->lang);
        return;
    }
    const char *end = b->content;
    for (size_t i = 0; i < PREVIEW_BLOCK_LINES; i++) end = strchr(end, '\n') + 1;
    char *head = xstrndup(b->content, (size_t)(end - 1 - b->content)), *more = xasprintf("\xe2\x80\xa6 +%zu more lines", n - PREVIEW_BLOCK_LINES);
    tui_node_t *col = msg_node(parent, "col", NULL, NULL);
    tui_node_set_str(col, "gap", "xs");
    code(col, head, b->lang);
    msg_spans(col, NULL, NULL, msg_span(NULL, more, "dim"));
    free(head), free(more);
}

/* previewSection: a click copies all of it through omc, not Tern's own Copy */
static tui_node_t *section(tui_node_t *parent, const char *key, const char *head, bool focused, const char *href) {
    tui_node_t *n = msg_node(parent, "section", key, focused ? "omp.picker.block.focused" : "omp.picker.block");
    tui_node_set(n, "head", msg_str(head));
    if (focused) tui_node_set_str(n, "tone", "accent");
    json_t *acts = json_obj();
    json_set_str(acts, "click", "pick");
    if (href) {
        json_t *menu = json_arr();
        json_push_str(menu, "copy");
        json_push_str(menu, "open");
        json_set(acts, "menu", menu);
        tui_node_set(n, "href", msg_str(href));
    }
    tui_node_set(n, "actions", acts);
    return n;
}

static void block_section(tui_node_t *parent, const copy_block_t *b, size_t i, bool focused) {
    char key[24], *head = caption(b);
    snprintf(key, sizeof key, "b%zu", i);
    block_body(section(parent, key, head, focused, b->href), b);
    free(head);
}

static void preview(tui_node_t *n, copysel_t *c) {
    if (!copysel_on_turn(c)) return;
    const ui_tx_target_t *t = &c->targets.v[c->selected];
    const copy_blocks_t *blocks = copysel_blocks(c, c->selected);
    if (c->descended) {
        if (c->block_sel < blocks->n) block_section(n, &blocks->v[c->block_sel], c->block_sel, true);
        return;
    }
    char *content, *label;
    copy_turn(c->replayed, t->ents.v, t->ents.n, blocks, &content, &label);
    if (!blank(content)) copy_turn_preview(section(n, "whole", "Whole message", false, NULL), json_at(c->replayed, t->ents.v[0]), content);
    for (size_t i = 0; i < blocks->n; i++) block_section(n, &blocks->v[i], i, false);
    free(content), free(label);
}

/* ---------- events ---------- */

static void pick_row(copysel_t *c, const char *item, bool activate) {
    if (!item || !c->targets.n) return;
    if (c->descended) {
        size_t n = copysel_blocks(c, c->selected)->n;
        for (size_t i = 0; i < n; i++) {
            char *id = block_id(c, i);
            bool hit = !strcmp(id, item);
            free(id);
            if (!hit) continue;
            c->block_sel = i;
            if (activate) copysel_pick(c);
            return;
        }
        return;
    }
    for (size_t i = 0; i < c->targets.n; i++) {
        if (strcmp(c->targets.v[i].turn_id, item) != 0) continue;
        copysel_select(c, i);
        /* one tap can activate a row: it must not skip the choice of blocks */
        if (activate && !copysel_blocks(c, i)->n) copysel_pick(c);
        return;
    }
}

static bool copysel_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    copysel_t *c = ud;
    if (c->done) return true;
    tui_component_request_render(&c->base);
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        pick_row(c, ev->item, ev->type == TUI_EV_ACTIVATE);
        return true;
    }
    if (ev->type != TUI_EV_ACTION || !ev->act) return false;
    const char *a = ev->act, *key = ev->key ? strrchr(ev->key, '/') : NULL;
    key = key ? key + 1 : "";
    if (!strcmp(a, "pick")) { /* of a section of the preview, else of the bar */
        if (!strcmp(key, "whole")) copysel_pick_part(c, -1);
        else if (key[0] == 'b' && key[1] && !key[1 + strspn(key + 1, "0123456789")]) copysel_pick_part(c, atoi(key + 1));
        else copysel_pick(c);
    } else if (!strcmp(a, "blocks")) copysel_descend(c);
    else if (!strcmp(a, "back")) copysel_ascend(c);
    else if (!strcmp(a, "open") || !strcmp(a, "open-link")) copysel_open_link(c);
    else if (!strcmp(a, "earlier")) copysel_load_all(c);
    else if (!strcmp(a, "filter")) copysel_filter_open(c);
    else if (!strcmp(a, "clear")) { /* Tern's own "Clear search", shown when nothing matches */
        if (c->filtering && *ui_input_value(&c->filter)) {
            ui_input_set(&c->filter, "");
            copysel_filter_changed(c);
        }
    }
    else if (!strcmp(a, "close")) copysel_escape(c);
    else return false;
    return true;
}

/* ---------- the picker ---------- */

static json_t *actions(copysel_t *c) {
    json_t *bar = json_arr();
    const copy_blocks_t *blocks = copysel_on_turn(c) ? copysel_blocks(c, c->selected) : NULL;
    json_push(bar, ov_action("pick", "Copy", "enter"));
    json_set_bool(json_at(bar, 0), "primary", true);
    if (!c->descended && blocks && blocks->n) json_push(bar, ov_action("blocks", "Blocks", "tab"));
    if (c->descended && blocks && c->block_sel < blocks->n && blocks->v[c->block_sel].href) json_push(bar, ov_action("open-link", "Open link", "o"));
    if (!c->descended && !c->filtering) { /* while the field is up letters are its text, no action may claim one */
        json_push(bar, ov_action("filter", "Filter", "f"));
        if (c->truncated) json_push(bar, ov_action("earlier", "Earlier turns", "a"));
    }
    if (c->descended) {
        json_t *back = ov_close_action("Back"), *keys = json_arr(), *cancel = json_get(back, "keys"), *k;
        json_set_str(back, "id", "back");
        json_push_str(keys, "left");
        json_arr_foreach(cancel, i, k) json_push_str(keys, json_sv(k));
        json_set(back, "keys", keys);
        json_push(bar, back);
    } else json_push(bar, ov_close_action(c->filtering ? "Show all" : NULL));
    return bar;
}

tui_node_t *copysel_describe(tui_component_t *comp) {
    copysel_t *c = (copysel_t *)comp;
    if (!tui_native_rendering()) return NULL;
    static const char *const FIXED[][2] = {{"title", "Copy"}, {"subtitle", "Pick what to put on the clipboard"}, {"icon", "clipboard"}, {"size", "lg"},
                                           {"preview", "side"}, {"placeholder", "words\xe2\x80\xa6"}, {"focus", "list"}};
    tui_node_t *n = msg_node(NULL, "picker", NULL, NULL);
    ov_handle(n, comp, copysel_event);
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    if (c->filtering) {
        char *typed = str_trim(ui_input_value(&c->filter)), *none = xasprintf("No turns match \"%s\"", typed);
        tui_node_set(n, "empty", msg_str(none));
        if (!c->descended) ov_input_props(n, "query", &c->filter);
        free(none), free(typed);
    } else tui_node_set_str(n, "empty", "Nothing to copy");
    tui_node_set_str(n, "noun", c->descended ? "blocks" : "turns");
    tui_node_set_str(n, "layout", c->descended ? "rows" : "timeline");
    json_t *columns = json_arr();
    sheet_column(columns, "at", NULL, "dim", 1);
    tui_node_set(n, "columns", columns);
    size_t total = c->targets.n;
    if (c->descended) {
        char *id = block_id(c, c->block_sel);
        total = copysel_blocks(c, c->selected)->n;
        tui_node_set(n, "items", block_items(c));
        tui_node_set_str(n, "selected", id);
        free(id);
    } else {
        if (!c->items) {
            c->items = json_arr();
            for (size_t i = 0; i < c->targets.n; i++) add_turn(c->items, c->replayed, &c->targets.v[i]);
        }
        bool *hit;
        if (copysel_shown(c, &hit) == total) tui_node_set(n, "items", json_ref(c->items));
        else {
            json_t *items = json_arr();
            for (size_t i = 0; i < total; i++)
                if (hit[i]) json_push(items, json_ref(json_at(c->items, i)));
            tui_node_set(n, "items", items);
        }
        if (total && hit[c->selected]) tui_node_set_str(n, "selected", c->targets.v[c->selected].turn_id);
        free(hit);
    }
    tui_node_set_int(n, "total", (int64_t)total);
    tui_node_set(n, "actions", actions(c));
    preview(n, c);
    return n;
}
