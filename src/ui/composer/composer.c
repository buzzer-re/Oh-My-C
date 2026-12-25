/* composer.c - the prompt as nodes for a Tern terminal (port of the view of omp ui/composer/composer.tsx).
 *
 * The editor (tui/editor.c) keeps the draft, its history, undo and completion, whichever renderer draws it. Here it describes
 * itself as omp's composer: the session's facts, the viewing header and attachment cards over the field, the mode chip beside
 * it, the bar under it, and the open completion. What Tern does in the field comes back as events; raw keys take the same way
 * through the field's widget (tui_editor_field_event). In any other terminal nothing is described and the editor draws rows. */
#include "ui/composer/view.h"

#include "coding/agents.h"
#include "config/settings.h"
#include "tui/keyhint.h"
#include "ui/overlays.h"

#define NATIVE_PLACEHOLDER "What are we cooking?"
#define NATIVE_ASK_PLACEHOLDER "Answer above, or type here to skip the questions"
#define FOCUS_ACTION "focus:"
#define MAIN_AGENT_ID "Main"
/* the field's keys go to the global shortcuts and the editor before any widget: this role has none of its own */
#define FIELD_ROLE "omp.composer.input"

static const char *const SHELL_KIND[] = {NULL, "bash", "python", "btw"};

/* ---------- keys ---------- */

json_t *composer_kbd(const char *key) {
    static const char *const NAMES[][2] = {{"escape", "esc"}, {"return", "enter"}, {"pageUp", "pageup"}, {"pageDown", "pagedown"}, {"super", "cmd"}};
    json_t *keys = json_arr();
    for (const char *p = key; *p;) {
        size_t n = strcspn(p + 1, "+") + 1; /* a `+` may be the key itself */
        char *part = xstrndup(p, n);
        const char *name = part;
        for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
            if (!strcmp(part, NAMES[i][0])) name = NAMES[i][1];
        json_push(keys, json_str(name));
        free(part);
        p += n;
        if (*p == '+') p++;
    }
    return keys;
}

static const char *interrupt_key(void) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.interrupt");
    return keys && keys->n ? keys->v[0] : "escape";
}

/* formatTooltipKey */
static char *tooltip_key(const char *key) {
    return strcmp(key, "escape") ? tui_key_hint_in(key, "unicode", ui_terminal_is_mac()) : xstrdup("esc");
}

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
    char *back = tooltip_key(interrupt_key()), *title = xasprintf("Viewing subagent %s: what you send goes to it", u->focus_id);
    tui_node_t *row = msg_node(col, "row", "focus", "omp.composer.focus");
    centered(row, title);
    msg_icon(row, "icon", NULL, "eye");
    tui_node_set_str(msg_text(row, "label", NULL, "Viewing"), "wrap", "none");
    for (size_t i = line.n; i-- > 1;) {
        char *key = xasprintf("crumb:%s", line.v[i]), *view = xasprintf("View %s", line.v[i]), *act = xasprintf(FOCUS_ACTION "%s", line.v[i]);
        tui_node_t *crumb = msg_text(row, key, "omp.composer.crumb", line.v[i]);
        tui_node_set_str(crumb, "wrap", "none");
        tui_node_set_str(crumb, "title", view);
        msg_click(crumb, act);
        free(key), free(view), free(act);
    }
    tui_node_set_str(msg_text(row, "agent", "omp.composer.agent", u->focus_id), "wrap", "none");
    tui_node_t *exit_ = msg_node(row, "row", "exit", "omp.composer.exit");
    free(title);
    title = xasprintf("Back to the main session  %s", back);
    centered(exit_, title);
    msg_click(exit_, FOCUS_ACTION MAIN_AGENT_ID);
    tui_node_set(msg_node(exit_, "kbd", "key", NULL), "keys", composer_kbd(interrupt_key()));
    tui_node_set_str(msg_text(exit_, "label", NULL, "main"), "wrap", "none");
    free(title), free(back);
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
        tui_node_set_str(stop, "title", "Stop  esc");
        tui_node_set_str(stop, "tone", "error");
    } else {
        tui_node_t *send = msg_node(bar, "kbd", "send", "omp.composer.send");
        msg_click(send, "submit");
        tui_node_set(send, "keys", composer_kbd("enter"));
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
    case TUI_EV_FOCUS: /* a click on the composer while an ask has the keys */
        if (!tui_overlay_visible(u->tui)) tui_set_focus(u->tui, &u->editor->base);
        break;
    case TUI_EV_ACTION:
        if (str_eq(ev->act, "submit")) tui_editor_submit(u->editor);
        else if (str_eq(ev->act, "interrupt")) ui_interrupt(u);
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
    bool excluded, running = u->worker_running || (u->loader && !u->loader->base.hidden) || ui_working_busy(u);
    int mode = ui_draft_mode(text, &excluded, NULL, NULL);
    composer_slots_t slots = {0};
    composer_facts(u, &slots);

    char role[32];
    snprintf(role, sizeof role, "omp.editor%s%s", mode ? "." : "", mode == UI_DRAFT_BTW ? "btw-ask" : mode ? SHELL_KIND[mode] : "");
    tui_node_t *col = msg_node(NULL, "col", "composer", role);
    if (running) tui_node_set_str(col, "tone", "pending");
    if (ui_ask_holds_keys(u) || (ui_selector_open(u) && !c->focused)) tui_node_set_bool(col, "folded", true);
    tui_node_set_handlers(col, &(tui_handlers_t){.on_event = on_event, .ud = u});

    slot(col, slots.context);
    if (u->focus_id) viewing_header(col, u);
    tui_node_add(col, composer_chips(u, text, &atoms));

    tui_node_t *line = msg_node(col, "row", "line", "omp.composer.line");
    tui_node_set_str(line, "align", "start");
    tui_node_set_str(line, "gap", "sm");
    if (mode) mode_chip(line, mode, excluded);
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
