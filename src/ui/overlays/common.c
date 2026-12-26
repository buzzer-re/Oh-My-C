/* common.c - see common.h */
#include "ui/overlays/common.h"

#include "tui/term/painters.h"

#include <ctype.h>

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

tui_node_t *ov_actions(tui_node_t *parent) {
    tui_node_t *n = msg_node(parent, "row", "actions", "omp.actions");
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "sm");
    tui_node_set_int(msg_node(n, "spacer", NULL, NULL), "grow", 1);
    return n;
}

void ov_close_button(tui_node_t *actions) {
    const char *key = dock_key("tui.select.cancel", "escape");
    char *title = dock_tooltip("Close", key);
    ov_button(actions, "close", "Close", &(ov_button_t){.title = title, .keycap = key});
    free(title);
}

/* ---------- reading ---------- */

typedef struct {
    bool bold, dim, italic, strike, inverse;
    char fg[24], bg[24]; /* the color's parameters without the 38 or 48 (`2;1;2;3`), a basic one as `b;31`; "": the default */
} sgr_t;

/* reads the color selected at `p` (after its 38 or 48); the parameters it takes */
static size_t color_key(const int *p, size_t n, char out[24]) {
    if (n >= 2 && p[0] == 5) return (size_t)snprintf(out, 24, "5;%d", p[1]) ? 2 : 0;
    if (n >= 4 && p[0] == 2) return (size_t)snprintf(out, 24, "2;%d;%d;%d", p[1], p[2], p[3]) ? 4 : 0;
    return 0;
}

/* `s` starts with ESC [; false: no SGR */
static bool sgr_read(sgr_t *st, const char *s, size_t len) {
    int p[32] = {0};
    size_t n = 0;
    if (!len || s[len - 1] != 'm') return false;
    for (size_t i = 2; i < len - 1; i++) {
        if (isdigit((unsigned char)s[i])) p[n] = p[n] * 10 + (s[i] - '0');
        else if ((s[i] == ';' || s[i] == ':') && n + 1 < ARRAY_LEN(p)) n++;
        else return false;
    }
    n++;
    for (size_t i = 0; i < n; i++) {
        int c = p[i];
        if (c == 0) *st = (sgr_t){0};
        else if (c == 1) st->bold = true;
        else if (c == 2) st->dim = true;
        else if (c == 3) st->italic = true;
        else if (c == 7) st->inverse = true;
        else if (c == 9) st->strike = true;
        else if (c == 22) st->bold = st->dim = false;
        else if (c == 23) st->italic = false;
        else if (c == 27) st->inverse = false;
        else if (c == 29) st->strike = false;
        else if ((c >= 30 && c <= 37) || (c >= 90 && c <= 97)) snprintf(st->fg, sizeof st->fg, "b;%d", c);
        else if ((c >= 40 && c <= 47) || (c >= 100 && c <= 107)) snprintf(st->bg, sizeof st->bg, "b;%d", c - 10);
        else if (c == 39) st->fg[0] = 0;
        else if (c == 49) st->bg[0] = 0;
        else if (c == 38 || c == 48) i += color_key(p + i + 1, n - i - 1, c == 38 ? st->fg : st->bg);
    }
    return true;
}

/* the theme's first name for a foreground; NULL: its plain text, or no color of it */
static const char *fg_token(const char *key) {
    static const struct {
        int code;
        const char *token;
    } BASIC[] = {{31, "error"}, {32, "success"}, {33, "warning"}, {34, "info"}, {35, "accent"}, {36, "info"}, {90, "dim"},
                 {91, "error"}, {92, "success"}, {93, "warning"}, {94, "info"}, {95, "accent"}, {96, "info"}};
    if (!*key) return NULL;
    for (int slot = 0; slot < TUI_TC__COUNT; slot++) {
        const char *seq = tui_fg_seq(NULL, (tui_tc_t)slot), *name = tui_theme_slot_name((tui_tc_t)slot);
        size_t n = strlen(name);
        sgr_t st = {0};
        if ((n > 2 && !strcmp(name + n - 2, "Bg")) || strncmp(seq, "\x1b[", 2) || !sgr_read(&st, seq, strlen(seq)) || strcmp(st.fg, key)) continue;
        return slot == TUI_TC_TEXT ? NULL : name;
    }
    for (size_t i = 0; key[0] == 'b' && i < ARRAY_LEN(BASIC); i++)
        if (atoi(key + 2) == BASIC[i].code) return BASIC[i].token;
    return NULL;
}

static bool selected_bg(const char *key) {
    sgr_t st = {0};
    const char *seq = tui_bg_seq(NULL, TUI_TC_SELECTED_BG);
    return *key && sgr_read(&st, seq, strlen(seq)) && !strcmp(st.bg, key);
}

static json_t *styled_run(json_t *spans, const sgr_t *st, const char *href, const char *t, size_t len) {
    char *raw = xstrndup(t, len);
    json_t *text = msg_str(raw), *last = json_at(spans, json_len(spans) - (json_len(spans) > 0));
    free(raw);
    sb_t s = SB_INIT;
    const char *fg = fg_token(st->fg);
    if (fg) sb_append(&s, fg);
    if (st->bold) sb_append(&s, s.len ? " strong" : "strong");
    if (st->dim) sb_append(&s, s.len ? " dim" : "dim");
    if (st->italic) sb_append(&s, s.len ? " em" : "em");
    if (st->strike) sb_append(&s, s.len ? " del" : "del");
    if (st->inverse || selected_bg(st->bg)) sb_append(&s, s.len ? " mark" : "mark");
    const char *style = s.len ? s.s : NULL;
    if (!*json_sv(text)) {
        json_free(text);
    } else if (last && str_eq(json_get_str(last, "s"), style) && str_eq(json_get_str(last, "href"), href)) {
        char *both = xasprintf("%s%s", json_get_str(last, "t"), json_sv(text));
        json_set(last, "t", json_str_own(both));
        json_free(text);
    } else {
        json_t *span = json_obj();
        if (style) json_set_str(span, "s", style);
        json_set(span, "t", text);
        if (href) json_set_str(span, "href", href);
        json_push(spans, span);
    }
    sb_free(&s);
    return spans;
}

json_t *ov_styled_spans(const char *styled) {
    json_t *spans = json_arr();
    sgr_t st = {0};
    char *href = NULL;
    for (const char *p = styled; *p;) {
        const char *esc = strchr(p, 0x1b);
        size_t len = esc ? (size_t)(esc - p) : strlen(p);
        if (len) styled_run(spans, &st, href, p, len);
        if (!esc) break;
        len = tui_esc_len(esc, strlen(esc));
        if (!strncmp(esc, "\x1b]8;", 4)) {
            const char *to = strchr(esc + 4, ';');
            size_t n = to && to < esc + len ? strcspn(to + 1, "\a\x1b") : 0;
            free(href);
            href = n ? xstrndup(to + 1, n) : NULL;
        } else if (esc[1] == '[') {
            sgr_read(&st, esc, len);
        }
        p = esc + MAX(len, (size_t)1);
    }
    free(href);
    return spans;
}

bool ov_scroll_key(tui_scroll_req_t *r, const tui_key_t *k) {
    const char *by = tui_kb(k, "tui.select.up")           ? "line-up"
                     : tui_kb(k, "tui.select.down")     ? "line-down"
                     : tui_kb(k, "tui.select.pageUp")   ? "page-up"
                     : tui_kb(k, "tui.select.pageDown") ? "page-down"
                     : tui_key_matches(k, "home")       ? "start"
                     : tui_key_matches(k, "end")        ? "end"
                                                        : NULL;
    if (!by) return false;
    r->by = by;
    r->n++;
    return true;
}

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
