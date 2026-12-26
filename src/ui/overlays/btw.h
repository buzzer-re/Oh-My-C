/* btw.h - what `/btw` shows in a Tern terminal, described from views the controller (ui/btw.c) fills: a topic as a note in the transcript
 * (btw_note.c) and the history sheet (btw_history_panel.c). */
#ifndef OMC_UI_OVERLAYS_BTW_H
#define OMC_UI_OVERLAYS_BTW_H

#include "coding/btw.h"
#include "ui/overlays/common.h"

/* What both ask the controller about a topic. */
typedef struct {
    const json_t *record;
    /* how a turn's `<inject>` block shows apart from its prose: "pending", "sent", NULL: as plain text */
    const char *(*inject_state)(void *ud, const json_t *record, size_t turn);
    void *ud;
    bool can_inject;        /* its drafted steer can be sent now */
    const char *inject_key; /* as shown (`Alt+I`), NULL: unbound */
} btw_topic_t;

typedef struct {
    btw_topic_t topic;
    bool folded, active; /* active: the composer's drafts are its follow-ups */
    bool can_branch;     /* its answer can become a branch: the entry shows */
    bool stoppable;      /* it is the one answering now */
} btw_note_view_t;

/* A topic's note. Its actions: btw-focus, btw-blur, btw-expand, btw-reply, btw-fold, btw-copy, btw-copy-conversation, btw-inject,
 * btw-branch, btw-stop, btw-history. */
tui_node_t *btw_note(const btw_note_view_t *v);

typedef struct {
    const json_t *records; /* newest first */
    size_t selected;
    btw_topic_t topic; /* of the selected one; record NULL: nothing asked yet */
    bool list_focus;
    bool running, copied, can_branch, can_copy, can_follow_up;
    /* the follow-up being written, NULL: none */
    const ui_input_t *draft;
    const char *notice;
    bool pending;
    tui_scroll_req_t scroll;
    int64_t now;
} btw_history_view_t;

/* The sheet. Its actions: close, copy-answer, branch, inject, follow-up, stop, send, discard; `select` and `activate` name a record. */
tui_node_t *btw_history_sheet(const btw_history_view_t *v);

/* ---------- shared (btw_note.c) ---------- */

char *btw_question_text(const json_t *turn); /* a question with its pictures as the composer's labels (owned) */
char *btw_conversation(const json_t *record); /* the answered turns as `Q:` and `A:` paragraphs (owned), NULL without one */
void btw_images(tui_node_t *parent, const json_t *turn);
json_t *btw_topic_spans(const char *text, const char *style); /* its `code` as mono, the rest in `style` (NULL: plain) */
/* A turn's answer as Markdown, its `<inject>` block apart as a card when `state` says so; `send`: the act of its offer, NULL: none */
void btw_answer(tui_node_t *parent, const char *role, const json_t *turn, const char *state, const char *send, const char *send_key);
char *btw_error_line(const char *message); /* sanitizeErrorLine (owned; ui/btw.c) */

#endif
