/* address.c - a draft that starts with agents' mentions goes to them, the view stays where it is (port of omp ui/composer/address.ts, the
 * address part of composer.tsx and the addressed submit of modes/controllers/input-controller.ts): the tray's Steer addresses one.
 * Only in a Tern terminal, which shows whom the draft goes to. */
#include "ui/composer/view.h"

#include "coding/agents.h"
#include "modes/tray.h"

#define SCHEME "agent://"

static const char *skip_blanks(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* trimTokenPunctuation: closing punctuation after an id belongs to the sentence */
static size_t id_length(const char *id, size_t n) {
    while (n && strchr(".,;:!?)]}\"'`", id[n - 1])) n--;
    return n;
}

/* draftAddress: the recipients in draft order, and where the message after them starts; 0: the draft addresses nobody. `text` is
 * the draft with its atoms expanded. */
static size_t draft_address(const char *text, strvec_t *ids) {
    size_t body = 0;
    for (const char *p = skip_blanks(text); str_starts(p, SCHEME);) {
        const char *id = p + strlen(SCHEME);
        size_t n = strcspn(id, " \t\r\n/\"'`()<>");
        if (!n || (id[n] && !strchr(" \t\r\n", id[n]))) break;
        size_t len = id_length(id, n);
        char *name = xstrndup(id, len);
        bool agent = len && strcmp(name, "all") != 0 && name[strspn(name, "0123456789")]; /* no broadcast, no mesh peer */
        if (agent && !strvec_contains(ids, name)) strvec_push(ids, name);
        free(name);
        if (!agent) break;
        const char *tail = skip_blanks(id + n);
        body = (size_t)(tail - text);
        if (tail == id + n || tail[0] != '+' || skip_blanks(tail + 1) == tail + 1) break;
        p = skip_blanks(tail + 1);
    }
    return body;
}

/* the same in the field, where the mentions are atoms: the recipients, and the draft's length before the message */
static size_t field_address(ui_t *u, strvec_t *ids) {
    char *expanded = tui_editor_get_expanded_text(u->editor), *text = tui_editor_get_text(u->editor);
    size_t body = draft_address(expanded, ids);
    if (body) { /* what follows is the same in both, but for its own atoms: count from the front */
        tui_editor_atoms_t atoms = {0};
        tui_editor_atoms(u->editor, text, &atoms);
        size_t grown = 0;
        for (size_t i = 0; i < atoms.n; i++) {
            size_t shown = atoms.v[i].to - atoms.v[i].from, sent = strlen(atoms.v[i].atom->content);
            if (atoms.v[i].from + grown >= body) break;
            grown += sent - shown; /* unsigned, so a longer label counts back */
        }
        body -= grown;
        vec_free(&atoms);
    }
    free(expanded);
    free(text);
    return body;
}

static bool addressable(const char *id) {
    json_t *a = agents_get(id);
    json_free(a);
    return a != NULL;
}

static void cut_front(ui_t *u, size_t bytes) {
    char *text = tui_editor_get_text(u->editor);
    tui_event_t ev = {.type = TUI_EV_EDIT, .from = 0, .to = pt_utf16_at(text, bytes), .text = "", .len = pt_utf16_at(text, strlen(text))};
    size_t caret = tui_editor_caret(u->editor);
    ev.cursor = caret > bytes ? pt_utf16_at(text, caret) - ev.to : 0;
    tui_editor_field_event(u->editor, &ev);
    free(text);
}

bool composer_clear_address(ui_t *u) {
    strvec_t ids = {0};
    size_t body = tui_native_rendering() ? field_address(u, &ids) : 0;
    bool shown = body && (ids.n > 1 || addressable(ids.v[0]));
    if (shown) cut_front(u, body);
    strvec_free(&ids);
    return shown;
}

static void address_to(ui_t *u, const strvec_t *ids, bool anyone) {
    strvec_t old = {0};
    size_t body = field_address(u, &old);
    strvec_free(&old);
    if (body) cut_front(u, body);
    sb_t to = SB_INIT;
    for (size_t i = 0; i < ids->n; i++)
        if (anyone || addressable(ids->v[i])) sb_appendf(&to, "%s" SCHEME "%s", to.len ? " + " : "", ids->v[i]);
    if (to.len) {
        sb_putc(&to, ' ');
        tui_editor_move_to_message_start(u->editor);
        tui_editor_insert_text(u->editor, to.s); /* a finished mention turns into its chip */
        tui_editor_move_to_message_end(u->editor);
        tui_set_focus(u->tui, &u->editor->base);
    }
    sb_free(&to);
    tui_request_render(u->tui);
}

void ui_composer_address(ui_t *u, const strvec_t *ids) { address_to(u, ids, false); }

/* `omp.composer.to`: whom the draft goes to, what a single one is doing, and the way back */
void composer_address(tui_node_t *col, ui_t *u) {
    strvec_t ids = {0};
    if (!field_address(u, &ids) || (ids.n == 1 && !addressable(ids.v[0]))) {
        strvec_free(&ids);
        return;
    }
    const char *status = NULL, *key = dock_key("app.interrupt", "escape");
    char *doing = NULL, *name = ids.n == 1 ? xstrdup(ids.v[0]) : xasprintf("%zu agents", ids.n);
    const tray_model_t *tray = tray_model(u);
    for (size_t i = 0; ids.n == 1 && i < tray->cards.n; i++) {
        const json_t *f = tray->cards.v[i].face, *e;
        if (str_eq(json_get_str(f, "ref"), ids.v[0])) {
            char *what = tray_doing_text(f);
            status = json_get_str(f, "status");
            doing = xasprintf("%s%s%s", status, *what ? " \xc2\xb7 " : "", what);
            free(what);
        }
        json_arr_foreach(json_get_arr(f, "entries"), k, e) if (str_eq(json_get_str(e, "id"), ids.v[0])) status = json_get_str(e, "status");
    }
    if (!doing && status) doing = xstrdup(status);
    char *shown = !strcmp(key, "escape") ? xstrdup("esc") : tui_key_hint_in(key, "unicode", omc_platform_darwin());
    tui_node_t *row = msg_node(col, "row", "to", "omp.composer.to");
    if (ids.n == 1) tui_node_set_str(row, "ref", ids.v[0]);
    if (status) tui_node_set_str(row, "status", status);
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    tui_node_set(row, "title", json_str_own(xasprintf("Sending to %s without leaving this view  \xc2\xb7  %s clears it", name, shown)));
    tui_node_set_str(msg_text(row, "name", "omp.composer.to.name", name), "wrap", "none");
    if (doing) dock_line(msg_text(row, "doing", "omp.composer.to.doing", doing), 0, 0);
    tui_node_t *clear = msg_node(row, "button", "clear", NULL);
    json_t *keys = json_arr();
    json_push_str(keys, key);
    tui_node_set_str(clear, "text", "Main");
    tui_node_set_str(clear, "size", "sm");
    tui_node_set_str(clear, "variant", "quiet");
    tui_node_set(clear, "keys", keys);
    tui_node_set(clear, "title", json_str_own(xasprintf("Back to the main session: clear the address  %s", shown)));
    msg_click(clear, "composer.to.clear");
    free(shown), free(name), free(doing);
    strvec_free(&ids);
}

/* richTextToPlainCopy: a picture has no text of its own; owned */
static char *without_pictures(const char *text) {
    sb_t b = SB_INIT;
    for (const char *p = text; *p;) {
        int num;
        size_t len;
        if (ui_image_marker_at(p, &num, &len)) p += len;
        else sb_putc(&b, *p++);
    }
    char *plain = str_trim(sb_cstr(&b));
    sb_free(&b);
    return plain;
}

bool composer_send_addressed(ui_t *u, const char *text, const json_t *attachments) {
    strvec_t ids = {0}, failed = {0};
    size_t at = tui_native_rendering() ? draft_address(text, &ids) : 0;
    if (!at || (ids.n == 1 && !addressable(ids.v[0]))) {
        strvec_free(&ids);
        return false;
    }
    char *body = str_trim(text + at), *receipt = json_len(attachments) ? without_pictures(body) : xstrdup(body);
    if (!*body) ui_composer_address(u, &ids); /* nothing to send yet: the address stays */
    sb_t errors = SB_INIT;
    for (size_t i = 0; *body && i < ids.n; i++) {
        char *err = NULL;
        if (!addressable(ids.v[i])) err = xstrdup("Agent is no longer available");
        else if (agents_prompt_attachments(ids.v[i], body, attachments, &err)) {
            ui_fleet_sent(u, ids.v[i], receipt);
            continue;
        }
        strvec_push(&failed, ids.v[i]);
        sb_appendf(&errors, "%s%s: %s", errors.len ? "\n" : "", ids.v[i], err ? err : "prompt failed");
        free(err);
    }
    if (failed.n) {
        ui_attach_restore_draft(u, body, json_clone(attachments));
        address_to(u, &failed, true); /* one that is gone, too: the message was not meant for the main session */
        add_notice(u, "error", errors.s);
    }
    sb_free(&errors);
    strvec_free(&failed);
    strvec_free(&ids);
    free(body);
    free(receipt);
    return true;
}
