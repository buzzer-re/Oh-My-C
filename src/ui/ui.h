/* ui.h - shared state and building blocks of the interactive coding-agent UI (port of omp's
 * packages/tui chat/chrome/status-line/prompt layers). The controller lives in modes/interactive.c;
 * each visual area has its own module here:
 *   chat.c        transcript (blank-row separated blocks), message views (user, assistant, notices,
 *                 custom/summary/TTSR), transcript replay
 *   dock/         the live rows between transcript and composer: working row, job lines, queue, pinned error, …
 *   toolcards.c   tool execution cards
 *   statusline.c  status band / bottom bar, composer wiring, key hints
 *   welcome.c     welcome banner (gradient logo + intro, wordmark, version, tip)
 */
#ifndef OMC_UI_H
#define OMC_UI_H

#include "coding/app.h"
#include "coding/goal.h"
#include "coding/loop.h"
#include "coding/tokrate.h"
#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/editor.h"
#include "tui/keyhint.h"
#include "tui/markdown.h"
#include "tui/render.h"
#include "tui/symbols.h"
#include "tui/theme.h"
#include "ui/overlays.h"

#include <pthread.h>


typedef enum { MV_USER, MV_ASSISTANT, MV_TOOL, MV_NOTICE, MV_BASH, MV_CUSTOM, MV_SUMMARY, MV_TTSR, MV_TODO, MV_SKILL, MV_IRC } mv_kind_t;

/* Where a status goes in a Tern terminal (omp StatusDelivery); a text terminal always gets the dim line */
typedef enum {
    UI_DELIVER_INLINE,   /* a readable row */
    UI_DELIVER_TERMINAL, /* nowhere: the state shows elsewhere */
    UI_DELIVER_SUCCESS,  /* a toast: a receipt of an effect that does not show */
    UI_DELIVER_INFO,     /* a toast: a hint for right now */
    UI_DELIVER_ADVICE,   /* the advisor's notes: their card */
} ui_delivery_t;

typedef struct msgview {
    tui_component_t base;
    mv_kind_t kind;
    json_t *msg;        /* assistant / custom message or summary entry (owned clone) */
    char *text;         /* user/notice text */
    /* notice: "info" (a status), "warning", "error", "styled" (text with colors of its own), "done" (`✔ …`), "usage" (a request's
     * metrics), "jobs" and "reports" (background work, in `msg`), "recap", "update"; summary: "compaction", "branch" */
    const char *level;
    ui_delivery_t delivery; /* notice "info" */
    bool synthetic;     /* user: agent-attributed input (dim) */
    bool streaming;     /* assistant: still receiving deltas */
    bool error_pinned;  /* assistant: its error is shown in the banner instead of inline */
    char *retry_note;   /* assistant: failed attempt recovered by a retry ("switched model; retried") */
    char *retry_detail; /* ... why it failed and what recovered it, in full */
    int retry_attempt;  /* ... how many attempts it took */
    size_t revealed;    /* assistant: smooth streaming reveal position (codepoints of visible text) */
    int reveal_timer;
    bool activity;      /* tool activity (cards, read groups, TTSR / todo notices, job rows): hidden by
                         * display.toolActivity: hidden (omp ToolActivityComponent) */
    int64_t cache_miss; /* assistant: prompt tokens reprocessed after a cache invalidation (0 = no marker) */
    json_t *tool_images; /* assistant: {toolCallId: [image blocks]} of its grouped reads (setToolResultImages) */
    json_t *images;      /* user: the prompt's attached image blocks, drawn under the bubble (NULL when none) */
    int64_t at;          /* user, IRC: when it was sent (its message's `timestamp`, ms), 0 unknown */
    char *caption;       /* usage row: its step's caption (display.stepSummaries), NULL until it lands */
    char *turn_usage;    /* assistant: the turn's usage line under the answer that ends it (display.usage.items) */
    char *turn_title;    /* ... its exact figures, a Tern terminal's tooltip */
    bool ends_turn;      /* assistant: it ends a turn, whether or not a usage line shows */
    struct msg_live *live; /* assistant: its thinking as it streamed (ui/messages/messages.h), NULL when none was seen */
    struct reqtrace *trace; /* assistant: the provider request a pending or streaming reply follows (connection line) */
    bool req_shown;         /* assistant: the connection line drew in the last render */
    /* tool */
    char *tool_name, *tool_id;
    json_t *args;
    char *output;
    bool done, is_error;
    int frame_row;      /* the last frame's row of its first drawn row (-1: not drawn) */
    uint64_t seq;       /* names the description: another number after each (tui_component_t.version) */
    int8_t fold;        /* a Tern terminal folded (-1) or opened (1) the block itself (cardExpansion), 0: as the transcript */
    bool fold_under;    /* the transcript's expand state that fold was made under */
    const bool *expand; /* that state, NULL: the session's (ui_t.expand_tools). It stands there while the block is described. */
    bool copy_only;     /* of another session than the view's: its turns cannot be edited, retried, rewound or forked from here */
    bool dirty;
} msgview_t;

/* display.toolActivity: full cards, one recent-activity row per call (Ctrl+O opens the cards), or none */
enum { TOOL_ACTIVITY_DETAILED, TOOL_ACTIVITY_CONCISE, TOOL_ACTIVITY_HIDDEN };
int ui_tool_activity_mode(const char *name); /* "detailed" | "concise" | "hidden" (else detailed) */
/* states of the hub inspector's recent-activity rows */
enum { UI_ACT_PENDING = 1, UI_ACT_SUCCESS, UI_ACT_ERROR, UI_ACT_ABORTED };
/* a call's summary in its concise row, as one plain line: its intent, else a short form of its args, then what a failure
 * (`error`: its text) reported */
char *ui_concise_activity_summary(const char *tool, const json_t *args, const char *error);

typedef struct ui ui_t;
extern ui_t *g_ui; /* the running interactive UI (one per process) */

/* what holds the status row (omp modes/interactive/working.ts) */
typedef enum { UI_ROW_NONE, UI_ROW_TURN, UI_ROW_RETRY, UI_ROW_COMPACTION } ui_row_t;
/* what the dock shows; written by ui/dock/ only */
typedef struct {
    ui_row_t row;
    int64_t started;      /* mono ms the row's work began */
    char *message;        /* the turn row's label, NULL: `Working…` */
    char *compaction, *compaction_native; /* the compaction row's label, in cells and in Tern */
    struct {
        int attempt, max;
        int64_t delay;    /* ms from `started` */
        char *reason;     /* the failed attempt's error as one line, NULL: unknown */
        int64_t reset;    /* ms from `started` the account's usage limit resets, 0: none; counted down after the reason */
    } retry;
    struct {
        char *label, *native; /* in cells and in Tern; NULL: no compaction runs in the background */
        int64_t started;
    } background;
    bool retry_hint;      /* the idle `F5 to retry` row */
    bool occupied;        /* the status row drew rows this frame */
    bool jobs_shown;      /* so did the job lines */
    char *error;          /* the pinned error, NULL: none */
    bool error_open;      /* natively: its Details are open */
    strvec_t track;       /* the Ctrl+P role track; empty: not shown */
    int track_active, track_timer;
} ui_dock_t;

struct ui {
    app_t *app;
    tui_t *tui;
    tui_container_t *chat;    /* ui_transcript_new() */
    ui_dock_t dock;
    tui_editor_t *editor;
    tui_component_t *status;
    msgview_t *cur_assistant;
    msgview_t *pinned_error; /* assistant view whose error the banner shows */
    hmap_t tools; /* toolCallId -> msgview_t* */
    /* cards settled by a synthetic aborted/error result (a call of a failed turn that never ran); an auto-retry
     * that supersedes the turn removes them (omp #syntheticFailureCards) */
    VEC(msgview_t *) synthetic_cards;
    VEC(msgview_t *) retry_hidden; /* failed attempts whose error a pending retry keeps out of the transcript */
    /* this run announced a retry (auto_retry_start): omp's retry is a new run whose agent_end reaches the UI before the
     * saga's auto_retry_end, so the settled status reads idle and no composer prediction is requested */
    bool retry_announced;
    pthread_t worker;
    bool worker_running;
    bool wt_hook_row; /* the working row shows /wt's "Running post-checkout hook…": a turn starting takes it over */
    bool expand_tools;
    unsigned expand_seq; /* moves with each Ctrl+O and tool activity mode: folds of single cards end */
    bool hide_thinking;
    int tool_activity;        /* display.toolActivity: TOOL_ACTIVITY_* (app.tools.toggleVisibility cycles it) */
    tokrate_t tokrate;        /* generation tok/s of the main session (composer.tokenRate) */
    char *hover_id;           /* tui.mouse: agent whose HUD rows carry the hover band */
    int64_t last_ctrl_c;      /* app.clear double-press window (500 ms) */
    int64_t last_escape;      /* app.interrupt double-press window (doubleEscapeAction) */
    /* coalesced streaming updates */
    pthread_mutex_t mu;
    json_t *pending_partial;
    bool partial_posted;
    /* ask bridge */
    pthread_cond_t ask_cv;
    json_t *ask_questions;
    json_t *ask_answers;
    bool ask_done;
    char *form_html;      /* the ask tool's form while its dialog is up (formDialog bridge) */
    int64_t form_timeout;
    bool form_timed_out;
    json_t *form_notes; /* optionNotes of the submitted form (owned until handed to the tool) */
    json_t *form_given; /* givenAnswers of a form its signal closed ({data, notes?}, owned until handed to the tool) */
    tui_select_list_t *picker;
    char *goal_cont; /* pending hidden continuation prompt (goal / advisor) */
    const char *cont_type;
    int picker_kind; /* 1 model, 2 session, 3 ask, 4 thinking */
    json_t *picker_data;
    /* chrome (welcome.c / statusline.c) */
    tui_component_t *welcome;
    json_t *att_images; /* pending composer image attachments [{image, path?, w?, h?}] (attach.c) */
    json_t *cmd_attachments; /* the submitted draft's attachments while its slash command runs (iqueue.c); a whole-draft
                              * command (/btw) may take them, setting it NULL */
    struct btw_ctl *btw;      /* /btw controller (btw.c), created on first use */
    struct omfg_req *omfg;    /* the running or ended /omfg whose panel shows (omfg.c), NULL: none */
    /* message queue and background input work (queue.c, modes/interactive.c) */
    tui_container_t *pending_shell; /* `!`/`$` runs started while streaming (omp pendingShellContainer) */
    strvec_t q_steer, q_follow;     /* band snapshot (ui_queue_refresh) */
    json_t *compaction_queue;       /* [{text, mode: steer|followUp}] typed while compacting / behind a yield compaction */
    char *yield_compaction;         /* `/compact …` queued with the follow-up key while streaming */
    char *compact_pending;          /* `/compact` sent with Enter mid-run: runs once the aborted turn unwinds */
    bool resume_pending;            /* `.`/`c` interrupted the running turn: the continuation starts once it unwinds */
    strvec_t optimistic;            /* submitted prompts already drawn: their user message_start is not drawn again */
    int bg_kind;                    /* running maintenance op: 0 none, 1 compaction, 2 handoff */
    bool bg_commit_posted;          /* a background compaction asked the UI thread to apply it once idle */
    /* iq_compact_then: runs once the manual compaction settles (ok: committed or nothing to compact) */
    void (*after_compact)(ui_t *u, bool ok, void *ud);
    void *after_compact_ud;
    pthread_t bg_thread;
    struct ui_bash *bash;           /* running `!cmd` */
    struct ui_bash *python;         /* running `$ code` */
    json_t *deferred_bash;          /* `!cmd` / `$ code` results that finished mid-run: recorded at the run's end */
    /* session focus (agenthub.c, SessionFocusController): the view shows a subagent's live session */
    app_t *view;                    /* pinned subagent session the transcript/status line show; NULL = main */
    char *focus_id;                 /* its registry id */
    int64_t focus_handed_at;        /* #handedOverAt: a handover already on record when the view focused it */
    struct agent_hub *hub;          /* open Agent Hub overlay (agenthub.c) */
    tui_component_t *subagent_hud;  /* "Subagents · N running" block above the editor */
    int64_t last_left_tap;          /* ←← double-tap detector (LEFT_DOUBLE_TAP_*) */
    int left_taps;
    bool agents_dirty;              /* registry changed: badge / HUD / hub refresh pending (posted once) */
    struct loop_state *loop;        /* /loop mode while enabled (modes/loopctl.c), NULL when off */
    /* the run ended while background jobs can still wake it: the working row names the wait (omp #showAsyncWait) */
    bool async_wait;
    bool async_hold;                /* agent_end kept the status-line activity window open for that wait */
    int async_wait_timer;
    struct tray_feed *tray;         /* the agents' cards of a Tern terminal (modes/tray.h), created on first use */
    bool wake_suppressed;           /* Esc ended that wait: settled results fold into context without a turn */
};

/* the session the view shows: the focused subagent's, else the main one */
static inline app_t *ui_view_app(const ui_t *u) { return u->view ? u->view : u->app; }


/* attach.c - composer image attachments (pasted / dropped image paths, clipboard images, chips band) */
tui_component_t *ui_attach_band_new(ui_t *u); /* also installs the editor paste hook */
bool ui_attach_paste_clipboard(ui_t *u);      /* app.clipboard.pasteImage (ctrl+v) */
char *ui_clipboard_text(void);                /* the clipboard's text (owned; NULL when unreadable) */
void ui_attach_paste_raw(ui_t *u);            /* app.clipboard.pasteTextRaw (ctrl+shift+v): clipboard text inline */
char *ui_paste_attachment_sgr(int n);         /* attachmentSgr("paste", n) */
/* Drop unreferenced attachments, renumber `[Image #N...]` markers densely; returns the kept entries
 * ([{image, path?}], NULL when none) and the rewritten text (owned). Clears the pending list. */
json_t *ui_attach_take(ui_t *u, const char *text, char **out_text);
void ui_attach_clear(ui_t *u);
void ui_attach_restore(ui_t *u, json_t *attachments);
/* restoreDetachedDraft: `text` and the entries ui_attach_take() returned with it (owned) are the draft again, chips included */
void ui_attach_restore_draft(ui_t *u, const char *text, json_t *attachments);
bool ui_extract_image_paths(const char *text, strvec_t *out);
char *ui_attachment_sgr(int n);
char *ui_chip_label(int n);
/* `[Image #N, WxH]` markers as chips; `reset` (may be NULL: plain labels) resumes the surrounding color */
char *ui_collapse_image_markers(const char *text, const char *reset);
bool ui_image_marker_at(const char *p, int *num, size_t *len); /* a `[Image #N…]` marker starts at `p` */

/* hooksel.c - showHookSelector with option descriptions and a custom helpText (ui_hook_select in planreview.c
 * covers plain label lists): options in the composer's place; `cb` gets the chosen index, -1 on cancel. `help`
 * replaces the default controls hint (NULL = default). Title lines after the first are accent detail rows. `icons`
 * (NULL = none): per option an icon name (symbols.icon: `code`, `file`, …) drawn before the label in a two-cell slot. */
void ui_hook_select_desc(ui_t *u, const char *title, const char *const *labels, const char *const *descs,
                         const char *const *icons, size_t n, const char *help, void (*cb)(void *ud, int choice), void *ud);

/* histsearch.c - Ctrl+R prompt history search (overlays/history-search.ts) over prompt-history.jsonl */
void ui_history_search(ui_t *u);
typedef struct {
    char *prompt;
    int64_t created_at; /* unix seconds of the latest submission */
    char *cwd;
    size_t id;          /* 1 for the prompt submitted first */
} ui_hist_entry_t;
typedef VEC(ui_hist_entry_t) ui_hist_list_t;
/* HistoryStorage over the jsonl lines: unique normalized prompts, latest submission first. `query` NULL/blank:
 * getRecent; else search (every whitespace-delimited term as an FTS phrase of its letter/digit runs or a literal
 * case-insensitive substring). At most `limit` entries. */
void ui_hist_query(const char *jsonl, const char *query, int limit, ui_hist_list_t *out);
/* the same in two steps: the jsonl folded once into rows (latest first), then each query filters them */
typedef ui_hist_list_t ui_hist_store_t;
void ui_hist_load(const char *jsonl, ui_hist_store_t *out);
void ui_hist_filter(const ui_hist_store_t *store, const char *query, int limit, ui_hist_list_t *out);
void ui_hist_list_free(ui_hist_list_t *l);

/* theme helpers */
const tui_theme_t *TH(void);
char *fg(tui_tc_t slot, const char *s); /* owned */
void push_wrapped(strvec_t *out, const char *text, int width, int indent);

/* chat.c */
/* transcript container: children render as blocks (blank edge rows trimmed) separated by one blank row;
 * lead_gap also puts a blank row above the first block */
tui_container_t *ui_transcript_new(bool lead_gap);
void ui_transcript_mount(tui_t *t, tui_container_t *c); /* adds it to the root as the session's transcript */
msgview_t *mv_new(mv_kind_t k);
/* Whether the block shows in full: the transcript-wide expand (Ctrl+O), unless a Tern terminal folded this one since */
bool mv_expanded(msgview_t *v);
void mv_set_expanded(msgview_t *v, bool on);
/* A transcript action a Tern terminal sent (omp #onTranscriptAction, #onPromptAction): `edit-turn`, `retry-turn`, `rewind-turn`
 * and `fork-turn` on the message of `role` sent at `at`; `copy-*` of `text`; `retry`, `switch-model`, `restart-request`.
 * Runs after the event, since it may rebuild the transcript. */
void ui_transcript_action(ui_t *u, const char *act, const char *role, int64_t at, const char *text);
/* a parent-agent IRC steer (message with `parentIrc`) as an IRC card; NULL when `m` has none */
msgview_t *ui_parent_irc_view(const json_t *m);
void add_view(ui_t *u, msgview_t *v);
void ui_prompt_sent(ui_t *u, const char *text, int64_t at); /* the drawn prompt's message went out, stamped `at` */
/* "info" -> dim status line (consecutive ones update in place); "receipt" (an effect that does not show), "hint" (for right now) and
 * "state" (it shows elsewhere) are the same in a text terminal and go where omp sends them in Tern; "warning" -> "Warning: …",
 * "error" -> "Error: …"; "Injecting rule: …" becomes a TTSR notice, "Retrying (n/m) in Ns…" the retry row */
void add_notice(ui_t *u, const char *level, const char *text);
/* setHookStatus: a keyed status row under the status bar (NULL / "" removes it; statusLine.showHookStatus) */
void ui_set_hook_status(ui_t *u, const char *key, const char *text);
/* the composer's mention palette engine (ui/mentions.c): every source of the interactive session; free before the TUI */
struct mention_engine *ui_mentions_new(ui_t *u);
void ui_mentions_free(struct mention_engine *e);
/* resolvers for mention chip labels (session titles, subagent names) */
const struct mention_chip_host *ui_mention_chip_host(void);

void add_activity_warning(ui_t *u, const char *text); /* a warning hidden with tool activity (display.toolActivity) */
/* a notice of one of msgview_t's other levels: `text` and `msg` (owned) as it wants them */
msgview_t *ui_notice_view(const char *level, const char *text, json_t *msg);
ui_delivery_t ui_status_delivery(const char *level, const char *text); /* of add_notice's status levels */
/* a blank row; in Tern the `sm` spacer that sets a block apart, settled while `*final` (may be NULL: the transcript says) */
tui_component_t *ui_gap_new(const bool *final);
void ui_native_stylesheets(void);  /* registers the stylesheets the transcript's nodes need in a Tern terminal */
void add_styled_notice(ui_t *u, const char *styled); /* a pre-styled transcript line (rows split on newlines) */
void ui_open_in_browser(const char *url_or_path); /* openPath: xdg-open/open, detached; OMC_NO_BROWSER skips */
/* chrome/segment-track.ts renderSegmentTrack (modelhub.c); owned */
char *ui_segment_track(const char *const *labels, size_t n, int active);
/* resolveSegmentPalette: up to min(n, 12) distinct theme colors (tui_tc_t) into out[12]; returns the count */
size_t ui_segment_palette(size_t n, int *out);
/* `• Background job completed …` rows for a delivered async-result prompt (no-op for other messages) */
void ui_async_result(ui_t *u, const json_t *msg);
/* a finished background agent's receipt at the end of the main transcript, kept in the session for display only; `agent`: its row
 * of agents_fleet() (messages/fleet.c) */
void ui_fleet_receipt(ui_t *u, const json_t *agent);
void ui_fleet_sent(ui_t *u, const char *id, const char *text); /* likewise what was sent to an addressed agent */
void ui_async_delivered(ui_t *u, const json_t *msg); /* the same as it arrives: finished tasks are a toast in a Tern terminal */
void ui_retry_recovered(ui_t *u, const char *notes); /* "\n"-separated notes for the failed attempts */
void ui_retry_failed(ui_t *u, int attempts, const char *final_error, const char *error);
/* auto_retry_end failure that supersedes nothing (a classifier refusal with no model left to walk to) */
void ui_retry_ended(ui_t *u, int attempts, const char *final_error);
/* a run ended with retry-hidden attempt errors the saga never accounted for: show them again */
void ui_retry_restore_hidden(ui_t *u);
void ui_assistant_streamed(ui_t *u, msgview_t *v); /* message_update applied: drive the smooth reveal */
void ui_assistant_end(ui_t *u, msgview_t *v);      /* message_end: pin a provider error in the banner */
/* the connection line (request-line.tsx): a viewed-session request went out (mount its pending reply, which the
 * reply's first event adopts); after a rebuild, the request in flight gets its pending reply back; message_end ends
 * the reply's following of its request */
void ui_request_present(ui_t *u, struct reqtrace *t);
void ui_request_restore(ui_t *u);
void ui_request_settled(msgview_t *v);
void ui_tool_started(ui_t *u, const char *tool_call_id); /* tool card added: post-tool text follows */
void ui_agent_start(ui_t *u);                 /* agent_start: unpin/clear the banner, start the working row */

/* ---------- ui/dock/: the live rows between the transcript and the composer ---------- */

/* mounts every dock slot around the composer, whose editor exists, and names their order in a Tern terminal */
void ui_dock_mount(ui_t *u);
void ui_dock_free(ui_t *u);
void ui_tape_sheet(ui_t *u, bool open); /* the Tape's sheet over the session (dock/tape.c) */
/* the error pinned over the composer until the next message */
void ui_error_banner_show(ui_t *u, const char *message);
void ui_error_banner_clear(ui_t *u);
/* the working row of a turn; its label stands until another is set (NULL: `Working…`), whether the row shows or not */
void ui_working_start(ui_t *u);
void ui_working_stop(ui_t *u); /* takes down whatever row holds the status row */
void ui_working_set_message(ui_t *u, const char *message);
bool ui_working_shown(const ui_t *u); /* the turn's row holds the status row */
bool ui_working_busy(const ui_t *u);  /* a retry countdown or a compaction does */
/* the retry countdown; `reason` (the failed attempt's error, may be NULL) follows the wait. `reset_ms` > 0 is when (from now)
 * the account's usage limit resets, counted down after the reason */
void ui_working_retry(ui_t *u, int attempt, int max, int64_t delay_ms, const char *reason, int64_t reset_ms);
/* `reason` and `method` make the label in Tern: `Idle: Snapcompacting…` (both may be NULL) */
void ui_working_compaction(ui_t *u, const char *label, const char *reason, const char *method);
/* background compaction (/handoff): its working row while idle, a progress row beside a running turn */
void ui_bg_compaction_start(ui_t *u, const char *label, const char *method);
void ui_bg_compaction_stop(ui_t *u);
/* interruptFromPointer (modes/interactive.c): what the interrupt key does, from a Stop button: an explicit stop, so it skips
 * input.confirmInterrupt. The key itself keeps asking. */
void ui_interrupt(ui_t *u);
/* the Stop control (InputController.handleStop): viewing a subagent it stops that agent's turn and nothing else */
void ui_stop(ui_t *u);
/* stopAgent: ends subagent `id`'s turn; the messages still queued for it come back unsent, ahead of the draft */
void ui_stop_agent(ui_t *u, const char *id);
/* syncRetryHintRow: mount the idle "F5 to retry" row when the last turn died on a tool call and the status row is
 * free, unmount it when stale. Runs at turn end and after every transcript replay; a working row replaces it. */
void ui_sync_retry_hint(ui_t *u);
void ui_show_model_cycle_track(ui_t *u, int active); /* the Ctrl+P role track, for 4 s */
char *ui_dock_right(const char *left, const char *right, int width); /* one row, `right` docked a cell from the edge */
/* the slots alone (ui_dock_mount() makes them) */
tui_component_t *ui_status_row_new(ui_t *u);
tui_component_t *ui_editor_gap_new(ui_t *u); /* blank row above the editor (collapses under band) */
tui_component_t *ui_queue_band_new(ui_t *u); /* "Steering · N" / "After yield · N" band */
tui_component_t *ui_todo_hud_new(ui_t *u);
/* highlightMagicKeywords over a rendered row: paints each keyword standing as prose with its gradient; escapes in the row are
 * kept. `reset_to`: the SGR restored after a keyword (NULL: foreground reset); `only_fg`: only paint where this is the active
 * foreground. NULL when nothing was painted. */
char *ui_keywords_paint(const char *row, const char *reset_to, double phase, const char *only_fg);
/* the composer's row decoration: the gradient, animated while the prompt is focused and motion allows */
void ui_keywords_attach(ui_t *u);
/* the draft's mode from its leading sigil (composer draftMode): `!` bash, `$ ` python, `?` btw; `!!` / `$$` keep the run
 * from the model (*excluded); *sigil_at / *sigil_len locate the sigil (any may be NULL) */
enum { UI_DRAFT_NONE, UI_DRAFT_BASH, UI_DRAFT_PYTHON, UI_DRAFT_BTW };
int ui_draft_mode(const char *text, bool *excluded, size_t *sigil_at, size_t *sigil_len);
/* the draft's sigil in its mode's color on the composer's first row (omp d31d06cda7); NULL when nothing changes */
char *ui_draft_sigil_deco(tui_editor_t *ed, size_t line, size_t seg_start, const char *row);
void ui_chat_rebuild(ui_t *u); /* replay the transcript from the session tree (resume, branch, reload) */
void ui_chat_rebuild_in_place(ui_t *u); /* the same after a compaction: in Tern the rows that did not change stay as they are */
/* detectCacheInvalidation(prev usage, current usage): reprocessed prompt tokens, 0 = no invalidation */
int64_t ui_detect_cache_invalidation(const json_t *prev, const json_t *cur);
char *ui_cache_miss_divider(int64_t tokens, int width); /* the marker's rule row (owned) */
void ui_toggle_tool_activity(ui_t *u);                  /* app.tools.toggleVisibility */
bool ui_inline_images(void); /* terminal.showImages and an image protocol: images draw as graphics */
/* one inline image's rows at `width` (Image component with resolveImageOptions; text fallback in toolOutput) */
/* an image's rows at `width`, at most `max_rows` tall (0: the tui.maxInlineImageRows / viewport cap) */
void ui_image_rows(const char *b64, const char *mime, const char *key, int width, int max_rows, strvec_t *out);
/* a sent prompt's attached images for its MV_USER view: the image blocks of a message's `content`, or the `image`s of
 * composer attachments ([{image, path?}]); NULL when there are none */
json_t *ui_user_images(const json_t *content_or_attachments);
/* a grouped read's result images: shown by the assistant message that issued the call */
void ui_read_images(ui_t *u, const char *tool_call_id, const json_t *content);
void ui_set_tool_activity(ui_t *u, int mode);
void ui_apply_screen_mode(ui_t *u); /* tui.screen + fullscreen options (modes/interactive.c) */             /* display.toolActivity changed */
/* replay transcript entries (message / custom_message, one path) into `dest`, a container apart from the
 * live transcript (rewind selector replica); ends[i] receives dest's child count after entries[i] */
void ui_chat_replay_into(ui_t *u, tui_container_t *dest, const json_t *entries, size_t *ends);
/* the same as the Agent Hub's viewer shows an agent's file: compactions too, a card for each call, one without a result pending */
void ui_chat_replay_file(ui_t *u, tui_container_t *dest, const json_t *entries, size_t *ends);
/* the folds a Tern terminal's user gave a block: kept by the block that takes its place in a new replay, dropped when what they were
 * made under changes (a replica's own Ctrl+O) */
void mv_keep_folds(msgview_t *to, const msgview_t *from);
void mv_drop_folds(msgview_t *v);
/* the main session's title (NULL: none), safe while its worker renames it; borrowed for the process lifetime */
const char *ui_session_title(ui_t *u);
/* toolcards.c: the open read group (omp #lastReadGroup); returns the previous one */
msgview_t *toolcard_group_swap(msgview_t *group);

/* toolcards.c - tool cards (MV_TOOL views keep their card state in `msg`) */
/* the card as its node (an owned reference) */
tui_node_t *toolcard_describe(msgview_t *v);
msgview_t *toolcard_of(tui_component_t *c);     /* a child of the transcript that is a call's card; NULL: something else */
void toolcard_fold(msgview_t *v, bool collapsed); /* as a click on its head does */
const json_t *toolcard_details(msgview_t *v);   /* of its result so far, borrowed; NULL without one */
void toolcards_init(void); /* the UI's hooks for the renderers in ui/tools */
bool toolcard_concise(const msgview_t *v);
void toolcard_set_replay_ts(int64_t ts); /* the replayed message's timestamp (concise rows' clock) */ /* drawn as its concise row (display.toolActivity: concise) */
char *args_summary(const char *tool, const json_t *args);
/* tool_execution_start: creates the card (or joins the current read group); takes `args`. */
msgview_t *toolcard_start(ui_t *u, const char *id, const char *name, json_t *args);
/* partial/final result {content, details} for call `id` on card `v`; takes `result`. */
void toolcard_result(ui_t *u, msgview_t *v, const char *id, json_t *result, bool partial, bool is_error);
/* a visible text/thinking block, user message or non-read tool ends the current read group */
void toolcard_break_group(ui_t *u);
/* the read group later reads still join (omp: a ReadToolGroup is unfinalized until the run breaks) */
bool toolcard_group_open(const msgview_t *v);
/* wait runs (omp displaceable.ts): seal the open wait card (a prompt, the run's end); close it when something visible
 * landed below it; join the async-notify message that woke it (false: draw the message) */
void toolcard_wait_resolve(ui_t *u);
msgview_t *toolcard_wait_swap(msgview_t *v); /* replay into another container: park the live open card */
void toolcard_wait_close(ui_t *u);
bool toolcard_wait_join(ui_t *u, const json_t *msg);
/* an async-notify message the open wait card did not take: its own block (asyncNotifyRows) */
void ui_async_notify(ui_t *u, const json_t *m);
/* streamed/final assistant message: a new visible text/thinking block ends the read group */
void toolcard_note_message(ui_t *u, const json_t *msg, bool final);
/* transcript rebuild: cards for an assistant message's toolCall blocks, results from toolResult messages */
void toolcard_replay(ui_t *u, const json_t *msg);
/* a later result frame of a background call (async task progress); takes `details`. A frame whose
 * details.async.state is running keeps the card live; completed/failed/cancelled settles it. */
void toolcard_frame(ui_t *u, const char *id, json_t *details);
/* history rebuild in progress: persisted background results render settled, not live */
void toolcard_set_replaying(bool on);
void toolcard_set_single(bool on); /* calls that start get a card of their own, which waits for the result without a clock */
void toolcard_frames_reset(void); /* a session switch drops the cached background-job frames */
/* #priorTurnToolComponents: the cards of the run that just ended, by call id. A tool replay (F5 on a failed batch)
 * re-executes those ids in the next run: its start drops the stale card so the fresh one takes its place. */
void toolcard_run_track(const char *id, msgview_t *v); /* a card this run drew for `id` */
void toolcard_run_end(void);                           /* the run settled: its cards become the prior turn's */
void toolcard_prior_evict(ui_t *u, const char *id);    /* tool start: drop the prior turn's card for `id` */
void toolcard_prior_reset(ui_t *u);                    /* transcript rebuilt: the tracked cards are gone */
/* a view is being destroyed (chat.c mv_destroy): every registry that borrows it lets go (previews,
 * background frames, run/prior cards, the call-id map, synthetic cards, current/pinned assistant) */
void toolcard_forget(msgview_t *v);
bool toolcard_tracked(const msgview_t *v); /* some registry above still borrows `v` (tests) */
/* a tool call streaming in an assistant message: draws (or updates) its pending card before execution;
 * toolcard_start then adopts that card */
void toolcard_preview(ui_t *u, const char *id, const char *name, const json_t *args);
/* omp setArgsComplete at message_end: the assistant message's tool-call arguments are final */
void toolcard_args_complete(ui_t *u, const json_t *msg);
/* the ask panel mounted: a started ask card's streamed draft gives way to it */
void toolcard_ask_shown(void);
/* a new assistant message starts streaming: forget the previous message's previews */
void toolcard_stream_begin(void);
/* a provider replay restarted the streaming message: drop previews of tool calls it no longer holds */
void toolcard_retract_abandoned(ui_t *u, const json_t *partial);

/* statusline.c */
tui_component_t *ui_status_new(ui_t *u);   /* standalone bottom bar (pi/borderless/claude/rule/field/rail) */
void ui_chrome_setup(ui_t *u);              /* composer shape, chrome colors, status top, hint, cursor */
void ui_chrome_turn(ui_t *u, bool active);  /* agent turn start/end: brand spinner, time_spent */
void ui_chrome_renderer_changed(ui_t *u);   /* a Tern terminal draws the UI from now on, or cells do: whose clocks run */
const char *ui_composer_shape(void);        /* composer.shape setting (default band) */
char *ui_status_render(ui_t *u, int width, const char *layout); /* box|band|plain-full|plain-left|plain-right */
void ui_hint_record(const char *id);        /* composer hint gesture used ("effort", "agents") */
/* status line VCS reads: mark stale (run start, turn end), settle an owed read (run end), refresh (after `!`/`$`) */
void ui_statusline_vcs_mark(void);
void ui_statusline_vcs_settle(ui_t *u);
void ui_statusline_refresh_vcs(ui_t *u);
void ui_picker_age(int64_t at_ms, char *buf, size_t n); /* pickerAge: now, 5m, 3h, 2d, 1w, 4mo, 2y */
char *ui_picker_date(int64_t at_ms); /* pickerDate: `28 Sep 2026, 18:02`, local (owned) */
bool ui_terminal_is_mac(void);                 /* the terminal runs on a Mac (also over ssh / from a VM) */
char *ui_key_hint_terminal(const char *key); /* a terminal-side chord (Cmd+click): Mac labels in a Mac terminal */
char *ui_key_hint_ascii(const char *key);   /* the same in the ascii preset: "Shift+Tab" (setup's keyLabel) */
char *ui_editor_key_ascii(const char *action);
char *ui_double_tap_hint(const char *key);
/* $VISUAL / $EDITOR on a temp file with the TUI stopped (interactive.c); owned result, NULL when it failed or
 * exited non-zero; *no_editor when none is configured */
char *ui_external_edit(ui_t *u, const char *text, const char *ext, bool *no_editor);
char *ui_editor_command(void); /* getEditorCommand: trimmed $VISUAL, else $EDITOR, else notepad on Windows; owned or NULL */
/* openEditorOnPath: `ed` on `path` with the TUI handed over; the editor's exit code (-1 when it did not start) */
int ui_editor_on_path(ui_t *u, const char *ed, const char *path);
/* move.c: the /move overlay (move-overlay.ts); done(dir or NULL on cancel) runs once on the UI thread */
tui_component_t *ui_move_overlay_new(const char *cwd, void (*done)(void *ud, const char *dir), void *ud);
/* editDialogExternally: openInEditor(text, ".md") with the trailing newline trimmed; NULL when no editor is
 * configured or it exited non-zero (no warning) */
char *ui_dialog_external_edit(ui_t *u, const char *text);
int64_t ui_context_used(app_t *a);         /* the context gauge's used tokens (anchored on provider usage) */

/* btw.c - /btw side questions: inline answer panel, BTW history, follow-ups, copy, branch */
tui_component_t *ui_btw_container_new(ui_t *u); /* the inline panel's slot (between transcript and banner) */
/* /btw <question>: ask (true when it started); an empty question opens the BTW history. `title` heads the
 * panel instead of `/btw <question>` (side commands); images may be NULL. */
bool ui_btw_command(ui_t *u, const char *question, const json_t *images, const char *title);
bool ui_btw_key(ui_t *u, const tui_key_t *k); /* Esc while the panel shows; c/f/b on an empty editor */
/* natively each topic is a note in the transcript: put back after a rebuild; those no one reads minimize when a run ends */
void ui_btw_place_notes(ui_t *u);
void ui_btw_run_ended(ui_t *u);
bool ui_btw_is_note(const tui_component_t *c);
bool ui_btw_focused(const ui_t *u); /* the composer's drafts go to a note */
bool ui_btw_follow_up(ui_t *u, const char *question, const json_t *images); /* ... as this; false: none started */
const msgview_t *ui_message_view(const tui_component_t *c); /* a transcript block as a message, NULL when it is none (ui/chat.c) */
void ui_btw_dispose(ui_t *u);                 /* ui_side_requests_dispose()'s part: cancel, hide, forget */
void ui_btw_free(ui_t *u);

/* omfg.c - /omfg: a stream rule forged from a complaint, its panel in the dock and the questions about saving it */
tui_component_t *ui_omfg_slot_new(ui_t *u);
void ui_omfg_command(ui_t *u, const char *complaint); /* replaces the one before */
bool ui_omfg_escape(ui_t *u);                         /* Esc: cancels it, or dismisses the panel of an ended one; false: none */
void ui_omfg_free(ui_t *u);
void ui_side_requests_dispose(ui_t *u); /* session switch / fork: ends /btw and /omfg, which belong to the session */

/* queue.c */
void ui_queue_refresh(ui_t *u);              /* re-read the agent + compaction queues into the band */
const char *ui_queue_shorthand(const char *text); /* body after a leading `->` / `=>`, else NULL */
void ui_split_queued_messages(const char *text, strvec_t *out); /* queue-input.ts splitQueuedMessages */
char *ui_format_queue_shorthand(const strvec_t *msgs);           /* queue-input.ts formatQueueShorthand */
typedef struct {
    size_t from, to; /* byte range of the draft */
} ui_qrange_t;
typedef VEC(ui_qrange_t) ui_qranges_t;
/* queueShorthandMarks: false when `text` is no `->` / `=>` shorthand; else the prefix length and each marker of a
 * sequential list body (`1.`, `b)`), appended to *markers */
bool ui_queue_marks(const char *text, size_t *prefix_len, ui_qranges_t *markers);
void ui_queue_shorthand_attach(ui_t *u); /* queue-shorthand.ts attachQueueShorthand on the composer */

/* dock/todo.c - the todo HUD docked above the composer (ui/dock/todo.tsx) */
void ui_todo_hud_set(ui_t *u, json_t *phases); /* setTodos (takes `phases`); syncs the persisted visibility */
void ui_todo_hud_reload(ui_t *u);              /* the session's latest todo snapshot (loadTodoList) */
void ui_todo_hud_refresh(ui_t *u);             /* reload when the session or its plan changed */
bool ui_todo_hud_expanded(void);
void ui_todo_hud_set_expanded(ui_t *u, bool expanded);
json_t *ui_todo_current_phases(app_t *a); /* todocmd.c: the latest todo snapshot on the branch, else the live state */

/* agenthub.c - subagent HUD, Agent Hub (/hub, Alt+A, ←←), transcript viewer, session focus */
tui_component_t *ui_subagent_hud_new(ui_t *u);
const char *ui_hud_agent_at(int frame_row); /* agent id drawn on a frame row of the HUD (tui.mouse), or NULL */   /* "Subagents · N running" block (display.pinnedAgents) */
/* open the hub (Agents, or the Activity tab); `require_content`: stay closed without subagents (←←);
 * `arm_close`: the opening ←← also arms the hub's own ←← close */
void ui_agent_hub_open(ui_t *u, bool activity, bool require_content, bool arm_close);
void ui_agent_hub_key(ui_t *u, bool require_content, bool arm_close); /* Alt+A and a double left arrow: into the tray where there is one */
bool ui_focus_agent(ui_t *u, const char *id, char **err); /* view a subagent's live session (revives it) */
void ui_unfocus(ui_t *u, const char *status);              /* back to main; `status` (may be NULL) is shown */
void ui_left_tap(ui_t *u);                                 /* ← on an empty composer (double tap gesture) */
void ui_agents_init(ui_t *u);                              /* registry listener: badge / HUD / hub / focus refresh */
void ui_agents_shutdown(ui_t *u);
size_t ui_background_job_count(ui_t *u);                   /* ui/status/facts.c: running jobs outside the subagent badge */

/* pause.c - `/pause` (overlays/pause-screen.ts runPauseScreen): engage the agent pause gate and hold the
 * fullscreen pause screen until a resume key; then "Resumed after <d> — agents are running again." */
void ui_pause_run(ui_t *u);
/* ui/status/facts.c: the `stream` segment's `● REC` badge while /record runs */
void ui_status_set_recording(bool on);
void ui_status_set_awaiting_answer(ui_t *u, bool awaiting); /* the `pi` segment's spinner becomes a question mark */
bool ui_pause_active(void);
/* renderPauseScreen: exactly `height` rows (exposed for tests) */
void ui_pause_render(int width, int height, int64_t elapsed_ms, const char *session_name, int turns, int jobs,
                     strvec_t *out);
char *ui_coarse_duration(int64_t ms); /* chrome/format.ts formatCoarseDuration (owned) */
/* test hooks: pi-utils formatDuration / formatNumber / formatAge (v = ms / n / s), hub cost (v = micro-dollars);
 * formatMetricColumns of a roster ref; an agent's activity rows */
char *ui_hub_format(const char *what, int64_t v);
char *ui_hub_metric_columns(const json_t *ref, const char *age);
json_t *ui_hub_activity_rows(const json_t *ref, const json_t *messages);
/* interactive.c: (un)subscribe the transcript's agent-event listener on a session */
void ix_view_subscribe(ui_t *u, app_t *a, bool on);

/* mcpcmd.c - /mcp (MCPCommandController) and sshcmd.c - /ssh (SSHCommandController); `text` is the whole line */
void ui_mcp_command(ui_t *u, const char *text);
void ui_ssh_command(ui_t *u, const char *text);
void ui_mcp_uninstall(void);                          /* the run ended: its ui is gone (omc_main can run again) */
void ui_mcp_install(ui_t *u);                         /* live MCP tool / prompt refresh, mcp.notifications */
void ui_mcp_rescope(ui_t *u);                         /* /move: reconnect the MCP servers configured for the new cwd */
/* reloadServers ahead of `/reload` (reloadTuiPluginState): the session's MCP servers reconnect on a worker, then `done`
 * runs on the UI thread; without an MCP manager it runs at once */
void ui_mcp_reload_then(ui_t *u, void (*done)(void *ud), void *ud);
bool ui_mcp_escape(ui_t *u);                          /* Esc: stop an MCP OAuth wait / cancel /mcp test */
bool ui_mcp_manual_input(ui_t *u, const char *value); /* `/login <value>` for a waiting MCP OAuth flow */
/* buildMcpArgumentCompletions past the subcommand ("<sub> <name prefix>"): 1 when items were added, else 0 */
int ui_mcp_complete(ui_t *u, const char *arg, tui_ac_result_t *out);

/* welcome.c */
tui_component_t *ui_welcome_new(void);
void ui_welcome_play_intro(tui_component_t *w, tui_t *tui); /* nothing where Tern draws */
void ui_welcome_skip_intro(tui_component_t *w);
bool *ui_welcome_final(tui_component_t *w); /* set: nothing of the card will change (a resumed session), so Tern need not keep it */
void ui_welcome_set_tip(tui_component_t *w, const char *tip); /* fixed tip (tests); NULL = random */
/* the background auto-update after the version label (welcome.ts VersionUpdate): UI_UPD_UPDATING (fraction in 0..1,
 * < 0 before bytes are counted), UI_UPD_READY, UI_UPD_FAILED; UI_UPD_NONE or a NULL version clears it */
enum { UI_UPD_NONE, UI_UPD_UPDATING, UI_UPD_READY, UI_UPD_FAILED };
void ui_welcome_set_update(tui_component_t *w, int phase, const char *version, double fraction);
void ui_welcome_tip_lines(const char *tip, int width, double phase, strvec_t *out);

#endif
