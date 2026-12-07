/* mcpelicit.c - MCP form elicitation through the session's form surface (omp mcp/elicitation.ts elicitHandler /
 * elicitFromUser): the decoded request becomes an HTML form, the submitted data is typed back to its schema and
 * checked against it, and answers that break it reopen the form as the user left it, with the problem stated in it. */
#include "app.h"

#include "coding/agents.h"
#include "mcp/elicit.h"
#include "mcp/mcp.h"

#include <pthread.h>

static tool_env_t *env_of(tool_ctx_t *ctx) {
    app_t *a = ctx ? ctx->app : NULL;
    return a && !a->opts.subagent ? a->env : NULL;
}

/* elicitHandler: a handler only where the session can show the user a form (the TUI, --mode rpc-ui, an ACP client
 * with form elicitation); print / JSON modes, tool calls in plain RPC and subagents declare no elicitation */
static bool can_elicit(tool_ctx_t *ctx) {
    tool_env_t *env = env_of(ctx);
    return env && env->subagent_depth == 0 && (env->can_prompt_user || env->ask_ui) && env->ui.form;
}

/* the form's signal: the call's abort, or a message the user sends (only the user's own message closes the form;
 * other steering is not an answer) */
typedef struct {
    agent_t *agent;
    volatile sig_atomic_t *call;
    volatile sig_atomic_t cancel, stop, steered;
} watch_t;

static bool aborted(const watch_t *w) { return (w->call && *w->call) || (w->agent && w->agent->cancel); }

static void *watch_main(void *p) {
    watch_t *w = p;
    while (!w->stop) {
        if (aborted(w)) w->cancel = 1;
        else if (w->agent && agent_tool_steering_signal(w->agent) && str_eq(agent_tool_interrupt_source(w->agent), "user")) {
            w->steered = 1;
            w->cancel = 1;
        }
        if (w->cancel) break;
        sleep_ms(20);
    }
    return NULL;
}

static json_t *action(const char *a, json_t *content) {
    json_t *r = json_obj();
    json_set_str(r, "action", a);
    if (content) json_set(r, "content", content);
    return r;
}

static json_t *elicit_from_user(tool_ctx_t *ctx, const char *server, const json_t *req, char **err) {
    tool_env_t *env = env_of(ctx);
    *err = NULL;
    watch_t w = {.agent = ctx->agent, .call = ctx->cancel};
    if (aborted(&w)) {
        *err = xstrdup("Aborted");
        return NULL;
    }
    pthread_t th;
    bool watching = pthread_create(&th, NULL, watch_main, &w) == 0;
    volatile sig_atomic_t *cancel = watching ? &w.cancel : ctx->cancel;
    json_t *draft = NULL, *result = NULL;
    char *problem = NULL;
    agents_user_wait(env, true);
    for (;;) {
        /* the form as the user last submitted it, and what was wrong with it: a reopened form shows both */
        char *html = mcp_elicit_form_html(server, req, draft, problem);
        bool timed_out = false;
        json_t *notes = NULL, *given = NULL;
        char *ferr = NULL;
        json_t *data = env->ui.form(env->ui.ud, html, 0, &timed_out, &notes, &given, cancel, &ferr);
        free(html);
        json_free(notes);
        json_free(given);
        if (aborted(&w)) {
            json_free(data);
            free(ferr);
            *err = xstrdup("Aborted");
            break;
        }
        if (ferr) {
            json_free(data);
            *err = ferr;
            break;
        }
        /* closed without a choice, closed by the user's message, or timed out with nobody answering: no answer */
        if (!data || timed_out) {
            json_free(data);
            result = action("cancel", NULL);
            break;
        }
        json_free(draft);
        draft = data;
        json_t *content = mcp_elicit_content(req, draft);
        free(problem);
        problem = mcp_elicit_problem(req, content);
        if (!problem) {
            result = action("accept", content);
            break;
        }
        json_free(content);
    }
    agents_user_wait(env, false);
    if (watching) {
        w.stop = 1;
        pthread_join(th, NULL);
    }
    free(problem);
    json_free(draft);
    return result;
}

static void install(void) {
    mcp_elicit_hooks_t h = {can_elicit, elicit_from_user};
    mcp_set_elicit_hooks(&h);
}

void app_mcp_elicit_install(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, install);
}
