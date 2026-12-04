/* imgquestion.c - `read <image>?q=<question>` (port of omp utils/image-question.ts): pick a vision-capable model
 * (images.questionRouting, models.offline), ask it with image-question-system.md under images.questionTimeoutMs, and
 * journal the request as a model_usage entry of purpose "image-question". */
#include "coding/imgquestion.h"
#include "coding/app.h"
#include "coding/costgate.h"
#include "config/model_resolver.h"
#include "config/settings.h"
#include "prompt/template.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>

bool imgq_active_only(void) { return str_eq(settings_str("images.questionRouting", "auto"), "active"); }

/* sendsImageInputOnWire (vision-guard.ts): the pi-native transport carries the declared input; the Chat Completions
 * paths (openai-completions, openrouter with PI_OPENROUTER_RESPONSES=0) drop images a stripImageInput model gets */
static bool on_wire(const ai_model_t *m) {
    if (!m || !m->input_image) return false;
    if (str_eq(json_get_str(m->raw, "transport"), "pi-native")) return true;
    const char *or = getenv("PI_OPENROUTER_RESPONSES");
    bool guarded = str_eq(m->api, "openai-completions") || (str_eq(m->api, "openrouter") && or && !strcmp(or, "0"));
    return !guarded || !model_compat_bool(m, "stripImageInput", false);
}

/* resolvePattern: the role alias expanded, then resolveModelFromString over the candidate pool */
static const ai_model_t *resolve_pattern(const char *pattern, const mr_pool_t *pool) {
    if (!pattern) return NULL;
    char *expanded = mr_expand_role_alias(pattern);
    const ai_model_t *m = mr_resolve_string(expanded, pool);
    free(expanded);
    return m;
}

const ai_model_t *imgq_resolve(const ai_model_t *active, char **selected_pattern, char **err) {
    *selected_pattern = NULL;
    *err = NULL;
    char *active_pattern = active ? mr_model_key(active) : NULL;
    if (imgq_active_only()) {
        if (!active) {
            *err = xstrdup("Image questions are limited to the active model (images.questionRouting=active), and it could "
                           "not be resolved.");
            return NULL;
        }
        if (!on_wire(active)) {
            *err = xasprintf("Active model %s/%s does not support image input, and images.questionRouting=active keeps "
                             "image questions on the active model.",
                             active->provider, active->id);
            free(active_pattern);
            return NULL;
        }
        *selected_pattern = active_pattern;
        return active;
    }

    /* offline mode reads only the active provider's catalog; an empty one reaches the offline error below */
    bool offline = settings_bool("models.offline", false);
    const char *offline_provider = offline && active ? active->provider : NULL;
    mr_pool_t pool = {0};
    if (!offline) {
        mr_pool_available(&pool, "chat");
        if (!pool.n) {
            *err = xstrdup("No models available for image questions.");
            free(active_pattern);
            return NULL;
        }
    } else if (offline_provider) {
        mr_pool_t all = {0};
        mr_pool_available(&all, "chat");
        for (size_t i = 0; i < all.n; i++)
            if (!strcasecmp(all.v[i]->provider, offline_provider)) mr_pool_push(&pool, all.v[i]);
        mr_pool_free(&all);
    }

    const ai_model_t *model = NULL;
    const char *patterns[3] = {"@vision", "@default", active_pattern};
    for (size_t i = 0; i < 3 && !model; i++) {
        const ai_model_t *m = resolve_pattern(patterns[i], &pool);
        if (m && on_wire(m)) {
            model = m;
            *selected_pattern = xstrdup(patterns[i]);
        }
    }
    const ai_model_t *am = resolve_pattern(active_pattern, &pool);
    const char *active_provider = am ? am->provider : NULL;
    for (size_t i = 0; i < pool.n && !model; i++)
        if (str_eq(pool.v[i]->provider, active_provider) && on_wire(pool.v[i])) model = pool.v[i];
    for (size_t i = 0; i < pool.n && !model; i++)
        if (on_wire(pool.v[i])) model = pool.v[i];
    if (!model && offline) {
        *err = offline_provider ? xasprintf("Offline mode (models.offline) keeps image questions on the active model's "
                                            "provider (%s), which has no image-capable model.",
                                            offline_provider)
                                : xstrdup("Offline mode (models.offline) keeps image questions on the active model's "
                                          "provider, and there is no active model.");
    } else if (!model) {
        const ai_model_t *text_only = resolve_pattern("@vision", &pool);
        if (!text_only) text_only = resolve_pattern("@default", &pool);
        if (!text_only) text_only = resolve_pattern(active_pattern, &pool);
        *err = text_only ? xasprintf("Resolved model %s/%s does not support image input. Configure a vision-capable "
                                     "model for modelRoles.vision.",
                                     text_only->provider, text_only->id)
                         : xstrdup("Unable to resolve a model for image questions.");
    }
    mr_pool_free(&pool);
    free(active_pattern);
    if (!model) {
        free(*selected_pattern);
        *selected_pattern = NULL;
    }
    return model;
}

/* modelRoleAliasPrefixLength: `*` (and `*:level`) 0, `@role` 1, `pi/role` 3, else -1 */
static int role_prefix_len(const char *v) {
    if (!strcmp(v, "*") || str_starts(v, "*:")) return 0;
    if (str_starts(v, "@")) return 1;
    if (str_starts(v, "pi/")) return 3;
    return -1;
}

/* isLiteralModelSelector against the answering model: a `provider/id` or bare id that names it exactly */
static bool literal_selector(const char *v, const ai_model_t *m) {
    const char *slash = strchr(v, '/');
    if (slash && slash > v && slash[1]) return !strncmp(v, m->provider, (size_t)(slash - v)) && !m->provider[slash - v] &&
                                              !strcmp(slash + 1, m->id);
    return !strcasecmp(v, m->id);
}

/* extractExplicitThinkingSelector(selectedPattern): the thinking level a selector (through its role aliases) pins, a
 * static string or NULL */
static const char *explicit_level(const char *value, const ai_model_t *m) {
    if (!value) return NULL;
    char *cur = str_trim(value);
    if (!*cur || !strcmp(cur, "default")) {
        free(cur);
        return NULL;
    }
    strvec_t visited = {0};
    const char *found = NULL;
    for (;;) {
        bool seen = false;
        for (size_t i = 0; i < visited.n; i++)
            if (!strcmp(visited.v[i], cur)) seen = true;
        if (seen) break;
        strvec_push(&visited, cur);
        int pl = role_prefix_len(cur);
        char *base = NULL;
        const char *strict = mr_split_level(cur, pl < 0 ? 0 : pl, false, &base);
        free(base);
        if (strict) {
            found = strict;
            break;
        }
        const char *guarded = mr_split_level(cur, pl < 0 ? 0 : pl, true, &base);
        free(base);
        if (guarded && (pl >= 0 || !literal_selector(cur, m))) {
            found = guarded;
            break;
        }
        char *ex = mr_expand_role_alias(cur);
        char *expanded = str_trim(ex);
        free(ex);
        if (!*expanded || !strcmp(expanded, cur)) {
            free(expanded);
            break;
        }
        if (!strcmp(expanded, "default")) {
            free(expanded);
            break;
        }
        free(cur);
        cur = expanded;
    }
    strvec_free(&visited);
    free(cur);
    return found;
}

typedef struct {
    pthread_mutex_t mu;
    bool done;
    bool timed_out;
    volatile sig_atomic_t flag;
    volatile sig_atomic_t *caller;
    int64_t deadline; /* mono ms, 0 = none */
} watch_t;

/* the request's abort: the caller's cancel, or images.questionTimeoutMs running out */
static void *watch_main(void *ud) {
    watch_t *w = ud;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        bool done = w->done;
        pthread_mutex_unlock(&w->mu);
        if (done) break;
        if (w->caller && *w->caller) w->flag = 1;
        if (w->deadline && mono_ms() >= w->deadline && !w->flag) {
            pthread_mutex_lock(&w->mu);
            w->timed_out = true;
            pthread_mutex_unlock(&w->mu);
            w->flag = 1;
        }
        sleep_ms(20);
    }
    return NULL;
}

char *imgq_ask(void *app, const ai_model_t *model, const char *selected_pattern, const char *data, const char *mime,
               const char *question, volatile sig_atomic_t *cancel, char **err) {
    app_t *a = app;
    *err = NULL;
    if (settings_bool("images.blockImages", false)) {
        *err = xstrdup("Image submission is disabled by settings (images.blockImages=true). Disable it to ask about images.");
        return NULL;
    }
    char *key = app_api_key_for(model);
    if (!key || !*key) {
        free(key);
        *err = xasprintf("No API key available for %s/%s. Configure credentials for this provider or choose another "
                         "vision-capable model.",
                         model->provider, model->id);
        return NULL;
    }
    double timeout_ms = settings_num("images.questionTimeoutMs", 300000);
    bool has_timeout = isfinite(timeout_ms) && timeout_ms > 0;

    /* the selector's explicit thinking level, resolved for the model (concreteThinkingLevel: `auto` is none) */
    ai_effort_t reasoning = EFFORT_OFF;
    const char *level = explicit_level(selected_pattern, model);
    ai_effort_t e;
    if (level && strcmp(level, "auto") && strcmp(level, "inherit") && strcmp(level, "off") && effort_parse(level, &e) == 0)
        reasoning = model_clamp_effort(model, e);

    char *refusal = costgate_refusal();
    if (refusal) {
        free(key);
        *err = refusal;
        return NULL;
    }
    app_usage_owner_t owner = {0};
    if (a) app_usage_owner(a, &owner);

    char *system = prompt_render("coding-agent/prompts/tools/image-question-system.md", NULL);
    json_t *sys = json_arr();
    json_push(sys, json_str_own(system ? system : xstrdup("")));
    json_t *content = json_arr(), *img = json_obj(), *txt = json_obj();
    json_set_str(img, "type", "image");
    json_set_str(img, "data", data);
    json_set_str(img, "mimeType", mime);
    json_push(content, img);
    json_set_str(txt, "type", "text");
    json_set_str(txt, "text", question);
    json_push(content, txt);
    json_t *user = json_obj();
    json_set_str(user, "role", "user");
    json_set(user, "content", content);
    json_set_int(user, "timestamp", now_ms());
    json_t *msgs = json_arr();
    json_push(msgs, user);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs};

    watch_t w = {.caller = cancel, .deadline = has_timeout ? mono_ms() + (int64_t)timeout_ms : 0};
    pthread_mutex_init(&w.mu, NULL);
    pthread_t th;
    bool watching = pthread_create(&th, NULL, watch_main, &w) == 0;
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.api_key = key;
    o.reasoning = reasoning;
    o.cancel = watching ? &w.flag : cancel;
    json_t *r = ai_complete(model, &ctx, &o);
    if (watching) {
        pthread_mutex_lock(&w.mu);
        w.done = true;
        pthread_mutex_unlock(&w.mu);
        pthread_join(th, NULL);
    }
    bool timed_out = w.timed_out && !(cancel && *cancel);
    pthread_mutex_destroy(&w.mu);
    free(key);
    json_free(msgs);
    json_free(sys);

    if (a) app_note_side_usage_ex(a, "image-question", r, &owner, true, question);
    else costgate_record(json_get_num(json_get(json_get(r, "usage"), "cost"), "total", 0));
    app_usage_owner_free(&owner);

    char *answer = NULL;
    const char *stop = json_get_str(r, "stopReason");
    if (str_eq(stop, "error")) {
        const char *m = json_get_str(r, "errorMessage");
        *err = xstrdup(m ? m : "Image question request failed.");
    } else if (timed_out && str_eq(stop, "aborted")) {
        int64_t t = (int64_t)timeout_ms;
        char *secs = t % 1000 == 0 ? xasprintf("%lld", (long long)(t / 1000)) : xasprintf("%.1f", timeout_ms / 1000.0);
        *err = xasprintf("Image question timed out after %ss. Increase images.questionTimeoutMs (currently %lldms; 0 "
                         "disables) or check the vision model provider.",
                         secs, (long long)t);
        free(secs);
    } else if (str_eq(stop, "aborted")) {
        *err = xstrdup("Image question request aborted.");
    } else {
        char *t = ai_message_text(r);
        answer = str_trim(t ? t : "");
        free(t);
        if (!*answer) {
            free(answer);
            answer = NULL;
            *err = xstrdup("Vision model returned no text output.");
        }
    }
    json_free(r);
    return answer;
}
