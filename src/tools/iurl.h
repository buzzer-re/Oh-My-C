/* iurl.h - router-handled internal URLs of the read/write tools that are not file-backed:
 *   conflict://  git merge-conflict blocks registered by `read` (internal-urls/conflict-protocol.ts,
 *                tools/conflict-detect.ts, tools/conflict-uri.ts; conflict.c)
 *   cfg://       the agent's view of the settings registry (internal-urls/cfg-protocol.ts; cfg_url.c) */
#ifndef OMC_IURL_H
#define OMC_IURL_H

#include "tools.h"

/* Read a router URL handled here (conflict://; cfg:// renders through read.c's resource pipeline with
 * cfg_resolve). Returns false when `path` is not one of them; otherwise fills `out` (errors included). */
bool iurl_read(tool_env_t *env, const char *path, tool_result_t *out);
/* Write a router URL handled here; false when `path` is not one of them. `content` may be NULL. */
bool iurl_write(tool_env_t *env, const char *path, const char *content, tool_result_t *out);

/* ---------- conflict:// ---------- */
typedef struct conflict_history conflict_history_t;
void conflict_history_free(conflict_history_t *h);
/* `read` of a mutable text window: register its complete blocks and return the warning footer (owned, starts with
 * "\n") or NULL when the window has none. lines are the shown file lines, first_line their 1-based number. */
char *conflict_on_read(tool_env_t *env, const char *abs, const char *display, const strvec_t *lines, int64_t first_line,
                       int *count);
/* `<path>:conflicts` selector: scan the whole file, register every block, return the summary text (owned). */
char *conflict_read_summary(tool_env_t *env, const char *abs, const char *display, int *count);
/* `<file>:conflict://N` -> `conflict://N` plus the note (owned) the model sees; NULL when no prefix */
char *conflict_recover_prefix(const char *raw, char **note);

/* ---------- cfg:// ---------- */
/* render a cfg:// URL (no line selector) as text (owned) with details {cfg: {path, count, modified}}; NULL with *err */
char *cfg_resolve(const char *url, json_t **details, char **err);
/* settings approval UI: the top-level interactive session (omp settingsApproval) */
bool cfg_settings_approval(const tool_env_t *env);
/* omp's settings registry (assets/config/settings-registry.json, registry order): borrowed array of
 * {id, type, tab, order, default?, values?, description?, credential?, env?} */
const json_t *cfg_registry(void);
const json_t *cfg_setting(const char *id); /* registry entry or NULL (borrowed) */
/* Setting.parse for `id` (owned value, or NULL with *err) */
json_t *cfg_parse(const json_t *setting, const char *text, char **err);
/* the effective value omp reports: configured layers, else the registry default (borrowed; NULL = undefined) */
const json_t *cfg_value(const json_t *setting);

/* ---------- git:// (git_url.c) ---------- */
typedef struct {
    char *content; /* the resource (owned) */
    size_t len;
    bool immutable; /* a commit or range named by full shas, or anything git://show returns */
    bool binary;    /* git://show of a non-UTF-8 blob or a PDF: bytes `read` decodes like a local file */
    char *name;     /* git://show of a blob: its file name (owned), for the file pipeline */
} git_resource_t;
struct artifact_store;
/* resolve a git:// URL (selectors peeled) for the repository of `cwd`; `spill` (may be NULL) saves patches past 64 KiB as
 * local://<N>.log. 0 with *out, -1 with *err (owned) */
int git_url_resolve(const char *cwd, struct artifact_store *spill, const char *url, git_resource_t *out, char **err);
void git_resource_free(git_resource_t *r);

/* ---------- session:// (session_url.c) ---------- */
/* resolve a session:// URL (selectors peeled): the Markdown resource and its session file (*source_path, NULL for the
 * listing), owned; -1 with *err (owned) */
int session_url_resolve(const char *cwd, const char *url, char **content, char **source_path, char **err);

#endif
