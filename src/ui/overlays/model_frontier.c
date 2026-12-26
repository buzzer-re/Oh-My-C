/* model_frontier.c - see model_frontier.h */
#include "ui/overlays/model_frontier.h"

#include "config/model_resolver.h"
#include "ui/messages/messages.h"

#include <ctype.h>
#include <math.h>
#include <strings.h>

/* ---------- a model's id without what names a route or a version of it (modelStem) ---------- */

static bool digits(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return false;
    return n > 0;
}

/* cuts a tail of `s` that starts at `at`; false when nothing would be left */
static bool cut(char *s, size_t at) {
    if (!at) return false;
    s[at] = 0;
    return true;
}

static bool cut_suffix(char *s, const char *suffix) {
    size_t n = strlen(s), k = strlen(suffix);
    return n > k && !strcmp(s + n - k, suffix) && cut(s, n - k);
}

/* LEADING_ and TRAILING_BRACKETED_AFFIX_PATTERN: wrapper tags in `[…]` or `【…】` around an id or a name (owned) */
static char *strip_brackets(const char *s) {
    static const char *const OPEN[] = {"[", "\xe3\x80\x90"}, *const CLOSE[] = {"]", "\xe3\x80\x91"};
    char *all = str_trim(s), *from = all;
    for (bool again = true; again;) {
        again = false;
        for (int k = 0; k < 2 && !again; k++) {
            const char *end = str_starts(from, OPEN[k]) ? strstr(from, CLOSE[k]) : NULL;
            if (!end || end == from + strlen(OPEN[k])) continue;
            from += (size_t)(end - from) + strlen(CLOSE[k]);
            while (isspace((unsigned char)*from)) from++;
            again = true;
        }
    }
    size_t n = strlen(from);
    for (bool again = true; again && n;) {
        again = false;
        for (int k = 0; k < 2 && !again; k++) {
            size_t c = strlen(CLOSE[k]), o = strlen(OPEN[k]);
            if (n < c || memcmp(from + n - c, CLOSE[k], c)) continue;
            for (size_t i = n - c; i-- > 0;)
                if (!strncmp(from + i, OPEN[k], o)) {
                    n = i;
                    while (n && isspace((unsigned char)from[n - 1])) n--;
                    again = true;
                    break;
                }
        }
    }
    char *r = n ? xstrndup(from, n) : xstrdup(*from ? from : all);
    free(all);
    return r;
}

/* DOTTED_PREFIX: namespaces before a dot (`global.anthropic.`); the last of them may name the vendor (owned) */
static char *cut_namespaces(char *stem) {
    static const char *const REGIONS[] = {"global", "us", "eu", "apac", "jp", "au", "ca", "us-gov"};
    char *vendor = NULL, *s = stem;
    for (;;) {
        size_t n = islower((unsigned char)s[0]) ? strspn(s, "abcdefghijklmnopqrstuvwxyz-") : 0;
        if (!n || s[n] != '.' || !s[n + 1]) break;
        free(vendor);
        vendor = xstrndup(s, n);
        s += n + 1;
    }
    for (size_t i = 0; vendor && i < ARRAY_LEN(REGIONS); i++)
        if (!strcmp(vendor, REGIONS[i])) free(vendor), vendor = NULL;
    /* Bedrock's `deepseek.r1` is everyone else's `deepseek-r1` */
    bool worded = islower((unsigned char)s[0]) && islower((unsigned char)s[1]) && islower((unsigned char)s[2]);
    char *r = vendor && !str_starts(s, vendor) && !worded ? xasprintf("%s-%s", vendor, s) : xstrdup(s);
    free(vendor);
    free(stem);
    return r;
}

/* `-v1:0`, `@default` */
static void cut_version(char *s) {
    size_t n = strlen(s), at = n;
    while (at && (isalnum((unsigned char)s[at - 1]) || strchr("_.-", s[at - 1]))) at--;
    if (at && at < n && s[at - 1] == '@') {
        cut(s, at - 1);
        return;
    }
    char *colon = strrchr(s, ':');
    if (!colon || !digits(colon + 1, strlen(colon + 1))) return;
    char *v = colon;
    while (v > s && isdigit((unsigned char)v[-1])) v--;
    if (v < colon && v - s >= 2 && v[-1] == 'v' && v[-2] == '-') cut(s, (size_t)(v - s) - 2);
}

static void cut_colon_tag(char *s) {
    static const char *const TAGS[] = {"cloud", "latest", "batch", "exacto", "nitro", "floor", "online", "extended", "beta", "thinking"};
    char *tag = strrchr(s, ':');
    if (!tag) return;
    bool known = digits(tag + 1, strlen(tag + 1));
    for (size_t i = 0; i < ARRAY_LEN(TAGS) && !known; i++) known = !strcmp(tag + 1, TAGS[i]);
    if (known) *tag = 0;
}

/* SNAPSHOT_TAIL: `-20251101`, `-2025-11-01`, `-05-20`, `-0731`, `-latest`, a bare `-v1` after a digit */
static bool cut_snapshot(char *s) {
    size_t n = strlen(s);
    if (n > 11 && s[n - 11] == '-' && digits(s + n - 10, 4) && s[n - 6] == '-' && digits(s + n - 5, 2) && s[n - 3] == '-' && digits(s + n - 2, 2))
        return cut(s, n - 11);
    if (n > 9 && s[n - 9] == '-' && digits(s + n - 8, 8)) return cut(s, n - 9);
    if (cut_suffix(s, "-latest")) return true;
    if (n > 6 && s[n - 6] == '-' && digits(s + n - 5, 2) && s[n - 3] == '-' && digits(s + n - 2, 2)) return cut(s, n - 6);
    if (n > 5 && s[n - 5] == '-' && digits(s + n - 4, 4)) return cut(s, n - 5);
    size_t v = n;
    while (v && isdigit((unsigned char)s[v - 1])) v--;
    return v < n && v > 2 && s[v - 1] == 'v' && s[v - 2] == '-' && isdigit((unsigned char)s[v - 3]) && cut(s, v - 2);
}

static char *model_stem(const ai_model_t *m, bool *variant) {
    const json_t *identity = json_get(m->raw, "identity");
    const char *logical = json_get_str(identity, "logicalId");
    *variant = json_get(identity, "effort") || json_get_bool(identity, "thinkingVariant", false);
    char *plain = strip_brackets(logical ? logical : m->id), *stem = str_lower(plain);
    free(plain);
    const char *slash = strrchr(stem, '/');
    if (slash) memmove(stem, slash + 1, strlen(slash + 1) + 1);
    stem = cut_namespaces(stem);
    cut_version(stem);
    /* frontierTrailingMarkers: routes the catalog scores as the model they serve */
    if (!cut_suffix(stem, "-tee") && !cut_suffix(stem, ":tee") && !cut_suffix(stem, "-maas")) cut_suffix(stem, ":maas");
    cut_colon_tag(stem);
    for (char *p = stem; *p; p++)
        if (*p == ':') *p = '-';
    for (;;) {
        if (cut_snapshot(stem)) continue;
        if (!cut_suffix(stem, "-thinking") && !cut_suffix(stem, "-non-reasoning") && !cut_suffix(stem, "-reasoning")) break;
        *variant = true;
    }
    if (!cut_suffix(stem, "-free")) cut_suffix(stem, "-contributor"); /* billingVariantSuffixes */
    if (str_starts(m->provider, "openai-codex")) cut_suffix(stem, "-wm"); /* routingVariants */
    return stem;
}

/* ---------- names ---------- */

/* cleanName: the catalog's name without its `Vendor: ` lead, tags and a note of the route; NULL when it is no name (owned) */
static char *clean_name(const ai_model_t *m) {
    static const char *const NOTES[] = {"thinking", "reasoning", "non-reasoning", "batch", "free", "exacto", "nitro", "beta", "no zdr", "global",
                                        "us", "eu", "apac", "au", "jp", "india", "canada", "govcloud", "minimal", "low", "medium", "high",
                                        "xhigh", "max", "persistent"};
    char *trimmed = str_trim(m->name ? m->name : "");
    size_t colon = strcspn(trimmed, ":"), from = 0;
    if (colon && colon <= 40 && trimmed[colon] && isspace((unsigned char)trimmed[colon + 1])) from = colon + 1;
    char *name = strip_brackets(trimmed + from);
    free(trimmed);
    size_t n = strlen(name);
    char *open = strrchr(name, '(');
    if (open && n && name[n - 1] == ')')
        for (size_t i = 0; i < ARRAY_LEN(NOTES); i++)
            if (strlen(NOTES[i]) == (size_t)(name + n - 1 - open) - 1 && !strncasecmp(open + 1, NOTES[i], strlen(NOTES[i]))) {
                *open = 0;
                break;
            }
    char *r = str_trim(name);
    free(name);
    if (r[strspn(r, "abcdefghijklmnopqrstuvwxyz0123456789._:/-")]) return r;
    free(r); /* an id standing in for a name */
    return NULL;
}

/* prettyId: `claude-opus-4-5` -> `Claude Opus 4.5`, `gpt-5.5-pro` -> `GPT-5.5 Pro` */
static char *pretty_id(const char *stem) {
    sb_t b = SB_INIT;
    bool version = false, gpt = false; /* the last word is a version; the first is GPT */
    for (const char *p = stem; *p;) {
        size_t n = strcspn(p, "-_ \t");
        if (n) {
            bool number = digits(p, n), sized = n > 1 && digits(p, n - 1) && strchr("bkm", p[n - 1]);
            bool caps = sized || (n == 3 && (!strncmp(p, "gpt", 3) || !strncmp(p, "glm", 3) || !strncmp(p, "oss", 3))) || (n == 2 && !strncmp(p, "ai", 2));
            if (b.len) sb_append(&b, number && version ? "." : gpt && isdigit((unsigned char)*p) ? "-" : " ");
            gpt = !b.len && n == 3 && !strncmp(p, "gpt", 3);
            for (size_t i = 0; i < n; i++) sb_putc(&b, i && !caps ? p[i] : (char)toupper((unsigned char)p[i]));
            size_t dotted = strspn(p, "0123456789.");
            version = dotted >= n && isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[n - 1]);
        }
        p += n + (p[n] != 0);
    }
    return sb_detach(&b);
}

static const char *family_of(const ai_model_t *m) {
    static const char *const NAMES[][2] = {
        {"ai21", "Jamba"}, {"amazon", "Nova"}, {"anthropic", "Claude"}, {"baidu", "ERNIE"}, {"bytedance", "Doubao"}, {"cohere", "Command"},
        {"deepseek", "DeepSeek"}, {"gemini", "Gemini"}, {"gemma", "Gemma"}, {"glm", "GLM"}, {"gpt-oss", "GPT-OSS"}, {"kimi", "Kimi"},
        {"meta", "Llama"}, {"mimo", "MiMo"}, {"minimax", "MiniMax"}, {"mistral", "Mistral"}, {"openai", "GPT"}, {"qwen", "Qwen"},
        {"stepfun", "Step"}, {"xai", "Grok"},
    };
    const char *cls = json_get_str(json_get(m->raw, "identity"), "class");
    for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
        if (str_eq(NAMES[i][0], cls)) return NAMES[i][1];
    return "Other";
}

/* ---------- grouping ---------- */

typedef struct {
    const ai_model_t *m;
    size_t rank, order; /* the provider's, the row's */
    bool variant;
} route_t;

typedef struct {
    char *key, *stem, *name, *id;
    const char *family;
    VEC(route_t) routes;
    double price, intelligence, tps; /* tps 0: unknown */
    json_t *assigned, *automatic;    /* the roles held through any route */
    int place;                       /* its group's in the legend */
    size_t at;
} group_t;
typedef VEC(group_t) groups_t;

static int by_preference(const void *a, const void *b) {
    const route_t *x = a, *y = b;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    if (x->variant != y->variant) return x->variant - y->variant;
    return x->order < y->order ? -1 : x->order > y->order;
}

/* the list price, blended 3:1. Three times the input as a sum: a product and the addition after it may be fused, which rounds
 * once where JavaScript rounds twice (0.19999999999999998 for 0.2) */
static double blended(const ai_model_t *m) { return (m->cost_input + m->cost_input + m->cost_input + m->cost_output) / 4; }

/* what most routes charge, else the lowest; 0: no route has one */
static double list_price(const group_t *g) {
    double best = 0;
    size_t most = 0;
    for (size_t i = 0; i < g->routes.n; i++) {
        double mine = blended(g->routes.v[i].m);
        size_t same = 0;
        if (!(mine > 0) || !isfinite(mine)) continue;
        for (size_t k = 0; k < g->routes.n; k++)
            same += fabs(blended(g->routes.v[k].m) - mine) < 5e-7;
        if (same > most || (same == most && mine < best)) best = mine, most = same;
    }
    return best;
}

static double speed_of(const ai_model_t *m) { /* measured, else the catalog's */
    char *cell = model_perf_cell(m, false);
    double tps = cell[0] == '~' || !*cell ? json_get_num(m->raw, "tps", 0) : 0;
    char *key = xasprintf("%s/%s", m->provider, m->id);
    if (!tps && *cell && !model_perf_get(key, &tps, NULL, NULL)) tps = strtod(cell, NULL);
    free(cell), free(key);
    return isfinite(tps) && tps > 0 ? tps : 0;
}

/* what the point says of the model, from its routes in order of preference; false: it has no score or no price */
static bool complete(group_t *g) {
    bool scored = false;
    if (g->routes.n > 1) qsort(g->routes.v, g->routes.n, sizeof *g->routes.v, by_preference);
    for (size_t i = 0; i < g->routes.n && !scored; i++) {
        const json_t *score = json_get(g->routes.v[i].m->raw, "int");
        scored = json_is_num(score) && isfinite(score->u.num.d);
        if (scored) g->intelligence = score->u.num.d;
    }
    if (!scored || !(g->price = list_price(g))) return false;
    for (size_t i = 0; i < g->routes.n && !g->tps; i++) g->tps = speed_of(g->routes.v[i].m);
    for (int variants = 0; variants < 2; variants++) /* resellers misname: a plain route's name first */
        for (size_t i = 0; i < g->routes.n && !g->name; i++)
            if (g->routes.v[i].variant == variants) g->name = clean_name(g->routes.v[i].m);
    if (!g->name) g->name = pretty_id(g->stem);
    g->family = family_of(g->routes.v[0].m);
    return true;
}

static void add_role(json_t **list, const char *label) {
    const json_t *have;
    if (!*list) *list = json_arr();
    json_arr_foreach(*list, i, have) if (!strcmp(json_sv(have), label)) return;
    json_push_str(*list, label);
}

static void hold_roles(group_t *g, const ui_model_browser_t *b) {
    for (size_t i = 0; i < g->routes.n; i++)
        for (size_t r = 0; r < b->nroles; r++)
            if (b->roles[r].model == g->routes.v[i].m && !b->roles[r].hidden)
                add_role(b->roles[r].auto_selected ? &g->automatic : &g->assigned, b->roles[r].label);
}

/* ---------- the legend ---------- */

#define GROUP_COLORS 10 /* Tern's chart repeats its colors after these */

typedef struct {
    const char *name;
    int count;
} family_t;

static int by_count(const void *a, const void *b) {
    const family_t *x = a, *y = b;
    return x->count != y->count ? y->count - x->count : strcasecmp(x->name, y->name);
}

/* Models with a configured role first, then the largest families, each with a color of its own; what is past the palette is Other. */
static void place_groups(groups_t *gs) {
    VEC(family_t) families = {0};
    bool other = false, assigned = false;
    for (size_t i = 0; i < gs->n; i++) {
        const char *name = gs->v[i].family;
        size_t k = 0;
        if (gs->v[i].assigned) assigned = true;
        if (gs->v[i].assigned) continue;
        if (!strcmp(name, "Other")) {
            other = true;
            continue;
        }
        while (k < families.n && strcmp(families.v[k].name, name)) k++;
        if (k == families.n) vec_push(&families, ((family_t){name, 0}));
        families.v[k].count++;
    }
    xqsort(families.v, families.n, sizeof *families.v, by_count);
    size_t colors = GROUP_COLORS - assigned, own = other || families.n > colors ? MIN(colors - 1, families.n) : families.n;
    for (size_t i = 0; i < gs->n; i++) {
        size_t k = 0;
        while (k < own && strcmp(families.v[k].name, gs->v[i].family)) k++;
        gs->v[i].place = gs->v[i].assigned ? -1 : (int)k;
        if (gs->v[i].assigned) gs->v[i].family = "Assigned";
        else if (k == own) gs->v[i].family = "Other";
        gs->v[i].at = i;
    }
    vec_free(&families);
}

static int by_place(const void *a, const void *b) {
    const group_t *x = a, *y = b;
    return x->place != y->place ? x->place - y->place : x->at < y->at ? -1 : 1;
}

/* ---------- the points ---------- */

static void list_roles(sb_t *title, const char *what, const json_t *roles) {
    const json_t *r;
    json_arr_foreach(roles, i, r) sb_appendf(title, "%s%s", i ? ", " : what, json_sv(r));
}

static char *point_title(const group_t *g) {
    sb_t t = SB_INIT;
    sb_appendf(&t, "%s \xc2\xb7 Int %.0f", g->name, floor(g->intelligence + 0.5));
    if (g->tps) sb_appendf(&t, g->tps >= 10 ? " \xc2\xb7 %.0f t/s" : " \xc2\xb7 %.1f t/s", g->tps >= 10 ? floor(g->tps + 0.5) : g->tps);
    char *price = ui_model_cost_leg(g->price);
    sb_appendf(&t, " \xc2\xb7 $%s/M \xc2\xb7 via ", price);
    free(price);
    strvec_t names = {0};
    for (size_t i = 0; i < g->routes.n; i++) {
        const char *name = catalog_provider_display_name(g->routes.v[i].m->provider);
        if (!strvec_contains(&names, name)) strvec_push(&names, name);
    }
    for (size_t i = 0; i < names.n && i < 4; i++) sb_appendf(&t, "%s%s", i ? ", " : "", names.v[i]);
    if (names.n > 4) sb_appendf(&t, " +%zu", names.n - 4);
    strvec_free(&names);
    list_roles(&t, " \xc2\xb7 role ", g->assigned);
    list_roles(&t, " \xc2\xb7 auto ", g->automatic);
    return sb_detach(&t);
}

static json_t *point(const group_t *g) {
    json_t *p = json_obj();
    json_set_str(p, "id", g->id);
    json_set_num(p, "x", g->price);
    json_set_num(p, "y", g->intelligence);
    if (g->tps) json_set_num(p, "size", g->tps);
    json_set(p, "label", msg_str(g->name));
    json_set_str(p, "group", g->family);
    char *title = point_title(g);
    json_set(p, "title", msg_str(title));
    free(title);
    return p;
}

static void free_routes(void *v) {
    strvec_free(v);
    free(v);
}

void model_frontier_free(model_frontier_t *f) {
    if (!f->points) return;
    json_free(f->points);
    hmap_free(&f->point_of, NULL);
    hmap_free(&f->routes, free_routes);
    f->points = NULL;
}

void model_frontier_build(model_frontier_t *f, const ui_model_browser_t *b, const ai_model_t *const *models, size_t n) {
    model_frontier_free(f);
    f->points = json_arr();
    hmap_init(&f->point_of);
    hmap_init(&f->routes);
    groups_t all = {0}, shown = {0};
    hmap_t by_key, ranks;
    hmap_init(&by_key);
    hmap_init(&ranks);
    strvec_t priority = mr_provider_priority();
    for (size_t i = 0; i < priority.n; i++) hmap_put(&ranks, priority.v[i], (void *)(uintptr_t)(i + 1));
    for (size_t i = 0; i < n; i++) {
        route_t route = {.m = models[i], .order = i};
        char *stem = model_stem(models[i], &route.variant), *key = str_replace(stem, ".", "-"), *provider = str_lower(models[i]->provider);
        for (char *p = key; *p; p++)
            if (isspace((unsigned char)*p)) *p = '-';
        size_t rank = (size_t)(uintptr_t)hmap_get(&ranks, provider), at = (size_t)(uintptr_t)hmap_get(&by_key, key);
        route.rank = rank ? rank : SIZE_MAX;
        free(provider);
        if (!at) {
            vec_push(&all, ((group_t){.key = key, .stem = stem}));
            at = all.n;
            hmap_put(&by_key, key, (void *)(uintptr_t)at);
        } else free(stem), free(key);
        vec_push(&all.v[at - 1].routes, route);
    }
    for (size_t i = 0; i < all.n; i++) {
        group_t *g = &all.v[i];
        if (!complete(g)) {
            free(g->key), free(g->stem);
            vec_free(&g->routes);
            continue;
        }
        g->id = xasprintf("%s/%s", g->routes.v[0].m->provider, g->routes.v[0].m->id);
        hold_roles(g, b);
        vec_push(&shown, *g);
    }
    place_groups(&shown);
    xqsort(shown.v, shown.n, sizeof *shown.v, by_place);
    for (size_t i = 0; i < shown.n; i++) {
        group_t *g = &shown.v[i];
        json_push(f->points, point(g));
        strvec_t *routes = xcalloc(1, sizeof *routes);
        for (size_t k = 0; k < g->routes.n; k++) strvec_push_own(routes, xasprintf("%s/%s", g->routes.v[k].m->provider, g->routes.v[k].m->id));
        for (size_t k = 0; k < routes->n; k++) hmap_put(&f->point_of, routes->v[k], routes->v[0]);
        hmap_put(&f->routes, g->id, routes);
        free(g->key), free(g->stem), free(g->name), free(g->id);
        json_free(g->assigned);
        json_free(g->automatic);
        vec_free(&g->routes);
    }
    vec_free(&all);
    vec_free(&shown);
    strvec_free(&priority);
    hmap_free(&by_key, NULL);
    hmap_free(&ranks, NULL);
}

tui_node_t *model_frontier_chart(tui_node_t *parent, const model_frontier_t *f, const char *selected) {
    tui_node_t *n = msg_node(parent, "chart", "frontier", NULL);
    static const char *const FIXED[][2] = {{"kind", "scatter"}, {"frontier", "up-left"}, {"xUnit", "$"}, {"xLabel", "$/M"}, {"yLabel", "Int"}};
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    tui_node_set_bool(n, "xLog", true);
    tui_node_set(n, "points", json_ref(f->points));
    if (selected) tui_node_set_str(n, "selected", hmap_get(&f->point_of, selected));
    return n;
}

bool model_frontier_select(const model_frontier_t *f, ui_model_browser_t *b, const char *point) {
    const strvec_t *routes = f->points && point ? hmap_get(&f->routes, point) : NULL;
    for (size_t i = 0; routes && i < routes->n; i++)
        if (ui_model_browser_select(b, routes->v[i])) return true;
    return false;
}
