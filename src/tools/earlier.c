/* earlier.c - waits on the earlier calls of a tool call's batch (port of omp coding-agent tools/earlier-calls.ts).
 *
 * The calls of one assistant message start together; a built-in tool whose result depends on an earlier call's effect
 * (a read after a shell command, a test run after an edit) waits here first, by its own effect through the shared rule
 * (tool_effect_waits_for) or for calls it names. Tools that can name the files a call touches (touched_files) wait only
 * for earlier calls on the same files, so edits to different files run side by side. */
#include "approval.h"
#include "tools.h"

#include <strings.h>

static bool observed_by(const tool_earlier_t *call, void *ud) {
    return tool_effect_waits_for((tool_effect_t)(intptr_t)ud, call->effect);
}

static bool every_call(const tool_earlier_t *call, void *ud) {
    (void)call;
    (void)ud;
    return true;
}

bool tools_wait_observed(tool_ctx_t *ctx, tool_effect_t effect) {
    return tool_ctx_wait_earlier(ctx, observed_by, (void *)(intptr_t)effect);
}

bool tools_wait_every(tool_ctx_t *ctx) { return tool_ctx_wait_earlier(ctx, every_call, NULL); }

/* the length of an absolute key's root (path.parse(key).root), 0 when the key is not absolute (a URL key) */
static size_t abs_root_len(const char *k) {
    if (k[0] == '/') return 1;
#ifdef _WIN32
    if (k[0] == '\\') return 1;
    if (((k[0] | 32) >= 'a' && (k[0] | 32) <= 'z') && k[1] == ':' && (k[2] == '\\' || k[2] == '/')) return 3;
#endif
    return 0;
}

/* containerKey: an archive or database member (`a.zip:dir/f.txt`) rewrites its container, so members of one container
 * share its key; URL keys stay whole. Returns the key's length up to the container. */
static size_t container_len(const char *k) {
    size_t root = abs_root_len(k), n = strlen(k);
    if (!root) return n;
    const char *c = strchr(k + root, ':');
    return c ? (size_t)(c - k) : n;
}

/* isWithin: `inner` is `outer` or lies under it, `outer` taken as a directory */
static bool is_within(const char *outer, size_t on, const char *inner, size_t in) {
    if (in < on || strncmp(inner, outer, on) != 0) return false;
    if (in == on || (on && (outer[on - 1] == '/' || outer[on - 1] == '\\'))) return true;
    return inner[on] == '/' || inner[on] == '\\';
}

static bool files_overlap(const strvec_t *ours, const strvec_t *theirs) {
    for (size_t i = 0; i < ours->n; i++) {
        size_t on = container_len(ours->v[i]);
        for (size_t k = 0; k < theirs->n; k++) {
            size_t in = container_len(theirs->v[k]);
            if (is_within(ours->v[i], on, theirs->v[k], in) || is_within(theirs->v[k], in, ours->v[i], on)) return true;
        }
    }
    return false;
}

typedef struct {
    tool_effect_t effect;
    const strvec_t *files; /* NULL: unknown */
} file_order_t;

/* fileOrder: the earlier calls the effect rule orders this one after, except earlier reads and writes that name only
 * other files. Commands may touch any file; unknown files on either side count as overlapping. */
static bool file_order(const tool_earlier_t *call, void *ud) {
    const file_order_t *o = ud;
    if (!tool_effect_waits_for(o->effect, call->effect)) return false;
    if (call->effect == TOOL_EFFECT_EXEC || !o->files || !call->tool || !call->tool->touched_files) return true;
    strvec_t theirs = {0};
    bool known = call->tool->touched_files(call->tool, call->args, &theirs);
    bool r = !known || files_overlap(o->files, &theirs);
    strvec_free(&theirs);
    return r;
}

bool tools_wait_files(tool_ctx_t *ctx, tool_effect_t effect, const strvec_t *files) {
    file_order_t o = {effect, files};
    return tool_ctx_wait_earlier(ctx, file_order, &o);
}

bool tools_wait_touched(tool_ctx_t *ctx, agent_tool_t *self, tool_effect_t effect, const json_t *args) {
    if (!ctx || !ctx->batch || !ctx->batch_index) return true;
    strvec_t files = {0};
    bool known = self->touched_files && self->touched_files(self, args, &files);
    bool r = tools_wait_files(ctx, effect, known ? &files : NULL);
    strvec_free(&files);
    return r;
}

bool tools_touches_nothing(agent_tool_t *self, const json_t *args, strvec_t *out) {
    (void)self;
    (void)args;
    (void)out;
    return true;
}

/* the approval cache keys of a call; false (unknown) when there are none */
static bool approval_targets(agent_tool_t *self, const json_t *args, strvec_t *out) {
    approval_call_t c = {self->ud, NULL, self->name, args};
    approval_cache_targets(&c, out);
    return out->n > 0;
}

/* a `conflict://` target rewrites its backing file, which omc does not name here: unknown, so it stays ordered with
 * every earlier and later call on files */
static bool conflict_target(const char *p) { return p && strstr(p, "conflict://") != NULL; }

/* EditTool / WriteTool touchedFiles: the files the payload writes, keyed as approval grants key them */
bool tools_write_touched(agent_tool_t *self, const json_t *args, strvec_t *out) {
    if (conflict_target(json_get_str(args, "path"))) return false;
    return approval_targets(self, args, out);
}

/* ReadTool touchedFiles: none for one web URL, unknown for a `;` list, else the file or folder it looks at */
bool tools_read_touched(agent_tool_t *self, const json_t *args, strvec_t *out) {
    const char *p = json_get_str(args, "path");
    if (!p) p = "";
    if (strchr(p, ';')) return false;
    if (!strncasecmp(p, "http://", 7) || !strncasecmp(p, "https://", 8)) return true;
    if (conflict_target(p)) return false;
    return approval_targets(self, args, out);
}
