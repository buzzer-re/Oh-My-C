/* tray.h - the subagents' cards of a Tern terminal that draws a tray (port of omp modes/tray.ts): the data, the words, the cards' order,
 * which card is looked at closer, the Tape's history and what a card's acts do. ui/dock/tray.c and tape.c draw it.
 *
 * A face is a flat object (omp TrayItem), compared as a whole, so that a card nothing happened to stays the node it is:
 *  {item: "agent", key, ref, name, status, why, aria, acted, waiting, unread, tool, text, added, removed, callFailed, type, model, tools?,
 *   stats, start, duration?, openable, switchModel, look}
 *  {item: "done", key, ref, name, status, aria, count, names, look, entries: [{id, name, status, meta, line, openable}]}
 * `status` is failed | queued | running | done | stopped. What they are built from is agents_fleet() (coding/agents.h). */
#ifndef OMC_MODES_TRAY_H
#define OMC_MODES_TRAY_H

#include "agent/agent.h"
#include "core/json.h"
#include "tui/node.h"

struct ui;
typedef struct tray_feed tray_feed_t;

/* ---------- building ---------- */

typedef struct tray_memory tray_memory_t; /* what the tray remembers between builds */
tray_memory_t *tray_memory_new(void);
void tray_memory_free(tray_memory_t *m);
void tray_memory_dismiss(tray_memory_t *m, const char *id); /* the agent's card goes until it runs again */

/* The cards, most urgent first: failed, live (newest first), done, stopped, then the card that stands for the other finished
 * agents. `*quiet`: only finished work. Owned. */
json_t *tray_items(tray_memory_t *m, const json_t *fleet, bool show_agents, int64_t now, bool *quiet);
/* what an agent's closer look adds: {task, tail: [{tool, text, state: ok|err|run, age?}]}, oldest call first; owned */
json_t *tray_agent_detail(const json_t *agent, int64_t now);
/* The Tape: {start, now, lanes: [{ref, name, kind: agent|job, status, meta, spans: [{t0, t1?, state, label, tool?, target?}]}]}. `jobs` are
 * jobs_snapshot() rows with `consumed` and, of a failed one, `error`. Owned. */
json_t *tray_tape(tray_memory_t *m, const json_t *fleet, const json_t *jobs, const json_t *items, int64_t now);
char *tray_doing_text(const json_t *face); /* `Edit tray.tsx +42 −12`; owned */
bool tray_active(const char *status);      /* queued or running */

/* What the main agent does (TrayMainActivity): idle once it yielded, waiting while its calls only block on agents or jobs, and after
 * them until it starts another, else working. */
typedef struct {
    bool looping, still_waiting;
    strvec_t ids, tools; /* the calls it runs */
} tray_main_t;
/* `fleet` tells a `task` call that runs its agent inline from one that only spawns */
bool tray_main_event(tray_main_t *m, agent_event_type_t type, const char *id, const char *tool, const json_t *fleet);
const char *tray_main_state(const tray_main_t *m, const json_t *fleet);

/* ---------- the feed ---------- */

typedef struct {
    json_t *face;
    int64_t at; /* epoch ms it was built: the clocks on the card count from there */
} tray_card_t;

/* what the dock draws */
typedef struct {
    VEC(tray_card_t) cards;
    bool quiet;
    const char *main;  /* NULL without cards */
    int focus;         /* moves when the keys go into the tray */
    char *peek;        /* the card looked at closer, NULL: none */
    json_t *detail;    /* of that agent */
    int64_t detail_at;
    json_t *tape;      /* while it is open */
    char *caption;     /* `3 agents in the background`, NULL: nothing to say */
    uint64_t rev;      /* moves with any of these */
} tray_model_t;

bool tray_shown(void);                       /* a native terminal that draws the tray has the UI */
const tray_model_t *tray_model(struct ui *u);
void tray_schedule(struct ui *u);            /* the agents or jobs changed: build again soon */
void tray_host_changed(struct ui *u);        /* the renderer or the terminal's features may have changed */
void tray_act(struct ui *u, const char *act, const char *ref); /* one act of the tray, the Tape or a receipt: `tray.open`, `Scout` */
bool tray_focus(struct ui *u);               /* moves the keys into the tray; false: it has no cards */
void tray_follow_main(struct ui *u, agent_event_type_t type, const char *id, const char *tool); /* UI thread */
void tray_receipts(struct ui *u);            /* a finished background agent leaves a receipt in the transcript; UI thread */
bool tray_open_tape(struct ui *u);           /* `/hub` where the tray is drawn: the Tape; false elsewhere */
void tray_free(struct ui *u);

/* ---------- threads (fleetthreads.c) ---------- */

bool fleet_thread_open(struct ui *u, const char *ref); /* unfolds an agent or a job in the shown transcript; false: it has no card there */
void fleet_thread_fold(struct ui *u, const char *ref);
void fleet_threads_changed(struct ui *u); /* the unfolded ones show live steps */
void fleet_threads_free(void);
struct msgview;
void fleet_thread_describe(struct ui *u, struct msgview *v, tui_node_t *card); /* adds them to a card's description */

#endif
