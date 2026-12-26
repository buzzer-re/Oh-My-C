/* agenthub.h - the state of the Agent Hub and its transcript viewer, shared by their keys and cells (agenthub.c) and the page
 * and picker in a Tern terminal (overlays/agent_hub.c, overlays/agent_transcript_viewer.c); omp
 * ui/overlays/pickers/agent-hub.tsx and ui/overlays/panels/agent-transcript-viewer.tsx. */
#ifndef OMC_UI_AGENTHUB_H
#define OMC_UI_AGENTHUB_H

#include "ui/ui.h"

/* ---------- an agent of the roster (agents_list) ---------- */

typedef struct {
    double cost;
    int64_t duration, requests, tools, tokens;
    int64_t ctx_tokens, ctx_window; /* 0 = unknown */
    bool active;                    /* durationKind active */
} aghub_metrics_t;

bool aghub_metrics(const json_t *ref, aghub_metrics_t *m); /* hubRowMetrics; false: none reported */
/* owned: `1m5s active` (NULL without a duration), `$0.042 · 1m5s active · 4 req · 9 tools · 12K tok` */
char *aghub_duration(const aghub_metrics_t *m);
char *aghub_metrics_text(const aghub_metrics_t *m);
const char *aghub_task(const json_t *ref); /* agentTask, NULL: none */
char *aghub_task_summary(const char *task); /* owned */
char *aghub_current(const json_t *ref);    /* agentCurrent: its tool, last intent or activity; owned, NULL: none */
/* The model its work came from, without the provider; its reasoning level when it reasons, with that level's color. NULL: none. */
char *aghub_model(const json_t *ref, const char **level, tui_tc_t *color);

/* ---------- activity ---------- */

enum { AK_RESPONSE, AK_TOOL, AK_IRC, AK_LIFECYCLE };
enum { AS_NONE, AS_PENDING = UI_ACT_PENDING, AS_SUCCESS = UI_ACT_SUCCESS, AS_ERROR = UI_ACT_ERROR, AS_ABORTED = UI_ACT_ABORTED };

typedef struct {
    char *id, *agent;
    int64_t ts;
    int kind, status;
    char *title, *summary, *tool;
    bool intent; /* summaryIsToolIntent: the summary is a tool-call intent, shown by its label (omp 4d08e232b3) */
} aghub_act_t;
typedef VEC(aghub_act_t) aghub_acts_t;

const char *aghub_act_glyph(const aghub_act_t *r, tui_tc_t *color); /* activityGlyph */
const char *aghub_act_title(const aghub_act_t *r);
char *aghub_act_summary(const aghub_act_t *r); /* owned */

/* owned: `21:59:20`, `2023-11-14 21:13 +00:00`, and text on one line without control characters */
char *aghub_clock(int64_t ms);
char *aghub_datetime(int64_t ms);
char *aghub_line(const char *s);

/* ---------- the hub ---------- */

enum { AGHUB_AGENTS, AGHUB_ACTIVITY };                       /* section */
enum { AGHUB_ALL, AGHUB_ERRORS, AGHUB_RESPONSES, AGHUB_TOOLS }; /* filter */

typedef struct agent_hub {
    tui_component_t base;
    ui_t *u;
    int section;
    json_t *rows;     /* roster in display order */
    json_t *matched;  /* what the filter leaves of it, whatever its status; the same agents without `status` */
    json_t *ranks;    /* id -> [batch, statusOrder, lastActivity] frozen when first seen */
    int spawn_batches;
    bool opened;
    int sel, act_sel;
    bool follow;
    int filter;
    int scope;        /* all, agent, subtree */
    bool tree;
    ui_input_t agent_filter, act_search;
    bool agent_filter_editing, act_search_editing;
    char *notice;
    int detail_scroll;
    char *detail_id;
    int64_t last_left_tap;
    bool narrow_details;
    bool split;       /* last render's layout */
    aghub_acts_t acts;     /* every agent's merged rows */
    VEC(size_t) act_view; /* filtered rows (indices into acts) */
    json_t *depth, *parent, *last_sib; /* tree projection */
    int max_depth;
    int age_timer;
    struct atv *viewer;
    /* a Tern terminal only */
    const char *status;    /* the roster shows agents of this status, NULL: all */
    size_t total, running, idle, parked; /* agents of the session, without any filter */
    json_t *items, *act_items; /* as they were sent; NULL: to be made again */
    int refresh_timer;     /* registry changes since the last refresh */
    tui_scroll_req_t scrolled; /* of the preview */
} aghub_t;

const json_t *aghub_selected(const aghub_t *h); /* NULL: the roster is empty */
int aghub_children(const aghub_t *h, const char *id);
void aghub_refresh(aghub_t *h);          /* the registry read again; the selection stays on its agent */
void aghub_refresh_activity(aghub_t *h); /* the activity rows its filter, scope and search leave */
void aghub_show(aghub_t *h, int section);
void aghub_select(aghub_t *h, int row);
void aghub_toggle_follow(aghub_t *h);
void aghub_activate(aghub_t *h, const json_t *ref); /* the main view shows the agent and the hub closes */
void aghub_open_transcript(aghub_t *h, const char *id);
void aghub_revive(aghub_t *h);
void aghub_kill(aghub_t *h);
void aghub_close(aghub_t *h);

/* ---------- the transcript viewer ---------- */

typedef struct atv {
    tui_component_t base;
    ui_t *u;
    aghub_t *hub;
    char *id;
    tui_editor_t *ed; /* NULL: read-only */
    tui_container_t *body;
    size_t msg_count;  /* messages replayed into body */
    char *last_sig;    /* last message's shape (a streaming/changed tail rebuilds) */
    char *notice;
    char *model;
    int offset;        /* scroll offset into the body (rows from the top) */
    bool follow;       /* stick to the bottom */
    bool expanded;
    int timer;
    /* a Tern terminal only */
    json_t *entries;   /* what is replayed of the agent's session file; the cells show its live messages */
    struct {
        char *path;
        dev_t dev;
        ino_t ino;
        off_t size, read; /* of the file when it was read; up to the end of the last whole line */
        struct timespec mtime;
    } file;
    uint64_t rev;      /* of the description */
    char *meta;        /* the agent's state and progress as last described */
    int64_t reveal;    /* asks for the end of the page: when it opens and when a message sent from it shows */
    tui_scroll_req_t scrolled;
} atv_t;

void atv_close(atv_t *v, bool hub_too);
void atv_escape(atv_t *v); /* clears the draft, else closes */
char *atv_context_text(const json_t *progress); /* `12.5%/200K`, `25K` without a window; owned, NULL: unknown */

/* ---------- overlays/agent_hub.c, overlays/agent_transcript_viewer.c ---------- */

tui_node_t *aghub_describe(tui_component_t *c);
tui_node_t *aghub_focus(tui_component_t *c);
tui_node_t *atv_describe(tui_component_t *c);
tui_node_t *atv_focus(tui_component_t *c);
uint64_t atv_version(tui_component_t *c, int width);
void atv_poll(atv_t *v); /* the agent's transcript and state again: another description when they show differently */

#endif
