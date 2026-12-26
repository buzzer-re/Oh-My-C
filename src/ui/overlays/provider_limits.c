/* provider_limits.c - the in-flight request limits editor (`providers.maxInFlightRequests`): a provider list, each with its cap, plus
 * "Clear all limits" once any is set, then a number field for the picked provider (port of omp coding-agent/src/ui/overlays/
 * settings/provider-limits.tsx). The settings window shows it over its page while Tern draws. */
#include "config/model_resolver.h"
#include "config/settings.h"
#include "ui/overlays/settings.h"

#include <math.h>

#define PATH "providers.maxInFlightRequests"
#define CLEAR_ALL "__clear_all"
#define LIST_ROWS 12

struct limits_editor {
    strvec_t providers;
    strvec_t ids, details; /* the list: provider ids, then CLEAR_ALL */
    size_t selected;
    char *provider; /* the one its number field is open for; NULL: the list */
    ui_input_t line;
    char *error;
};

/* normalizeProviderMaxInFlightRequests: a whole number from 1; 0: no limit */
static int64_t limit_of(const char *provider) {
    double v = json_get_num(settings_get(PATH), provider, 0);
    return isfinite(v) && v > 0 ? MAX((int64_t)1, (int64_t)floor(v)) : 0;
}

/* what actually bounds a provider: the user's limit, capped by the plan's, or the plan's alone */
static char *limit_detail(int64_t configured, int64_t plan) {
    if (!configured) return plan ? xasprintf("Plan limit: %lld", (long long)plan) : xstrdup("Unlimited");
    return plan && configured >= plan ? xasprintf("Limit: %lld (plan limit)", (long long)plan) : xasprintf("Limit: %lld", (long long)configured);
}

static void load_list(limits_editor_t *e) {
    strvec_free(&e->ids);
    strvec_free(&e->details);
    for (size_t i = 0; i < e->providers.n; i++) strvec_push(&e->ids, e->providers.v[i]);
    bool any = false, planned = false;
    const json_t *limits = settings_get(PATH), *v;
    const char *id;
    json_obj_foreach(limits, i, id, v) {
        (void)v;
        if (!limit_of(id)) continue;
        any = true;
        if (!strvec_contains(&e->ids, id)) strvec_push(&e->ids, id);
    }
    strvec_sort(&e->ids);
    for (size_t i = 0; i < e->ids.n; i++) {
        int64_t plan = catalog_provider_max_in_flight(e->ids.v[i]);
        planned = planned || plan;
        strvec_push_own(&e->details, limit_detail(limit_of(e->ids.v[i]), plan));
    }
    if (!any) return;
    strvec_push(&e->ids, CLEAR_ALL);
    strvec_push(&e->details, planned ? "Remove every limit you set; plan limits still apply" : "Make every provider unlimited");
}

limits_editor_t *limits_editor_new(const app_t *a) {
    UNUSED(a);
    limits_editor_t *e = xcalloc(1, sizeof *e);
    mr_pool_t pool = {0};
    mr_pool_available(&pool, "chat");
    for (size_t i = 0; i < pool.n; i++)
        if (pool.v[i]->provider && !strvec_contains(&e->providers, pool.v[i]->provider)) strvec_push(&e->providers, pool.v[i]->provider);
    mr_pool_free(&pool);
    load_list(e);
    return e;
}

void limits_editor_free(limits_editor_t *e) {
    if (!e) return;
    strvec_free(&e->providers);
    strvec_free(&e->ids);
    strvec_free(&e->details);
    free(e->provider);
    ui_input_free(&e->line);
    free(e->error);
    free(e);
}

/* ---------- keys and events ---------- */

static void set_error(limits_editor_t *e, char *msg) {
    free(e->error);
    e->error = msg;
}

/* the limits with `provider`'s set to `limit` (0: taken away); NULL: none at all */
static limits_result_t apply(const char *provider, int64_t limit) {
    json_t *next = json_obj(), *v;
    const char *id;
    json_obj_foreach(provider ? settings_get(PATH) : NULL, i, id, v) {
        (void)v;
        if (limit_of(id) && strcmp(id, provider)) json_set(next, id, json_num((double)limit_of(id)));
    }
    if (limit) json_set(next, provider, json_num((double)limit));
    settings_set_global(PATH, next);
    return LIMITS_APPLIED;
}

static limits_result_t submit(limits_editor_t *e) {
    char *text = msg_trim(ui_input_value(&e->line)), *end;
    double limit = strtod(text, &end);
    bool empty = !*text, valid = !*end && isfinite(limit) && limit > 0;
    free(text);
    if (empty) return apply(e->provider, 0);
    int64_t plan = catalog_provider_max_in_flight(e->provider);
    if (!valid) set_error(e, xstrdup("Limit must be a positive number."));
    else if (plan && floor(limit) > (double)plan)
        set_error(e, xasprintf("The plan allows at most %lld concurrent request%s.", (long long)plan, plan == 1 ? "" : "s"));
    else return apply(e->provider, MAX((int64_t)1, (int64_t)floor(limit)));
    return LIMITS_TAKEN;
}

static limits_result_t pick(limits_editor_t *e) {
    const char *id = e->selected < e->ids.n ? e->ids.v[e->selected] : NULL;
    if (!id) return LIMITS_TAKEN;
    if (!strcmp(id, CLEAR_ALL)) return apply(NULL, 0);
    char limit[32] = "";
    if (limit_of(id)) snprintf(limit, sizeof limit, "%lld", (long long)limit_of(id));
    ui_input_set(&e->line, limit);
    e->provider = xstrdup(id);
    return LIMITS_TAKEN;
}

limits_result_t limits_editor_key(limits_editor_t *e, const tui_key_t *k) {
    if (e->provider) {
        if (tui_kb(k, "tui.select.cancel")) {
            free(e->provider);
            e->provider = NULL;
            set_error(e, NULL);
            load_list(e);
        } else if (tui_kb(k, "tui.input.submit")) {
            return submit(e);
        } else if (ui_input_key(&e->line, k)) {
            set_error(e, NULL);
        }
        return LIMITS_TAKEN;
    }
    size_t n = e->ids.n;
    if (tui_kb(k, "tui.select.cancel")) return LIMITS_CLOSE;
    if (!n) return LIMITS_TAKEN;
    if (tui_kb(k, "tui.select.up")) e->selected = (e->selected + n - 1) % n;
    else if (tui_kb(k, "tui.select.down")) e->selected = (e->selected + 1) % n;
    else if (tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "ctrl+j")) return pick(e);
    return LIMITS_TAKEN;
}

limits_result_t limits_editor_event(limits_editor_t *e, const tui_event_t *ev) {
    if (e->provider) {
        if (!ov_input_event(&e->line, ev, false)) return LIMITS_IGNORED;
        set_error(e, NULL);
        return LIMITS_TAKEN;
    }
    if (ev->type != TUI_EV_SELECT && ev->type != TUI_EV_ACTIVATE) return LIMITS_IGNORED;
    for (size_t i = 0; i < e->ids.n; i++)
        if (str_eq(e->ids.v[i], ev->item)) {
            e->selected = i;
            return ev->type == TUI_EV_ACTIVATE ? pick(e) : LIMITS_TAKEN;
        }
    return LIMITS_IGNORED;
}

/* ---------- the nodes ---------- */

/* a labelled form field: what comes before its control, and after it */
static tui_node_t *field(tui_node_t *parent, const char *label, const char *description) {
    tui_node_t *n = msg_node(parent, "col", NULL, "omp.form.field");
    tui_node_set_str(n, "gap", "sm");
    msg_spans(n, NULL, NULL, msg_span(NULL, label, "strong"));
    msg_spans(n, NULL, NULL, msg_span(NULL, description, "muted"));
    return n;
}

static void field_end(tui_node_t *n, const char *error, const char *fmt, const char *confirm) {
    if (error) msg_spans(n, NULL, NULL, msg_span(NULL, error, "error"));
    else tui_node_set_bool(msg_text(n, NULL, NULL, ""), "hidden", true);
    char *ok = ui_editor_key(confirm), *cancel = ui_editor_key("tui.select.cancel"), *hint = xasprintf(fmt, ok, cancel);
    msg_spans(n, NULL, NULL, msg_span(NULL, hint, "muted"));
    free(ok), free(cancel), free(hint);
}

void limits_editor_describe(limits_editor_t *e, tui_node_t *parent) {
    tui_node_t *col = msg_node(parent, "col", NULL, NULL), *n;
    if (e->provider) {
        int64_t plan = catalog_provider_max_in_flight(e->provider);
        char *label = xasprintf("Max In-Flight Requests: %s", catalog_provider_display_name(e->provider));
        char *about = plan ? xasprintf("Enter a positive number up to the plan limit of %lld. Decimals round down. Clear the field to use the plan limit.", (long long)plan)
                           : xstrdup("Enter a positive number. Decimals round down. Clear the field to make this provider unlimited.");
        n = field(col, label, about);
        free(label), free(about);
        tui_node_t *input = ov_input(n, NULL, &e->line, NULL, false);
        tui_node_set_str(input, "prompt", "> ");
        tui_node_set_bool(input, "sendable", false);
        field_end(n, e->error, "  %s to save \xc2\xb7 %s to cancel \xc2\xb7 Clear field to unset", "tui.input.submit");
        return;
    }
    n = field(col, "Max In-Flight Requests",
              "Select a provider, enter a positive number to cap concurrent LLM requests, or clear it to remove your limit (a plan limit still applies).");
    tui_node_t *list = msg_node(msg_node(n, "col", NULL, "omp.select"), "list", "list", NULL);
    json_t *max = json_obj();
    json_set_int(max, "lines", (int64_t)MIN(e->ids.n ? e->ids.n : 1, LIST_ROWS));
    tui_node_set_str(list, "empty", "No items");
    tui_node_set(list, "max", max);
    tui_node_set_str(list, "selected", e->selected < e->ids.n ? e->ids.v[e->selected] : NULL);
    for (size_t i = 0; i < e->ids.n; i++) {
        const char *id = e->ids.v[i];
        tui_node_t *item = msg_node(list, "item", id, NULL);
        tui_node_set(item, "label", msg_span(NULL, strcmp(id, CLEAR_ALL) ? catalog_provider_display_name(id) : "Clear all limits", NULL));
        tui_node_set(item, "detail", msg_span(NULL, e->details.v[i], "muted"));
    }
    field_end(n, NULL, "  %s to edit provider \xc2\xb7 %s to go back", "tui.select.confirm");
}
