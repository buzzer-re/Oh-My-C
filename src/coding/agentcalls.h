/* agentcalls.h - the calls a subagent runs, writes and made last, for the tray's cards (port of what the run monitor of omp
 * task/executor.ts keeps in AgentProgress: activeTools, recentTools and streaming). The caller locks. */
#ifndef OMC_CODING_AGENTCALLS_H
#define OMC_CODING_AGENTCALLS_H

#include "agent/agent.h"

typedef struct {
    char *id, *tool, *args, *key, *intent; /* `args`: the argument that tells what it acts on, `key` its name; may be NULL */
    int64_t started;                       /* epoch ms; when it ended, once it did */
    int64_t added, removed;                /* lines a finished edit changed */
    bool failed;
} agent_call_t;

typedef struct {
    VEC(agent_call_t) active; /* running, in the order they started */
    size_t current;           /* the one shown: the newest started until it ends, then the oldest left */
    VEC(agent_call_t) recent; /* finished, newest first, at most 5 */
    agent_call_t writing;     /* the call the model is writing (tool NULL: none) */
    int64_t written_at;       /* when its arguments were last read */
    int64_t added, removed;   /* lines all edits of the run changed */
} agent_calls_t;

/* Folds one event of the agent's run in; `edit_mode` as in tool_env_t. True when what a card shows changed. */
bool agent_calls_event(agent_calls_t *c, const agent_event_t *ev, const char *edit_mode);
void agent_calls_end(agent_calls_t *c);  /* the run ended: nothing runs or is written any more */
void agent_calls_free(agent_calls_t *c); /* also for the next run's start */
/* {current?, writing?, recent: []} of {tool, args?, key?, intent?, startMs | endMs, added?, removed?, isError?}; owned */
json_t *agent_calls_json(const agent_calls_t *c);

#endif
