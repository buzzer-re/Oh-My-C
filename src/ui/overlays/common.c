/* common.c - see common.h */
#include "ui/overlays/common.h"

#include "tui/term/painters.h"

#define BULLET "\xe2\x80\xa2"

static bool on_key(tui_node_t *n, const tui_key_t *k, void *ud) {
    UNUSED(n);
    tui_component_t *c = ud;
    if (c->tui) tui_component_key(c->tui, k);
    return true;
}

static bool on_key_first(tui_node_t *n, const tui_key_t *k, void *ud) {
    UNUSED(n);
    tui_component_t *c = ud;
    return c->tui && tui_component_key(c->tui, k);
}

static bool on_paste(tui_node_t *n, const char *text, size_t len, void *ud) {
    char *s = xstrndup(text, len);
    tui_key_t k = {.kind = TUI_KEY_PASTE, .text = s, .text_len = len};
    on_key(n, &k, ud);
    free(s);
    return true;
}

void ov_handle(tui_node_t *root, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud)) {
    tui_node_set_handlers(root, &(tui_handlers_t){.on_event = on_event, .on_key = on_key, .on_paste = on_paste, .ud = c});
}

void ov_handle_first(tui_node_t *root, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud)) {
    tui_node_set_handlers(root, &(tui_handlers_t){.on_event = on_event, .on_key = on_key_first, .on_paste = on_paste, .ud = c});
}

tui_node_t *ov_sheet(const char *role, const char *title) {
    tui_node_t *n = msg_node(NULL, "overlay", NULL, role);
    tui_node_set_str(n, "anchor", "center");
    tui_node_set_str(n, "size", "md");
    tui_node_set_bool(n, "modal", true);
    if (title) tui_node_set(n, "title", msg_str(title));
    return n;
}

/* ---------- buttons ---------- */

static bool buttons(void) { return tui_native_supports("button"); }

static void click(tui_node_t *n, const char *act) { msg_click(n, act); }

static json_t *keycaps(const char *key_name) {
    tui_node_t *kbd = dock_kbd(NULL, NULL, key_name);
    json_t *keys = json_clone(json_get(tui_node_props(kbd), "keys"));
    tui_node_unref(kbd);
    return keys;
}

tui_node_t *ov_button(tui_node_t *parent, const char *act, const char *label, const ov_button_t *b) {
    static const ov_button_t NONE;
    if (!b) b = &NONE;
    const char *key = b->key ? b->key : act, *tone = b->disabled ? "muted" : b->tone;
    tui_node_t *n = msg_node(parent, buttons() ? "button" : "row", key, "omp.btn");
    tui_node_set(n, "title", msg_str(b->title ? b->title : label));
    tui_node_set_str(n, "tone", tone);
    tui_node_set_str(n, "href", b->href);
    tui_node_set_str(n, "mark", b->mark);
    if (buttons()) {
        tui_node_set(n, "text", msg_str(label));
        click(n, act);
        if (b->keycap) tui_node_set(n, "keys", keycaps(b->keycap));
        tui_node_set_str(n, "icon", b->icon);
        tui_node_set_str(n, "variant", str_eq(tone, "accent") ? "primary" : str_eq(tone, "error") ? "danger" : NULL);
        if (b->disabled) tui_node_set(n, "disabled", *b->disabled ? msg_str(b->disabled) : json_bool(true));
        if (b->busy) tui_node_set_bool(n, "busy", true);
        return n;
    }
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "xs");
    if (!b->disabled) click(n, act);
    if (b->busy) tui_node_set_str(msg_node(n, "spinner", NULL, NULL), "style", "dots");
    msg_text(n, NULL, NULL, label);
    if (b->icon) msg_icon(n, "icon", NULL, b->icon);
    if (b->keycap) dock_kbd(n, NULL, b->keycap);
    return n;
}

tui_node_t *ov_esc_close(tui_node_t *parent, const char *key, const char *act) {
    tui_node_t *n = msg_node(parent, buttons() ? "button" : "row", key ? key : "esc-close", "omp.btn");
    click(n, act ? act : "close");
    tui_node_set_str(n, "title", "Close  esc");
    if (buttons()) {
        tui_node_set(n, "keys", keycaps("escape"));
        tui_node_set_str(n, "aria", "Close");
    } else {
        tui_node_set_str(n, "align", "center");
        dock_kbd(n, NULL, "escape");
    }
    return n;
}

tui_node_t *ov_icon_button(tui_node_t *parent, const char *key, const char *name, const char *act, const char *title, const char *aria,
                           bool on) {
    tui_node_t *n = msg_node(parent, buttons() ? "button" : "icon", key, on ? "omp.app.ibtn.set" : "omp.app.ibtn");
    if (buttons()) {
        tui_node_set_str(n, "variant", "quiet");
        tui_node_set_str(n, "icon", name);
        if (on) tui_node_set_bool(n, "on", true);
    } else {
        tui_node_set_str(n, "name", name);
    }
    tui_node_set(n, "title", msg_str(title));
    tui_node_set(n, "aria", msg_str(aria ? aria : title));
    click(n, act);
    return n;
}

tui_node_t *ov_quiet_button(tui_node_t *parent, const char *act, const char *label, const char *title, const char *icon) {
    tui_node_t *n = msg_node(parent, buttons() ? "button" : "row", act, "omp.app.qbtn");
    click(n, act);
    tui_node_set(n, "title", msg_str(title));
    if (buttons()) {
        tui_node_set_str(n, "variant", "quiet");
        tui_node_set_str(n, "size", "sm");
        tui_node_set_str(n, "icon", icon);
        tui_node_set(n, "text", msg_str(label));
    } else {
        tui_node_set_str(n, "align", "center");
        tui_node_set_str(n, "gap", "xs");
        if (icon) msg_icon(n, "icon", NULL, icon);
        msg_text(n, NULL, NULL, label);
    }
    return n;
}

const char *ov_segmented(void) { return buttons() ? "segmented" : NULL; }

/* ---------- hints ---------- */

tui_node_t *ov_hints(tui_node_t *parent, const char *key) {
    tui_node_t *n = msg_node(parent, "row", key ? key : "hints", "omp.overlay.hints");
    tui_node_set_str(n, "gap", "md");
    tui_node_set_bool(n, "wrap", true);
    return n;
}

tui_node_t *ov_hint(tui_node_t *hints, const char *key_name, const char *label) {
    tui_node_t *n = msg_node(hints, "row", NULL, NULL);
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "xs");
    dock_kbd(n, NULL, key_name);
    msg_spans(n, NULL, NULL, msg_span(NULL, label, "muted"));
    return n;
}

/* ---------- pickers ---------- */

json_t *ov_action(const char *id, const char *label, const char *key_name) {
    json_t *a = json_obj();
    json_set_str(a, "id", id);
    json_set(a, "label", msg_str(label));
    if (key_name) {
        /* pickerKeys: Escape is the wire's `esc` keycap */
        json_t *keys = json_arr(), *caps = keycaps(key_name), *k;
        json_arr_foreach(caps, i, k) json_push_str(keys, str_eq(json_sv(k), "escape") ? "esc" : json_sv(k));
        json_free(caps);
        json_set(a, "keys", keys);
    }
    return a;
}

json_t *ov_close_action(const char *label) {
    json_t *a = ov_action("close", label ? label : "Close", dock_key("tui.select.cancel", "escape"));
    json_set_bool(a, "end", true);
    return a;
}

json_t *ov_pick_actions(const char *label) {
    json_t *bar = json_arr(), *a = ov_action("confirm", label ? label : "Select", dock_key("tui.select.confirm", "enter"));
    json_set_bool(a, "primary", true);
    json_push(bar, a);
    json_push(bar, ov_close_action(NULL));
    return bar;
}

ov_pick_t ov_picker_event(const tui_event_t *ev) {
    if (ev->type == TUI_EV_SELECT) return OV_SELECT;
    if (ev->type == TUI_EV_ACTIVATE) return OV_PICK;
    if (ev->type != TUI_EV_ACTION || !ev->act) return OV_NONE;
    return !strcmp(ev->act, "close") || !strcmp(ev->act, "cancel") ? OV_CLOSE : OV_ACT;
}

/* ---------- text fields ---------- */

void ov_input_props(tui_node_t *n, const char *text_prop, const ui_input_t *in) {
    const char *v = ui_input_value(in);
    tui_node_set_str(n, text_prop, v);
    tui_node_set_int(n, "cursor", pt_utf16_at(v, in->cur));
}

tui_node_t *ov_input(tui_node_t *parent, const char *key, const ui_input_t *in, const char *placeholder, bool secret) {
    tui_node_t *n = msg_node(parent, "input", key, NULL);
    if (secret) {
        sb_t b = SB_INIT;
        const char *v = ui_input_value(in);
        int64_t at = 0;
        for (size_t i = 0; v[i]; i++) {
            if ((v[i] & 0xc0) == 0x80) continue;
            sb_append(&b, BULLET);
            at += i < in->cur;
        }
        tui_node_set_str(n, "text", sb_cstr(&b));
        tui_node_set_int(n, "cursor", at);
        sb_free(&b);
    } else {
        ov_input_props(n, "text", in);
    }
    if (placeholder) tui_node_set(n, "placeholder", msg_str(placeholder));
    return n;
}

/* the byte where the `chars`-th character of `s` starts (a secret's offsets count its bullets) */
static size_t char_at(const char *s, int64_t chars) {
    size_t i = 0;
    for (; s[i] && (chars > 0 || (s[i] & 0xc0) == 0x80); i++)
        if ((s[i + 1] & 0xc0) != 0x80) chars--;
    return i;
}

bool ov_input_event(ui_input_t *in, const tui_event_t *ev, bool secret) {
    if (ev->type != TUI_EV_EDIT) return false;
    const char *v = ui_input_value(in);
    int64_t len = secret ? (int64_t)utf8_strlen(v) : pt_utf16_at(v, strlen(v));
    if (ev->len != len || ev->from < 0 || ev->to < ev->from || ev->to > len) return false;
    size_t from = secret ? char_at(v, ev->from) : pt_byte_at(v, ev->from), to = secret ? char_at(v, ev->to) : pt_byte_at(v, ev->to);
    char *text = xstrndup(ev->text ? ev->text : "", ev->text ? ev->text_len : 0);
    char *next = xasprintf("%.*s%s%s", (int)from, v, text, v + to);
    int64_t text_units = pt_utf16_at(text, strlen(text));
    size_t cur;
    if (!secret) cur = pt_byte_at(next, ev->cursor);
    else if (ev->cursor <= ev->from) cur = char_at(next, ev->cursor);
    else if (ev->cursor >= ev->from + text_units) cur = char_at(next, ev->cursor - text_units + (int64_t)utf8_strlen(text));
    else cur = from + pt_byte_at(text, ev->cursor - ev->from);
    ui_input_set(in, next);
    in->cur = cur;
    free(next);
    free(text);
    return true;
}
