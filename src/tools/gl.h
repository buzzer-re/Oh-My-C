/* gl.h - GitLab CLI (`glab`) runner, project references, API helpers and MR views (ports of omp's
 * utils/gitlab.ts, tools/glab-mr.ts, tools/gl-common.ts and tools/gl-view.ts). Shared by the `mr://` reader (mr.c)
 * and the `gitlab` tool (gl_tool.c, gl_ci.c). */
#ifndef OMC_GL_H
#define OMC_GL_H

#include "tools/gh.h"

/* `glab` on PATH (gitlab.available()) */
bool gl_available(void);

/* gitlab.run: `glab args…` in cwd with the non-interactive forge env; -1 + *err when glab is missing / timed out */
int gl_run(const char *cwd, const strvec_t *args, bool trim, gh_res_t *r, char **err);
/* gitlab.json / gitlab.text: NULL + *err (owned ToolError message) on failure */
json_t *gl_json(const char *cwd, const strvec_t *args, char **err);
char *gl_text(const char *cwd, const strvec_t *args, bool trim, char **err);

/* GITLAB_PATH_SEGMENT_PATTERN, GITLAB_HOST_PATTERN, isGitlabHostSegment */
bool gl_segment_ok(const char *s);
bool gl_host_ok(const char *s);
bool gl_is_host_segment(const char *s);
/* parseGitlabProjectWebUrl: `<host>/<namespace…>/<project>` (owned) or NULL */
char *gl_project_from_web_url(const char *url);

/* `<host>/<group…>/<project>` (or a group) reference */
typedef struct {
    char *host, *path, *full;
} gl_ref_t;
void gl_ref_free(gl_ref_t *r);

/* resolveDefaultGitlabProjectMemoized: `glab repo view` for cwd (owned) or NULL + *err */
char *gl_default_project(const char *cwd, char **err);
/* assertGitlabHostTrustedForEnvToken: false + *err when a glab token env var would reach an untrusted host */
bool gl_host_trusted(const char *host, const char *cwd, char **err);
/* defaultGitlabHost (owned) */
char *gl_default_host(const char *cwd);
bool gl_has_explicit_host(const char *raw, int min_segments);
bool gl_parse_project_ref(const char *raw, const char *fallback_host, gl_ref_t *out, char **err);
bool gl_parse_group_ref(const char *raw, const char *fallback_host, gl_ref_t *out, char **err);
bool gl_parse_canonical(const char *project, gl_ref_t *out, char **err);
/* requireConsistentUrlProject over n candidates (NULL entries skipped); *out owned or NULL */
bool gl_consistent_url_project(const char *const *projects, size_t n, char **out, char **err);
/* resolveGitlabProject (explicit `repo`, URL-derived project, else the checkout's project) */
bool gl_resolve_project(const char *cwd, const char *explicit_repo, const char *url_project, gl_ref_t *out, char **err);
/* parseGitlabMrUrl / IssueUrl / PipelineUrl / JobUrl: the id (-1 when none) and *project (owned or NULL) */
int64_t gl_parse_resource_url(const char *value, const char *resource, char **project);

/* glab api: `query` is an ordered object (null values skipped, arrays repeat the key), `body` JSON or NULL */
json_t *gl_api_json(const char *cwd, const char *host, const char *endpoint, const char *method, const json_t *query,
                    const json_t *body, char **err);
char *gl_api_text(const char *cwd, const char *host, const char *endpoint, const json_t *query, bool trim, char **err);
/* glabApiPaginatedWithMeta: concatenated pages (owned array) or NULL + *err */
json_t *gl_api_paginated(const char *cwd, const char *host, const char *endpoint, const json_t *query, int max_pages,
                         bool *truncated, char **err);
char *gl_encode(const char *s); /* encodeURIComponent */
/* resolveGitlabMrIid; -1 + *err */
int64_t gl_resolve_mr_iid(const char *cwd, const gl_ref_t *ref, const char *mr, char **err);
/* requireSingleMrIdentifier: false + *err when `mr` is an array; *out the trimmed string or NULL */
bool gl_single_mr(const json_t *mr, const char *op, char **out, char **err);
/* requireCurrentGitBranch (owned) or NULL + *err */
char *gl_current_branch(const char *cwd, char **err);

/* formatGlUser / formatGlUsers / formatGlLabels (owned or NULL) */
char *gl_user(const json_t *u);
char *gl_users(const json_t *users);
char *gl_labels(const json_t *labels);

/* gl-view.ts */
bool gl_discussion_unresolved(const json_t *d);
bool gl_discussion_resolved(const json_t *d);
void gl_format_discussions(strvec_t *L, const json_t *discussions, bool unresolved_only, bool include_system);
/* fetchMrViewFresh payload {mr, approvals?, discussions?} (owned) or NULL + *err; asserts host trust first */
json_t *gl_fetch_mr_view(const char *cwd, const char *project, int64_t iid, bool comments, char **err);
char *gl_format_mr_view(const json_t *payload, bool unresolved_only);
/* fetchMrDiffFresh: the verbatim `glab mr diff --raw` text (owned) or NULL + *err; asserts host trust first */
char *gl_mr_diff_text(const char *cwd, const char *project, int64_t iid, char **err);

/* the `gitlab` tool (gl_tool.c); NULL when glab is not on PATH */
agent_tool_t *tool_gitlab_new(tool_env_t *env);

#endif
