/* agentcalls.c - see agentcalls.h */
#include "coding/agentcalls.h"

#include "tools/approval.h"

#define RECENT 5
#define ARGS_MAX 4096   /* a card shows 80 cells of it */
#define WRITING_MS 100  /* a call being written is read again this often */

static void call_free(agent_call_t *c) {
    free(c->id), free(c->tool), free(c->args), free(c->key), free(c->intent);
    *c = (agent_call_t){0};
}

void agent_calls_free(agent_calls_t *c) {
    agent_calls_end(c);
    for (size_t i = 0; i < c->recent.n; i++) call_free(&c->recent.v[i]);
    vec_free(&c->active);
    vec_free(&c->recent);
    *c = (agent_calls_t){0};
}

void agent_calls_end(agent_calls_t *c) {
    for (size_t i = 0; i < c->active.n; i++) call_free(&c->active.v[i]);
    c->active.n = c->current = 0;
    call_free(&c->writing);
}

static char *capped(const char *s) {
    size_t n = strlen(s);
    if (n > ARGS_MAX)
        for (n = ARGS_MAX; n && ((unsigned char)s[n] & 0xc0) == 0x80;) n--;
    return xstrndup(s, n);
}

/* extractToolArgsPreview, before it is cut to a row */
static void preview(agent_call_t *c, const json_t *args, const char *edit_mode) {
    static const char *const KEYS[] = {"command", "file_path", "path", "pattern", "query", "url", "task", "prompt"};
    if (str_eq(c->tool, "edit") || str_eq(c->tool, "apply_patch")) {
        strvec_t paths = {0};
        const char *path = json_get_str(args, "path");
        const json_t *edits = json_get_arr(args, "edits"), *e;
        if (json_get_str(args, "input")) edit_input_paths(str_eq(c->tool, "apply_patch") ? c->tool : edit_mode, args, &paths);
        if (!paths.n && edits) {
            if (path && *path) strvec_push(&paths, path);
            json_arr_foreach(edits, i, e) {
                const char *own = json_get_str(e, "path"), *to = json_get_str(e, "rename");
                if (own && *own && !strvec_contains(&paths, own)) strvec_push(&paths, own);
                if (to && *to && !strvec_contains(&paths, to)) strvec_push(&paths, to);
            }
        }
        if (paths.n) {
            char *all = strvec_join(&paths, ", ");
            c->args = capped(all);
            c->key = xstrdup("path");
            free(all);
        }
        strvec_free(&paths);
        if (c->args) return;
    }
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++) {
        const char *v = json_get_str(args, KEYS[i]);
        if (!v || !*v) continue;
        c->args = capped(v);
        c->key = xstrdup(KEYS[i]);
        return;
    }
}

static char *trimmed(const char *s) {
    char *t = s ? str_trim(s) : NULL;
    if (t && *t) return t;
    free(t);
    return NULL;
}

/* the lines of a diff an edit's result carries */
static void count_diff(agent_call_t *c, const tool_result_t *r) {
    const char *diff = r ? json_get_str(r->details, "diff") : NULL;
    for (const char *p = diff; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        c->added += *p == '+';
        c->removed += *p == '-';
    }
}

static bool ended(agent_calls_t *c, const agent_event_t *ev) {
    size_t at = 0;
    while (at < c->active.n && !str_eq(c->active.v[at].id, ev->tool_call_id)) at++;
    if (at == c->active.n) return false;
    agent_call_t done = c->active.v[at];
    memmove(&c->active.v[at], &c->active.v[at + 1], (c->active.n - at - 1) * sizeof done);
    c->active.n--;
    if (at == c->current) c->current = 0;
    else if (at < c->current) c->current--;
    done.failed = ev->is_error;
    done.started = now_ms();
    if (!ev->is_error && (str_eq(done.tool, "edit") || str_eq(done.tool, "apply_patch"))) count_diff(&done, ev->result);
    c->added += done.added;
    c->removed += done.removed;
    if (c->recent.n == RECENT) call_free(&vec_pop(&c->recent));
    vec_push(&c->recent, done);
    memmove(&c->recent.v[1], &c->recent.v[0], (c->recent.n - 1) * sizeof done);
    c->recent.v[0] = done;
    return true;
}

/* What the model writes now. A call it finished stays until it starts running; reasoning and prose clear it. */
static bool writing(agent_calls_t *c, const agent_event_t *ev, const char *edit_mode) {
    const ai_event_t *ai = ev->ai;
    if (!ai) return false;
    bool had = c->writing.tool != NULL;
    switch (ai->type) {
    case AI_EV_TEXT_START:
    case AI_EV_TEXT_DELTA:
    case AI_EV_THINKING_START:
    case AI_EV_THINKING_DELTA: call_free(&c->writing); return had;
    case AI_EV_TOOLCALL_START:
    case AI_EV_TOOLCALL_DELTA:
    case AI_EV_TOOLCALL_END: break;
    default: return false;
    }
    int64_t now = mono_ms();
    if (ai->type == AI_EV_TOOLCALL_DELTA && had && now - c->written_at < WRITING_MS) return false;
    const json_t *block = ai->block ? ai->block : json_at(json_get_arr(ev->message, "content"), (size_t)MAX(ai->content_index, 0));
    const char *tool = json_get_str(block, "name");
    if (!tool || !*tool) return false;
    const json_t *args = json_get_obj(block, "arguments");
    agent_call_t next = {.tool = xstrdup(tool), .intent = trimmed(json_get_str(args, "i"))};
    preview(&next, args, edit_mode);
    c->written_at = now;
    bool same = had && str_eq(next.tool, c->writing.tool) && str_eq(next.args, c->writing.args) && str_eq(next.key, c->writing.key) &&
                str_eq(next.intent, c->writing.intent);
    call_free(&c->writing);
    c->writing = next;
    return !same;
}

bool agent_calls_event(agent_calls_t *c, const agent_event_t *ev, const char *edit_mode) {
    if (ev->type == AGENT_EV_TOOL_START && ev->tool_name) {
        agent_call_t call = {.id = xstrdup(ev->tool_call_id ? ev->tool_call_id : ""), .tool = xstrdup(ev->tool_name),
                             .intent = trimmed(ev->intent), .started = now_ms()};
        preview(&call, ev->args, edit_mode);
        call_free(&c->writing);
        vec_push(&c->active, call);
        c->current = c->active.n - 1;
        return true;
    }
    if (ev->type == AGENT_EV_TOOL_END) return ended(c, ev);
    return ev->type == AGENT_EV_MESSAGE_UPDATE && writing(c, ev, edit_mode);
}

static json_t *call_json(const agent_call_t *c, bool done) {
    json_t *o = json_obj();
    json_set_str(o, "tool", c->tool);
    if (c->args) json_set_str(o, "args", c->args);
    if (c->key) json_set_str(o, "key", c->key);
    if (c->intent) json_set_str(o, "intent", c->intent);
    if (c->started) json_set_int(o, done ? "endMs" : "startMs", c->started);
    if (c->added) json_set_int(o, "added", c->added);
    if (c->removed) json_set_int(o, "removed", c->removed);
    if (c->failed) json_set_bool(o, "isError", true);
    return o;
}

json_t *agent_calls_json(const agent_calls_t *c) {
    json_t *o = json_obj(), *recent = json_arr();
    if (c->active.n) json_set(o, "current", call_json(&c->active.v[c->current], false));
    if (c->writing.tool) json_set(o, "writing", call_json(&c->writing, false));
    for (size_t i = 0; i < c->recent.n; i++) json_push(recent, call_json(&c->recent.v[i], true));
    json_set(o, "recent", recent);
    return o;
}
