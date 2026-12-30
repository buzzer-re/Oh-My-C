/* interceptor.h - toolInterceptor: block or redirect tool calls by regex patterns and judge questions
 * (omp tools/tool-interceptor.ts). */
#ifndef OMC_INTERCEPTOR_H
#define OMC_INTERCEPTOR_H

#include "tools.h"

typedef struct {
    const char *tool;
    const strvec_t *aliases;      /* other identities of the call (the approval policyKey); may be NULL */
    const char *policy;           /* the effective approval policy: "prompt" or "allow" (whenPolicy filter) */
    const json_t *args;           /* local pattern rules inspect these */
    const json_t *judgment_args;  /* the view the judge sees (NULL: args) */
    const strvec_t *available;    /* the session's tool names (gates suggestedTool) */
    volatile sig_atomic_t *cancel;
} tool_interceptor_call_t;

/* checkToolInterception against toolInterceptor.rules (the built-in rules when unset): the deny reason when a rule
 * blocks (owned; "" when the rule gives no message), NULL otherwise. *aborted: the caller's cancel ended the judge
 * request (the call is aborted, not allowed). */
char *tool_interceptor_check(tool_env_t *env, const tool_interceptor_call_t *call, bool *aborted);

/* the yes-probability at which a judged rule counts as violated */
#define JUDGED_RULE_THRESHOLD 0.7
/* jevPrefix: `text` cut to what one judgment takes (owned) */
char *judged_content(const char *text);

#endif
