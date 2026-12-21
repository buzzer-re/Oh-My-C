/* service_tier.c - service-tier families and wire gating (port of omp pi-ai types.ts serviceTierFamily,
 * resolveModelServiceTier, shouldSendServiceTier, realizesPriorityServiceTier). */
#include "ai.h"

#include <ctype.h>
#include <strings.h>

/* the catalog's identity class; custom models.yml rows carry none, so their id is classified like omp's
 * classifyModel does for the families that matter here (gpt-* / o<N> / codex, claude, gemini) */
static const char *identity_class(const ai_model_t *m) {
    if (!m) return NULL;
    const char *c = m->raw ? json_get_str(json_get_obj(m->raw, "identity"), "class") : NULL;
    if (c || !m->id) return c;
    const char *id = strrchr(m->id, '/');
    id = id ? id + 1 : m->id;
    if (!strncasecmp(id, "gpt-", 4) || !strncasecmp(id, "codex", 5) ||
        ((id[0] == 'o' || id[0] == 'O') && isdigit((unsigned char)id[1])))
        return "openai";
    if (!strncasecmp(id, "claude", 6)) return "anthropic";
    if (!strncasecmp(id, "gemini", 6)) return "gemini";
    return NULL;
}

static bool openai_tier_api(const char *api) {
    return str_eq(api, "openai-completions") || str_eq(api, "openai-responses") || str_eq(api, "openai-codex-responses");
}

/* Fireworks has its own priority-only control; GitHub Copilot rejects OpenAI's `service_tier` field */
static bool openai_tier_model(const ai_model_t *m) {
    return m && !str_eq(m->provider, "fireworks") && !str_eq(m->provider, "github-copilot") && openai_tier_api(m->api) &&
           str_eq(identity_class(m), "openai");
}

const char *ai_service_tier_family(const ai_model_t *m) {
    if (!m) return NULL;
    const char *cls = identity_class(m);
    if (str_eq(m->provider, "openrouter")) {
        if (str_eq(cls, "anthropic")) return "anthropic";
        if (str_eq(cls, "gemini")) return "google";
        if (str_eq(cls, "openai")) return "openai";
        return NULL;
    }
    if (str_eq(m->provider, "openai") || str_eq(m->provider, "openai-codex")) return "openai";
    if (str_eq(m->api, "anthropic-messages")) return "anthropic";
    if (str_eq(m->provider, "google") || str_eq(m->provider, "google-vertex")) return "google";
    if (openai_tier_model(m)) return "openai";
    return NULL;
}

bool ai_service_tier_for_family(const char *family, const char *tier) {
    if (str_empty(tier) || str_eq(tier, "none")) return false;
    if (str_eq(family, "openai"))
        return str_eq(tier, "auto") || str_eq(tier, "default") || str_eq(tier, "flex") || str_eq(tier, "scale") ||
               str_eq(tier, "priority") || str_eq(tier, "ultrafast");
    if (str_eq(family, "anthropic")) return str_eq(tier, "priority");
    if (str_eq(family, "google")) return str_eq(tier, "flex") || str_eq(tier, "priority");
    return false;
}

static bool advertised(const ai_model_t *m, const char *tier, size_t *count) {
    json_t *adv = json_get_arr(m->raw, "serviceTiers"), *e;
    bool listed = false;
    json_arr_foreach(adv, i, e) {
        if (str_eq(json_sv(e), tier)) listed = true;
    }
    *count = json_len(adv);
    return listed;
}

bool ai_should_send_service_tier_for(const char *tier, const char *provider, const ai_model_t *m) {
    if (str_empty(tier) || str_eq(tier, "auto")) return false;
    if (m) provider = m->provider;
    if (m && str_eq(m->api, "openai-codex-responses") && !str_eq(tier, "flex") && !str_eq(tier, "default")) {
        size_t n = 0;
        bool listed = advertised(m, tier, &n);
        if (str_eq(tier, "ultrafast")) return listed;
        if (n > 0) return listed;
    }
    if (str_eq(tier, "ultrafast")) {
        if (!m) return str_eq(provider, "openai") || str_eq(provider, "openai-codex");
        if (str_eq(provider, "openai")) return true;
        /* an OpenAI-family relay gets it only when its service_tiers lists it */
        size_t n = 0;
        return openai_tier_model(m) && advertised(m, tier, &n);
    }
    if (str_eq(provider, "openai") || str_eq(provider, "openai-codex")) return true;
    if (str_eq(provider, "openrouter")) return str_eq(tier, "flex") || str_eq(tier, "scale") || str_eq(tier, "priority");
    if (m && openai_tier_model(m)) return true;
    if (str_eq(provider, "google")) return str_eq(tier, "flex") || str_eq(tier, "priority");
    /* Vertex realizes only priority (via header); flex has no documented control */
    if (str_eq(provider, "google-vertex") || str_eq(provider, "fireworks")) return str_eq(tier, "priority");
    return false;
}

bool ai_should_send_service_tier(const char *tier, const ai_model_t *m) {
    return ai_should_send_service_tier_for(tier, m ? m->provider : NULL, m);
}

static bool compat_on(const ai_model_t *m, const char *key) {
    const json_t *v = model_compat_get(m, key);
    return json_is_bool(v) && v->u.b;
}

bool ai_anthropic_sends_fast_mode(const ai_model_t *m, const char *tier) {
    return !str_eq(m->provider, "stencil") &&
           (compat_on(m, "fastMode") || (compat_on(m, "firstPartyProvider") && str_eq(tier, "priority")));
}

/* a resolved Anthropic compat names firstPartyProvider; a model without one (a bare fixture) has no SKU rule */
static bool anthropic_resolved(const ai_model_t *m) {
    return str_eq(m->api, "anthropic-messages") && model_compat_get(m, "firstPartyProvider");
}

bool ai_anthropic_forces_fast_mode(const ai_model_t *m) {
    return m && anthropic_resolved(m) && ai_anthropic_sends_fast_mode(m, NULL);
}

bool ai_realizes_priority_tier(const char *tier, const ai_model_t *m) {
    if (!str_eq(tier, "priority") || !m) return false;
    /* selecting `priority` must change what the encoder sends: a first-party host does, a fast-mode SKU sends Fast on
     * every request whatever the tier */
    if (anthropic_resolved(m)) return ai_anthropic_sends_fast_mode(m, tier) && !ai_anthropic_forces_fast_mode(m);
    if (str_eq(m->provider, "anthropic")) return true;
    if (str_eq(m->provider, "openrouter")) {
        const char *f = ai_service_tier_family(m);
        return str_eq(f, "openai") || str_eq(f, "google");
    }
    if (str_eq(m->api, "anthropic-messages")) return false;
    return ai_should_send_service_tier(tier, m);
}

const char *ai_resolve_model_service_tier(const ai_service_tiers_t *tiers, const ai_model_t *m) {
    if (!tiers || !m) return NULL;
    if (str_eq(m->provider, "fireworks")) return tiers->fireworks && !ai_fireworks_fast_model_id(m->id) ? tiers->fireworks : NULL;
    const char *f = ai_service_tier_family(m);
    const char *tier = str_eq(f, "openai") ? tiers->openai : str_eq(f, "anthropic") ? tiers->anthropic : str_eq(f, "google") ? tiers->google : NULL;
    /* an `ultrafast` selection a model cannot send degrades to `priority` where the model realizes Fast, so it keeps
     * Fast on a switch to a model without Ultrafast (omp 6ef085418f) */
    if (str_eq(tier, "ultrafast") && !ai_should_send_service_tier(tier, m) && ai_realizes_priority_tier("priority", m))
        return ai_service_tier_intern("priority");
    return tier;
}

/* interned tier names so a map can hold borrowed static strings */
const char *ai_service_tier_intern(const char *tier) {
    static const char *const T[] = {"auto", "default", "flex", "scale", "priority", "ultrafast"};
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (str_eq(tier, T[i])) return T[i];
    return NULL;
}

/* Fireworks `-fast` model ids take the Fast serving path (pi-catalog fireworks-model-id.ts isFireworksFastModelId) */
bool ai_fireworks_fast_model_id(const char *id) {
    if (!id) return false;
    size_t n = strlen(id);
    return n >= 5 && !strcmp(id + n - 5, "-fast");
}

/* ---------- model speeds (coding-agent config/service-tier.ts, model-selector.ts, model-resolver.ts) ---------- */

static const char *const SPEED_NAMES[] = {NULL, "fast", "ultrafast", "slow", "std"};

const char *ai_model_speed_name(ai_model_speed_t s) { return s > AI_SPEED_NONE && s <= AI_SPEED_STD ? SPEED_NAMES[s] : NULL; }

/* MODEL_SPEED_TIERS: fast -> priority, ultrafast -> ultrafast, slow -> flex, std -> none (NULL) */
const char *ai_model_speed_tier(ai_model_speed_t s) {
    switch (s) {
    case AI_SPEED_FAST: return "priority";
    case AI_SPEED_ULTRAFAST: return "ultrafast";
    case AI_SPEED_SLOW: return "flex";
    default: return NULL;
    }
}

/* parseModelSpeed: an exact speed, or an unambiguous abbreviation of two or more characters */
ai_model_speed_t ai_parse_model_speed(const char *value, size_t n) {
    ai_model_speed_t hit = AI_SPEED_NONE;
    int matches = 0;
    for (int s = AI_SPEED_FAST; s <= AI_SPEED_STD; s++) {
        const char *name = SPEED_NAMES[s];
        if (strlen(name) == n && !strncmp(name, value, n)) return (ai_model_speed_t)s;
        if (n >= 2 && n < strlen(name) && !strncmp(name, value, n)) {
            hit = (ai_model_speed_t)s;
            matches++;
        }
    }
    return matches == 1 ? hit : AI_SPEED_NONE;
}

/* realizesServiceTierSetting: setting `m`'s family tier to `tier` (NULL = none) changes what it sends */
bool ai_realizes_service_tier_setting(const char *tier, const ai_model_t *m) {
    const char *family = ai_service_tier_family(m);
    if (!family) return false;
    if (!tier) return true;
    if (!ai_service_tier_for_family(family, tier)) return false;
    if (str_eq(tier, "priority")) return ai_realizes_priority_tier(tier, m);
    /* `ultrafast` also passes where the model realizes only the `priority` fallback resolution takes */
    if (str_eq(tier, "ultrafast")) return ai_should_send_service_tier(tier, m) || ai_realizes_priority_tier("priority", m);
    return ai_should_send_service_tier(tier, m);
}

/* supportedModelSpeeds, in suffix-completion order (fast, ultrafast, slow, std) */
int ai_supported_model_speeds(const ai_model_t *m, ai_model_speed_t out[4]) {
    int n = 0;
    for (int s = AI_SPEED_FAST; s <= AI_SPEED_STD; s++)
        if (ai_realizes_service_tier_setting(ai_model_speed_tier((ai_model_speed_t)s), m)) out[n++] = (ai_model_speed_t)s;
    return n;
}

char *ai_model_speed_error(const ai_model_t *m, ai_model_speed_t s) {
    ai_model_speed_t ok[4];
    int n = ai_supported_model_speeds(m, ok);
    for (int i = 0; i < n; i++)
        if (ok[i] == s) return NULL;
    return xasprintf("%s/%s cannot run at the \"%s\" speed.", m->provider, m->id, ai_model_speed_name(s));
}

/* parseThinkingSuffix(value, MAX_THINKING_SUFFIX_OPTIONS): a thinking level selector or `auto` */
static bool thinking_suffix(const char *v, size_t n) {
    static const char *const L[] = {"inherit", "off", "minimal", "low", "medium", "high", "xhigh", "max", "persistent", "auto"};
    for (size_t i = 0; i < ARRAY_LEN(L); i++)
        if (strlen(L[i]) == n && !strncmp(L[i], v, n)) return true;
    return false;
}

static const char *last_colon_before(const char *s, size_t end) {
    while (end-- > 0)
        if (s[end] == ':') return s + end;
    return NULL;
}

/* splitSpeedSuffix: a `:<speed>` suffix last or right before a thinking suffix (`opus:fast`, `opus:high:fast`,
 * `opus:fast:high`; the last two keep base `opus:high`). Owned base; *speed AI_SPEED_NONE when there is none. */
char *ai_split_speed_suffix(const char *pattern, ai_model_speed_t *speed) {
    *speed = AI_SPEED_NONE;
    size_t n = strlen(pattern);
    const char *last = last_colon_before(pattern, n);
    if (!last || last == pattern) return xstrdup(pattern);
    const char *tail = last + 1;
    ai_model_speed_t s = ai_parse_model_speed(tail, strlen(tail));
    if (s) {
        *speed = s;
        return xstrndup(pattern, (size_t)(last - pattern));
    }
    const char *prev = last_colon_before(pattern, (size_t)(last - pattern));
    if (!prev || prev == pattern || !thinking_suffix(tail, strlen(tail))) return xstrdup(pattern);
    s = ai_parse_model_speed(prev + 1, (size_t)(last - prev - 1));
    if (!s) return xstrdup(pattern);
    *speed = s;
    return xasprintf("%.*s:%s", (int)(prev - pattern), pattern, tail);
}

/* splitCliModelSpeed: as splitSpeedSuffix unless the whole selector is the id or `provider/id` of one of the `n`
 * models (a literal id wins over a speed as it does over a thinking level) */
char *ai_split_cli_model_speed(const char *selector, const ai_model_t *const *models, size_t n, ai_model_speed_t *speed) {
    char *base = ai_split_speed_suffix(selector, speed);
    if (!*speed) return base;
    for (size_t i = 0; i < n; i++) {
        const ai_model_t *m = models[i];
        if (!m || !m->id) continue;
        bool literal = !strcasecmp(m->id, selector);
        if (!literal && m->provider) {
            size_t pl = strlen(m->provider);
            literal = !strncasecmp(selector, m->provider, pl) && selector[pl] == '/' && !strcasecmp(selector + pl + 1, m->id);
        }
        if (literal) {
            free(base);
            *speed = AI_SPEED_NONE;
            return xstrdup(selector);
        }
    }
    return base;
}
