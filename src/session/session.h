/* session.h - session persistence (JSONL tree, omp-compatible format v3). */
#ifndef OMC_SESSION_H
#define OMC_SESSION_H

#include <pthread.h>

#include "core/core.h"
#include "core/json.h"

#define SESSION_VERSION 3
#define SESSION_TITLE_SLOT_BYTES 256

typedef struct {
    json_t *header;    /* {type:"session", version, id, timestamp, cwd, title?, ...} */
    json_t *entries;   /* array of entries (owned), insertion order */
    char *leaf_id;     /* current leaf (NULL => empty/new root) */
    char *file;        /* absolute path of the .jsonl (NULL for in-memory) */
    char *dir;
    bool persist;
    bool on_disk;      /* header written */
    char *title;
    char *title_source;
    hmap_t by_id;      /* id -> json_t* entry (borrowed) */
    bool rewrite_required; /* an append failed: the next persist rewrites the whole file (omp #rewriteRequired) */
    bool disk_failed;      /* a failure since the last successful write was reported (omp #diskFailure) */
    char *persist_error;   /* failure text not yet taken by session_take_persist_error (owned) */
    char *last_persist_error; /* the latest failure's text (owned) */
    pthread_mutex_t *mu; /* recursive; see "Threads" below */
    int lease_fd;        /* the session's ownership lease this process holds: fd + 1; -1 another process held it */
    /* the journal directory's identity when appends started (device, inode, birth time): a journal missing from that
     * same directory was deleted alone and is republished; a removed or recreated directory stays removed (omp
     * SessionFileMissingError) */
    bool dir_known;
    uint64_t dir_dev, dir_ino;
    int64_t dir_btime_ns;
} session_t;

/* Threads: one thread writes a session at a time (its prompt worker, or the UI thread while no run is going) and may
 * read the fields above directly. Another thread (the UI while the worker runs: a transcript rebuild after a
 * compaction, the status line, /btw) reads only through the locked calls: session_current_path, session_leaf_dup,
 * session_title_dup, session_path_to, session_get, session_build_context*, ... Every mutation below holds the lock;
 * code that edits entries in place (compaction prune / shake) wraps the edit in session_lock/session_unlock. */
void session_lock(const session_t *s);
void session_unlock(const session_t *s);
json_t *session_current_path(const session_t *s); /* owned clone of root..leaf (empty array without a leaf) */
char *session_leaf_dup(const session_t *s);       /* owned copy of leaf_id, or NULL */
char *session_title_dup(const session_t *s);      /* owned copy of title, or NULL (NULL session: NULL) */
/* titleTextFromSkillPrompt of a user skill-prompt message (owned), else NULL */
char *session_skill_prompt_title(const json_t *message);

/* lifecycle */
session_t *session_create(const char *cwd, const char *session_dir); /* lazy file creation */
session_t *session_in_memory(const char *cwd);
session_t *session_create_file(const char *cwd, const char *file); /* persisted at `file` (lazy, like session_create) */
/* the session holds only startup metadata (model / thinking / tier entries): no conversation or extension state */
bool session_metadata_only(const session_t *s);
/* caller-chosen session ids (--session-id, RPC sessionId) */
bool session_id_valid(const char *id);                 /* a lowercase UUID */
void session_set_id(session_t *s, const char *id);     /* before the first write: the file name follows the id */
/* findSessionFileById: a session file carrying `id` in `dir`, then (global) every project's; owned or NULL */
char *session_file_by_id(const char *id, const char *dir, bool global);
/* resolveExplicitSessionId: 1 resume (a saved session in `dir`, resume >= 1, or elsewhere, resume 2), 0 create; -1 with
 * *err (owned) for a malformed id or one a saved session (outside the allowed scope) or a live process carries.
 * resume: 0 never, 1 local, 2 global */
int session_explicit_id(const char *id, const char *dir, int resume, char **err);
session_t *session_open(const char *path, char **err);
session_t *session_continue_recent(const char *cwd, const char *session_dir); /* NULL if none */
void session_free(session_t *s);

const char *session_id(const session_t *s);
const char *session_cwd(const session_t *s);
const char *session_short_id(const char *id); /* last 8 chars (random part of UUIDv7) */
char *session_dir_for_cwd(const char *cwd); /* ~/.omc/agent/sessions/<encoded> (owned) */

/* appends (return the new entry id, borrowed) */
const char *session_append_message(session_t *s, const json_t *message);
const char *session_append_model_change(session_t *s, const char *provider_model, const char *role);
/* model_change with omp's resolvedModelIsFallback flag (retry fallback hops use role "fallback") */
const char *session_append_model_change_ex(session_t *s, const char *provider_model, const char *role, bool is_fallback);
/* appendModelUsage: `entry` (owned, a model_usage record) as a child of the owner's parent (the leaf when the request
 * started; NULL = root). Off the active branch it records `activeLeafId` and keeps the leaf. A stale owner (another
 * session id, an unknown parent) journals nothing (NULL). has_owner false: an ordinary child of the leaf. */
const char *session_append_usage(session_t *s, json_t *entry, const char *owner_session, bool has_owner,
                                 const char *owner_parent);
/* append `entry` (owned) just before the leaf while the session is still in memory (the leaf is the newest entry and
 * nothing is on disk yet): the leaf is reparented under it, so it reads as written first; else an ordinary append */
const char *session_append_before_leaf(session_t *s, json_t *entry);
/* appendSamplingChange: journal the session's sampling overrides `{temperature?, topP?, topK?}` (owned) as a
 * `sampling_change` child of the leaf that keeps the leaf where it is (activeLeafId) */
const char *session_append_sampling_change(session_t *s, json_t *sampling);
/* getSamplingOverrides: the newest sampling_change snapshot on any branch (owned clone), NULL when none */
json_t *session_sampling_overrides(const session_t *s);
/* forEachActiveModelUsage: the `usage` of every model_usage entry on the active branch since the latest compaction's
 * kept window (or the latest /clear), oldest first (owned array of clones) */
json_t *session_active_usages(session_t *s);
/* a retry fallback's model_change: resolvedModelIsFallback plus `fallback: {from, trigger, reason?}` (ModelFallbackCause;
 * trigger request-error | agent-loop | usage-preflight | missing-credential) */
const char *session_append_fallback_change(session_t *s, const char *provider_model, const char *role, const char *from,
                                           const char *trigger, const char *reason);
const char *session_append_thinking_change(session_t *s, const char *level);
/* omp appendThinkingLevelChange(level, configured): NULL writes null; configured "auto" marks auto thinking */
const char *session_append_thinking_change_ex(session_t *s, const char *level, const char *configured);
const char *session_append_compaction(session_t *s, const char *summary, const char *first_kept_id,
                                      int64_t tokens_before, json_t *details);
/* appendCompaction with every optional field (NULL / -1 / false omit it); clones details and preserve_data */
typedef struct {
    const char *summary, *short_summary, *first_kept_id, *method, *replay_through_id;
    int64_t tokens_before, tokens_after;
    const json_t *details, *preserve_data;
    bool from_extension;
} session_compaction_t;
const char *session_append_compaction_ex(session_t *s, const session_compaction_t *c);
const char *session_append_branch_summary(session_t *s, const char *from_id, const char *summary);
const char *session_append_custom(session_t *s, const char *custom_type, json_t *data);
const char *session_append_custom_message(session_t *s, const char *custom_type, const char *content, bool display);
const char *session_append_label(session_t *s, const char *target_id, const char *label);
const char *session_append_reset_boundary(session_t *s);
const char *session_append_entry(session_t *s, json_t *entry); /* generic: sets id/parentId/timestamp */
void session_set_title(session_t *s, const char *title, const char *source);
int session_ensure_on_disk(session_t *s);
int session_rewrite(session_t *s); /* rewriteEntries: rewrite the whole file after in-place entry edits */
/* the first write failure since the session last reached the disk (disk full, read-only dir, ...), once: owned text or
 * NULL. Entries stay in memory and the next append rewrites the whole file (omp onPersistenceError). */
char *session_take_persist_error(session_t *s);
/* dispose: retry a pending rewrite once; owned error text when the store is still failing, else NULL */
char *session_persist_retry(session_t *s);

/* tree navigation */
json_t *session_get(const session_t *s, const char *id); /* borrowed */
void session_branch(session_t *s, const char *entry_id);   /* moves leaf */
void session_reset_leaf(session_t *s);
json_t *session_path_to(const session_t *s, const char *leaf_id); /* owned array of borrowed->cloned entries root..leaf */
/* SentImages #recorded: what the current branch's requests left out of their images since the prompt last started over (a
 * compaction, /clear): {"provider/id": {image key: true}} (owned). Kept as custom entries of this type, each written just before
 * the reply its request got: {model, evicted: [keys]} */
#define IMAGE_EVICTIONS_CUSTOM_TYPE "image-evictions"
json_t *session_image_evictions(const session_t *s);
/* writes what `evictions` (same shape) adds to the branch's record */
void session_record_image_evictions(session_t *s, const json_t *evictions);
/* assistantCacheUsage: prompt-cache counters of the session's own assistant turns on the active branch since the latest
 * compaction or /clear (no side requests, subagent rollups or earlier history) */
void session_assistant_cache_usage(const session_t *s, double *input, double *cache_read, double *cache_write);
json_t *session_children(const session_t *s, const char *id);      /* owned array of entries */

/* SessionEntryIndex.treePosition (omp c9f03a4657): where the active leaf sits in the tree once it is off the tip of a
 * single line. `branch_index`/`branch_count` (both 0 when absent): the path's branch at the deepest fork it passes
 * through, 1-based in timestamp order, counting only siblings whose subtree holds a user turn (besides the path's
 * own); `ahead`: user turns on the newest continuation below the leaf. False (the position is undefined) at the tip
 * of a session without forks. */
typedef struct {
    int branch_index, branch_count;
    int ahead;
} session_tree_pos_t;
bool session_tree_position(const session_t *s, session_tree_pos_t *out);

/* context reconstruction: messages for the LLM along the current leaf. Owned array.
 * Also reports latest model/thinking selections (owned strings, may be NULL). */
typedef struct {
    json_t *messages;
    char *model;         /* "provider/id" of the latest default-role model_change */
    /* getRestorableSessionModels: the model selectors a resume tries, in fallback order: the model of the last
     * model_change's role (a /switch pick, the plan model, a cycled role) before the default role's; just the default
     * after a default or retry-fallback change. The default falls back to the newest assistant message's model when no
     * default model_change was recorded (legacy sessions). Owned. */
    strvec_t restore_models;
    char *thinking;      /* level name; NULL when the path saved no choice (retry-fallback hop entries don't count) */
    char *thinking_configured; /* configured selector of the latest thinking entry ("auto"), may be NULL */
    bool has_service_tier;     /* the path has a service_tier_change entry */
    json_t *service_tier;      /* its serviceTier ({family: tier} or null), owned, may be NULL */
    int64_t compaction_tokens_before;
} session_context_t;
void session_build_context(const session_t *s, session_context_t *out);
/* buildSessionContext({model}): the context as a reader (provider + api) reads it. A compaction whose OpenAI remote
 * payload the reader cannot replay (another provider, or a non-Responses API) summarizes nothing for it, so the
 * context stands on the newest compaction it can read and carries the raw history behind the unreadable one.
 * NULL provider: the newest compaction. */
void session_build_context_as(const session_t *s, const char *provider, const char *api, session_context_t *out);
/* getReadableCompactionEntry: id of the newest compaction on the current branch the reader can read (borrowed from
 * the session's entries), or NULL */
const char *session_readable_compaction(const session_t *s, const char *provider, const char *api);
/* canReplayRemoteCompaction: whether a reader can replay a compaction entry's provider-native payload */
bool session_compaction_readable(const json_t *compaction, const char *provider, const char *api);
/* the same over an explicit root..leaf entry array (projections over a pending entry) */
void session_build_context_for(const json_t *path, session_context_t *out);
/* convertToLlm for a persisted message (custom roles: bash/python execution, hook messages); owned or NULL */
json_t *session_message_to_llm(const json_t *msg);
/* a message omp's agent state holds with role "user" (session-stats.ts userMessages): not a converted
 * bashExecution / pythonExecution / custom / hookMessage / fileMention (`sourceRole`) or a session summary */
bool session_message_is_user(const json_t *m);
/* the provider replay payload of a compaction entry: {type:"openaiResponsesHistory", provider, items}
 * (*openai_history set) or {type:"anthropicCompaction", ...}; owned or NULL */
json_t *session_compaction_payload(const json_t *compaction, bool *openai_history);
/* buildSessionContext({transcript: true}).messages: the whole display transcript of the current branch (or an explicit
 * root..leaf path), compacted turns included: persisted messages as stored, custom messages as `custom`, each
 * compaction inline as a `compactionSummary` (an older one's summary elided), branch summaries as `branchSummary`, so
 * turns number as in the file however often the context was compacted (omp bbd292745c). Owned. */
json_t *session_transcript(const session_t *s);
json_t *session_transcript_for(const json_t *path);
void session_context_free(session_context_t *c);

/* new branch file containing only root..leaf path (leaf NULL: the current leaf; "": an empty session). `trigger`
 * (header forkTrigger; NULL: none recorded) says what made it: rewind, edit, retry (automatic: going back in the
 * conversation, also recording forkedAt and branchOf), fork, btw, tan, transfer, collab, task, linked */
session_t *session_fork(const session_t *s, const char *leaf_id, const char *session_dir, const char *trigger);
/* the same under a caller-chosen id (--fork with --session-id); NULL new_id: a fresh one */
session_t *session_fork_id(const session_t *s, const char *leaf_id, const char *session_dir, const char *new_id,
                           const char *trigger);
/* isAutomaticForkTrigger: a fork made by going back in a conversation (rewind, edit, retry) */
bool session_fork_trigger_automatic(const char *trigger);
/* the header's forkBaseline {own, subagents}: the spend the fork's copy already holds (plus `tree_cost`, the subagent
 * tree it carries); the status line's cost counts above it (omp 7ec130f963) */
void session_set_fork_baseline(session_t *s, double tree_cost);
/* header providerPromptCacheKey: the prompt-cache key a fork inherits (its parent's own inherited one, else the parent's
 * id), so its first requests read the parent's cached prefix. Owned, NULL when none; the drop rewrites the file. */
char *session_prompt_cache_key(const session_t *s);
void session_drop_prompt_cache_key(session_t *s);

/* multi-root workspace: header.additionalDirectories, the roots beyond cwd (session-workspace.ts) */
char *session_normalize_workspace_dir(const char *dir, const char *base); /* ~ expanded, resolved (owned) */
strvec_t session_additional_dirs(const session_t *s);                     /* owned copy, in order */
/* addWorkspaceDirectory: 1 added, 0 already present (*resolved set either way, owned), -1 with *err (the cwd) */
int session_add_workspace_dir(session_t *s, const char *dir, char **resolved, char **err);
/* removeWorkspaceDirectory: 1 removed, 0 not an extra root; *resolved owned */
int session_remove_workspace_dir(session_t *s, const char *dir, char **resolved);
/* setAdditionalDirectories: normalized, deduped, cwd dropped; rewrites only when the list changed */
void session_set_additional_dirs(session_t *s, const strvec_t *dirs);
/* moveTo: relocate the session to `new_cwd` (its file, artifacts and local:// root move to that cwd's session
 * bucket; header cwd + previousSessionFiles updated). 0, or -1 with *err (owned) and nothing moved */
int session_move(session_t *s, const char *new_cwd, char **err);

/* session pins (<agent>/session-pins.json; session-pins.ts) */
bool session_is_pinned(const char *id);
int session_pin_toggle(const char *id, char **err); /* 1 pinned, 0 unpinned, -1 with *err */
int session_pin_clear(const char *id, char **err);  /* unpinSession: 1 it was pinned, 0 it was not, -1 with *err */
void session_pins_sync(void);                       /* reload the cached set from disk, picking up other instances' pins */
bool session_pin_cached(const char *id);            /* the cached set: cheap enough for a frame */

/* listing */
typedef struct {
    char *path;
    char *id;
    char *cwd;
    char *title;
    char *first_message;
    char *parent;       /* header parentSession (the session it was forked from: an id or a path), NULL none */
    char *fork_trigger; /* header forkTrigger when it names a known trigger, NULL none */
    char *branch_of;    /* header branchOf: the session a rewind, edit or retry branches off */
    int64_t mtime_ms;
    int64_t created_ms; /* header timestamp, 0 unknown */
    int message_count;
    char *link;         /* listed through this folder's link (/switch-folder): the link file; NULL for its own session */
} session_info_t;
typedef VEC(session_info_t) session_list_t;
int session_list(const char *dir, session_list_t *out);   /* one project dir with its linked sessions, newest first */
/* /switch-folder (omc-only): list the session file `target` in the project session dir `dir` too, by a link file there
 * (`<id>.link.json`); the session stays where it is. 0 (an existing link is refreshed), or -1 with *err (owned).
 * *link_out (optional) gets the link's path (owned). */
int session_link_here(const char *target, const char *dir, char **link_out, char **err);
/* whether the project session dir `dir` lists the session `id` through a link */
bool session_linked_in(const char *dir, const char *id);
/* isSessionLeaseHeld: whether a running process (this one included) writes the session with this id */
bool session_lease_held(const char *id);
/* dropOnCloseIfEmpty (omp 16ecbee2f7): delete the session file `file` when, re-read from disk, it still holds only
 * startup metadata (model / thinking / service-tier / mode changes, credential pins, session_activation) and no live
 * process holds its lease; returns whether it was deleted */
bool session_drop_if_metadata_only(const char *file);
/* a switch that reloads the session `from` holds (same id): `to` takes over its ownership lease with no gap another
 * process could claim it in (SessionManager commitSessionClaim); a no-op for another session */
void session_hand_over_lease(session_t *from, session_t *to);
int session_list_all(session_list_t *out);                /* all projects */
/* allProjectsRootFor: the store `all projects` means under `--session-dir <dir>` (owned); NULL: the default one, which a
 * directory of its own keeps (omp 6eb3256cda) */
char *session_store_of(const char *session_dir);
/* every session of a store (NULL: the default one); `titled`: the resume picker's first pass */
int session_list_store(const char *store, bool titled, session_list_t *out);
void session_list_free(session_list_t *l);
/* the resume picker's first pass: titled sessions only, from each file's header, without a content scan */
int session_list_titled(const char *dir, session_list_t *out);
bool session_dir_has_sessions(const char *dir); /* stops at the first valid session */
bool session_any_sessions(const char *store);   /* any project of a store (NULL: the default one) */
void session_list_remove(session_list_t *l, size_t i);
/* sessionDisplayName: the title, else the first message, else `Untitled · <time>` (owned; tools/session_url.c) */
char *session_info_display_name(const session_info_t *s);
char *session_resolve(const char *query, const char *cwd); /* id prefix / path -> file path (owned) */
char *session_recorded_cwd(const char *path);               /* the header's cwd of a session file (owned) or NULL */

/* export */
char *session_export_markdown(const session_t *s);
char *session_export_html(const session_t *s); /* omp's export document (session/export_html.c) */

#endif
