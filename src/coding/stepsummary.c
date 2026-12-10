/* stepsummary.c - see stepsummary.h */
#include "coding/stepsummary.h"

#include "ai/ai.h"
#include "coding/sidereq.h"
#include "prompt/template.h"
#include "session/dump.h"
#include "text/rxbt.h"
#include "tools/jobtext.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>

/* hard cap; a caption is ~20 tokens, the headroom covers backends that ignore disableReasoning */
#define MAX_TOKENS 512
/* a caption that lands later than this is not worth the wait */
#define TIMEOUT_MS 15000
/* longest digest sent, in UTF-16 units */
#define DIGEST_MAX_CHARS 6000

char *step_summary_digest(const json_t *step, const json_t *tool_results) {
    json_t *msgs = json_arr(), *r;
    json_push(msgs, json_clone(step));
    json_arr_foreach((json_t *)tool_results, i, r) json_push(msgs, json_clone(r));
    dump_hist_opts_t o = {.include_tool_intent = true, .expand_tool_io = true};
    char *d = dump_history_markdown_ex(msgs, &o);
    json_free(msgs);
    size_t n = strlen(d);
    while (n && isspace((unsigned char)d[n - 1])) n--;
    d[n] = 0;
    char *cut = job_truncate(d, DIGEST_MAX_CHARS);
    free(d);
    return cut;
}

/* A code span (kept whole, so a glob inside it is never read as emphasis), or paired emphasis (`*x*`, `**x**`,
 * `***x***`) whose marks touch neither a word, a path, nor another star, and whose text neither starts with a space or
 * star (nor, after a single star, a dot) nor ends with a space or star. So a path glob (`src/` and two stars),
 * `*.ts,*.tsx` and `2*3` keep their stars while `**.env**` loses them. (JavaScript's \w is ASCII.) */
static const char EMPHASIS_RE[] = "(`[^`\\n]*`)|(?<![A-Za-z0-9_*/.\\\\])(\\*{1,3})(?![\\s*])(?!(?<=(?:^|[^*])\\*)\\.)"
                                  "([^\\n]*?[^\\s*])\\2(?![A-Za-z0-9_*/]|\\.\\S)";

static pthread_once_t g_rx_once = PTHREAD_ONCE_INIT;
static rxbt_t *g_emphasis;

static void compile_rx(void) { g_emphasis = rxbt_compile(EMPHASIS_RE, 0, NULL); }

char *step_summary_normalize(const char *reply) {
    if (!reply) return NULL;
    pthread_once(&g_rx_once, compile_rx);
    /* emphasis and code marks go first so the label, quote and period checks see bare text. Only paired marks go: a
     * glob's `*` stays, and `_` stays because captions name snake_case identifiers. */
    sb_t b = SB_INIT;
    size_t len = strlen(reply), pos = 0;
    ptrdiff_t caps[8];
    while (g_emphasis && pos <= len && rxbt_search(g_emphasis, reply, len, pos, caps, 8)) {
        sb_appendn(&b, reply + pos, (size_t)caps[0] - pos);
        int g = caps[2] >= 0 ? 1 : 3; /* code ?? text */
        sb_appendn(&b, reply + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]));
        pos = (size_t)caps[1];
    }
    if (pos < len) sb_appendn(&b, reply + pos, len - pos);
    /* /`([^`\n]*)`/g -> $1 */
    const char *s = sb_cstr(&b);
    sb_t plain = SB_INIT;
    for (const char *p = s; *p;) {
        if (*p == '`') {
            const char *e = p + 1;
            while (*e && *e != '`' && *e != '\n') e++;
            if (*e == '`') {
                sb_appendn(&plain, p + 1, (size_t)(e - p - 1));
                p = e + 1;
                continue;
            }
        }
        sb_putc(&plain, *p++);
    }
    sb_free(&b);
    char *r = caption_normalize(sb_cstr(&plain), STEP_CAPTION_MAX_WIDTH);
    sb_free(&plain);
    return r;
}

char *step_summary_key(double timestamp) { return xasprintf("%.0f", timestamp); }

json_t *step_summaries_from_usage(const json_t *branch, const json_t *entries) {
    /* each branch entry's step: the latest assistant message at or before it */
    hmap_t step_of;
    hmap_init(&step_of);
    char *step = NULL;
    const json_t *e;
    json_arr_foreach((json_t *)branch, i, e) {
        const json_t *m = json_get(e, "message");
        if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), "assistant")) {
            free(step);
            step = step_summary_key(json_get_num(m, "timestamp", 0));
        }
        if (step && json_get_str(e, "id")) hmap_put(&step_of, json_get_str(e, "id"), xstrdup(step));
    }
    free(step);
    json_t *out = json_obj();
    json_arr_foreach((json_t *)entries, i, e) {
        if (!str_eq(json_get_str(e, "type"), "model_usage") || !str_eq(json_get_str(e, "purpose"), STEP_SUMMARY_PURPOSE)) continue;
        const char *stop = json_get_str(e, "stopReason");
        if (str_eq(stop, "error") || str_eq(stop, "aborted")) continue;
        const char *reply = json_get_str(json_get_obj(e, "completion"), "reply");
        const char *parent = json_get_str(e, "parentId");
        const char *at = parent ? hmap_get(&step_of, parent) : NULL;
        if (!reply || !*reply || !at) continue;
        char *summary = step_summary_normalize(reply);
        if (summary) json_set(out, at, json_str_own(summary));
    }
    hmap_free(&step_of, free);
    return out;
}

typedef struct {
    app_t *app;
    char *digest;
    app_usage_owner_t owner;
    char *provider;
    void (*done)(void *ud, char *caption);
    void *ud;
} request_t;

/* only the reply is journaled: the digest is never stored */
static void journal(void *ud, const json_t *msg) {
    request_t *rq = ud;
    app_journal_completion(rq->app, STEP_SUMMARY_PURPOSE, "tiny", msg, &rq->owner, true, NULL);
}

static void *request_thread(void *p) {
    request_t *rq = p;
    char *system = prompt_render("coding-agent/prompts/system/step-summary.md", NULL);
    /* a dedicated routing id keeps caption traffic out of the foreground conversation's provider state */
    char *routing = rq->owner.session ? xasprintf("%s-step-summary", rq->owner.session) : NULL;
    side_request_t sr = {.role = "tiny",
                         .system_prompt = system ? system : "",
                         .prompt = rq->digest,
                         .max_tokens = MAX_TOKENS,
                         .temperature = 0,
                         .routing_session_id = routing,
                         .oneshot_kind = "step_summary",
                         /* a local primary is an explicit on-device boundary */
                         .local_boundary = true,
                         /* a caption never takes a rationed slot the conversation's next request could be waiting for */
                         .avoid_capped_providers = true,
                         .prepare_stream_options = true,
                         .session_provider = rq->provider,
                         .timeout_ms = TIMEOUT_MS,
                         .on_usage = journal,
                         .ud = rq};
    char *err = NULL;
    json_t *r = side_request_complete(&sr, &err);
    char *caption = NULL;
    if (r) {
        char *text = ai_message_text(r);
        caption = step_summary_normalize(text);
        free(text);
    } else if (err) {
        LOGD("step-summary: caption dropped: %s", err);
    }
    json_free(r);
    free(err);
    free(routing);
    free(system);
    rq->done(rq->ud, caption);
    app_usage_owner_free(&rq->owner);
    free(rq->digest);
    free(rq->provider);
    free(rq);
    return NULL;
}

/* the session entry of the step's last tool result, so the caption attaches to its step even when the session already
 * moved on to the next one (owned), NULL when it is not persisted */
static char *step_anchor(session_t *s, const json_t *tool_results) {
    size_t n = json_len(tool_results);
    const char *call = n ? json_get_str(json_at(tool_results, n - 1), "toolCallId") : NULL;
    if (!s || !call) return NULL;
    char *id = NULL;
    session_lock(s);
    for (size_t i = json_len(s->entries); i-- > 0 && !id;) {
        const json_t *e = json_at(s->entries, i), *m = json_get(e, "message");
        if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), "toolResult") &&
            str_eq(json_get_str(m, "toolCallId"), call) && json_get_str(e, "id"))
            id = xstrdup(json_get_str(e, "id"));
    }
    session_unlock(s);
    return id;
}

void step_summary_request(app_t *a, const json_t *step, const json_t *tool_results, void (*done)(void *ud, char *caption),
                          void *ud) {
    request_t *rq = xcalloc(1, sizeof *rq);
    rq->app = a;
    rq->digest = step_summary_digest(step, tool_results);
    /* journalCompletion after the step's messages were persisted: on the step itself */
    app_usage_owner(a, &rq->owner);
    char *anchor = rq->owner.set ? step_anchor(a->session, tool_results) : NULL;
    if (anchor) {
        free(rq->owner.parent);
        rq->owner.parent = anchor;
    }
    /* offline mode keeps side requests on the session's provider, like the session's own stream */
    rq->provider = a->model ? xstrdup(a->model->provider) : NULL;
    rq->done = done;
    rq->ud = ud;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, request_thread, rq) != 0) {
        done(ud, NULL);
        app_usage_owner_free(&rq->owner);
        free(rq->digest);
        free(rq->provider);
        free(rq);
    }
    pthread_attr_destroy(&attr);
}
