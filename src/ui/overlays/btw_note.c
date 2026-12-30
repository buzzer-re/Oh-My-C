/* btw_note.c - a `/btw` topic as a note in a Tern terminal's transcript (port of omp coding-agent/src/ui/overlays/panels/btw-note.tsx,
 * btw-answer.tsx, btw-question.tsx and the frame of ui/transcript/btw-aside.tsx): behind an accent rail the head with the question and
 * a chevron that folds it, how its turn ended and its tools, then a column per turn; folded, one line. The style is btw-aside.css.
 *
 * omc has no messages answered aside while the agent works, no key that folds a note and no steering with a whole conversation, so
 * those are left out. */
#include "ui/overlays/btw.h"

#include "config/settings.h"

#define INJECT_LABEL "Send as steer"

/* ---------- a turn ---------- */

char *btw_question_text(const json_t *turn) {
    const char *q = json_get_str(turn, "question") ? json_get_str(turn, "question") : "";
    return json_len(json_get(turn, "images")) ? ui_collapse_image_markers(q, NULL) : xstrdup(q);
}

char *btw_conversation(const json_t *record) {
    const json_t *turns[512];
    size_t n = btw_turns(record, turns, ARRAY_LEN(turns));
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        const char *title = i ? NULL : json_get_str(record, "title"), *text = json_get_str(turns[i], "answer");
        char *shown = btw_sanitize_display(text ? text : ""), *answer = str_trim(shown);
        if (*answer) {
            char *question = title ? xstrdup(title) : btw_question_text(turns[i]), *clean = btw_sanitize_display(question), *q = str_trim(clean);
            sb_appendf(&b, "%sQ: %s\n\nA: %s", b.len ? "\n\n" : "", q, answer);
            free(question), free(clean), free(q);
        }
        free(shown), free(answer);
    }
    return b.len ? sb_detach(&b) : NULL;
}

void btw_images(tui_node_t *parent, const json_t *turn) {
    const json_t *images = json_get(turn, "images"), *img;
    if (!json_len(images) || !settings_bool("terminal.showImages", true)) return;
    tui_node_t *row = msg_node(parent, "row", NULL, "omp.user.images");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_bool(row, "wrap", true);
    tui_node_set_str(row, "align", "start");
    json_arr_foreach(images, i, img) {
        char name[24];
        snprintf(name, sizeof name, "#%zu", i + 1);
        if (json_get_str(img, "mimeType") && str_starts(json_get_str(img, "mimeType"), "image/")) msg_image(row, name, img, name, name);
    }
}

json_t *btw_topic_spans(const char *text, const char *style) {
    size_t ticks = 0;
    for (const char *p = text; *p; p++) ticks += *p == '`';
    if (ticks % 2) return msg_span(NULL, text, style);
    json_t *spans = NULL;
    bool code = false;
    for (const char *at = text;; code = !code) {
        size_t n = strcspn(at, "`");
        if (n) {
            char *part = xstrndup(at, n);
            spans = msg_span(spans, part, code ? "mono" : style);
            free(part);
        }
        if (!at[n]) break;
        at += n + 1;
    }
    return spans ? spans : json_arr();
}

static void prose(tui_node_t *parent, const char *role, const char *text, bool stream) {
    char *clean = btw_sanitize_display(text), *t = str_trim(clean);
    if (*t) {
        tui_node_t *md = msg_md(parent, NULL, t);
        if (role) tui_node_set_str(md, "role", role);
        if (stream) tui_node_set_bool(md, "stream", true);
    }
    free(clean), free(t);
}

/* BtwInjectAnswer: prose before, the card, prose after */
static void inject_card(tui_node_t *parent, const char *role, const btw_inject_parts_t *parts, bool sent, bool stream, const char *send, const char *send_key) {
    tui_node_t *col = msg_node(parent, "col", NULL, NULL);
    tui_node_set_str(col, "gap", "sm");
    prose(col, role, parts->before, stream);
    tui_node_t *card = msg_node(col, "col", NULL, "omp.btw.inject"), *action;
    tui_node_set_str(card, "tone", sent ? "success" : "user");
    tui_node_set_str(card, "gap", "xs");
    char *text = btw_format_inject_text(parts->inject);
    strvec_t lines = str_split(text, "\n");
    for (size_t i = 0; i < lines.n; i++) tui_node_set_str(msg_text(card, NULL, NULL, lines.v[i]), "wrap", "word");
    strvec_free(&lines);
    free(text);
    bool offers = !sent && !stream && send;
    char *hint = offers && send_key ? xasprintf("  %s", send_key) : NULL;
    json_t *spans = sent ? msg_span(NULL, "\xe2\x9e\xa4 Sent to main", "success") : msg_span(NULL, INJECT_LABEL, "customMessageLabel");
    if (hint) spans = msg_span(spans, hint, "dim");
    action = msg_spans(card, NULL, offers ? "omp.btw.inject.action" : NULL, spans);
    if (offers) {
        tui_node_set(action, "title", json_str_own(xasprintf("%s%s", INJECT_LABEL, hint ? hint : "")));
        msg_click(action, send);
    }
    free(hint);
    prose(col, role, parts->after, stream);
}

void btw_answer(tui_node_t *parent, const char *role, const json_t *turn, const char *state, const char *send, const char *send_key) {
    const char *answer = json_get_str(turn, "answer");
    bool stream = str_eq(json_get_str(turn, "status"), "running");
    btw_inject_parts_t parts;
    if (state && btw_split_inject(answer, json_get_str(turn, "question"), &parts)) {
        bool apart = parts.closed || stream;
        if (apart) inject_card(parent, role, &parts, str_eq(state, "sent"), stream, send, send_key);
        btw_inject_parts_free(&parts);
        if (apart) return;
    }
    prose(parent, role, answer ? answer : "", stream);
}

/* ---------- the note ---------- */

/* how a turn ended that did not complete */
static json_t *ended(const char *status) {
    return str_eq(status, "error")         ? msg_span(NULL, "Failed", "error")
           : str_eq(status, "interrupted") ? msg_span(NULL, "Interrupted", "warning")
           : str_eq(status, "cancelled")   ? msg_span(NULL, "Cancelled", "warning")
                                           : NULL;
}

/* a side answer's question as muted spans behind its label */
static json_t *question_spans(const char *question, bool label) {
    char *clean = btw_sanitize_display(question), *name = xasprintf("%s btw", tui_sym("btw.aside"));
    json_t *spans = label ? msg_span(msg_span(NULL, name + strspn(name, " "), "accent"), "  ", "muted") : NULL, *topic = btw_topic_spans(clean, "muted"), *s;
    if (spans) {
        json_arr_foreach(topic, i, s) spans = msg_span(spans, json_get_str(s, "t"), json_get_str(s, "s"));
        json_free(topic);
    } else {
        spans = topic;
    }
    free(clean), free(name);
    return spans;
}

static void entry(json_t *menu, const char *id, const char *label, const char *icon) {
    json_t *it = json_obj();
    json_set_str(it, "id", id);
    json_set_str(it, "label", label);
    if (icon) json_set_str(it, "icon", icon);
    json_push(menu, it);
}

/* #noteMenu: what can be done with the topic now */
static json_t *note_menu(const btw_note_view_t *v, bool copyable) {
    json_t *menu = json_arr();
    const json_t *rec = v->topic.record;
    const char *status = btw_latest_status(rec);
    bool running = str_eq(status, "running");
    if (!running && !v->active) entry(menu, "btw-reply", "Follow up", "corner-down-right");
    if (v->topic.can_inject) entry(menu, "btw-inject", INJECT_LABEL, NULL);
    if (copyable) {
        entry(menu, "btw-copy", "Copy answer", "copy");
        entry(menu, "btw-copy-conversation", "Copy conversation", "copy");
    }
    if (v->stoppable) entry(menu, "btw-stop", "Stop answer", "stop");
    if (v->can_branch) entry(menu, "btw-branch", "Branch into chat", "branch");
    entry(menu, "btw-history", "Open in BTW history", "history");
    json_push_str(menu, "-");
    if (v->folded) entry(menu, "btw-expand", "Expand", NULL);
    else entry(menu, "btw-fold", "Fold", NULL);
    return menu;
}

static void row_actions(tui_node_t *row, const char *click, json_t *menu) {
    json_t *actions = json_obj();
    json_set_str(actions, "click", click);
    json_set(actions, "hold", json_clone(menu));
    json_set(actions, "menu", menu);
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    tui_node_set(row, "actions", actions);
}

static void tool(tui_node_t *tools, const char *key, const char *icon, const char *title) {
    char *act = xasprintf("btw-%s", key);
    tui_node_t *n = msg_icon(tools, key, "omp.btw.aside.tool", icon);
    tui_node_set_str(n, "title", title);
    msg_click(n, act);
    free(act);
}

static void turn_col(tui_node_t *col, const btw_note_view_t *v, const json_t *turn, size_t i, bool latest) {
    const char *status = json_get_str(turn, "status"), *answer = json_get_str(turn, "answer");
    bool running = str_eq(status, "running"), blank = !answer || !answer[strspn(answer, " \t\r\n")];
    if (!i && running && blank && !json_len(json_get(turn, "images"))) return; /* an empty column would still take a gap */
    char key[32];
    snprintf(key, sizeof key, "turn-%zu", i);
    tui_node_t *t = msg_node(col, "col", key, "omp.btw.aside.turn");
    tui_node_set_str(t, "gap", "sm");
    if (i) {
        char *q = btw_question_text(turn);
        tui_node_set_str(msg_spans(t, NULL, "omp.btw.aside.question", question_spans(q, false)), "wrap", "word");
        free(q);
    }
    btw_images(t, turn);
    bool send = latest && v->topic.can_inject;
    if (!blank) btw_answer(t, "omp.btw.aside.answer", turn, v->topic.inject_state(v->topic.ud, v->topic.record, i), send ? "btw-inject" : NULL, v->topic.inject_key);
    if (str_eq(status, "error")) {
        char *why = json_get_str(turn, "error") ? btw_error_line(json_get_str(turn, "error")) : xstrdup("Failed");
        tui_node_set_str(msg_spans(t, "error", "omp.btw.aside.error", msg_span(NULL, why, "error")), "wrap", "word");
        free(why);
    } else if (blank && !running) {
        msg_spans(t, NULL, "omp.btw.pending", msg_span(NULL, "No answer text.", "dim"));
    }
}

/* the last request a turn of the topic passed to the main chat (owned), NULL: none */
static char *sent_steer(const btw_note_view_t *v, const json_t *const *turns, size_t n) {
    for (size_t i = n; i-- > 0;) {
        if (!str_eq(v->topic.inject_state(v->topic.ud, v->topic.record, i), "sent")) continue;
        char *sent = btw_inject_of(json_get_str(turns[i], "answer"), json_get_str(turns[i], "question"));
        if (sent) return sent;
    }
    return NULL;
}

static void one_line(char *s) {
    char *w = s;
    for (const char *p = s; *p; p++) {
        if (!strchr(" \t\r\n", *p)) *w++ = *p;
        else if (w > s && w[-1] != ' ') *w++ = ' ';
    }
    while (w > s && w[-1] == ' ') w--;
    *w = 0;
}

tui_node_t *btw_note(const btw_note_view_t *v) {
    const json_t *rec = v->topic.record, *turns[512];
    const char *status = btw_latest_status(rec);
    bool running = str_eq(status, "running");
    size_t n = btw_turns(rec, turns, ARRAY_LEN(turns));
    char *steer = sent_steer(v, turns, n), *copy = btw_copy_text(rec), *question = json_get_str(rec, "title") ? xstrdup(json_get_str(rec, "title")) : btw_question_text(rec);
    tui_node_t *col = msg_node(NULL, "col", NULL, "omp.btw.aside"), *row, *text;
    if (steer) tui_node_set_str(col, "tone", "success");
    tui_node_set_str(col, "gap", v->folded ? "none" : "sm");
    if (v->active) {
        json_t *actions = json_obj();
        json_set_str(actions, "outside", "btw-blur");
        tui_node_set(col, "actions", actions);
    }
    json_t *menu = note_menu(v, copy != NULL);
    if (v->folded) {
        row = msg_node(col, "row", "folded", "omp.btw.aside.folded");
        row_actions(row, "btw-expand", menu);
        tui_node_set_str(row, "title", "Show this btw");
        one_line(question);
        json_t *spans = question_spans(question, true);
        if (steer) one_line(steer);
        bool told = steer && !strcmp(steer, question); /* the question went to the main chat as it stands: the line has it already */
        if (steer && !told) {
            char *clean = btw_sanitize_display(steer);
            json_t *topic = btw_topic_spans(clean, "muted"), *s;
            spans = msg_span(spans, "  \xe2\x86\x92 ", "accent");
            json_arr_foreach(topic, i, s) spans = msg_span(spans, json_get_str(s, "t"), json_get_str(s, "s"));
            json_free(topic);
            free(clean);
        }
        text = msg_spans(row, "question", "omp.btw.aside.question", spans);
        tui_node_set_int(text, "lines", 1);
        tui_node_set_str(text, "truncate", "end");
        tui_node_set_int(msg_icon(row, "chev", NULL, "chev-r"), "shrink", 0);
        if (running) msg_node(row, "spinner", "spinner", NULL);
        json_t *note = told ? msg_span(NULL, "Sent to main", "success") : steer ? NULL : ended(status);
        if (!note && !steer && v->topic.can_inject) note = msg_span(NULL, "Steer ready", "accent");
        if (note) tui_node_set_int(msg_spans(row, "note", "omp.btw.aside.note", note), "shrink", 0);
    } else {
        row = msg_node(col, "row", "head", "omp.btw.aside.head");
        row_actions(row, "btw-focus", menu);
        tui_node_set_str(msg_spans(row, NULL, "omp.btw.aside.question", question_spans(question, true)), "wrap", "word");
        tui_node_t *chev = msg_icon(row, "chev", NULL, "chev");
        tui_node_set_int(chev, "shrink", 0);
        tui_node_set_str(chev, "title", "Fold");
        msg_click(chev, "btw-fold");
        if (running) msg_node(row, "spinner", "spinner", NULL);
        json_t *note = n > 1 || str_eq(status, "error") ? NULL : ended(status); /* a failed turn says so with its error */
        if (note) tui_node_set_int(msg_spans(row, "note", "omp.btw.aside.note", note), "shrink", 0);
        tui_node_t *tools = msg_node(row, "row", "tools", "omp.btw.aside.tools");
        tui_node_set_str(tools, "align", "center");
        tui_node_set_str(tools, "gap", "xs");
        if (!v->active && !running) tool(tools, "reply", "corner-down-right", "Follow up in this thread");
        if (copy) tool(tools, "copy", "copy", "Copy answer");
        for (size_t i = 0; i < n; i++) turn_col(col, v, turns[i], i, i + 1 == n);
        if (v->active) msg_spans(col, "active", "omp.btw.aside.note", msg_span(NULL, "Your next message goes to this side chat", "dim"));
    }
    free(steer), free(copy), free(question);
    return col;
}
