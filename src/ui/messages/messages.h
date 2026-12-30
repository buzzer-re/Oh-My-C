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
tui_node_t *msg_assistant(msgview_t *v);
tui_node_t *msg_notice_view(msgview_t *v);
tui_node_t *msg_job_results(msgview_t *v); /* finished background jobs: v->msg {jobs} */
tui_node_t *msg_job_reports(msgview_t *v); /* output running ones report: v->msg {reports} */
tui_node_t *msg_rules(msgview_t *v);       /* rules a stream rewind injected: v->text names them */
tui_node_t *msg_todo_reminder(msgview_t *v);
tui_node_t *msg_summary(msgview_t *v);
tui_node_t *msg_custom(msgview_t *v);
tui_node_t *msg_fleet_row(msgview_t *v); /* fleet.c: a recorded receipt or addressed draft; NULL: `v` is neither */
/* a receipt of {ref, kind: agent|job, name, status: done|failed|stopped, added?, removed?, durationMs?, cost?, exitCode?, summary} */
void msg_fleet_receipt(tui_node_t *parent, const json_t *details);
char *msg_receipt_line(const char *text); /* one line, capped; owned */

/* registers the looks; called before the first message is described */
void msg_looks_init(void);
void msg_user_look(void);
void msg_skill_look(void);
void msg_assistant_look(void);
void msg_marker_look(void);
void msg_notice_look(void);
void msg_activity_look(void);
void msg_summary_look(void);
void msg_frame_look(void);

/* ---------- parts of a reply ---------- */

/* A thinking block of a reply that was seen streaming, by content index. */
typedef struct {
    int index;
    int64_t start, end; /* mono ms, 0: not yet */
    double tokens;
    int8_t fold; /* a Tern terminal folded (-1) or opened (1) it */
} msg_thought_t;

/* A live headline run in a text terminal, for its idle dots. */
typedef struct {
    bool on;       /* the run was described live: its dots move by themselves */
    int first;     /* content index of its first item */
    size_t titles; /* finished ones */
    int64_t since; /* mono ms the last one finished */
    double gap;    /* running mean of the ms between them, 0: not started */
} msg_pace_t;

/* what a reply remembers of its thinking (msgview_t.live) */
struct msg_live {
    VEC(msg_thought_t) thoughts;
    double rate;             /* tok/s to show now */
    double last_tokens;
    int64_t last_time;
    bool sampled, streams;   /* the rate meter has a sample; it saw tokens stream */
    msg_pace_t pace;
};

bool msg_visible(const char *text);      /* canonicalizeMessage: more than dots and blanks */
char *msg_trim(const char *s);           /* owned */
char *msg_thinking(const char *raw);     /* the displayable thinking (owned), NULL when the block shows nothing */
/* the headlines of a displayed thought that holds nothing else, appended to `titles`; `open`: the last one is being typed */
bool msg_headlines(const char *text, strvec_t *titles, bool *open);
int msg_thinking_tail(const json_t *content); /* the thinking block the model is writing, -1: it is not thinking */
int msg_live_thought(const msgview_t *v);     /* the one that shows as live */
double msg_thinking_tokens(const json_t *msg);
msg_thought_t *msg_thought(const msgview_t *v, int index);      /* NULL: never seen streaming */
msg_thought_t *msg_thought_new(msgview_t *v, int index);
void msg_track_thoughts(msgview_t *v);   /* after each change of the reply: starts and stops their clocks, samples the rate */
void msg_live_free(msgview_t *v);
void msg_reveal_stop(msgview_t *v);

void msg_request_line(tui_node_t *parent, msgview_t *v); /* the connection line, when it shows */
void msg_request_rows(const tui_node_t *section, tui_paint_t *cx, tui_block_t *out);
char *msg_request_diagnostics(const msgview_t *v);       /* what Copy diagnostics copies; NULL without a request */
char *msg_request_facts(const json_t *msg);              /* first token, duration and id for the usage line's tooltip, or NULL */
void msg_cache_miss(tui_node_t *parent, int64_t tokens);
void msg_request_note(tui_node_t *parent, const char *note);
/* a turn-ending error's rows (assistant.ts errorRows), at most `max_rows`; `banner`: with the error glyph, as pinned */
void msg_error_rows(strvec_t *o, const char *message, int width, size_t max_rows, bool banner);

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
json_t *msg_prop_node(const char *kind, json_t *props); /* a node inside a prop (a hovercard): {k, p}; takes `props` */
void msg_click(tui_node_t *n, const char *act);
bool msg_on_fold(tui_node_t *n, const tui_event_t *ev, void *ud); /* on_event of a block's own fold; ud: its msgview_t */
json_t *msg_ansi_spans(const char *styled); /* styled text as spans: attributes stay, colors are a terminal look */
/* A notice row (`omp.notice.<tone>`): the icon (NULL: the tone's), the message (spans or a string, taken), and `body` rows under it. In a
 * text terminal only the row is made: its look draws `term`. */
tui_node_t *msg_notice(tui_node_t *parent, const char *tone, const char *icon, json_t *message, tui_node_t *const *body, size_t nbody);
char *msg_grouped(int64_t v); /* 1234567 -> 1,234,567 (owned) */
char *msg_compaction_name(const char *method); /* compactionLabel: its icon and what it did (owned) */
/* an icon that acts on a click, with its name as tooltip and for screen readers */
void msg_tool(tui_node_t *parent, const char *key, const char *role, const char *name, const char *act, const char *title, const char *aria);
/* The `actions.hold` menu of a turn (turn-actions.ts turnHoldEntries); `copy_only`: without what acts on the session. */
void msg_hold_menu(tui_node_t *n, bool prompt, bool copy_only);
/* An `image` node for an image block ({data, mimeType}): its bytes go to the blob registry once. */
tui_node_t *msg_image(tui_node_t *parent, const char *key, const json_t *image, const char *alt, const char *title);
bool msg_image_blob(const json_t *image, char id[65], int *w, int *h);
char *msg_file_url(const char *path); /* owned */
char *msg_resolve_links(char *text, const char *cwd); /* a reply's links to files that are there as file URLs; takes `text`, owned */
/* a clock time as the terminal shows it (toLocaleTimeString / toLocaleString, en-US); owned */
char *msg_time(int64_t at_ms, bool full);

/* A prompt's text as Markdown with its chips and glowing keywords, `images` its attachments (user.c), and the bubble a text
 * terminal draws of it. */
tui_node_t *msg_prompt(tui_node_t *parent, const char *text, bool synthetic, const json_t *images);
void msg_bubble_rows(const tui_node_t *md, int width, strvec_t *o);

/* ---------- drawing rows (common.c) ---------- */

const char *msg_expand_key(void); /* the key that expands the transcript: `Ctrl+O` (static) */
/* styled text wrapped at the standard inset of prose (fill.ts paddedText without its trailing fill) */
void msg_text_rows(strvec_t *out, const char *styled, int width);
/* foreground for text over a theme background: explicit theme color, else near-black/near-white by the background's luma */
void msg_fg_on_bg(tui_tc_t fgslot, tui_tc_t bgslot, char out[48]);

#endif
