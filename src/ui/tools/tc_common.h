/* tc_common.h - what the presenters and looks of the agent tools share (port of omp coding-agent/src/ui/tools/agent-common.tsx
 * and args.ts, and ui/styles/tools/agent-common.ts): notes and errors for a body, the facts a look starts from. */
#ifndef OMC_UI_TC_COMMON_H
#define OMC_UI_TC_COMMON_H

#include "tui/term/painters.h"
#include "ui/tools/tc_view.h"

/* registers the tools of tc_todo.c, tc_think.c, tc_mcp.c, tc_goal.c, tc_debug.c, tc_resolve.c, tc_lsp.c, tc_web.c (web_search),
 * tc_forge.c (github, gitlab), tc_task.c, tc_wait.c and tc_ask.c */
void tc_agent_tools_init(void);
void tc_todo_init(void);
void tc_think_init(void);
void tc_mcp_init(void);
void tc_goal_init(void);
void tc_debug_init(void);
void tc_resolve_init(void);
void tc_lsp_init(void);
void tc_web_init(void);
void tc_forge_init(void);
void tc_task_init(void);
void tc_wait_init(void);
void tc_irc_init(void);
void tc_ask_init(void);

/* ---------- presenters ---------- */

json_t *tc_spans(const char *t, const char *style);          /* one span as a text value */
tui_node_t *tc_spans_role(const char *role, json_t *spans, const char *wrap); /* tc_spans_node() with a role */
tui_node_t *tc_note(const char *message, const char *token); /* NoteText: a word-wrapped note, tabs as spaces */
tui_node_t *tc_error(const char *message);                   /* ErrorText: `omp.tool.error`, JSON as code */
json_t *tc_visible_args(const json_t *args);                 /* the args without call metadata; NULL when none is left */
void tc_set_str(json_t *o, const char *key, const char *s);  /* json_set_str, nothing for NULL */
void tc_set_copy(json_t *o, const char *key, const json_t *v); /* a copy of `v`, nothing for NULL */
char *tc_abs_href(const char *path);                         /* fileHref: the `file:` URI of an absolute path, else NULL */
/* FileRow (`omp.tool.file`): the file's icon and path, a count badge titled `title` */
tui_node_t *tc_file_row(const char *key, const char *path, int64_t count, const char *title);
/* what a look draws in place of the text of `n`, the body's node: kept in `term.text` only when `text` (owned, NULL: nothing) is
 * not what the node says, so a long output is not held twice */
void tc_term_text(tc_view_t *v, const tui_node_t *n, char *text);
json_t *tc_lines_json(const strvec_t *lines);                /* an array of strings */

/* A message from another agent as a card (`omp.irc.incoming`). `ts`: when it was sent, 0 unknown; a terminal shows `age`, the text
 * its host formatted when the message came (NULL: none), and Tern counts from `ts`. */
tui_node_t *tc_irc_card(const char *from, const char *body, int64_t ts, bool reply, const char *age, bool expanded);

/* ---------- looks ---------- */

/* the messages a `wait` of an older session returned: [{from, body, ts, replyTo}], two lines of each while collapsed */
void tc_irc_rows(const json_t *messages, bool expanded, int width, strvec_t *out);


/* a `tool` node as a look reads it */
typedef struct {
    const tui_node_t *node;
    tui_paint_t *cx;
    int width;
    bool active;   /* pending or running */
    bool failed;   /* its result reported an error */
    bool expanded;
    int spinner;   /* the spinner's frame while the call runs, -1 when it stands still */
} tc_facts_t;
tc_facts_t tc_facts(tui_node_t *n, tui_paint_t *cx);
const char *tc_term_str(const tc_facts_t *p, const char *key);
bool tc_term_flag(const tc_facts_t *p, const char *key);
char *tc_node_plain(const tui_node_t *n); /* nodePlain: the characters of a `text`, `md` or `code` node */
const char *tc_span_at(const json_t *spans, size_t i); /* the text of span `i` of a text value, "" past its end */
void tc_json_lines(const json_t *arr, strvec_t *out);  /* the strings of an array */
char *tc_body_text(const tc_facts_t *p);               /* what tc_term_text() was given: `term.text`, else the first node's text */

#endif
