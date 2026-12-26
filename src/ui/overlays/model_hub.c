/* model_hub.c - the Models hub in a Tern terminal (port of omp ui/overlays/pickers/model-hub.tsx): a large `picker` whose scopes
 * are the sidebar (Roles, All models, providers), whose rows are the models or the Roles view, whose `strip` is the open row of
 * chips or name field, and whose preview says what the selection is. State and actions are modelhub.c's. */
#include "ui/modelhub.h"

#include "coding/modelpreset.h"
#include "tui/mention.h"
#include "ui/modelrank.h"
#include "ui/overlays/model_browser.h"
#include "ui/overlays/model_frontier.h"

#include <limits.h>

/* from this width on the preview has room for the chart beside the rows */
#define CHART_MIN_COLUMNS 120

static const char *const ROLE_TABS[][2] = {{"all", "All"}, {"chat", "Chat"}, {"kind", "Kinds"}};

typedef struct mhub_view {
    model_rows_t rows;          /* every available model */
    model_frontier_t frontier;  /* the listed ones */
    json_t *tabs;               /* the listed scope's kinds */
    ui_model_browser_t *all;    /* every available model, for its ranker */
    ui_model_rank_t *rank;
    char *counted;              /* the query `counts` are for */
    hmap_t counts;              /* a provider -> its matches */
    int total;
} view_t;

static view_t *view(const hub_t *h) {
    hub_t *hub = (hub_t *)h;
    if (!hub->view) {
        hub->view = xcalloc(1, sizeof *hub->view);
        hmap_init(&hub->view->counts);
    }
    return hub->view;
}

void mhub_view_drop_listed(hub_t *h) {
    if (!h->view) return;
    model_frontier_free(&h->view->frontier);
    json_free(h->view->tabs);
    h->view->tabs = NULL;
}

void mhub_view_drop(hub_t *h) {
    view_t *v = h->view;
    if (!v) return;
    mhub_view_drop_listed(h);
    model_rows_drop_items(&v->rows);
    ui_model_rank_free(v->rank);
    ui_model_browser_free(v->all);
    free(v->counted);
    v->rank = NULL;
    v->all = NULL;
    v->counted = NULL;
}

void mhub_view_free(hub_t *h) {
    if (!h->view) return;
    mhub_view_drop(h);
    model_rows_free(&h->view->rows);
    hmap_free(&h->view->counts, NULL);
    free(h->view);
    h->view = NULL;
}

static ui_model_browser_t *catalogue(const hub_t *h) {
    view_t *v = view(h);
    if (v->all) return v->all;
    v->all = ui_model_browser_new();
    for (size_t i = 0; i < h->available.n; i++) ui_model_browser_add(v->all, h->available.v[i]);
    return v->all;
}

int mhub_view_matches(const hub_t *h, const char *provider) {
    view_t *v = view(h);
    const char *query = mhub_query(h);
    if (!query) return 0;
    if (!str_eq(v->counted, query)) {
        const ui_model_browser_t *all = catalogue(h);
        if (!v->rank) v->rank = ui_model_rank_new(all, true);
        tui_fuzzy_query_t *q = tui_fuzzy_query_new(query);
        hmap_free(&v->counts, NULL);
        hmap_init(&v->counts);
        v->total = 0;
        for (size_t i = 0; i < all->items.n; i++) {
            if (!ui_model_rank_matches(v->rank, i, q)) continue;
            const char *of = all->items.v[i].model->provider;
            hmap_put(&v->counts, of, (void *)((uintptr_t)hmap_get(&v->counts, of) + 1));
            v->total++;
        }
        tui_fuzzy_query_free(q);
        free(v->counted);
        v->counted = xstrdup(query);
    }
    return provider ? (int)(uintptr_t)hmap_get(&v->counts, provider) : v->total;
}

static bool roles_view(const hub_t *h) { return h->entries.v[h->active].kind == E_ROLES && h->assigning == A_NONE; }
static bool locked_view(const hub_t *h) { return h->entries.v[h->active].locked && h->assigning == A_NONE; }

static const char *current_model(const hub_t *h, char out[256]) {
    const ai_model_t *m = h->u->app->model;
    if (m) snprintf(out, 256, "%s/%s", m->provider, m->id);
    return m ? out : NULL;
}

/* ---------- the sidebar ---------- */

/* the variables whose values sign a provider in, joined; NULL: it has none (owned) */
static char *env_vars(const char *provider) {
    sb_t b = SB_INIT;
    const json_t *v;
    json_arr_foreach(json_get_arr(catalog_provider_info(provider), "envVars"), i, v) sb_appendf(&b, "%s%s", i ? " or " : "", json_sv(v) ? json_sv(v) : "");
    return b.len ? sb_detach(&b) : NULL;
}

/* providerDot: how the last look for its models went */
static const char *provider_dot(const char *provider) {
    static const char *const DOTS[][2] = {{"ok", "success"}, {"cached", "warning"}, {"empty", "warning"}, {"unavailable", "error"}, {"unauthenticated", "muted"}};
    json_t *state = catalog_local_discovery_state(provider);
    const char *dot = NULL;
    for (size_t i = 0; i < ARRAY_LEN(DOTS); i++)
        if (str_eq(json_get_str(state, "status"), DOTS[i][0])) dot = DOTS[i][1];
    json_free(state);
    return dot;
}

static char *entry_id(const entry_t *e) {
    return e->kind == E_PROVIDER ? xasprintf("provider:%s", e->provider) : xstrdup(e->kind == E_ROLES ? "roles" : "all");
}

static json_t *scopes(const hub_t *h) {
    json_t *out = json_arr();
    bool searching = mhub_query(h) != NULL;
    for (size_t i = 0; i < h->entries.n; i++) {
        const entry_t *e = &h->entries.v[i];
        if (e->kind == E_SEP) continue;
        json_t *o = json_obj();
        json_set(o, "id", json_str_own(entry_id(e)));
        json_set(o, "label", msg_str(e->label));
        json_push(out, o);
        if (e->kind != E_PROVIDER) {
            strvec_t roles = mhub_visible_roles(h);
            json_set_str(o, "icon", e->kind == E_ROLES ? "sparkles" : "list");
            json_set_int(o, "count", (int64_t)(e->kind == E_ROLES ? roles.n : searching ? (size_t)mhub_match_count(h, NULL) : h->available.n));
            strvec_free(&roles);
            continue;
        }
        json_set(o, "mark", sheet_provider_mark(e->provider));
        json_set_str(o, "group", e->locked ? "Not signed in" : "Providers");
        if (e->locked) {
            char *vars = e->oauth ? NULL : env_vars(e->provider);
            json_set(o, "disabled", e->oauth ? json_str("Sign in with /login") : vars ? json_str_own(xasprintf("Set %s to sign in", vars))
                                                                                      : json_str("Add an API key in config to sign in"));
            json_set_str(o, "dot", "muted");
            free(vars);
            continue;
        }
        const char *dot = provider_dot(e->provider);
        json_set_int(o, "count", searching ? mhub_match_count(h, e->provider) : e->annotation ? atoi(e->annotation) : 0);
        if (dot) json_set_str(o, "dot", dot);
    }
    return out;
}

/* ---------- the action bar ---------- */

static json_t *act(json_t *bar, const char *id, const char *label, const char *key, bool primary) {
    json_t *a = ov_action(id, label, key);
    if (primary) json_set_bool(a, "primary", true);
    json_push(bar, a);
    return a;
}

/* a command of the Roles view by its key; while a query is typed that takes the letters, and the button has no keycap */
static void role_act(json_t *bar, const hub_t *h, const char *name, const char *label, const char *key) {
    char *id = xasprintf("roles:%s", name);
    bool enter = !strcmp(key, "enter");
    act(bar, id, label, mhub_query(h) && !enter ? NULL : key, enter);
    free(id);
}

static bool in_cycle(const char *role) {
    strvec_t order = mhub_cycle_order();
    bool in = strvec_contains(&order, role);
    strvec_free(&order);
    return in;
}

static void role_row_actions(json_t *bar, const hub_t *h) {
    const rrow_t *row = h->role_index < (int)h->rrows.n ? &h->rrows.v[h->role_index] : NULL;
    bool compaction = mhub_row_model(h) != NULL;
    if (!row) return;
    if (row->kind == R_ROLE) {
        assign_t *a;
        int scope;
        mhub_assigned(h, row->role, &a);
        role_act(bar, h, "pick", "Pick model", "enter");
        role_act(bar, h, "fallback", "Add fallback", "f");
        if (a && !a->auto_selected) role_act(bar, h, "clear", "Clear", "x");
        if (mhub_thinking_target(h, row->role, &scope)) role_act(bar, h, "thinking", "Thinking", "t");
        if (compaction) role_act(bar, h, "compaction", "Compaction limit", "k");
        role_act(bar, h, "cycle", in_cycle(row->role) ? "Leave cycle" : "Add to cycle", "c");
        role_act(bar, h, "new", "New role", "n");
        role_act(bar, h, "save", "Save preset", "s");
        strvec_t presets = mp_names();
        if (presets.n) role_act(bar, h, "nextPreset", "Next preset", "p");
        strvec_free(&presets);
    } else if (row->kind == R_FALLBACK) {
        role_act(bar, h, "pick", "Replace", "enter");
        role_act(bar, h, "fallback", "Add another", "f");
        role_act(bar, h, "clear", "Remove", "x");
        if (mhub_fallback_model(row->selector, NULL, NULL)) role_act(bar, h, "thinking", "Thinking", "t");
        if (compaction) role_act(bar, h, "compaction", "Compaction limit", "k");
        role_act(bar, h, "earlier", "Earlier", "[");
        role_act(bar, h, "later", "Later", "]");
    } else if (row->kind == R_CHAINKEY) {
        role_act(bar, h, "pick", "Add fallback", "enter");
        role_act(bar, h, "clear", "Clear chain", "x");
    } else if (row->kind == R_NEWFALLBACK) {
        role_act(bar, h, "pick", "New fallback chain", "enter");
    } else if (row->kind == R_NEWROLE) {
        role_act(bar, h, "pick", "New role", "enter");
    }
}

/* each button runs the path of the key it shows */
static json_t *actions(const hub_t *h) {
    json_t *bar = json_arr();
    const entry_t *e = &h->entries.v[h->active];
    const char *close = NULL, *confirm = dock_key("tui.select.confirm", "enter");
    if (h->strip == S_NAME) {
        bool pending = h->name_confirm && !strcmp(h->name_confirm, sb_cstr((sb_t *)&h->name_input));
        if (h->name_purpose == N_COMPACTION) act(bar, "compactionPoint", pending ? "Accept compaction point" : "Set compaction point", "enter", true);
        else if (h->name_purpose == N_PRESET) act(bar, "presetName", "Save preset", "enter", true);
        else act(bar, "roleName", "Create role", "enter", true);
        close = "Cancel";
    } else if (h->strip) {
        act(bar, "stripApply", h->strip == S_THINKING ? "Apply" : h->strip == S_SCOPE ? "Save to scope" : "Assign / clear", "enter", true);
        close = h->strip == S_THINKING ? "Keep" : "Cancel";
    } else if (h->assigning != A_NONE) {
        act(bar, "assign", h->assigning == A_FALLBACK ? "Pick fallback" : h->assigning == A_FALLBACKKEY ? "Pick protected model" : "Assign", confirm, true);
        if (mhub_can_refresh(e)) act(bar, "refresh", "Refresh provider", "f5", false);
        close = "Cancel";
    } else if (e->kind == E_ROLES) {
        role_row_actions(bar, h);
    } else if (e->locked) {
        if (e->oauth) act(bar, "login", "Log in", confirm, true);
    } else {
        json_t *assign = act(bar, "assign", "Assign role", "enter", true);
        if (!ui_model_browser_selected(h->b)) json_set_str(assign, "disabled", "No model selected");
        if (mhub_can_refresh(e)) act(bar, "refresh", "Refresh provider", "f5", false);
        if (mhub_manage_url(h)) act(bar, "manage", "Manage access", "f6", false);
        if (mhub_query(h)) close = "Clear search";
    }
    json_push(bar, ov_close_action(close));
    return bar;
}

/* ---------- the strip ---------- */

static json_t *name_strip(hub_t *h) {
    const char *style;
    char *notice = mhub_name_notice(h, &style), *text = xasprintf("  %s", notice);
    json_t *strip = json_obj(), *label;
    if (h->name_purpose == N_COMPACTION) label = msg_span(msg_span(NULL, h->strip_model->id, "mono"), " limit ", "muted");
    else label = msg_span(NULL, h->name_purpose == N_PRESET ? "Preset name " : "New role name ", "muted");
    label = msg_span(msg_span(label, sb_cstr(&h->name_input), "mono"), "\xe2\x96\x8f", "accent");
    json_set(strip, "label", msg_span(label, text, style));
    json_set(strip, "items", json_arr());
    free(notice), free(text);
    return strip;
}

static json_t *strip_label(const hub_t *h) {
    if (h->strip == S_ROLE) {
        bool keys = true; /* the second step of a new fallback chain has only these */
        for (size_t i = 0; i < h->chips.n; i++) keys = keys && str_starts(h->chips.v[i].label, "for ");
        if (keys) return msg_span(NULL, "New fallback chain", "muted");
        return msg_span(msg_span(msg_span(NULL, "Assign ", "muted"), h->strip_model->id, "mono"), " to", "muted");
    }
    rinfo_t info = mhub_role_info(h->strip_role ? h->strip_role : "");
    char *role = str_lower(info.tag ? info.tag : h->strip_role ? h->strip_role : "");
    json_t *label = msg_span(msg_span(NULL, h->strip == S_THINKING ? "Thinking for " : "Save ", "muted"), role, "strong");
    label = msg_span(msg_span(label, " \xc2\xb7 ", "muted"), h->strip_model->id, "mono");
    if (h->strip == S_SCOPE) label = msg_span(label, " to", "muted");
    free(role);
    mhub_role_info_free(&info);
    return label;
}

static json_t *strip(hub_t *h) {
    if (!h->strip) return NULL;
    if (h->strip == S_NAME) return name_strip(h);
    json_t *out = json_obj(), *items = json_arr();
    for (size_t i = 0; i < h->chips.n; i++) {
        const chip_t *c = &h->chips.v[i];
        assign_t *a = NULL;
        if (c->role && c->action == CH_UNASSIGN) mhub_assigned(h, c->role, &a);
        const char *level = c->action == CH_THINKING ? c->level : a && !a->auto_selected ? a->level : NULL;
        char *dot = mention_thinking_dot(level);
        json_t *o = json_obj();
        json_set(o, "id", json_str_own(xasprintf("%zu", i)));
        json_set(o, "label", msg_str(c->label));
        if (c->action == CH_UNASSIGN || (h->strip == S_THINKING && h->strip_fallback_index < 0 && str_eq(c->level, h->strip_initial))) json_set_bool(o, "on", true);
        if (dot) json_set_str(o, "dot", dot);
        json_push(items, o);
        free(dot);
    }
    json_set(out, "label", strip_label(h));
    json_set(out, "items", items);
    json_set(out, "selected", json_str_own(xasprintf("%zu", h->chip_index)));
    return out;
}

/* ---------- the Roles view ---------- */

static char *row_key(const rrow_t *r) { /* rolesRowKey */
    switch (r->kind) {
    case R_ROLE: return xasprintf("role:%s", r->role);
    case R_CHAINKEY: return xasprintf("chain:%s", r->role);
    case R_FALLBACK: return xasprintf("fallback:%s:%d", r->role, r->chain_index);
    case R_NEWROLE: return xstrdup("newRole");
    case R_NEWFALLBACK: return xstrdup("newFallback");
    default: return NULL;
    }
}

static void role_item(json_t *items, const hub_t *h, const rrow_t *r, const char *id, const strvec_t *cycle) {
    rinfo_t info = mhub_role_info(r->role);
    assign_t *a;
    mhub_assigned(h, r->role, &a);
    json_t *it = sheet_item(items, id, info.label, strcmp(info.name, info.label) ? info.name : NULL), *facts = json_obj();
    if (a) {
        json_set(facts, "model", json_str_own(xasprintf("%s%s/%s", a->auto_selected ? "auto \xe2\x86\x92 " : "", a->model->provider, a->model->id)));
        if (a->level && strcmp(a->level, "inherit")) json_set_str(facts, "thinking", ui_thinking_label(a->level));
    } else json_set_str(facts, "model", "\xe2\x80\x94");
    json_set(it, "facts", facts);
    if (!a || a->auto_selected) json_set_str(it, "tone", "muted");
    for (size_t i = 0; i < cycle->n; i++) {
        if (strcmp(cycle->v[i], r->role)) continue;
        json_t *badges = json_arr(), *b = json_obj();
        json_set(b, "text", json_str_own(xasprintf("cycle %zu", i + 1)));
        json_set_str(b, "tone", "accent");
        json_set(b, "title", json_str_own(xasprintf("Stop %zu of the quick-switch cycle", i + 1)));
        json_push(badges, b);
        json_set(it, "badges", badges);
        break;
    }
    mhub_role_info_free(&info);
}

static json_t *head(json_t *order, const char *group, const char *label) {
    json_t *g = json_obj();
    json_set_str(g, "group", group);
    json_set_str(g, "label", label);
    json_set_int(g, "count", 0);
    json_push(order, g);
    return g;
}

/* the rows and their order: the separators become heads, which count roles and chains */
static void role_rows(tui_node_t *n, const hub_t *h) {
    json_t *items = json_arr(), *order = json_arr();
    json_t *group = h->role_tab == 2 ? head(order, "kind", "Kind roles") : head(order, "chat", "Chat roles");
    strvec_t cycle = mhub_cycle_order();
    for (size_t i = 0; i < h->rrows.n; i++) {
        const rrow_t *r = &h->rrows.v[i];
        char *id = row_key(r);
        if (r->kind == R_SEP) {
            group = i && h->rrows.v[i - 1].kind == R_NEWROLE ? head(order, "chains", "Model fallback chains") : head(order, "kind", "Kind roles");
            continue;
        }
        json_push_str(order, id);
        if (r->kind == R_ROLE || r->kind == R_CHAINKEY) json_set_int(group, "count", json_get_int(group, "count", 0) + 1);
        if (r->kind == R_ROLE) {
            role_item(items, h, r, id, &cycle);
        } else if (r->kind == R_CHAINKEY || r->kind == R_FALLBACK) {
            char *detail = r->kind == R_FALLBACK ? xasprintf("fallback %d", r->chain_index + 1) : NULL;
            json_t *it = sheet_item(items, id, r->kind == R_FALLBACK ? r->selector : r->role, detail ? detail : "fallback chain");
            json_set_bool(it, "mono", true);
            if (r->kind == R_FALLBACK) json_set_int(it, "depth", 1);
            else json_set_str(it, "icon", "git-branch");
            free(detail);
        } else {
            json_t *it = sheet_item(items, id, r->kind == R_NEWROLE ? "New role\xe2\x80\xa6" : "New fallback chain\xe2\x80\xa6", NULL);
            json_set_str(it, "icon", "plus");
            json_set_str(it, "tone", "muted");
        }
        if ((int)i == h->role_index) tui_node_set_str(n, "selected", id);
        free(id);
    }
    strvec_free(&cycle);
    tui_node_set(n, "items", items);
    tui_node_set(n, "order", order);
}

static json_t *tab(json_t *tabs, const char *id, const char *label, int64_t count) {
    json_t *t = json_obj();
    json_set_str(t, "id", id);
    json_set_str(t, "label", label);
    json_set_int(t, "count", count);
    json_push(tabs, t);
    return t;
}

static void describe_roles(tui_node_t *n, const hub_t *h) {
    json_t *tabs = json_arr(), *columns = json_arr();
    strvec_t roles = mhub_visible_roles(h);
    int64_t kinds = 0, total = 2; /* the rows of the All tab with the two "New" ones */
    for (size_t i = 0; i < roles.n; i++) {
        rinfo_t info = mhub_role_info(roles.v[i]);
        strvec_t chain = mhub_chain(roles.v[i]);
        kinds += info.kind_section;
        total += 1 + (int64_t)chain.n;
        strvec_free(&chain);
        mhub_role_info_free(&info);
    }
    const char *key;
    const json_t *entries;
    json_obj_foreach(mhub_chains(), i, key, entries) {
        if (!strchr(key, '/') || !json_is_arr(entries)) continue;
        strvec_t chain = mhub_chain(key);
        total += 1 + (int64_t)chain.n;
        strvec_free(&chain);
    }
    int64_t counts[] = {(int64_t)roles.n, (int64_t)roles.n - kinds, kinds};
    for (size_t i = 0; i < ARRAY_LEN(ROLE_TABS); i++) tab(tabs, ROLE_TABS[i][0], ROLE_TABS[i][1], counts[i]);
    strvec_free(&roles);
    tui_node_set(n, "tabs", tabs);
    tui_node_set_str(n, "tab", ROLE_TABS[h->role_tab][0]);
    sheet_column(columns, "model", "Model", "text", 2);
    sheet_column(columns, "thinking", "Thinking", "dim", 1);
    tui_node_set(n, "columns", columns);
    role_rows(n, h);
    tui_node_set_int(n, "total", total);
}

/* ---------- the models ---------- */

static json_t *kind_tabs(const hub_t *h) {
    static const char *const LABELS[] = {"All", "Chat", "Tiny", "Image", "TTS", "STT", "Search", "Judge", "Embedding", "Rerank", "Video"};
    const entry_t *e = &h->entries.v[h->active];
    int64_t counts[ARRAY_LEN(LABELS)] = {0};
    for (size_t i = 0; i < h->available.n; i++) {
        const ai_model_t *m = h->available.v[i];
        if ((e->kind == E_PROVIDER && strcmp(m->provider, e->provider)) || !mhub_accepts(h, m)) continue;
        counts[0]++;
        for (size_t k = 1; k < ARRAY_LEN(LABELS); k++) counts[k] += !strcmp(catalog_model_kind(m), MHUB_KINDS[k]);
    }
    json_t *tabs = json_arr();
    for (size_t k = 0; k < ARRAY_LEN(LABELS); k++) tab(tabs, MHUB_KINDS[k], LABELS[k], counts[k]);
    return tabs;
}

static void describe_models(tui_node_t *n, hub_t *h) {
    view_t *v = view(h);
    const entry_t *e = &h->entries.v[h->active];
    const ui_model_browser_t *all = catalogue(h);
    char current[256];
    model_rows_items(&v->rows, h->b, all->items.v, all->items.n);
    if (locked_view(h)) {
        const char *used = current_model(h, current);
        tui_node_set(n, "columns", model_columns());
        tui_node_set(n, "items", json_ref(v->rows.items));
        tui_node_set(n, "order", json_arr());
        tui_node_set_int(n, "total", e->catalog_count);
        if (used) {
            json_t *list = json_arr();
            json_push_str(list, used);
            tui_node_set(n, "current", list);
        }
        return;
    }
    bool searching = mhub_query(h) != NULL;
    model_grouping_t by = {.providers = e->kind == E_ALL && !searching, .rest = e->kind == E_PROVIDER ? e->label : searching ? "Matches" : "All models"};
    model_rows_describe(n, &v->rows, h->b, by, current_model(h, current));
    if (!v->tabs) v->tabs = kind_tabs(h);
    tui_node_set(n, "tabs", json_ref(v->tabs));
    tui_node_set_str(n, "tab", MHUB_KINDS[h->kind_tab]);
    tui_node_set_str(n, "state", !h->b->visible.n && !searching && ui_model_catalog_refreshing() ? "loading" : "ready");
    char *why = mhub_empty_state(h), *plain = str_trim(why ? why : "");
    if (*plain) tui_node_set(n, "empty", msg_str(plain));
    else if (e->kind == E_PROVIDER) tui_node_set(n, "empty", json_str_own(xasprintf("No models from %s yet", e->label)));
    else tui_node_set_str(n, "empty", "No models available in this scope");
    free(why), free(plain);
}

/* ---------- the subtitle ---------- */

static json_t *subtitle(const hub_t *h) {
    const char *url = mhub_manage_url(h);
    if (h->assigning == A_FALLBACKKEY) return json_str("New fallback chain \xe2\x80\x94 pick the model it protects");
    if (h->assigning != A_NONE) {
        rinfo_t info = mhub_role_info(h->assign_role);
        const char *verb = h->assigning == A_ROLE ? "Assigning " : h->assign_index < 0 ? "Adding fallback for " : "Replacing fallback of ";
        json_t *s = msg_span(msg_span(NULL, verb, NULL), info.label, "strong");
        mhub_role_info_free(&info);
        return s;
    }
    if (url) {
        char *text = xasprintf("F6 manages access at %s", url);
        json_t *s = msg_span(msg_span(NULL, "On \xc2\xb7 ", "muted"), text, "muted");
        free(text);
        return s;
    }
    if (h->entries.v[h->active].kind != E_ROLES) return NULL;
    strvec_t presets = mp_names();
    size_t saved = presets.n;
    strvec_free(&presets);
    if (!saved) return json_str("Cleared roles fall back to auto-selection");
    char *active = mp_active();
    json_t *s = msg_span(msg_span(NULL, "Preset ", "muted"), active ? active : "custom", active ? "strong" : "muted");
    free(active);
    return msg_span(s, " \xc2\xb7 Cleared roles fall back to auto-selection", "muted");
}

/* ---------- the preview ---------- */

static void preview_model(tui_node_t *n, const hub_t *h, const ai_model_t *m) {
    char current[256];
    ui_model_item_t it = {.model = m, .selector = xasprintf("%s/%s", m->provider, m->id)};
    model_preview(n, h->b, &it, current_model(h, current));
    free(it.selector);
}

static void preview_chain(tui_node_t *n, const char *key) {
    strvec_t chain = mhub_chain(key);
    sb_t md = SB_INIT;
    for (size_t i = 0; i < chain.n; i++) sb_appendf(&md, "%s%zu. `%s`", i ? "\n" : "", i + 1, chain.v[i]);
    if (chain.n) {
        tui_node_t *section = msg_node(n, "section", NULL, NULL);
        tui_node_set_str(section, "head", "Fallback chain");
        msg_md(section, NULL, md.s);
    }
    sb_free(&md);
    strvec_free(&chain);
}

static void role_fact(json_t *facts, const char *name, const char *value) {
    json_t *f = json_obj();
    json_set(f, "k", msg_span(NULL, name, "muted"));
    json_set_str(f, "v", value);
    json_push(facts, f);
}

static void titled(tui_node_t *n, const char *title, const char *text) {
    msg_text(n, NULL, "omp.picker.title", title);
    tui_node_set_str(msg_spans(n, NULL, NULL, msg_span(NULL, text, "muted")), "wrap", "word");
}

static void preview_role(tui_node_t *n, const hub_t *h) {
    const rrow_t *r = h->role_index < (int)h->rrows.n ? &h->rrows.v[h->role_index] : NULL;
    if (!r) return;
    if (r->kind == R_ROLE) {
        rinfo_t info = mhub_role_info(r->role);
        assign_t *a;
        mhub_assigned(h, r->role, &a);
        if (a) {
            json_t *facts = json_arr();
            preview_model(n, h, a->model);
            role_fact(facts, "Role", info.name);
            role_fact(facts, "Thinking", ui_thinking_label(a->level ? a->level : "inherit"));
            role_fact(facts, "Source", a->auto_selected ? "auto-selected" : "configured");
            tui_node_set(msg_node(n, "kv", NULL, NULL), "items", facts);
        } else titled(n, info.name, "Not assigned; no available model fits this role.");
        mhub_role_info_free(&info);
        preview_chain(n, r->role);
    } else if (r->kind == R_FALLBACK || r->kind == R_CHAINKEY) {
        const ai_model_t *m = r->kind == R_FALLBACK ? mhub_fallback_model(r->selector, NULL, NULL) : NULL;
        if (m) preview_model(n, h, m);
        else msg_spans(n, NULL, "omp.picker.title", msg_span(NULL, r->kind == R_FALLBACK ? r->selector : r->role, "mono"));
        preview_chain(n, r->role);
    } else if (r->kind == R_NEWROLE) {
        titled(n, "New role", "Name a custom role, then pick the model it runs on.");
    } else if (r->kind == R_NEWFALLBACK) {
        titled(n, "New fallback chain", "Pick the model (or provider) a new retry fallback chain protects.");
    }
}

static char *locked_message(const entry_t *e) {
    char *vars = env_vars(e->provider);
    char *r = vars ? xasprintf("%s has no credentials configured. Set %s in your environment, or add a key in config.", e->label, vars)
                   : xasprintf("%s has no credentials configured. Add an API key for this provider in config.", e->label);
    free(vars);
    return r;
}

static void preview_locked(tui_node_t *n, const entry_t *e, const char *message) {
    titled(n, e->label, message);
    if (!e->catalog_count) return;
    sb_t md = SB_INIT;
    for (size_t i = 0; i < catalog_count(); i++) {
        const ai_model_t *m = catalog_at(i);
        if (!strcmp(m->provider, e->provider) && !json_get_bool(m->raw, "gone", false)) sb_appendf(&md, "%s- `%s`", md.len ? "\n" : "", m->id);
    }
    tui_node_t *section = msg_node(n, "section", NULL, NULL);
    tui_node_set(section, "head", json_str_own(xasprintf("%d models in catalog", e->catalog_count)));
    msg_md(section, NULL, sb_cstr(&md));
    sb_free(&md);
}

static bool hub_event(tui_node_t *n, const tui_event_t *ev, void *ud);

/* the selected model, on All models of a wide pane under the chart of what is listed */
static void preview_listed(tui_node_t *n, hub_t *h) {
    const ui_model_item_t *sel = ui_model_browser_selected(h->b);
    view_t *v = view(h);
    char current[256];
    if (h->entries.v[h->active].kind == E_ALL && tui_term(h->u->tui)->cols >= CHART_MIN_COLUMNS) {
        if (!v->frontier.points) {
            const ai_model_t **listed = xcalloc(h->b->items.n + 1, sizeof *listed);
            for (size_t i = 0; i < h->b->items.n; i++) listed[i] = h->b->items.v[i].model;
            model_frontier_build(&v->frontier, h->b, listed, h->b->items.n);
            free(listed);
        }
        if (json_len(v->frontier.points)) {
            tui_node_t *chart = model_frontier_chart(n, &v->frontier, sel ? sel->selector : NULL);
            tui_node_set_str(chart, "size", "lg");
            tui_node_set_handlers(chart, &(tui_handlers_t){.on_event = hub_event, .ud = h});
        }
    }
    if (sel) model_preview(n, h->b, sel, current_model(h, current));
}

/* ---------- events ---------- */

static void pick_role_tab(hub_t *h, const char *id) {
    for (size_t i = 0; i < ARRAY_LEN(ROLE_TABS); i++)
        if (str_eq(id, ROLE_TABS[i][0])) mhub_set_role_tab(h, (int)i);
}

static void pick_kind(hub_t *h, const char *id) {
    for (size_t i = 0; i < ARRAY_LEN(MHUB_KINDS); i++)
        if (str_eq(id, MHUB_KINDS[i])) mhub_set_kind(h, (int)i);
}

/* a row was clicked; the hub may be gone after an activation */
static void pick_row(hub_t *h, const char *item, bool activate) {
    if (h->strip || !item) return;
    if (roles_view(h)) {
        for (size_t i = 0; i < h->rrows.n; i++) {
            char *id = row_key(&h->rrows.v[i]);
            bool hit = str_eq(id, item);
            free(id);
            if (!hit) continue;
            h->focus_list = true;
            h->role_index = (int)i;
            if (activate) mhub_activate_row(h, (int)i);
            return;
        }
    } else if (mhub_lists_models(h) && ui_model_browser_select(h->b, item)) {
        const ai_model_t *m = ui_model_browser_selected(h->b)->model;
        if (m != h->committed_model) mhub_committed_clear(h);
        h->focus_list = true;
        if (activate) mhub_activate_model(h, m);
    }
}

static void role_command(hub_t *h, const char *name) {
    static const struct {
        const char *name;
        char key;
    } COMMANDS[] = {{"pick", 'e'},    {"clear", 'x'},    {"fallback", 'f'},   {"cycle", 'c'}, {"earlier", '['},   {"later", ']'},
                    {"new", 'n'},     {"thinking", 't'}, {"compaction", 'k'}, {"save", 's'},  {"nextPreset", 'p'}};
    if (!roles_view(h) || h->strip) return;
    h->focus_list = true;
    for (size_t i = 0; i < ARRAY_LEN(COMMANDS); i++)
        if (!strcmp(COMMANDS[i].name, name)) mhub_roles_action(h, COMMANDS[i].key);
}

static void pick_chip(hub_t *h, const char *id) {
    char *end;
    unsigned long i = id && *id ? strtoul(id, &end, 10) : ULONG_MAX;
    if (!h->strip || h->strip == S_NAME || i >= h->chips.n || *end) return;
    h->chip_index = i;
    mhub_committed_clear(h); /* a pointer's activation is deliberate */
    mhub_activate_chip(h);
}

static void pick_scope(hub_t *h, const char *id) {
    for (size_t i = 0; i < h->entries.n; i++) {
        if (h->entries.v[i].kind == E_SEP) continue;
        char *mine = entry_id(&h->entries.v[i]);
        bool hit = str_eq(mine, id);
        free(mine);
        if (!hit) continue;
        mhub_select_entry(h, i); /* the hub may be gone */
        return;
    }
}

static bool hub_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    hub_t *h = ud;
    ui_t *u = h->u;
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        if (strcmp(tui_node_kind(n), "chart") != 0) pick_row(h, ev->item, ev->type == TUI_EV_ACTIVATE);
        else if (!h->strip && mhub_lists_models(h) && model_frontier_select(&view(h)->frontier, h->b, ev->item)) h->focus_list = true;
        tui_request_render(u->tui);
        return true;
    }
    if (ev->type != TUI_EV_ACTION || !ev->act) return false;
    const entry_t *e = &h->entries.v[h->active];
    const char *a = ev->act;
    if (!strcmp(a, "close")) mhub_cancel(h);
    else if (str_starts(a, "roles:")) role_command(h, a + strlen("roles:"));
    else if (!strcmp(a, "scope")) pick_scope(h, ev->value);
    else if (!strcmp(a, "tab")) {
        if (roles_view(h)) pick_role_tab(h, ev->value);
        else pick_kind(h, ev->value);
    } else if (!strcmp(a, "strip")) pick_chip(h, ev->value);
    else if (!strcmp(a, "stripApply")) {
        mhub_committed_clear(h);
        if (h->strip && h->strip != S_NAME) mhub_activate_chip(h);
    } else if (!strcmp(a, "roleName") || !strcmp(a, "presetName") || !strcmp(a, "compactionPoint")) {
        if (h->strip == S_NAME) mhub_submit_name(h);
    } else if (!strcmp(a, "cancel")) {
        if (h->strip) mhub_close_strip(h);
    } else if (!strcmp(a, "clear")) {
        if (mhub_query(h)) {
            ui_model_browser_clear_query(h->b);
            mhub_query_changed(h);
        }
    } else if (!strcmp(a, "assign")) {
        const ui_model_item_t *sel = !h->strip && mhub_lists_models(h) ? ui_model_browser_selected(h->b) : NULL;
        h->focus_list = h->focus_list || sel;
        if (sel) mhub_activate_model(h, sel->model);
    } else if (!strcmp(a, "refresh")) mhub_refresh(h);
    else if (!strcmp(a, "manage")) {
        if (mhub_manage_url(h)) ui_open_in_browser(mhub_manage_url(h));
    } else if (!strcmp(a, "login")) {
        if (locked_view(h)) mhub_login(h, e);
    } else return false;
    tui_request_render(u->tui);
    return true;
}

/* ---------- the picker ---------- */

tui_node_t *mhub_describe(tui_component_t *c) {
    hub_t *h = (hub_t *)c;
    if (!tui_native_rendering()) return NULL;
    static const char *const FIXED[][2] = {{"title", "Models"}, {"icon", "cpu"}, {"size", "lg"}, {"layout", "rows"}, {"preview", "side"},
                                           {"placeholder", "Search models\xe2\x80\xa6"}};
    const entry_t *e = &h->entries.v[h->active];
    bool roles = roles_view(h), locked = locked_view(h);
    tui_node_t *n = msg_node(NULL, "picker", NULL, NULL);
    ov_handle(n, c, hub_event);
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    ui_model_browser_set_max_visible(h->b, MAX(10, MAX(16, tui_term(h->u->tui)->rows) - 4) - 7);
    const char *query = h->b->query ? h->b->query : "";
    if (!roles || *query) tui_node_set_str(n, "query", query); /* the Roles view's letters are commands until one is typed */
    tui_node_set_int(n, "cursor", pt_utf16_at(query, h->b->caret));
    tui_node_set_str(n, "noun", roles ? "roles" : "models");
    tui_node_set(n, "subtitle", subtitle(h));
    tui_node_set(n, "scopes", scopes(h));
    tui_node_set(n, "scope", json_str_own(entry_id(e)));
    tui_node_set(n, "actions", actions(h));
    tui_node_set(n, "strip", strip(h));
    tui_node_set_str(n, "focus", h->strip ? "strip" : h->focus_list ? "list" : "scopes");
    if (roles) {
        describe_roles(n, h);
        preview_role(n, h);
        return n;
    }
    describe_models(n, h);
    if (locked) {
        char *message = locked_message(e);
        tui_node_set(n, "empty", msg_str(message));
        preview_locked(n, e, message);
        free(message);
    } else preview_listed(n, h);
    return n;
}
