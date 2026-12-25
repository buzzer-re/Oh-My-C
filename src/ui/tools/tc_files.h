/* tc_files.h - what the file and search tools share (omp ui/tools/{file-common,search-common}.tsx, the notes of agent-common.tsx):
 * paths, file rows and chips, numbered code, notes and errors, and how a look gets back the call it draws. */
#ifndef OMC_UI_TC_FILES_H
#define OMC_UI_TC_FILES_H

#include "ui/tools/tc_view.h"

/* ---------- paths ---------- */

char *tc_file_href(const char *path);                      /* fileHref: the `file:` URI of an absolute path, else NULL */
char *tc_display_path(const char *path, const char *cwd);  /* displayPath: relative inside `cwd`, else home-shortened */
char *tc_file_names(const strvec_t *paths);                /* fileNames: `touch/mod.rs, vfs/mod.rs`, past four the first three */
json_t *tc_path_spans(const char *path, const char *href); /* the directory dim, the name strong (and linked) */

/* ---------- body nodes ---------- */

tui_node_t *tc_keyed(tui_node_t *n, const char *key, const char *role); /* sets both, either may be NULL */
void tc_add(tui_node_t *parent, tui_node_t *child);        /* nothing for NULL */
/* FileRow (`omp.tool.file`): icon, path cut in the middle, a count badge; `href` links the name */
tui_node_t *tc_path_row(const char *key, const char *path, const char *href, const char *badge, const char *badge_title);
tui_node_t *tc_path_chip(const char *path, const char *href); /* FileChip (`omp.tool.chip`) */
/* One numbered code block: `nums` names each line (null: the line is left out), else they count from `start`. NULL when no
 * line is left. */
tui_node_t *tc_numbered_code(const char *text, int64_t start, const json_t *nums, const char *path);
tui_node_t *tc_error_node(const char *message);            /* ErrorText (`omp.tool.error`) */
tui_node_t *tc_note_node(const char *message, const char *style); /* NoteText */
/* StatsFoot: the notes, then the output's truncation and artifact notices; NULL when there is none. Frees `notes`. */
tui_node_t *tc_notes_foot(strvec_t *notes, const json_t *meta);
/* inlineErrorView: `— first line` after the head's meta, the whole message below when it has more */
void tc_inline_error(tc_view_t *v, const char *message);
char *tc_count_text(int64_t n, const char *noun);          /* `1 match`, `2 matches` */

/* ---------- from presenter to look ---------- */

/* What a look that draws the raw facts of a call needs: the named args and details (NULL-terminated, "*": all) in
 * `term.args` and `term.details`, and the flags tc_look_call() gives back. */
void tc_term_call(tc_view_t *v, const tc_call_t *c, const char *const *args, const char *const *details);
/* the call as tc_term_call() described it; borrows from the node, and `content` stays NULL */
tc_call_t tc_look_call(const tui_node_t *n, tui_paint_t *cx);

/* a call's path argument, `file_path` first as in omp; NULL: none */
const char *tc_path_arg(const json_t *args);

#endif
