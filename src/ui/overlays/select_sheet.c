/* select_sheet.c - see select_sheet.h */
#include "ui/overlays/select_sheet.h"

#include "ai/ai.h"

#include <ctype.h>

tui_node_t *sheet_select(tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud), const char *title,
                         const char *noun, json_t *actions, tui_node_t **picker) {
    tui_node_t *col = msg_node(NULL, "col", NULL, NULL), *n = msg_node(col, "picker", "picker", NULL);
    ov_handle(col, c, on_event);
    tui_node_set(n, "title", msg_str(title));
    tui_node_set_str(n, "noun", noun);
    tui_node_set_str(n, "size", "md");
    tui_node_set_str(n, "layout", "rows");
    tui_node_set_str(n, "preview", "none");
    tui_node_set(n, "actions", actions ? actions : ov_pick_actions(NULL));
    *picker = n;
    return col;
}

bool sheet_list_event(tui_select_list_t *l, const tui_event_t *ev) {
    ov_pick_t did = ov_picker_event(ev);
    bool confirm = did == OV_ACT && !strcmp(ev->act, "confirm");
    if (did == OV_CLOSE) {
        if (l->on_cancel) l->on_cancel(l, l->ud);
        return true;
    }
    if (!confirm && did != OV_SELECT && did != OV_PICK) return false;
    const tui_select_item_t *was = tui_select_list_selected(l);
    if (!confirm && !tui_select_list_select_value(l, ev->item)) return true;
    const tui_select_item_t *it = tui_select_list_selected(l);
    if (it != was && l->on_change) l->on_change(l, it, l->ud);
    tui_component_request_render(&l->base);
    if (did != OV_SELECT && it && !it->disabled && l->on_select) l->on_select(l, it, l->ud); /* may destroy the list */
    return true;
}

json_t *sheet_item(json_t *items, const char *id, const char *label, const char *detail) {
    json_t *it = json_obj();
    json_set_str(it, "id", id);
    json_set(it, "label", msg_str(label));
    if (detail && *detail) json_set(it, "detail", msg_str(detail));
    json_push(items, it);
    return it;
}

json_t *sheet_column(json_t *columns, const char *id, const char *head, const char *format, int priority) {
    json_t *c = json_obj();
    json_set_str(c, "id", id);
    if (head) json_set_str(c, "head", head);
    if (format) json_set_str(c, "format", format);
    if (priority) json_set_int(c, "priority", priority);
    json_push(columns, c);
    return c;
}

/* ---------- marks ---------- */

json_t *sheet_mark(const char *text, const char *seed) {
    json_t *m = json_obj();
    json_set(m, "text", msg_str(text));
    json_set(m, "seed", msg_str(seed));
    return m;
}

/* defaultProviderMark: `amazon-bedrock` -> `AB`, `mock` -> `Mo`; logoIcon: the logo's id as Tern spells it */
json_t *sheet_provider_mark(const char *provider) {
    const char *word[2] = {provider, NULL};
    size_t words = 0;
    for (const char *p = provider; *p && words < 2;) {
        size_t n = strcspn(p, "-_. \t");
        if (n) word[words++] = p;
        p += n + (p[n] != 0);
    }
    const char *w = word[0];
    char text[3] = {(char)toupper((unsigned char)w[0]), words > 1 ? (char)toupper((unsigned char)word[1][0]) : w[0] ? w[1] : 0, 0};
    json_t *m = sheet_mark(text, provider);
    const char *logo = catalog_provider_auth_text(provider, "logo");
    sb_t icon = SB_INIT;
    sb_append(&icon, "provider:");
    for (const char *p = logo ? logo : provider; *p; p++) {
        if (isalnum((unsigned char)*p) || *p == '-') sb_putc(&icon, (char)tolower((unsigned char)*p));
        else if (icon.s[icon.len - 1] != '-') sb_putc(&icon, '-');
    }
    json_set(m, "icon", json_str_own(sb_detach(&icon)));
    return m;
}

/* ---------- search ---------- */

bool sheet_search_key(ui_input_t *in, const tui_key_t *k) {
    const char *text = ui_input_value(in), *typed = tui_key_text(k);
    if (!*text && (tui_key_matches(k, "backspace") || (typed && *typed && !typed[strspn(typed, " \t\r\n")]))) return false;
    return sheet_line_key(in, k);
}

bool sheet_line_key(ui_input_t *in, const tui_key_t *k) {
    const char *text = ui_input_value(in);
    /* editLine's words end at blanks only */
    bool left = tui_kb(k, "tui.editor.cursorWordLeft"), right = tui_kb(k, "tui.editor.cursorWordRight");
    bool back = tui_kb(k, "tui.editor.deleteWordBackward"), ahead = tui_kb(k, "tui.editor.deleteWordForward");
    if (!left && !right && !back && !ahead) return ui_input_key(in, k);
    size_t at = in->cur;
    if (left || back) {
        while (at > 0 && isspace((unsigned char)text[at - 1])) at--;
        while (at > 0 && !isspace((unsigned char)text[at - 1])) at--;
    } else {
        while (isspace((unsigned char)text[at])) at++;
        while (text[at] && !isspace((unsigned char)text[at])) at++;
    }
    if (back || ahead) {
        size_t from = MIN(at, in->cur), to = MAX(at, in->cur);
        char *next = xasprintf("%.*s%s", (int)from, text, text + to);
        ui_input_set(in, next);
        free(next);
        at = from;
    }
    in->cur = at;
    return true;
}

/* ---------- hits ---------- */

/* the marked bytes of `label` as ranges */
static json_t *ranges(const char *label, const bool *marked, size_t n) {
    json_t *out = NULL;
    for (size_t i = 0; i < n; i++) {
        if (!marked[i]) continue;
        size_t from = i;
        while (i < n && marked[i]) i++;
        json_t *r = json_arr();
        json_push(r, json_int(pt_utf16_at(label, from)));
        json_push(r, json_int(pt_utf16_at(label, i)));
        if (!out) out = json_arr();
        json_push(out, r);
    }
    return out;
}

json_t *sheet_fuzzy_hits(const char *label, const char *query) {
    char *lower = str_lower(label), *words = str_lower(query ? query : "");
    size_t n = strlen(label);
    bool *marked = strlen(lower) == n ? xcalloc(n + 1, sizeof *marked) : NULL;
    for (char *w = words; marked && *w;) {
        size_t len = strcspn(w, " \t\r\n");
        char *next = w + len + (w[len] != 0);
        w[len] = 0;
        const char *at = len ? strstr(lower, w) : NULL;
        if (at) memset(marked + (at - lower), true, len);
        else
            for (size_t i = 0, from = 0; i < len;) { /* its characters in order, as far as they go */
                size_t ch = 1;
                while (((unsigned char)w[i + ch] & 0xc0) == 0x80) ch++;
                const char *hit = lower + from;
                while (*hit && strncmp(hit, w + i, ch)) hit++;
                if (!*hit) break;
                from = (size_t)(hit - lower) + ch;
                memset(marked + (hit - lower), true, ch);
                i += ch;
            }
        w = next;
    }
    json_t *out = marked ? ranges(label, marked, n) : NULL;
    free(marked), free(lower), free(words);
    return out;
}

json_t *sheet_token_hits(const char *label, const strvec_t *tokens) {
    char *lower = str_lower(label);
    size_t n = strlen(label);
    bool *marked = strlen(lower) == n ? xcalloc(n + 1, sizeof *marked) : NULL;
    for (size_t t = 0; marked && t < tokens->n; t++) {
        size_t len = strlen(tokens->v[t]);
        for (const char *p = len ? strstr(lower, tokens->v[t]) : NULL; p; p = strstr(p + len, tokens->v[t]))
            memset(marked + (p - lower), true, len);
    }
    json_t *out = marked ? ranges(label, marked, n) : NULL;
    free(marked), free(lower);
    return out;
}
