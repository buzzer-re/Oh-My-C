/* composer.c - the prompt as nodes for a Tern terminal (port of the view of omp ui/composer/composer.tsx).
 *
 * The editor (tui/editor.c) keeps the draft, its history, undo and completion, whichever renderer draws it. Here it describes
 * itself as omp's composer: the session's facts, the viewing header and attachment cards over the field, the mode chip beside
 * it, the bar under it, and the open completion. What Tern does in the field comes back as events; raw keys take the same way
 * through the field's widget (tui_editor_field_event). In any other terminal nothing is described and the editor draws rows. */
#include "ui/composer/view.h"

#include "coding/agents.h"
#include "ui/overlays.h"

#define NATIVE_PLACEHOLDER "What are we cooking?"
#define NATIVE_ASK_PLACEHOLDER "Answer above, or type here to skip the questions"
#define FOCUS_ACTION "focus:"
#define BACK_ACTION "composer.back" /* a mode chip's way back to the chat: what the interrupt key does there */
#define MAIN_AGENT_ID "Main"
/* the field's keys go to the global shortcuts and the editor before any widget: this role has none of its own */
#define FIELD_ROLE "omp.composer.input"

static const char *const SHELL_KIND[] = {NULL, "bash", "python", "btw"};

/* ---------- the draft ---------- */

/* SHELL_SIGIL: where a shell or side-question sigil ends, with the blanks around it; 0 without one */
static size_t sigil_end(void *ud, const char *text) {
    size_t at, len;
    (void)ud;
    if (ui_draft_mode(text, NULL, &at, &len) == UI_DRAFT_NONE) return 0;
    at += len;
    return at + (text[at] == ' ' || text[at] == '\t');
}

static void decorate(json_t *decor, const char *text, size_t from, size_t to, const char *style) {
    json_t *d = json_obj();
    json_set_int(d, "from", pt_utf16_at(text, from));
    json_set_int(d, "to", pt_utf16_at(text, to));
    json_set_str(d, "s", style);
    json_push(decor, d);
}

static int by_from(const void *a, const void *b) {
    int64_t x = json_get_int(*(json_t *const *)a, "from", 0), y = json_get_int(*(json_t *const *)b, "from", 0);
    return x < y ? -1 : x > y;
}

/* what the draft's ranges look like: atoms, then a shell draft's hidden sigil, or keywords and the queue shorthand of prose */
static json_t *draft_decor(ui_t *u, const char *text, const tui_editor_atoms_t *atoms) {
    json_t *decor = json_arr();
    for (size_t i = 0; i < atoms->n; i++) json_push(decor, composer_atom_decor(u, text, &atoms->v[i]));
    size_t sigil = sigil_end(NULL, text), prefix = 0;
    if (sigil) {
        decorate(decor, text, 0, sigil, "hide");
    } else {
        ui_keywords_decor(text, decor);
        ui_qranges_t marks = {0};
        if (ui_queue_marks(text, &prefix, &marks)) {
            decorate(decor, text, 0, prefix, "dim");
            for (size_t i = 0; i < marks.n; i++) decorate(decor, text, marks.v[i].from, marks.v[i].to, "accent");
        }
        vec_free(&marks);
    }
    if (json_len(decor)) {
        qsort(decor->u.arr.items, decor->u.arr.n, sizeof *decor->u.arr.items, by_from);
        return decor;
    }
    json_free(decor);
    return NULL;
}

/* #nativeComposerPlaceholder */
static json_t *placeholder(ui_t *u) {
    if (ui_btw_focused(u)) return json_str("Ask about this\xe2\x80\xa6");
    if (ui_ask_current(u)) return json_str(NATIVE_ASK_PLACEHOLDER);
    if (u->focus_id) return json_str_own(xasprintf("Message %s", u->focus_id));
    const char *title = ui_session_title(u);
    return title && *title ? msg_span(NULL, title, "em") : json_str(NATIVE_PLACEHOLDER);
}

/* ---------- parts ---------- */

static void centered(tui_node_t *row, const char *title) {
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    if (title) tui_node_set_str(row, "title", title);
}

static void mode_chip(tui_node_t *line, int mode, bool excluded) {
    static const char *const TITLES[] = {NULL, "Runs in your shell", "Runs in Python", "Asks a /btw side question"};
    static const char *const ICONS[] = {NULL, "bash", "python", "question"};
    char *title = xasprintf("%s%s", TITLES[mode], excluded ? " \xc2\xb7 not sent to the model" : "");
    tui_node_t *chip = msg_node(line, "row", "mode", "omp.composer.mode");
    centered(chip, title);
    if (excluded) tui_node_set_str(msg_icon(chip, "excluded", NULL, "eye-off"), "title", "Not sent to the model");
    msg_icon(chip, "icon", NULL, ICONS[mode]);
    free(title);
}

/* the drafts go to a /btw note; a click leads back to the chat */
static void btw_chip(tui_node_t *line) {
    char *title = dock_tooltip("Asking the side question \xc2\xb7 back to the chat", dock_key("app.interrupt", "escape"));
    tui_node_t *chip = msg_node(line, "row", "mode", "omp.composer.mode");
    centered(chip, title);
    tui_node_set_str(chip, "tone", "accent");
    msg_click(chip, BACK_ACTION);
    msg_icon(chip, "icon", NULL, "question");
    free(title);
}

/* the subagent being viewed, its ancestors as links, and the way back */
static void viewing_header(tui_node_t *col, ui_t *u) {
    strvec_t line = {0}; /* innermost first */
    for (char *id = xstrdup(u->focus_id); id && strcmp(id, MAIN_AGENT_ID) && !strvec_contains(&line, id);) {
        strvec_push_own(&line, id);
        id = agents_parent_of(id);
        if (!id || !strcmp(id, MAIN_AGENT_ID) || strvec_contains(&line, id)) {
            free(id);
            break;
        }
    }
    const char *key = dock_key("app.interrupt", "escape");
    char *title = xasprintf("Viewing subagent %s: what you send goes to it", u->focus_id);
    tui_node_t *row = msg_node(col, "row", "focus", "omp.composer.focus");
    centered(row, title);
    msg_icon(row, "icon", NULL, "eye");
    tui_node_set_str(msg_text(row, "label", NULL, "Viewing"), "wrap", "none");
    for (size_t i = line.n; i-- > 1;) {
        char *id = xasprintf("crumb:%s", line.v[i]), *view = xasprintf("View %s", line.v[i]), *act = xasprintf(FOCUS_ACTION "%s", line.v[i]);
        tui_node_t *crumb = msg_text(row, id, "omp.composer.crumb", line.v[i]);
        tui_node_set_str(crumb, "wrap", "none");
        tui_node_set_str(crumb, "title", view);
        msg_click(crumb, act);
        free(id), free(view), free(act);
    }
    tui_node_set_str(msg_text(row, "agent", "omp.composer.agent", u->focus_id), "wrap", "none");
    tui_node_t *exit_ = msg_node(row, "row", "exit", "omp.composer.exit");
    free(title);
    title = dock_tooltip("Back to the main session", key);
    centered(exit_, title);
    msg_click(exit_, FOCUS_ACTION MAIN_AGENT_ID);
    dock_kbd(exit_, "key", key);
    tui_node_set_str(msg_text(exit_, "label", NULL, "main"), "wrap", "none");
    free(title);
    strvec_free(&line);
}

static void submit_control(tui_node_t *bar, ui_t *u, bool running) {
    if (ui_ask_draft_skips(u)) {
        tui_node_t *skip = msg_text(bar, "skip", "omp.composer.skip", "Skip & send");
        msg_click(skip, "submit");
        tui_node_set_str(skip, "title", "Send this message instead of answering the questions  \xe2\x8f\x8e");
        tui_node_set_str(skip, "tone", "warning");
    } else if (running) {
        tui_node_t *stop = msg_text(bar, "stop", "omp.composer.stop", "Stop");
        msg_click(stop, "interrupt");
        /* Esc leaves a viewed subagent instead of stopping it: there the title names the agent, not the key */
        char *title = u->focus_id ? xasprintf("Stop %s", u->focus_id) : xstrdup("Stop  esc");
        tui_node_set_str(stop, "title", title);
        free(title);
        tui_node_set_str(stop, "tone", "error");
    } else {
        tui_node_t *send = dock_kbd(bar, "send", "enter");
        tui_node_set_str(send, "role", "omp.composer.send");
        msg_click(send, "submit");
        tui_node_set_str(send, "title", "Send  \xe2\x8f\x8e");
    }
}

/* ---------- events ---------- */

static void focus_agent(ui_t *u, const char *id) {
    char *err = NULL;
    if (!ui_focus_agent(u, id, &err) && err) add_notice(u, "info", err);
    free(err);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    (void)n;
    switch (ev->type) {
    case TUI_EV_EDIT:
    case TUI_EV_UNDO:
    case TUI_EV_SEND: tui_editor_field_event(u->editor, ev); return true;
    case TUI_EV_FOCUS: /* a click on the composer while an ask or a dialog has the keys; one that is only rows could not get them back */
        if (tui_overlay_modal(u->tui)) break;
        if (ui_selector_open(u) && tui_component_floats(ui_selector_top(u))) ui_close_selector(u); /* a menu closes on a click outside */
        if (!ui_selector_open(u) || ui_selector_top(u)->describe) tui_set_focus(u->tui, &u->editor->base);
        break;
    case TUI_EV_ACTION:
        if (str_eq(ev->act, "submit")) tui_editor_submit(u->editor);
        else if (str_eq(ev->act, "composer.to.clear")) composer_clear_address(u);
        else if (str_eq(ev->act, "interrupt")) ui_stop(u);
        else if (str_eq(ev->act, BACK_ACTION)) ui_interrupt(u);
        else if (ev->act && str_starts(ev->act, FOCUS_ACTION)) focus_agent(u, ev->act + strlen(FOCUS_ACTION));
        else if (!ev->act || !composer_bar_action(u, ev->act, ev->value)) return false;
        break;
    default: return false;
    }
    tui_request_render(u->tui);
    return true;
}

/* Escape closes the chip preview before it does anything else: Tern's overlays take no keys */
static bool on_key(tui_node_t *n, const tui_key_t *k, void *ud) {
    (void)n;
    return tui_kb(k, "tui.select.cancel") && composer_close_preview(ud);
}

/* ---------- the view ---------- */

static void slot(tui_node_t *parent, tui_node_t *n) {
    if (n) tui_node_add(parent, n);
}

static void set_str(tui_node_t *n, const char *prop, char *s) {
    if (s && *s) tui_node_set(n, prop, msg_str(s));
    free(s);
}

static tui_node_t *describe(tui_component_t *c) {
    if (!tui_native_rendering()) return NULL;
    ui_t *u = c->user;
    tui_editor_t *ed = u->editor;
    char *text = tui_editor_get_text(ed);
    tui_editor_atoms_t atoms = {0};
    tui_editor_atoms(ed, text, &atoms);
    /* Stop acts on the viewed session: over an idle subagent main's work shows none */
    bool excluded, running = u->view ? u->dock.row != UI_ROW_NONE || agent_is_running(u->view->agent)
                                     : u->worker_running || u->dock.row != UI_ROW_NONE || ui_working_busy(u);
    int mode = ui_draft_mode(text, &excluded, NULL, NULL);
    composer_slots_t slots = {0};
    composer_facts(u, &slots);

    char role[32];
    bool btw = !mode && ui_btw_focused(u); /* drafts are the follow-ups of a note */
    snprintf(role, sizeof role, "omp.editor%s%s", mode || btw ? "." : "", mode == UI_DRAFT_BTW ? "btw-ask" : mode ? SHELL_KIND[mode] : btw ? "btw" : "");
    tui_node_t *col = msg_node(NULL, "col", "composer", role);
    if (running) tui_node_set_str(col, "tone", "pending");
    if (ui_ask_holds_keys(u) || (ui_selector_open(u) && !c->focused && !tui_component_floats(ui_selector_top(u)))) tui_node_set_bool(col, "folded", true);
    tui_node_set_handlers(col, &(tui_handlers_t){.on_event = on_event, .ud = u});

    slot(col, slots.context);
    if (u->focus_id) viewing_header(col, u);
    composer_address(col, u);
    tui_node_add(col, composer_chips(u, text, &atoms));

    tui_node_t *line = msg_node(col, "row", "line", "omp.composer.line");
    tui_node_set_str(line, "align", "start");
    tui_node_set_str(line, "gap", "sm");
    if (mode) mode_chip(line, mode, excluded);
    if (btw) btw_chip(line);
    tui_node_t *field = msg_node(line, "editor", "input", NULL);
    json_t *term = json_obj();
    json_set_str(term, "role", FIELD_ROLE);
    tui_node_set(field, "term", term);
    tui_node_set_str(field, "text", text);
    tui_node_set_int(field, "cursor", pt_utf16_at(text, tui_editor_caret(ed)));
    tui_node_set(field, "decor", draft_decor(u, text, &atoms));
    char *prediction = *text ? NULL : tui_editor_prediction_suffix(ed);
    if (!*text && !prediction) tui_node_set(field, "placeholder", placeholder(u));
    free(prediction);
    set_str(field, "ghost", tui_editor_ghost(ed));
    tui_node_set_int(field, "maxLines", ui_editor_max_lines(tui_term(u->tui)->rows, 0));
    if (mode == UI_DRAFT_BASH || mode == UI_DRAFT_PYTHON) tui_node_set_str(field, "lang", SHELL_KIND[mode]);
    tui_node_set_bool(field, "sendable", !ed->disable_submit);
    tui_node_set_handlers(field, &(tui_handlers_t){.on_key = on_key, .ud = u});

    tui_node_t *bar = msg_node(col, "row", "bar", "omp.composer.bar");
    tui_node_set_str(bar, "align", "center");
    tui_node_set_str(bar, "gap", "sm");
    if (slots.host_chips) tui_node_set(bar, "hostChips", slots.host_chips);
    slot(bar, slots.model);
    slot(bar, slots.effort);
    slot(bar, slots.rate);
    if (slots.extras) tui_node_add(bar, slots.extras);
    else tui_node_set_int(msg_node(bar, "row", "gap", NULL), "grow", 1);
    slot(bar, slots.usage);
    submit_control(bar, u, running);

    slot(col, composer_popup(u));
    slot(col, composer_chip_preview(u, text, &atoms));
    vec_free(&atoms);
    free(text);
    return col;
}

static tui_node_t *child(const tui_node_t *n, const char *key) {
    for (size_t i = 0; n && i < tui_node_count(n); i++)
        if (str_eq(tui_node_key(tui_node_at(n, i)), key)) return tui_node_at(n, i);
    return NULL;
}

static tui_node_t *field_node(tui_component_t *c) { return child(child(c->node, "line"), "input"); }

void composer_attach(ui_t *u) {
    tui_widget_define_role("editor", FIELD_ROLE, false, &(tui_widget_t){0});
    u->editor->base.user = u;
    u->editor->base.describe = describe;
    u->editor->base.focus_node = field_node;
    u->editor->hidden_fn = sigil_end;
}
