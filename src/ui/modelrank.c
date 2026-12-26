/* modelrank.c - see modelrank.h */
#include "ui/modelrank.h"

#include "config/settings.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>

/* what a query does not change of an item */
typedef struct {
    char *id, *selector, *provider; /* compact */
    long model_affinity, provider_affinity, group;
    tui_fuzzy_text_t *text, *model_text; /* the latter made when a scoped query first needs it */
} rank_keys_t;

struct ui_model_rank {
    const ui_model_browser_t *b;
    bool names;
    size_t n;
    rank_keys_t *keys;
};

char *ui_model_compact(const char *s) {
    sb_t b = SB_INIT;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++)
        if (*p >= 0x80 || isalnum(*p)) sb_putc(&b, (char)tolower(*p));
    return sb_detach(&b);
}

char *ui_model_scoped_query(const char *query, const char **model) {
    while (isspace((unsigned char)*query)) query++;
    size_t n = strcspn(query, "/");
    if (!n || !query[n]) return NULL;
    char *prefix = xstrndup(query, n), *key = ui_model_compact(prefix);
    bool one_word = !prefix[strcspn(prefix, " \t\r\n")];
    free(prefix);
    *model = query + n + 1;
    if (one_word && *key) return key;
    free(key);
    return NULL;
}

/* ---------- affinity (buildSearchAffinity) ---------- */

static void push_unique(strvec_t *v, const char *s) {
    char *t = str_trim(s), *l = str_lower(t);
    free(t);
    if (*l && !strvec_contains(v, l)) strvec_push(v, l);
    free(l);
}

static const ui_role_assign_t *role_of(const ui_model_browser_t *b, const char *role) {
    for (size_t i = 0; i < b->nroles; i++)
        if (!strcmp(b->roles[i].role, role)) return &b->roles[i];
    return NULL;
}

typedef struct {
    char *name;
    int count, first;
} role_provider_t;

static int by_roles(const void *a, const void *b) {
    const role_provider_t *x = a, *y = b;
    return x->count != y->count ? y->count - x->count : x->first - y->first;
}

/* models: those of configured roles, then the recently used. Providers: `modelProviderOrder`, those of roles (most first), those
 * recently used */
static void affinity(const ui_model_browser_t *b, strvec_t *models, strvec_t *providers) {
    static const char *const ROLE_IDS[] = {"default", "smol", "slow", "vision", "plan", "commit", "tiny", "memory",
                                           "task", "advisor", "widget", "image", "web", "speech", "dictation", "judge"};
    const json_t *x;
    json_arr_foreach(settings_get("modelProviderOrder"), i, x) if (json_is_str(x)) push_unique(providers, json_sv(x));
    strvec_t seen = {0};
    VEC(role_provider_t) held = {0};
    int at = 0;
    for (size_t r = 0; r < ARRAY_LEN(ROLE_IDS) + b->nroles; r++) {
        const char *role = r < ARRAY_LEN(ROLE_IDS) ? ROLE_IDS[r] : b->roles[r - ARRAY_LEN(ROLE_IDS)].role;
        if (strvec_contains(&seen, role)) continue;
        strvec_push(&seen, role);
        const ui_role_assign_t *a = role_of(b, role);
        if (a && a->model && !a->auto_selected) {
            char *selector = xasprintf("%s/%s", a->model->provider, a->model->id), *provider = str_lower(a->model->provider);
            push_unique(models, selector);
            size_t k = 0;
            while (k < held.n && strcmp(held.v[k].name, provider)) k++;
            if (k < held.n) held.v[k].count++, free(provider);
            else vec_push(&held, ((role_provider_t){provider, 1, at}));
            free(selector);
        }
        at++;
    }
    xqsort(held.v, held.n, sizeof *held.v, by_roles);
    for (size_t i = 0; i < b->mru.n; i++) push_unique(models, b->mru.v[i]);
    for (size_t i = 0; i < held.n; i++) {
        push_unique(providers, held.v[i].name);
        free(held.v[i].name);
    }
    for (size_t i = 0; i < b->mru.n; i++) {
        size_t n = strcspn(b->mru.v[i], "/");
        if (!n || !b->mru.v[i][n]) continue;
        char *p = xstrndup(b->mru.v[i], n);
        push_unique(providers, p);
        free(p);
    }
    strvec_free(&seen);
    vec_free(&held);
}

static hmap_t places(const strvec_t *v) {
    hmap_t m;
    hmap_init(&m);
    for (size_t i = 0; i < v->n; i++) hmap_put(&m, v->v[i], (void *)(uintptr_t)(i + 1));
    return m;
}

static long place_of(hmap_t *m, const char *s) {
    char *l = str_lower(s);
    size_t at = (size_t)(uintptr_t)hmap_get(m, l);
    free(l);
    return at ? (long)at : LONG_MAX;
}

/* ---------- the texts ---------- */

/* modelLabelSearchText: the id, the model's name when it is another one, `free` */
static char *label_text(const ui_model_rank_t *r, const ui_model_item_t *it) {
    const char *id = it->label ? it->label : it->model->id, *name = it->model->name;
    bool named = r->names && !it->label && name && strcmp(name, id) != 0;
    return xasprintf("%s%s%s%s", id, named ? " " : "", named ? name : "", ui_model_is_free(it->model) ? " free" : "");
}

static char *search_text(const ui_model_rank_t *r, const ui_model_item_t *it) {
    const char *provider = it->label ? "" : it->model->provider, *name = r->names && *provider ? catalog_provider_display_name(provider) : provider;
    char *label = label_text(r, it);
    char *text = strcmp(name, provider) ? xasprintf("%s %s/%s", name, provider, label) : xasprintf("%s/%s", provider, label);
    free(label);
    return text;
}

ui_model_rank_t *ui_model_rank_new(const ui_model_browser_t *b, bool names) {
    ui_model_rank_t *r = xcalloc(1, sizeof *r);
    r->b = b;
    r->names = names;
    r->n = b->items.n;
    r->keys = xcalloc(r->n ? r->n : 1, sizeof *r->keys);
    strvec_t models = {0}, providers = {0};
    affinity(b, &models, &providers);
    hmap_t by_model = places(&models), by_provider = places(&providers);
    const ai_model_t **list = xcalloc(r->n ? r->n : 1, sizeof *list);
    long *groups = xcalloc(r->n ? r->n : 1, sizeof *groups);
    for (size_t i = 0; i < r->n; i++) list[i] = b->items.v[i].model;
    ui_model_order_groups(list, r->n, &b->mru, groups);
    for (size_t i = 0; i < r->n; i++) {
        const ui_model_item_t *it = &b->items.v[i];
        rank_keys_t *k = &r->keys[i];
        const char *provider = it->label ? "" : it->model->provider;
        char *text = search_text(r, it);
        *k = (rank_keys_t){.id = ui_model_compact(it->label ? it->label : it->model->id), .selector = ui_model_compact(it->selector),
                           .provider = ui_model_compact(provider), .model_affinity = place_of(&by_model, it->selector),
                           .provider_affinity = place_of(&by_provider, provider), .group = groups[i], .text = tui_fuzzy_text_new(text)};
        free(text);
    }
    free(list), free(groups);
    hmap_free(&by_model, NULL);
    hmap_free(&by_provider, NULL);
    strvec_free(&models);
    strvec_free(&providers);
    return r;
}

void ui_model_rank_free(ui_model_rank_t *r) {
    if (!r) return;
    for (size_t i = 0; i < r->n; i++) {
        rank_keys_t *k = &r->keys[i];
        free(k->id), free(k->selector), free(k->provider);
        tui_fuzzy_text_free(k->text);
        tui_fuzzy_text_free(k->model_text);
    }
    free(r->keys);
    free(r);
}

bool ui_model_rank_matches(const ui_model_rank_t *r, size_t item, const tui_fuzzy_query_t *query) {
    return tui_fuzzy_query_match_text(query, r->keys[item].text, NULL);
}

/* ---------- a query ---------- */

enum { SCOPE_EXACT, SCOPE_PREFIX, SCOPE_NONE };

typedef struct {
    const rank_keys_t *k;
    size_t i;
    int scope, tier;
    double score;
} rank_row_t;

/* searchTier: the exact id or selector, one that holds the query, a fuzzy match only */
static int tier(const char *query, const char *id, const char *selector) {
    if (!*query) return 2;
    if (!strcmp(query, id) || !strcmp(query, selector)) return 0;
    return strstr(id, query) || strstr(selector, query) ? 1 : 2;
}

static int sign(double d) { return d < 0 ? -1 : d > 0; }

static int by_rank(const void *a, const void *b) {
    const rank_row_t *x = a, *y = b;
    if (x->scope != y->scope) return x->scope - y->scope;
    if (x->tier != y->tier) return x->tier - y->tier;
    if (x->k->model_affinity != y->k->model_affinity) return x->k->model_affinity < y->k->model_affinity ? -1 : 1;
    if (x->k->provider_affinity != y->k->provider_affinity) return x->k->provider_affinity < y->k->provider_affinity ? -1 : 1;
    int d = sign(floor(x->score / 10 + 0.5) - floor(y->score / 10 + 0.5)); /* Math.round */
    if (!d && x->k->group != y->k->group) d = x->k->group < y->k->group ? -1 : 1;
    if (!d) d = sign(x->score - y->score);
    return d ? d : x->i < y->i ? -1 : x->i > y->i;
}

size_t *ui_model_rank_query(const ui_model_rank_t *r, const char *query, size_t *n) {
    size_t *out = xcalloc(r->n ? r->n : 1, sizeof *out);
    *n = 0;
    if (!query[strspn(query, " \t\r\n")]) {
        for (size_t i = 0; i < r->n; i++) out[(*n)++] = i;
        return out;
    }
    const char *model = NULL;
    char *provider = ui_model_scoped_query(query, &model), *model_key = provider ? ui_model_compact(model) : NULL, *key = ui_model_compact(query);
    tui_fuzzy_query_t *whole = tui_fuzzy_query_new(query), *part = provider && *model_key ? tui_fuzzy_query_new(model) : NULL;
    VEC(rank_row_t) rows = {0};
    size_t provider_len = provider ? strlen(provider) : 0;
    for (size_t i = 0; i < r->n; i++) {
        rank_keys_t *k = &r->keys[i];
        rank_row_t row = {.k = k, .i = i, .scope = SCOPE_NONE};
        if (provider && !strncmp(k->provider, provider, provider_len)) {
            if (part && !k->model_text) {
                char *text = label_text(r, &r->b->items.v[i]);
                k->model_text = tui_fuzzy_text_new(text);
                free(text);
            }
            if (!part || tui_fuzzy_query_match_text(part, k->model_text, &row.score)) {
                row.scope = k->provider[provider_len] ? SCOPE_PREFIX : SCOPE_EXACT;
                row.tier = tier(model_key, k->id, k->id);
                vec_push(&rows, row);
                continue;
            }
        }
        if (!tui_fuzzy_query_match_text(whole, k->text, &row.score)) continue;
        row.tier = tier(key, k->id, k->selector);
        vec_push(&rows, row);
    }
    xqsort(rows.v, rows.n, sizeof *rows.v, by_rank);
    for (size_t i = 0; i < rows.n; i++) out[i] = rows.v[i].i;
    *n = rows.n;
    vec_free(&rows);
    tui_fuzzy_query_free(whole);
    tui_fuzzy_query_free(part);
    free(provider), free(model_key), free(key);
    return out;
}
