/* hook_dialogs.c - the text prompts of tools and commands in the composer's place, the one of a line (showHookInput) and the
 * multi-line one (showHookEditor, hook style), in cells and as omp's cards in a Tern terminal (port of omp
 * coding-agent/src/ui/overlays/panels/hook-dialogs.tsx). omc opens no secret or timed one. */
#include "ui/composer/view.h"
#include "ui/overlays/common.h"

typedef struct {
    tui_component_t base;
    ui_t *u;
    char *title;
    tui_editor_t *ed;
    bool done;
    void (*cb)(void *ud, const char *text);
    void *ud;
} hook_editor_t;

static void he_render(tui_component_t *c, int width, strvec_t *out) {
    hook_editor_t *h = (hook_editor_t *)c;
    int inner = MAX(1, width - 4);
    strvec_t body = {0};
    strvec_push(&body, ""); /* FormField spaceBeforeControl */
    h->ed->base.focused = h->base.focused;
    tui_component_render(&h->ed->base, inner, &body);
    strvec_push(&body, ""); /* spaceAfterControl */
    char *fu1 = tui_key_hint("ctrl+q"), *fu2 = tui_key_hint("ctrl+enter");
    char *intr = ui_editor_key("app.interrupt"), *ext = ui_editor_key("app.editor.external");
    if (!*intr) free(intr), intr = tui_key_hint("escape");
    if (!*ext) free(ext), ext = tui_key_hint("ctrl+g");
    char *hint = xasprintf("%s/%s submit  %s cancel  %s external editor", fu1, fu2, intr, ext);
    strvec_push_own(&body, tui_fgs(NULL, TUI_TC_DIM, hint)); /* formTheme.hint */
    strvec_push(&body, "");
    strvec_push_own(out, ui_box_top(width, h->title));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    strvec_push_own(out, ui_box_bottom(width));
    free(hint), free(fu1), free(fu2), free(intr), free(ext);
    strvec_free(&body);
}

typedef struct {
    hook_editor_t *h;
    char *text;
} he_done_t;

static void he_finish_posted(void *p) {
    he_done_t *d = p;
    void (*cb)(void *, const char *) = d->h->cb;
    void *ud = d->h->ud;
    ui_close_selector(d->h->u); /* destroys h */
    if (cb) cb(ud, d->text);
    free(d->text);
    free(d);
}

static void he_finish(hook_editor_t *h, char *text) {
    if (h->done) {
        free(text);
        return;
    }
    h->done = true;
    he_done_t *d = xcalloc(1, sizeof *d);
    d->h = h;
    d->text = text;
    tui_post(h->u->tui, he_finish_posted, d);
}

/* ---------- the card in a Tern terminal ---------- */

#define COMPLETION_ROWS 10

static void he_external(hook_editor_t *h) { /* #openExternalEditor via editDialogExternally */
    char *cur = tui_editor_get_expanded_text(h->ed);
    char *r = ui_dialog_external_edit(h->u, cur);
    if (r && !h->done) tui_editor_set_text(h->ed, r);
    free(r);
    free(cur);
}

static bool he_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    hook_editor_t *h = ud;
    if (h->done) return true;
    if (ev->type == TUI_EV_EDIT || ev->type == TUI_EV_UNDO) tui_editor_field_event(h->ed, ev);
    else if (ev->type != TUI_EV_ACTION && ev->type != TUI_EV_FOCUS) return false;
    ui_focus_editor_area(h->u); /* back from the composer */
    if (ev->type == TUI_EV_ACTION) {
        if (str_eq(ev->act, "submit")) he_finish(h, tui_editor_get_text(h->ed));
        else if (str_eq(ev->act, "cancel")) he_finish(h, NULL);
        else if (str_eq(ev->act, "external")) he_external(h);
    }
    tui_component_request_render(&h->base);
    return true;
}

/* Ctrl+Q leads: Ctrl+Enter does not reach every terminal */
static const char *submit_key(void) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.message.followUp");
    for (size_t i = 0; keys && i < keys->n; i++)
        if (!strcmp(keys->v[i], "ctrl+q")) return keys->v[i];
    return keys && keys->n ? keys->v[0] : "ctrl+q";
}

/* the rest of the highlighted path, when the caret ends its line; owned, NULL for none */
static char *path_ghost(const tui_editor_t *ed) {
    const tui_select_list_t *l = ed->ac_list;
    const char *line = ed->lines.v[ed->cl], *value = l && l->selected < l->visible.n ? l->items.v[l->visible.v[l->selected]].value : NULL;
    size_t n = MIN(ed->ac_prefix_len, ed->cc);
    if (!value || line[ed->cc] || strncmp(value, line + ed->cc - n, n) || !value[n]) return NULL;
    size_t end = strlen(value);
    while (end > n && value[end - 1] == ' ') end--; /* a file's value ends its token */
    return end > n ? xstrndup(value + n, end - n) : NULL;
}

static tui_node_t *he_describe(tui_component_t *c) {
    hook_editor_t *h = (hook_editor_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *card = msg_node(NULL, "col", NULL, "omp.overlay.hook-editor"), *n;
    ov_handle(card, c, he_event);
    n = msg_node(card, "col", "head", "omp.hook-editor.head");
    tui_node_set_str(n, "gap", "xs");
    tui_node_set_str(msg_spans(n, "title", "omp.hook-editor.title", msg_span(NULL, h->title, NULL)), "wrap", "word");

    tui_node_t *box = msg_node(card, "col", NULL, "omp.hook-editor.field"), *field = msg_node(box, "editor", "input", NULL);
    char *text = tui_editor_get_text(h->ed), *ghost = path_ghost(h->ed);
    tui_node_set_str(field, "text", text);
    tui_node_set_int(field, "cursor", pt_utf16_at(text, tui_editor_caret(h->ed)));
    tui_node_set_bool(field, "sendable", false);
    tui_node_set_int(field, "maxLines", h->ed->max_height);
    if (!*text) tui_node_set(field, "placeholder", msg_span(NULL, "Type here", NULL));
    if (ghost) tui_node_set(field, "ghost", msg_str(ghost));
    free(ghost), free(text);
    tui_node_t *popup = composer_completion(h->u, h->ed, "input", COMPLETION_ROWS);
    if (popup) tui_node_add(box, popup);

    n = msg_node(card, "row", "actions", "omp.actions");
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "sm");
    const char *ext = dock_key("app.editor.external", "ctrl+g"), *stop = dock_key("app.interrupt", "escape"), *send = submit_key();
    char *ext_tip = dock_tooltip("Edit in your external editor", ext), *stop_tip = dock_tooltip("Cancel", stop),
         *send_tip = dock_tooltip("Submit", send), *line_tip = dock_tooltip(" \xc2\xb7 New line", "enter"), *tip = xasprintf("%s%s", send_tip, line_tip);
    ov_button(n, "external", "Open in editor", &(ov_button_t){.title = ext_tip, .keycap = ext});
    tui_node_set_int(msg_node(n, "spacer", NULL, NULL), "grow", 1);
    ov_button(n, "cancel", "Cancel", &(ov_button_t){.title = stop_tip, .keycap = stop});
    ov_button(n, "submit", "Submit", &(ov_button_t){.title = tip, .tone = "accent", .keycap = send});
    free(ext_tip), free(stop_tip), free(send_tip), free(line_tip), free(tip);
    return card;
}

static bool he_key(tui_component_t *c, const tui_key_t *k) {
    hook_editor_t *h = (hook_editor_t *)c;
    if (h->done) return true;
    if (tui_editor_autocomplete_open(h->ed)) tui_component_handle_key(&h->ed->base, k); /* an open `@` popup first */
    else if (tui_kb(k, "app.message.followUp")) he_finish(h, tui_editor_get_text(h->ed));
    else if (tui_kb(k, "app.interrupt")) he_finish(h, NULL);
    else if (tui_key_matches(k, "enter")) tui_editor_insert_text(h->ed, "\n"); /* hook style: Enter is a newline */
    else if (tui_kb(k, "app.editor.external")) he_external(h);
    else tui_component_handle_key(&h->ed->base, k);
    tui_component_request_render(c);
    return true;
}

static void he_destroy(tui_component_t *c) {
    hook_editor_t *h = (hook_editor_t *)c;
    tui_component_destroy(&h->ed->base);
    free(h->title);
    free(h);
}

static const tui_component_vt HE_VT = {"hook-editor", he_render, he_key, NULL, he_destroy};

tui_editor_t *ui_hook_editor_of(tui_component_t *c) { return c && c->vt == &HE_VT ? ((hook_editor_t *)c)->ed : NULL; }

/* getEditorTheme(): borderMuted frame, accent */
static char *he_border(void *ud, const char *s) {
    UNUSED(ud);
    return tui_fgs(NULL, TUI_TC_BORDER_MUTED, s);
}

static char *he_accent(void *ud, const char *s) {
    UNUSED(ud);
    return tui_fgs(NULL, TUI_TC_ACCENT, s);
}

void ui_hook_editor(ui_t *u, const char *title, void (*cb)(void *ud, const char *text), void *ud) {
    hook_editor_t *h = xcalloc(1, sizeof *h);
    tui_component_init(&h->base, &HE_VT);
    h->base.describe = he_describe;
    h->u = u;
    h->title = xstrdup(title);
    h->cb = cb;
    h->ud = ud;
    h->ed = tui_editor_new();
    h->ed->disable_submit = true;
    tui_editor_set_composer(h->ed, "box"); /* the Editor's default border style, not the composer shape */
    tui_editor_set_chrome_colors(h->ed, he_border, he_accent, NULL, NULL);
    int rows = u->tui ? tui_term(u->tui)->rows : 40;
    h->ed->max_height = MAX(3, (rows > 0 ? rows : 40) - 12);
    if (u->editor) snprintf(h->ed->text_fg, sizeof h->ed->text_fg, "%s", u->editor->text_fg);
    tui_editor_set_autocomplete(h->ed, tui_ac_at_provider, NULL); /* `@` paths complete as in the composer */
    h->ed->base.tui = u->tui;
    ui_show_selector(u, &h->base, &h->base);
}

/* ---------- one line (HookInput) ---------- */

typedef struct {
    tui_component_t base;
    ui_t *u;
    char *title, *placeholder;
    ui_input_t in;
    bool done, submit;
    void (*cb)(void *ud, const char *text);
    void *ud;
} hook_input_t;

static void hi_render(tui_component_t *c, int width, strvec_t *out) {
    hook_input_t *h = (hook_input_t *)c;
    if (width < 6) return;
    int inner = width - 4;
    char *send = tui_key_hint(dock_key("tui.input.submit", "enter")), *stop = tui_key_hint(dock_key("app.interrupt", "escape"));
    char *hint = xasprintf("%s submit  %s cancel", send, stop), *dim = tui_fgs(NULL, TUI_TC_DIM, hint);
    strvec_t body = {0};
    strvec_push(&body, "");
    strvec_push_own(&body, ui_input_render(&h->in, "> ", inner, c->focused));
    strvec_push(&body, "");
    ui_push_text(&body, dim, inner);
    strvec_push(&body, "");
    strvec_push_own(out, ui_box_top(width, h->title));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    strvec_push_own(out, ui_box_bottom(width));
    strvec_free(&body);
    free(dim), free(hint), free(stop), free(send);
}

static void hi_finish_posted(void *p) {
    hook_input_t *h = p;
    void (*cb)(void *, const char *) = h->cb;
    void *ud = h->ud;
    char *text = h->submit ? xstrdup(ui_input_value(&h->in)) : NULL;
    ui_close_selector(h->u); /* destroys h */
    cb(ud, text);
    free(text);
}

static void hi_finish(hook_input_t *h, bool submit) {
    if (h->done) return;
    h->done = true;
    h->submit = submit;
    tui_post(h->u->tui, hi_finish_posted, h);
}

static bool hi_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    hook_input_t *h = ud;
    if (h->done) return true;
    if (ev->type == TUI_EV_EDIT) ov_input_event(&h->in, ev, false);
    else if (ev->type != TUI_EV_ACTION && ev->type != TUI_EV_FOCUS) return false;
    ui_focus_editor_area(h->u); /* back from the composer */
    if (dock_click(ev, "submit")) hi_finish(h, true);
    else if (dock_click(ev, "cancel")) hi_finish(h, false);
    tui_component_request_render(&h->base);
    return true;
}

static tui_node_t *hi_describe(tui_component_t *c) {
    hook_input_t *h = (hook_input_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *card = msg_node(NULL, "col", NULL, "omp.overlay.hook-input"), *n = msg_node(card, "col", "head", "omp.hook-input.head");
    ov_handle(card, c, hi_event);
    tui_node_set_str(n, "gap", "xs");
    n = msg_node(n, "row", "line", NULL);
    tui_node_set_str(n, "align", "baseline");
    tui_node_set_str(n, "gap", "md");
    n = msg_spans(n, "title", "omp.hook-input.title", msg_span(NULL, h->title, NULL));
    tui_node_set_int(n, "grow", 1);
    tui_node_set_str(n, "wrap", "word");

    n = msg_node(msg_node(card, "col", "field", "omp.hook-input.field"), "col", NULL, "omp.form");
    tui_node_set_str(n, "gap", "md");
    tui_node_t *field = msg_node(n, "col", NULL, "omp.form.field"), *input = ov_input(field, NULL, &h->in, h->placeholder, false);
    tui_node_set_str(field, "gap", "sm");
    tui_node_set_str(input, "prompt", "> ");
    tui_node_set_bool(input, "sendable", false);
    tui_node_set_bool(msg_text(field, NULL, NULL, ""), "hidden", true);

    n = ov_actions(card);
    const char *stop = dock_key("app.interrupt", "escape"), *send = dock_key("tui.input.submit", "enter");
    char *stop_tip = dock_tooltip("Cancel", stop), *send_tip = dock_tooltip("Submit", send);
    ov_button(n, "cancel", "Cancel", &(ov_button_t){.title = stop_tip, .keycap = stop});
    ov_button(n, "submit", "Submit", &(ov_button_t){.title = send_tip, .tone = "accent", .keycap = send});
    free(stop_tip), free(send_tip);
    return card;
}

static tui_node_t *hi_focus(tui_component_t *c) { /* card > field > form > form field > input */
    return tui_node_at(tui_node_at(tui_node_at(tui_node_at(c->node, 1), 0), 0), 0);
}

static bool hi_key(tui_component_t *c, const tui_key_t *k) {
    hook_input_t *h = (hook_input_t *)c;
    if (h->done) return true;
    if (tui_kb(k, "tui.input.submit") || tui_key_matches(k, "enter")) hi_finish(h, true);
    else if (tui_kb(k, "app.interrupt") || tui_key_matches(k, "ctrl+c")) hi_finish(h, false);
    else ui_input_key(&h->in, k);
    tui_component_request_render(c);
    return true;
}

static void hi_destroy(tui_component_t *c) {
    hook_input_t *h = (hook_input_t *)c;
    ui_input_free(&h->in);
    free(h->title), free(h->placeholder);
    free(h);
}

static const tui_component_vt HI_VT = {"hook-input", hi_render, hi_key, NULL, hi_destroy};

void ui_hook_input(ui_t *u, const char *title, const char *placeholder, void (*cb)(void *ud, const char *text), void *ud) {
    hook_input_t *h = xcalloc(1, sizeof *h);
    tui_component_init(&h->base, &HI_VT);
    h->base.describe = hi_describe;
    h->base.focus_node = hi_focus;
    h->u = u;
    h->title = xstrdup(title);
    h->placeholder = placeholder ? xstrdup(placeholder) : NULL;
    h->cb = cb;
    h->ud = ud;
    ui_show_selector(u, &h->base, &h->base);
}
