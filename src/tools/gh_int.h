/* gh_int.h - internals shared by gh.c (runner/views), gh_tool.c (`github` tool) and github.c (pr:// issue://). */
#ifndef OMC_GH_INT_H
#define OMC_GH_INT_H

#include "gh.h"

#include <stdarg.h>

/* JS-semantics helpers over JSON values */
char *gh_jsv(const json_t *v);                       /* `${v}`; NULL -> "undefined" (owned) */
bool gh_truthy(const json_t *v);                     /* Boolean(v); NULL = undefined */
const json_t *gh_nn(const json_t *v);                /* v ?? undefined */
const json_t *gh_oc(const json_t *obj, const char *key); /* obj?.key */
void gh_push(strvec_t *L, const char *label, const json_t *v); /* pushLine */
void gh_push_s(strvec_t *L, const char *label, const char *v);
void gh_push_i(strvec_t *L, const char *label, int64_t v);
void gh_push_b(strvec_t *L, const char *label, bool v);
char *gh_join_trim(const strvec_t *L);
char *gh_short_sha(const char *v);
char *gh_author(const json_t *a);
char *gh_labels(const json_t *labels);
char *gh_uri_component(const char *s); /* encodeURIComponent */
strvec_t gh_args(const char *first, ...); /* NULL-terminated */

typedef struct {
    char *host; /* NULL when the ref names none */
    char *slug; /* OWNER/REPO */
} gh_ref_t;
void gh_parse_ref(const char *repo, gh_ref_t *ref);
void gh_ref_free(gh_ref_t *ref);
char *gh_format_ref(const char *host, const char *slug);
void gh_api_host_args(strvec_t *args, const gh_ref_t *ref);
char *gh_repo_from_url(const char *value);
/* https://HOST/OWNER/REPO/<kind>/N[/...] -> N (and *repo `HOST/OWNER/REPO`), else -1 */
int64_t gh_parse_item_url(const char *value, const char *kind, char **repo);
bool gh_repo_slug_equals(const char *left, const char *right);
char *gh_repo_from_cwd(const char *cwd, char **err);                         /* fresh `gh repo view` */
char *gh_origin_repo(const char *cwd); /* resolveOriginRepo's repo: `origin` as `gh` resolves it, or NULL */
char *gh_resolve_repo(const char *cwd, const char *repo, const char *run_repo, char **err);
void gh_append_repo_flag(strvec_t *args, const char *repo, const char *identifier);

char *gh_format_issue(const json_t *d, const char *issue, bool comments);
char *gh_format_pr(const json_t *d, const char *pr, bool comments);

/* ---------- shared with the gitlab tool (gh_tool.c) ---------- */
typedef struct {
    const char *mime;
    int64_t w, h; /* -1 unknown */
} gh_img_meta_t;
typedef struct {
    char *path, *branch;
} gh_wt_entry_t;
typedef VEC(gh_wt_entry_t) gh_wt_list_t;

/* buildTextResult: text plus `\n\n<label>: local://<id>.log` when an artifact was saved */
void gh_text_result(tool_result_t *out, const char *text, const char *artifact_id, const char *label, bool useless);
bool gh_cancelled(tool_ctx_t *ctx);
bool gh_wait_ms(tool_ctx_t *ctx, int64_t ms); /* false when cancelled */
char *gh_fmt_bytes(int64_t n);                /* formatBytes */
bool gh_image_meta(const unsigned char *b, size_t n, gh_img_meta_t *m);
bool gh_probably_binary(const unsigned char *b, size_t n);
/* forgeFileContentResult: an image, UTF-8 text (reshaped by `select` when given: owned result) or a binary notice */
typedef char *(*gh_select_text_fn)(const char *text, void *ud);
void gh_forge_file_result(tool_env_t *env, const char *path, const char *b64, const char *src, gh_select_text_fn select,
                          void *select_ud, tool_result_t *out);
int64_t gh_search_limit(const json_t *args, char **err); /* resolveSearchLimit; -1 + *err */
bool gh_parse_datetime(const char *s, double *out);      /* Date.parse (ISO shapes), seconds */
char *gh_date_bound(const char *raw, char **err);        /* parseSearchDateBound */
/* git in `cwd` with the non-interactive env; stdout without trailing newlines, or NULL (+ *err when err) */
char *gh_git_out(const char *cwd, char **err, const char *first, ...);
char *gh_git_config_get(const char *root, const char *key);
bool gh_git_ref_exists(const char *root, const char *ref);
char *gh_git_repo_root(const char *cwd);
char *gh_git_primary_root(const char *root);
char *gh_git_current_branch(const char *root);
void gh_git_worktrees(const char *root, gh_wt_list_t *out);
void gh_wt_list_free(gh_wt_list_t *l);
char *gh_worktree_add(const char *root, const char *branch, const char *base, const gh_wt_list_t *wts, char **err);
char *gh_slugify(const char *s);
void gh_sections_join(strvec_t *L, char **sections, size_t n); /* joinSections */
char *gh_save_artifact(tool_env_t *env, const char *text);    /* saveArtifactText: id (owned) or NULL */
void gh_emit_update(tool_ctx_t *ctx, char *text, json_t *details); /* onUpdate; takes both */
bool gh_rate_limited(const char *err);                         /* GH_RATE_LIMIT_ERROR_PATTERN */

/* internal-URL parts (github.c; shared with mr.c) */
typedef struct {
    char *host;    /* raw authority ("" when none) */
    char *path;    /* raw path after the authority (may be "") */
    json_t *query; /* decoded search params: name -> first value */
} gh_iurl_t;
void gh_iurl_parse(const char *url, size_t scheme_len, gh_iurl_t *u);
void gh_iurl_free(gh_iurl_t *u);
/* splitInternalUrlSegments; false + *err on an empty/unsafe segment */
bool gh_split_segments(const gh_iurl_t *u, const char *scheme, strvec_t *out, char **err);
#endif
