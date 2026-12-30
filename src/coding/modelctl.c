/* modelctl.c - service tiers, /fast, /slow and /extended-context (port of omp session/model-controls.ts
 * service-tier half, config/service-tier.ts, agent-session.ts #slowModeTarget / setSlowMode, and
 * slash-commands/builtin-modes.ts runFastCommand / runSlowCommand / applyExtendedContextCommand).
 *
 * The live per-family tier map (ServiceTierByFamily) starts from the `tier.*` settings (or the session's latest
 * `service_tier_change` entry on resume), `--service-tier` overrides its OpenAI entry, and every change is
 * persisted as a `service_tier_change` entry. A request consults only its model's family (Fireworks: the
 * `providers.fireworksTier` setting). */
#include "coding/app.h"
#include "coding/modelctl.h"

#include "ai/anthropic_slow.h"
#include "config/compaction_point.h"
#include "config/settings.h"

#include <ctype.h>

static const char *setting_tier(const char *path) {
    const char *v = settings_str(path, "none");
    return ai_service_tier_intern(v);
}

void modelctl_tiers_from_settings(ai_service_tiers_t *out) {
    out->openai = setting_tier("tier.openai");
    out->anthropic = ai_service_tier_for_family("anthropic", setting_tier("tier.anthropic")) ? setting_tier("tier.anthropic") : NULL;
    out->google = ai_service_tier_for_family("google", setting_tier("tier.google")) ? setting_tier("tier.google") : NULL;
}

/* serviceTierForAllFamilies: one tier broadcast across families, clamped to what each realizes */
void modelctl_tiers_for_all(const char *tier, ai_service_tiers_t *out) {
    memset(out, 0, sizeof *out);
    tier = ai_service_tier_intern(tier);
    if (!tier) return;
    out->openai = tier;
    if (str_eq(tier, "priority")) out->anthropic = tier;
    if (str_eq(tier, "flex") || str_eq(tier, "priority")) out->google = tier;
}

/* resolveSubagentServiceTier: "inherit" takes the parent's live map, a concrete tier is broadcast */
void modelctl_tiers_for_setting(const char *setting, const ai_service_tiers_t *inherited, ai_service_tiers_t *out) {
    if (str_eq(setting, "inherit")) {
        if (inherited) *out = *inherited;
        else memset(out, 0, sizeof *out);
        return;
    }
    modelctl_tiers_for_all(setting, out);
}

bool modelctl_tiers_empty(const ai_service_tiers_t *t) { return !t->openai && !t->anthropic && !t->google; }

json_t *modelctl_tiers_json(const ai_service_tiers_t *t) {
    if (modelctl_tiers_empty(t)) return json_null();
    json_t *o = json_obj();
    if (t->openai) json_set_str(o, "openai", t->openai);
    if (t->anthropic) json_set_str(o, "anthropic", t->anthropic);
    if (t->google) json_set_str(o, "google", t->google);
    return o;
}

/* coerceServiceTierByFamily: known families with a tier valid for them */
void modelctl_tiers_from_json(const json_t *j, ai_service_tiers_t *out) {
    memset(out, 0, sizeof *out);
    if (!json_is_obj(j)) return;
    const char *fam[] = {"openai", "anthropic", "google"};
    const char **slot[] = {&out->openai, &out->anthropic, &out->google};
    for (size_t i = 0; i < 3; i++) {
        const char *v = json_get_str(j, fam[i]);
        if (ai_service_tier_for_family(fam[i], v)) *slot[i] = ai_service_tier_intern(v);
    }
}

static const char **family_slot(ai_service_tiers_t *t, const char *family) {
    if (str_eq(family, "openai")) return &t->openai;
    if (str_eq(family, "anthropic")) return &t->anthropic;
    if (str_eq(family, "google")) return &t->google;
    return NULL;
}

static void with_fireworks(ai_service_tiers_t *t) {
    t->fireworks = str_eq(settings_str("providers.fireworksTier", "standard"), "priority") ? "priority" : NULL;
}

/* #serviceTierFor: Fireworks follows providers.fireworksTier, everything else its family's entry */
static const char *tier_for(const ai_model_t *m, const ai_service_tiers_t *t) {
    ai_service_tiers_t c = *t;
    with_fireworks(&c);
    return ai_resolve_model_service_tier(&c, m);
}

const char *app_effective_service_tier(app_t *a, const ai_model_t *m) {
    pthread_mutex_lock(&a->tier_mu);
    const char *t = tier_for(m, &a->tiers);
    pthread_mutex_unlock(&a->tier_mu);
    return t;
}

/* ---------- Anthropic fast-mode fallback (anthropic-state.ts) ---------- */

static char *fast_key(const ai_model_t *m) { return xasprintf("%s\x1f%s", m->base_url ? m->base_url : "", m->id); }

bool app_anthropic_fast_disabled(app_t *a, const ai_model_t *m) {
    if (!m || !str_eq(m->api, "anthropic-messages")) return false;
    char *k = fast_key(m);
    pthread_mutex_lock(&a->tier_mu);
    bool r = a->fast_disabled && json_get_bool(a->fast_disabled, k, false);
    pthread_mutex_unlock(&a->tier_mu);
    free(k);
    return r;
}

static void fast_disabled_cb(void *ud, const ai_model_t *m) {
    app_t *a = ud;
    char *k = fast_key(m);
    pthread_mutex_lock(&a->tier_mu);
    if (!a->fast_disabled) a->fast_disabled = json_obj();
    json_set_bool(a->fast_disabled, k, true);
    pthread_mutex_unlock(&a->tier_mu);
    free(k);
}

static bool fast_query_cb(void *ud, const ai_model_t *m) { return app_anthropic_fast_disabled(ud, m); }

/* ---------- service-tier refusals (auth/rotation.ts markServiceTierUnavailable, auth/blocks.ts) ----------
 * omp records a refused tier against the credential that served the turn (SERVICE_TIER_BLOCK_MS) and steers later
 * turns to a credential that offers it, else runs them at standard speed. omc holds one credential per provider, so
 * the refusal is the provider's for that tier and model, kept in this process. */
#define SERVICE_TIER_BLOCK_MS (30 * 60000)

static char *tier_key(const char *provider, const char *tier, const char *model) {
    return xasprintf("%s\x1f%s\x1f%s", provider ? provider : "", tier, model ? model : "");
}

static bool tier_refused_locked(app_t *a, const char *provider, const char *tier, const char *model) {
    char *k = tier_key(provider, tier, model);
    bool r = a->tier_refused && json_get_num(a->tier_refused, k, 0) > (double)now_ms();
    free(k);
    return r;
}

static bool tier_refused_cb(void *ud, const ai_model_t *m, const char *tier) {
    app_t *a = ud;
    if (!m || !tier || !m->id) return false;
    pthread_mutex_lock(&a->tier_mu);
    bool r = tier_refused_locked(a, m->provider, tier, m->id);
    pthread_mutex_unlock(&a->tier_mu);
    return r;
}

/* false when a refusal is already on record: selection knew, so recording again changes nothing */
static bool mark_tier_refused(app_t *a, const char *provider, const char *tier, const char *model) {
    pthread_mutex_lock(&a->tier_mu);
    bool fresh = !tier_refused_locked(a, provider, tier, model);
    if (fresh) {
        if (!a->tier_refused) a->tier_refused = json_obj();
        char *k = tier_key(provider, tier, model);
        json_set_int(a->tier_refused, k, now_ms() + SERVICE_TIER_BLOCK_MS);
        free(k);
    }
    pthread_mutex_unlock(&a->tier_mu);
    return fresh;
}

/* rearmServiceTier: turning a fast tier on again probes afresh instead of waiting out the cooldown */
static void rearm_tier(app_t *a, const ai_model_t *m, const char *tier) {
    if (!m) return;
    char *k = tier_key(m->provider, tier, m->id);
    pthread_mutex_lock(&a->tier_mu);
    if (a->tier_refused) json_del(a->tier_refused, k);
    pthread_mutex_unlock(&a->tier_mu);
    free(k);
}

static unsigned family_bit(const char *family) {
    return str_eq(family, "openai") ? 1u : str_eq(family, "anthropic") ? 2u : str_eq(family, "google") ? 4u : 0u;
}

void app_tier_request_opts(app_t *a, ai_stream_opts_t *o) {
    pthread_mutex_lock(&a->tier_mu);
    o->service_tiers = a->tiers;
    pthread_mutex_unlock(&a->tier_mu);
    with_fireworks(&o->service_tiers);
    o->has_service_tiers = true;
    o->fast_mode_disabled = fast_query_cb;
    o->on_fast_mode_unsupported = fast_disabled_cb;
    o->service_tier_refused = tier_refused_cb;
    o->fast_mode_ud = a;
}

/* clearAnthropicFastModeFallback */
static void clear_fast_fallback(app_t *a) {
    pthread_mutex_lock(&a->tier_mu);
    json_free(a->fast_disabled);
    a->fast_disabled = NULL;
    pthread_mutex_unlock(&a->tier_mu);
}

/* ---------- live map ---------- */

static void persist_tiers(app_t *a) {
    if (!a->session) return;
    json_t *e = json_obj();
    json_set_str(e, "type", "service_tier_change");
    pthread_mutex_lock(&a->tier_mu);
    json_set(e, "serviceTier", modelctl_tiers_json(&a->tiers));
    pthread_mutex_unlock(&a->tier_mu);
    session_append_entry(a->session, e);
}

void app_append_service_tier_entry(app_t *a) { persist_tiers(a); }

static void apply_tiers(app_t *a, const ai_service_tiers_t *next) {
    /* re-arming Anthropic priority clears the per-session fast-mode auto-disable */
    if (str_eq(next->anthropic, "priority") && !str_eq(a->tiers.anthropic, "priority")) clear_fast_fallback(a);
    pthread_mutex_lock(&a->tier_mu);
    a->tiers = *next;
    pthread_mutex_unlock(&a->tier_mu);
    persist_tiers(a);
}

void app_set_service_tier_family(app_t *a, const char *family, const char *tier) {
    a->tier_withheld &= ~family_bit(family);
    ai_service_tiers_t next = a->tiers;
    const char **slot = family_slot(&next, family);
    if (!slot) return;
    tier = ai_service_tier_intern(tier);
    if (*slot == tier) return;
    *slot = tier;
    apply_tiers(a, &next);
}

void app_restore_service_tiers(app_t *a, const ai_service_tiers_t *t) {
    pthread_mutex_lock(&a->tier_mu);
    a->tiers = *t;
    pthread_mutex_unlock(&a->tier_mu);
}

bool app_fast_mode_enabled(app_t *a) {
    const char *f = ai_service_tier_family(a->model);
    const char **slot = f ? family_slot(&a->tiers, f) : NULL;
    return slot && (str_eq(*slot, "priority") || str_eq(*slot, "ultrafast"));
}

bool app_ultrafast_mode_enabled(app_t *a) {
    return a->model && str_eq(ai_service_tier_family(a->model), "openai") && str_eq(a->tiers.openai, "ultrafast");
}

static bool realizes_fast(const ai_model_t *m, const ai_service_tiers_t *t) {
    const char *tier = tier_for(m, t);
    return str_eq(tier, "ultrafast") ? ai_should_send_service_tier(tier, m) : ai_realizes_priority_tier(tier, m);
}

bool app_fast_mode_active(app_t *a) {
    const ai_model_t *m = a->model;
    if (!m) return false;
    /* a fast-mode SKU sends Fast whatever the tier, so only the endpoint's fallback latch turns it off */
    if (!ai_anthropic_forces_fast_mode(m)) {
        pthread_mutex_lock(&a->tier_mu);
        bool r = realizes_fast(m, &a->tiers);
        pthread_mutex_unlock(&a->tier_mu);
        if (!r || (a->tier_withheld & family_bit(ai_service_tier_family(m)))) return false;
    }
    return !app_anthropic_fast_disabled(a, m);
}

/* isFastModeSupported: turning Fast on selects `priority` and that tier reaches the active model's requests */
bool app_fast_mode_supported(app_t *a) {
    static const char *const fast = "priority"; /* a tier, not a settings key */
    return a->model && ai_realizes_service_tier_setting(fast, a->model);
}

static bool has_feature(const json_t *msg, const char *f) {
    json_t *x;
    json_arr_foreach(json_get_arr(msg, "disabledFeatures"), i, x) if (str_eq(json_sv(x), f)) return true;
    return false;
}

void app_settle_service_tier(app_t *a, const json_t *msg) {
    if (!msg) return;
    if (has_feature(msg, "priority") && str_eq(a->tiers.anthropic, "priority")) {
        /* a provider refusal (Anthropic rejected fast mode and the turn was retried without it) is recorded against
         * the credential that served it, so later turns run at standard speed while /fast stays on; only a refusal
         * already on record switches the tier off */
        if (mark_tier_refused(a, json_get_str(msg, "provider"), "priority", json_get_str(msg, "model"))) {
            /* the refusal now keeps fast mode away; the session-wide latch would outlast a re-armed /fast */
            clear_fast_fallback(a);
            app_notice_src(a, "warning", "priority",
                       "Fast mode was refused for the account serving this turn; retried without it. Later turns use an "
                       "account or API key that offers it, else standard speed.");
        } else {
            app_set_service_tier_family(a, "anthropic", NULL);
            app_notice_src(a, "warning", "priority", "Priority/fast mode rejected for this model; retried without it. Fast mode is now off.");
        }
        return;
    }
    const ai_model_t *m = a->model;
    if (!m || !str_eq(m->provider, json_get_str(msg, "provider")) || !str_eq(m->id, json_get_str(msg, "model"))) return;
    unsigned bit = family_bit(ai_service_tier_family(m));
    bool withheld = has_feature(msg, "service-tier");
    if (!bit || ((a->tier_withheld & bit) != 0) == withheld) return;
    if (withheld) a->tier_withheld |= bit;
    else a->tier_withheld &= ~bit;
    if (withheld)
        app_notice_src(a, "info", "priority", "No available account offers the selected service tier for this model; running at standard speed until one does.");
}

bool app_fast_mode_configured_for(app_t *a, const ai_model_t *m) {
    ai_service_tiers_t t;
    modelctl_tiers_from_settings(&t);
    return m && realizes_fast(m, &t);
}

bool app_set_fast_mode(app_t *a, bool enabled) {
    const ai_model_t *m = a->model;
    const char *family = m ? ai_service_tier_family(m) : NULL;
    if (!m || !family) return false; /* the caller reports it (omp 581c521189 dropped the popup) */
    if (!enabled) {
        const char *t = *family_slot(&a->tiers, family);
        if (str_eq(t, "priority") || str_eq(t, "ultrafast")) app_set_service_tier_family(a, family, NULL);
        return true;
    }
    if (!app_fast_mode_supported(a)) return false; /* hosts that never receive Fast, models that always send it */
    if (str_eq(family, "anthropic") && str_eq(a->tiers.anthropic, "priority")) clear_fast_fallback(a);
    rearm_tier(a, m, "priority");
    app_set_service_tier_family(a, family, "priority");
    return true;
}

bool app_set_model_speed(app_t *a, ai_model_speed_t speed) {
    const ai_model_t *m = a->model;
    const char *family = m ? ai_service_tier_family(m) : NULL;
    ai_model_speed_t ok[4];
    int n = m && family ? ai_supported_model_speeds(m, ok) : 0;
    bool supported = false;
    for (int i = 0; i < n; i++) supported |= ok[i] == speed;
    if (!supported) return false;
    if (speed == AI_SPEED_FAST) return app_set_fast_mode(a, true);
    if (speed == AI_SPEED_ULTRAFAST) return app_set_ultrafast_mode(a, true);
    app_set_service_tier_family(a, family, ai_model_speed_tier(speed));
    return true;
}

bool app_set_ultrafast_mode(app_t *a, bool enabled) {
    const ai_model_t *m = a->model;
    if (!enabled) {
        if (str_eq(a->tiers.openai, "ultrafast")) app_set_service_tier_family(a, "openai", NULL);
        return true;
    }
    /* a model without Ultrafast that realizes Fast takes the selection as its `priority` fallback (omp 6ef085418f) */
    bool ultra = m && ai_should_send_service_tier("ultrafast", m);
    if (!m || !str_eq(ai_service_tier_family(m), "openai") || (!ultra && !ai_realizes_priority_tier("priority", m))) return false;
    rearm_tier(a, m, ultra ? "ultrafast" : "priority");
    app_set_service_tier_family(a, "openai", "ultrafast");
    return true;
}

bool app_toggle_fast_mode(app_t *a) {
    if (!app_set_fast_mode(a, !app_fast_mode_enabled(a))) return false;
    return app_fast_mode_enabled(a);
}

/* ---------- /slow (#slowModeTarget) ---------- */

static char *lane_copy(app_t *a) {
    pthread_mutex_lock(&a->tier_mu);
    char *l = a->slow_lane ? xstrdup(a->slow_lane) : NULL;
    pthread_mutex_unlock(&a->tier_mu);
    return l;
}

/* 0 none, 1 flex tier of *family, 2 Anthropic subscription low priority */
static int slow_target(app_t *a, const char **family) {
    const ai_model_t *m = a->model;
    if (!m) return 0;
    if (str_eq(m->provider, "anthropic")) return 2;
    const char *f = ai_service_tier_family(m);
    if (f && ai_service_tier_for_family(f, "flex")) {
        if (family) *family = f;
        return 1;
    }
    return 0;
}

bool app_slow_mode_supported(app_t *a) { return slow_target(a, NULL) != 0; }

const char *app_slow_mode_scope(app_t *a) {
    int k = slow_target(a, NULL);
    return k == 2 ? "global" : k == 1 ? "session" : NULL;
}

bool app_slow_mode_enabled(app_t *a) {
    const char *f = NULL;
    int k = slow_target(a, &f);
    if (k == 2) return str_eq(settings_str("providers.anthropic.slowMode", "off"), "auto");
    if (k == 1) return str_eq(*family_slot(&a->tiers, f), "flex");
    return false;
}

bool app_set_slow_mode(app_t *a, bool enabled) {
    const char *f = NULL;
    int k = slow_target(a, &f);
    if (!k) return false;
    if (k == 1) {
        if (enabled) app_set_service_tier_family(a, f, "flex");
        else if (str_eq(*family_slot(&a->tiers, f), "flex")) app_set_service_tier_family(a, f, NULL);
        return true;
    }
    settings_set_global("providers.anthropic.slowMode", json_str(enabled ? "auto" : "off"));
    char *lane = lane_copy(a);
    if (lane) {
        if (enabled) anthropic_slow_accept(lane);
        else anthropic_slow_stop(lane, "user");
    }
    free(lane);
    return true;
}

char *app_anthropic_slow_label(app_t *a) {
    if (!a->model || !str_eq(a->model->provider, "anthropic")) return NULL;
    char *lane = lane_copy(a);
    char *r = lane ? anthropic_slow_label(lane, str_eq(settings_str("providers.anthropic.slowMode", "off"), "auto")) : NULL;
    free(lane);
    return r;
}

json_t *app_usage_limit_state(app_t *a) {
    if (!a->model || !str_eq(a->model->provider, "anthropic")) return NULL;
    char *lane = lane_copy(a);
    json_t *r = lane ? anthropic_slow_status(lane, str_eq(settings_str("providers.anthropic.slowMode", "off"), "auto")) : NULL;
    free(lane);
    return r;
}

/* ---------- slow-mode hooks (SettingsStreamSlowModeContext) ---------- */

static bool hook_low_priority(void *ud) {
    UNUSED(ud);
    return str_eq(settings_str("providers.anthropic.slowMode", "off"), "auto");
}

static void hook_notify(void *ud, const char *level, const char *message) { app_notice(ud, level, "%s", message); }

static void hook_on_lane(void *ud, const char *lane) {
    app_t *a = ud;
    pthread_mutex_lock(&a->tier_mu);
    if (!str_eq(a->slow_lane, lane)) {
        free(a->slow_lane);
        a->slow_lane = xstrdup(lane);
    }
    pthread_mutex_unlock(&a->tier_mu);
}

void app_slow_hooks_init(app_t *a) {
    a->slow_hooks = (anthropic_slow_hooks_t){hook_low_priority, hook_notify, hook_on_lane, a};
    a->wrap_up_hinted = -1;
}

/* #steerAnthropicWrapUp: the wrap-up window key to steer once, or -1 */
int64_t app_anthropic_wrap_up_key(app_t *a) {
    if (!a->model || !str_eq(a->model->provider, "anthropic")) return -1;
    char *lane = lane_copy(a);
    int64_t k = lane ? anthropic_slow_wrap_up_hint_key(lane, hook_low_priority(NULL)) : -1;
    free(lane);
    if (k < 0 || k == a->wrap_up_hinted) return -1;
    a->wrap_up_hinted = k;
    return k;
}

/* ---------- slash commands ---------- */

/* builtin-modes.ts speedToggle: Fast and Ultrafast toggle their own tier; the legacy `/fast ultra` always
 * enables Ultrafast. `arg` is lowercased. */
char *modelctl_speed_command(app_t *a, bool ultrafast_cmd, const char *arg, modelctl_reply_t *kind) {
    *kind = MODELCTL_CONFIRM;
    bool legacy_ultra = !ultrafast_cmd && str_eq(arg, "ultra");
    bool ultra = ultrafast_cmd || legacy_ultra;
    const char *label = ultra ? "Ultrafast" : "Fast";
    bool ultra_on = app_ultrafast_mode_enabled(a);
    bool enabled = ultra ? ultra_on : !ultra_on && app_fast_mode_enabled(a);
    const char *target = legacy_ultra ? "on" : arg;
    bool enable;
    if (!*target) enable = !enabled; /* toggleTarget */
    else if (str_eq(target, "on")) enable = true;
    else if (str_eq(target, "off")) enable = false;
    else return NULL;
    const char *tier = legacy_ultra ? "Ultrafast" : label;
    bool applied = ultra ? (!enable && !ultra_on) || app_set_ultrafast_mode(a, enable) : app_set_fast_mode(a, enable);
    const ai_model_t *m = a->model;
    if (!applied) { /* a rejected speed fails the command; Ultrafast on a Fast-only model points at /fast */
        *kind = MODELCTL_ERROR;
        char *e = xasprintf("%s is unavailable for %s.", tier, m ? m->id : "the current model");
        if (ultra && m && ai_realizes_priority_tier("priority", m)) {
            char *x = xasprintf("%s%s", e, app_fast_mode_active(a) ? " Fast is already on." : " Use /fast on.");
            free(e);
            e = x;
        }
        return e;
    }
    /* Ultrafast taken as the Fast fallback says so (omp b5e15a9ea9) */
    if (ultra && enable && m && !ai_should_send_service_tier("ultrafast", m) && ai_realizes_priority_tier("priority", m)) {
        *kind = MODELCTL_RESULT;
        return xasprintf("Ultrafast is unavailable on %s; fell back to Fast.", m->id);
    }
    return xasprintf("%s mode %s.", tier, enable ? "enabled" : "disabled");
}

/* helpers/session-modes.ts: the "Fast tier" row of /session info */
const char *modelctl_fast_tier_label(app_t *a) {
    return app_ultrafast_mode_enabled(a) ? "Ultrafast" : app_fast_mode_enabled(a) ? "Fast (priority)" : "off";
}

/* helpers/session-modes.ts describeSlowMode: the "Slow mode" row of /session info (owned) */
char *modelctl_slow_mode_label(app_t *a) {
    if (!app_slow_mode_enabled(a)) return xstrdup("off");
    if (!a->model || !str_eq(a->model->provider, "anthropic")) return xstrdup("flex tier");
    char *label = app_anthropic_slow_label(a);
    return label ? label : xstrdup("low priority at the Claude session limit");
}

#define SLOW_UNSUPPORTED                                                                                               \
    "The current model has no slow mode: /slow uses the flex tier on OpenAI/Google models and low priority on "        \
    "Anthropic subscriptions."

/* runSlowCommand: `/slow [on|off]`, bare toggles (toggleTarget); `arg` is lowercased */
char *modelctl_slow_command(app_t *a, const char *arg) {
    bool enable;
    if (!*arg) enable = !app_slow_mode_enabled(a);
    else if (str_eq(arg, "on")) enable = true;
    else if (str_eq(arg, "off")) enable = false;
    else return NULL;
    bool anthropic = a->model && str_eq(a->model->provider, "anthropic");
    if (!app_set_slow_mode(a, enable)) return xstrdup(SLOW_UNSUPPORTED);
    if (!app_slow_mode_enabled(a))
        return xstrdup(anthropic ? "Slow mode off: at your Claude usage limit, requests may get a short wrap-up allowance, then "
                                   "wait for the limit to reset."
                                 : "Slow mode off.");
    if (!anthropic) return xstrdup("Slow mode on: requests use the flex tier (lower cost, higher latency).");
    char *lane = lane_copy(a);
    int64_t resets = lane ? anthropic_slow_active_resets_at(lane) : -1;
    free(lane);
    if (resets >= 0) {
        char *clock = anthropic_slow_reset_clock(resets);
        char *r = xasprintf("Slow mode on: continuing at low priority until your limit resets at %s. Your weekly limit still "
                            "applies, and responses may pause while waiting for spare capacity.",
                            clock);
        free(clock);
        return r;
    }
    return xstrdup("Slow mode on: when your Claude subscription hits its session limit and Anthropic offers low priority, "
                   "requests switch to it after any wrap-up allowance.");
}

/* ---------- extended context ---------- */

static bool opt_in(const ai_model_t *m, int64_t standard) { return cp_reaches(m, standard); }

void modelctl_apply_context_policy(void) { catalog_apply_context_policy(settings_bool("extendedContext", false), opt_in); }

/* cfgExtendedContext.listen -> #reapplyContextWindowPolicy (also compaction.modelThresholds opt-ins) */
static void on_settings_change(void *ud) {
    UNUSED(ud);
    modelctl_apply_context_policy();
}

void modelctl_watch_settings(void) {
    static bool done;
    if (done) return;
    done = true;
    settings_on_change(on_settings_change, NULL);
}

char *modelctl_extended_context_description(void) {
    return xasprintf("Extended context: %s", settings_bool("extendedContext", false) ? "on" : "off");
}

char *modelctl_extended_context_command(const char *args) {
    char *arg = str_trim(args ? args : "");
    for (char *p = arg; *p; p++) *p = (char)tolower((unsigned char)*p);
    bool cur = settings_bool("extendedContext", false);
    char *r = NULL;
    int set = -1;
    if (!*arg || str_eq(arg, "toggle")) {
        set = !cur;
        r = xasprintf("Extended context %s for this session.", set ? "enabled" : "disabled");
    } else if (str_eq(arg, "on")) {
        set = 1;
        r = xstrdup("Extended context enabled for this session.");
    } else if (str_eq(arg, "off")) {
        set = 0;
        r = xstrdup("Extended context disabled for this session.");
    } else if (str_eq(arg, "status")) {
        r = xasprintf("Extended context is %s.", cur ? "on" : "off");
    }
    if (set >= 0) {
        settings_set_runtime("extendedContext", json_bool(set)); /* a saved write would resize every running session's window */
        modelctl_apply_context_policy();
    }
    free(arg);
    return r;
}

/* ---------- RPC (rpc-mode.ts set_fast_mode / set_slow_mode / set_cache_warming) ---------- */

json_t *modelctl_rpc(app_t *a, const char *type, const json_t *cmd, bool *handled, char **err) {
    *handled = true;
    if (!strcmp(type, "set_fast_mode")) {
        bool enabled = json_truthy(json_get(cmd, "enabled"));
        bool supported = app_set_fast_mode(a, enabled);
        if (enabled && !supported) {
            *err = xstrdup("Fast mode is unavailable for the current model.");
            return NULL;
        }
        json_t *d = json_obj();
        json_set_bool(d, "enabled", app_fast_mode_enabled(a));
        json_set_bool(d, "active", app_fast_mode_active(a));
        return d;
    }
    if (!strcmp(type, "set_slow_mode")) {
        const json_t *en = json_get(cmd, "enabled");
        if (!json_is_bool(en)) { /* a truthy non-boolean must not flip a persisted global setting */
            *err = xstrdup("set_slow_mode requires boolean enabled");
            return NULL;
        }
        bool supported = app_set_slow_mode(a, en->u.b);
        if (en->u.b && !supported) {
            *err = xstrdup("Slow mode is unavailable for the current model.");
            return NULL;
        }
        json_t *d = json_obj();
        json_set_bool(d, "enabled", app_slow_mode_enabled(a));
        return d;
    }
    if (!strcmp(type, "set_cache_warming")) {
        const char *mode = json_get_str(cmd, "mode");
        if (!str_eq(mode, "off") && !str_eq(mode, "streaming") && !str_eq(mode, "idle")) {
            char *v = json_dump_js(json_get(cmd, "mode"));
            *err = xasprintf("Invalid cache warming mode: %s", json_is_str(json_get(cmd, "mode")) ? mode : json_get(cmd, "mode") ? v : "undefined");
            free(v);
            return NULL;
        }
        /* setCacheWarmingMode: a session override, never written to config.yml */
        settings_set_runtime("providers.cacheWarming", json_str(mode));
        json_t *d = json_obj();
        json_set_str(d, "mode", settings_str("providers.cacheWarming", "idle"));
        return d;
    }
    *handled = false;
    return NULL;
}
