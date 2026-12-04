/* gl_int.h - internals shared by the `gitlab` tool's files (gl_tool.c, gl_ci.c). */
#ifndef OMC_GL_INT_H
#define OMC_GL_INT_H

#include "tools/gh_int.h"
#include "tools/gl.h"

/* normalizeOptionalString(args[key]) (owned or NULL) */
char *gl_opt(const json_t *args, const char *key);
/* a ToolError: the message as the tool's error result (takes msg) */
void gl_fail(tool_result_t *out, char *msg);
/* buildGlTextResult: text (+ artifact reference), details (taken; may be NULL), useless flag */
void gl_result(tool_result_t *out, const char *text, json_t *details, const char *artifact_id, const char *artifact_label,
               bool useless);
/* details helpers: set when present */
void gl_det_str(json_t *d, const char *k, const char *v);
void gl_det_json(json_t *d, const char *k, const json_t *v); /* clones; skipped when NULL */
/* toGitlabIsoDateBound (owned) or NULL + *err */
char *gl_iso_date_bound(const char *raw, bool end, char **err);

/* gl-ci.ts ops */
void gl_op_pipeline_list(tool_env_t *env, const json_t *args, tool_result_t *out);
void gl_op_pipeline_view(tool_env_t *env, const json_t *args, tool_result_t *out);
void gl_op_pipeline_watch(tool_env_t *env, tool_ctx_t *ctx, const json_t *args, tool_result_t *out);
void gl_op_job_log(tool_env_t *env, const json_t *args, tool_result_t *out);
void gl_op_job_retry(tool_env_t *env, const json_t *args, tool_result_t *out);
void gl_op_ci_lint(tool_env_t *env, const json_t *args, tool_result_t *out);

#endif
