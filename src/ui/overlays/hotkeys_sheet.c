/* hotkeys_sheet.c - `/hotkeys`: the composer's fixed editing keys and every app action with the keys the user's bindings give it (port of
 * omp coding-agent/src/ui/keys/hotkeys.ts), as a sheet of keycaps in a Tern terminal (ui/overlays/panels/hotkeys-sheet.tsx) and as
 * markdown tables in any other. */
#include "ui/overlays/common.h"

/* One shortcut: `parts` alternate between keys and other text, `action` marks code with backticks. */
typedef struct {
    enum { HK_KEYS, HK_TOKEN, HK_TEXT } kind;
    const char *const *keys; /* ids; none: unbound */
    size_t n;
    const char *text;
} part_t;

typedef struct {
    void (*group)(void *ud, const char *title);
    void (*row)(void *ud, const part_t *parts, size_t n, const char *action);
    void *ud;
    bool native; /* leaves out what omc does not do: the terminal's table keeps omp's rows for it */
} walk_t;

static part_t act(const char *action) {
    const strvec_t *v = tui_keybindings_get(tui_keybindings_global(), action);
    return (part_t){HK_KEYS, v ? (const char *const *)v->v : NULL, v ? v->n : 0, NULL};
}

#define KEYS(...) ((part_t){HK_KEYS, (const char *const[]){__VA_ARGS__}, ARRAY_LEN(((const char *const[]){__VA_ARGS__})), NULL})
#define TOKEN(T) ((part_t){HK_TOKEN, NULL, 0, T})
#define TEXT(T) ((part_t){HK_TEXT, NULL, 0, T})
#define ROW(ACTION, ...) w->row(w->ud, (const part_t[]){__VA_ARGS__}, ARRAY_LEN(((const part_t[]){__VA_ARGS__})), ACTION)

static void exit_rows(const walk_t *w) {
    /* the composer tests the chord pressed: one that also deletes forward does so while the prompt holds a draft */
    const tui_keybindings_t *kb = tui_keybindings_global();
    part_t all = act("app.exit"), split[2] = {all, all}; /* deleting, quitting */
    const char *room[2][16];
    split[0].n = split[1].n = 0;
    split[0].keys = room[0], split[1].keys = room[1];
    for (size_t i = 0; i < all.n; i++) {
        int quits = !tui_keybindings_key_bound(kb, all.keys[i], "tui.editor.deleteCharForward");
        if (split[quits].n < ARRAY_LEN(room[0])) room[quits][split[quits].n++] = all.keys[i];
    }
    if (split[0].n) w->row(w->ud, &split[0], 1, "Delete char forward (with draft) / exit (empty prompt)");
    if (split[1].n || !split[0].n) w->row(w->ud, &split[1], 1, "Exit");
}

static void walk(const walk_t *w) {
    w->group(w->ud, "Navigation");
    char *up = tui_key_hint("up"), *nav = xasprintf("Move cursor / browse history (%s when empty)", up);
    ROW(nav, KEYS("up", "down", "left", "right"));
    free(up), free(nav);
    ROW("Move by word", KEYS("alt+left", "alt+right"));
    if (omc_platform_darwin()) {
        ROW("Start of line", KEYS("ctrl+a", "home", "super+left"));
        ROW("End of line", KEYS("ctrl+e", "end", "super+right"));
    } else {
        ROW("Start of line", KEYS("ctrl+a", "home"));
        ROW("End of line", KEYS("ctrl+e", "end"));
    }
    w->group(w->ud, "Editing");
    ROW("Send message", KEYS("enter"));
    ROW("New line", KEYS("shift+enter", "alt+enter"));
    ROW("Delete word backwards", KEYS("ctrl+w", "alt+backspace"));
    ROW("Delete to start of line", KEYS("ctrl+u"));
    ROW("Delete to end of line", KEYS("ctrl+k"));
    ROW("Copy current line", act("app.clipboard.copyLine"));
    ROW("Copy whole prompt", act("app.clipboard.copyPrompt"));
    w->group(w->ud, "Other");
    ROW("Path completion / accept autocomplete", KEYS("tab"));
    ROW("Cancel autocomplete / interrupt active work", act("app.interrupt"));
    ROW("Clear editor (first) / exit (second)", act("app.clear"));
    exit_rows(w);
    ROW("Suspend to background", act("app.suspend"));
    ROW("Reset terminal display", act("app.display.reset"));
    ROW("Scroll the transcript a page (fullscreen screen)", act("app.transcript.pageUp"), TEXT(" / "), act("app.transcript.pageDown"));
    ROW("Transcript start / end and follow (fullscreen screen)", act("app.transcript.top"), TEXT(" / "), act("app.transcript.bottom"));
    ROW("Find text in the fullscreen transcript", act("app.transcript.search"));
    ROW("Copy selected fullscreen transcript text", act("app.transcript.copySelection"));
    ROW("Cycle thinking level", act("app.thinking.cycle"));
    ROW("Cycle role models (slow/default/smol)", act("app.model.cycleForward"));
    ROW("Cycle role models (backward)", act("app.model.cycleBackward"));
    ROW("Select model (temporary)", act("app.model.selectTemporary"));
    ROW("Select model (set roles)", act("app.model.select"));
    ROW("Toggle plan mode", act("app.plan.toggle"));
    ROW("Search prompt history", act("app.history.search"));
    ROW("Toggle tool output expansion", act("app.tools.expand"));
    ROW("Cycle tool activity (detailed, concise, hidden)", act("app.tools.toggleVisibility"));
    if (!w->native) ROW("Pick an extension link on screen by its tag; press again to browse the whole transcript", act("app.links.hint"));
    ROW("Hide/show a pending ask question", act("app.ask.hide"));
    ROW("Add or edit a note on an ask option", act("app.ask.note"));
    ROW("Approve a pending tool call", act("app.approval.approve"));
    ROW("Toggle thinking block visibility", act("app.thinking.toggle"));
    ROW("Edit message in external editor", act("app.editor.external"));
    ROW("Open a local:// file in external editor", act("app.local.open"));
    ROW("Retry last failed turn, or abort and retry the request in flight", act("app.retry"));
    ROW("Paste image or text from clipboard", act("app.clipboard.pasteImage"));
    if (!w->native) {
        part_t talk = act("app.stt.pushToTalk");
        if (talk.n) ROW("Speech-to-text (push-to-talk): hold to record, release to transcribe", TEXT("Hold "), talk);
        else ROW("Speech-to-text (push-to-talk) (disabled)", talk);
        ROW("Start/stop live voice mode (/live)", act("app.live.toggle"));
    }
    ROW("Open the agent hub", act("app.agents.hub"), TEXT(" / "), act("app.session.observe"), TEXT(" / double-tap "), KEYS("left"),
        TEXT(" (empty editor)"));
    ROW("GitHub issue/PR reference (e.g. `#3164` \xe2\x86\x92 `pr://`/`issue://`)", TOKEN("#<number>"));
    ROW("Prompt actions (copy / undo / move cursor)", TOKEN("#"), TEXT(" / "), TOKEN("#<text>"));
    ROW("Slash commands", TOKEN("/"));
    ROW("Run bash command", TOKEN("!"));
    ROW("Run bash command (excluded from context)", TOKEN("!!"));
    ROW("Run Python in shared kernel", TOKEN("$"));
    ROW("Run Python (excluded from context)", TOKEN("$$"));
}

/* ---------- markdown (buildHotkeysMarkdown) ---------- */

static void md_group(void *ud, const char *title) {
    sb_t *b = ud;
    sb_appendf(b, "%s**%s**\n| Key | Action |\n|-----|--------|\n", b->len ? "\n" : "", title);
}

static void md_row(void *ud, const part_t *parts, size_t n, const char *action) {
    sb_t *b = ud;
    sb_append(b, "| ");
    for (size_t i = 0; i < n; i++) {
        const part_t *p = &parts[i];
        if (p->kind == HK_TEXT) {
            sb_append(b, p->text);
            continue;
        }
        sb_putc(b, '`');
        if (p->kind == HK_TOKEN) sb_append(b, p->text);
        else if (!p->n) sb_append(b, "Disabled");
        for (size_t k = 0; k < p->n; k++) {
            char *hint = tui_key_hint(p->keys[k]);
            sb_appendf(b, "%s%s", k ? "/" : "", hint);
            free(hint);
        }
        sb_putc(b, '`');
    }
    sb_appendf(b, " | %s |\n", action);
}

char *ui_hotkeys_markdown(void) {
    sb_t b = SB_INIT;
    walk(&(walk_t){md_group, md_row, &b, false});
    if (b.len) b.s[--b.len] = 0;
    return sb_detach(&b);
}

/* ---------- the sheet ---------- */

typedef struct {
    tui_node_t *col, *table;
    json_t *rows;
    int groups;
} sheet_t;

static void sheet_flush(sheet_t *s) {
    if (s->table) tui_node_set(s->table, "rows", s->rows);
    s->table = NULL;
}

static void sheet_group(void *ud, const char *title) {
    sheet_t *s = ud;
    sheet_flush(s);
    char id[24];
    snprintf(id, sizeof id, "g%d", s->groups++);
    tui_node_t *section = msg_node(s->col, "section", id, "omp.hotkeys.group");
    tui_node_set_str(section, "head", title);
    s->table = msg_node(section, "table", NULL, "omp.hotkeys.table");
    json_t *cols = json_arr(), *keys = json_obj(), *action = json_obj();
    json_set_str(keys, "id", "keys");
    json_set_str(keys, "head", "Key");
    json_set_str(action, "id", "action");
    json_set_str(action, "head", "Action");
    json_set_int(action, "grow", 1);
    json_push(cols, keys);
    json_push(cols, action);
    tui_node_set(s->table, "cols", cols);
    s->rows = json_arr();
}

static void sheet_row(void *ud, const part_t *parts, size_t n, const char *action) {
    sheet_t *s = ud;
    json_t *keys = json_arr(), *words = json_arr(), *cells = json_obj(), *row = json_obj();
    for (size_t i = 0; i < n; i++) {
        const part_t *p = &parts[i];
        if (p->kind == HK_TEXT) keys = msg_span(keys, p->text, "dim");
        else if (p->kind == HK_TOKEN) keys = msg_span(keys, p->text, "code");
        else if (!p->n) keys = msg_span(keys, "Disabled", "dim");
        for (size_t k = 0; k < p->n; k++) {
            if (k) keys = msg_span(keys, " ", "dim");
            keys = msg_span(keys, p->keys[k], "key");
        }
    }
    for (const char *at = action; *at;) { /* backtick runs are code */
        const char *end = *at == '`' ? strchr(at + 1, '`') : NULL;
        bool code = end && end > at + 1;
        if (!code) end = strchr(at + 1, '`');
        size_t len = code ? (size_t)(end - at - 1) : end ? (size_t)(end - at) : strlen(at);
        char *piece = xstrndup(at + code, len);
        words = msg_span(words, piece, code ? "code" : NULL);
        free(piece);
        at += len + 2 * code;
    }
    json_set(cells, "keys", keys);
    json_set(cells, "action", words);
    json_set(row, "id", json_str_own(xasprintf("%zu", json_len(s->rows))));
    json_set(row, "cells", cells);
    json_push(s->rows, row);
}

static tui_node_t *content(void) {
    sheet_t s = {.col = msg_node(NULL, "col", NULL, NULL)};
    tui_node_set_str(s.col, "gap", "lg");
    walk(&(walk_t){sheet_group, sheet_row, &s, true});
    sheet_flush(&s);
    ov_button(ov_actions(s.col), "close", "Close", &(ov_button_t){.title = "Close  esc", .keycap = "escape"});
    return s.col;
}

void ui_overlay_hotkeys(ui_t *u) {
    char *md = ui_hotkeys_markdown();
    ui_show_report_as(u, "Keyboard Shortcuts", md, &(ui_report_sheet_t){"omp.overlay.hotkeys", "Keyboard shortcuts", content});
    free(md);
}
