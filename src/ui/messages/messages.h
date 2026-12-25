/* messages.h - the transcript's messages as nodes (port of omp coding-agent/src/ui/transcript/messages) and their looks in a
 * text terminal (ui/styles/messages).
 *
 * As in omp a message has two halves. msg_*() describes a view as the node tree a Tern terminal draws itself: kinds, roles,
 * props and keys are omp's. The look, a painter of the root's role, draws the same node in any other terminal; what it needs
 * beyond omp's props is in `term`, which never reaches the wire. Parts only a Tern terminal shows (hover tools, thumbnails)
 * are described while one draws the UI, so a text terminal does not pay for them.
 */
#ifndef OMC_UI_MESSAGES_H
#define OMC_UI_MESSAGES_H

#include "tui/native/backend.h"
#include "tui/term/painters.h"
#include "ui/ui.h"

/* ---------- the messages: owned nodes ---------- */

tui_node_t *msg_user(msgview_t *v);
tui_node_t *msg_skill(msgview_t *v);

/* registers the looks; called before the first message is described */
void msg_looks_init(void);
void msg_user_look(void);
void msg_skill_look(void);

/* ---------- building nodes (common.c) ---------- */

/* a node, appended to `parent` unless that is NULL (it then belongs to the parent); `key` and `role` may be NULL */
tui_node_t *msg_node(tui_node_t *parent, const char *kind, const char *key, const char *role);
/* Text as a prop: a Tern terminal gets it without escape sequences and control characters. */
json_t *msg_str(const char *s);
/* appends a span; `spans` NULL starts a list. Returns the list. */
json_t *msg_span(json_t *spans, const char *t, const char *style);
tui_node_t *msg_text(tui_node_t *parent, const char *key, const char *role, const char *text);
tui_node_t *msg_spans(tui_node_t *parent, const char *key, const char *role, json_t *spans); /* takes `spans` */
tui_node_t *msg_icon(tui_node_t *parent, const char *key, const char *role, const char *name);
tui_node_t *msg_md(tui_node_t *parent, const char *key, const char *text);
void msg_click(tui_node_t *n, const char *act);
/* an icon that acts on a click, with its name as tooltip and for screen readers */
void msg_tool(tui_node_t *parent, const char *key, const char *role, const char *name, const char *act, const char *title, const char *aria);
/* The `actions.hold` menu of a turn (turn-actions.ts turnHoldEntries). */
void msg_hold_menu(tui_node_t *n, bool prompt);
/* An `image` node for an image block ({data, mimeType}): its bytes go to the blob registry once. */
tui_node_t *msg_image(tui_node_t *parent, const char *key, const json_t *image, const char *alt, const char *title);
bool msg_image_blob(const json_t *image, char id[65], int *w, int *h);
/* a clock time as the terminal shows it (toLocaleTimeString / toLocaleString, en-US); owned */
char *msg_time(int64_t at_ms, bool full);

/* A prompt's text as Markdown with its chips and glowing keywords, `images` its attachments (user.c), and the bubble a text
 * terminal draws of it. */
tui_node_t *msg_prompt(tui_node_t *parent, const char *text, bool synthetic, const json_t *images);
void msg_bubble_rows(const tui_node_t *md, int width, strvec_t *o);

/* ---------- drawing rows (common.c) ---------- */

/* styled text wrapped at the standard inset of prose (fill.ts paddedText without its trailing fill) */
void msg_text_rows(strvec_t *out, const char *styled, int width);
/* foreground for text over a theme background: explicit theme color, else near-black/near-white by the background's luma */
void msg_fg_on_bg(tui_tc_t fgslot, tui_tc_t bgslot, char out[48]);

#endif
