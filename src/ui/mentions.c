/* mentions.c - the interactive session's mention sources (ports of omp autocomplete/mentions/sources/{models,chat,
 * sessions,git,vcs,forge,mcp,ssh}.ts) and the engine the composer's `@` / `^` / `#<N>` palette asks (tui/mention.h).
 *
 * Not ported: the Chat scope's live peers (agents.ts reads omp's per-user mesh daemon, which omc does not run); the
 * GitHub index lives in memory for the process (omp keeps it in its SQLite github-cache.db across launches). */
#define _GNU_SOURCE
#include "ui/ui.h"
#include "ui/modelbrowser.h"
#include "tui/mention.h"
#include "tui/fuzzy.h"
#include "tui/symbols.h"
#include "core/fs.h"
#include "core/proc.h"
#include "config/model_resolver.h"
#include "config/settings.h"
#include "session/session.h"
#include "mcp/mcp.h"
#include "tools/gh.h"
#include "tools/tools.h"
#include "coding/agents.h"
#include "net/http.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_ITEMS 25

static pthread_mutex_t g_notify_mu = PTHREAD_MUTEX_INITIALIZER;
static ui_t *g_notify_ui;

static void refresh_cb(void *ud) {
    ui_t *u = ud;
    if (u->editor) tui_editor_mention_refresh(u->editor);
}

/* a background pass got new data: refresh an open palette on the UI thread */
static void notify(void) {
    pthread_mutex_lock(&g_notify_mu);
    if (g_notify_ui && g_notify_ui->tui) tui_post(g_notify_ui->tui, refresh_cb, g_notify_ui);
    pthread_mutex_unlock(&g_notify_mu);
}

static bool spawn_detached(void *(*fn)(void *), void *arg) {
    pthread_t th;
    if (pthread_create(&th, NULL, fn, arg) != 0) return false;
    pthread_detach(th);
    return true;
}

static char *flatten(const char *s) { /* replace(/\s+/g, " ").trim() */
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s ? s : ""; *p; p++) {
        if (isspace((unsigned char)*p)) sp = b.len > 0;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *p);
        }
    }
    return sb_detach(&b);
}

static char *lower(const char *s) { return str_lower(s ? s : ""); }

typedef struct {
    mention_item_t *it;
    int kind;
    double score;
    int64_t when;
} scored_t;
typedef VEC(scored_t) scoredv_t;

/* stable: tier, then kind order, then score, then newest */
static void scored_sort(scoredv_t *v, bool by_kind, bool by_when) {
    for (size_t a = 1; a < v->n; a++)
        for (size_t b = a; b > 0; b--) {
            scored_t *x = &v->v[b - 1], *y = &v->v[b];
            double d = x->it->tier - y->it->tier;
            if (!d && by_kind) d = x->kind - y->kind;
            if (!d) d = x->score - y->score;
            if (!d && by_when) d = (double)(y->when - x->when);
            if (d <= 0) break;
            scored_t t = *x;
            *x = *y, *y = t;
        }
}

static void scored_result(scoredv_t *v, int cat, bool loading, bool available, mention_result_t *out) {
    mention_items_t ranked = {0};
    for (size_t i = 0; i < v->n; i++) vec_push(&ranked, v->v[i].it);
    vec_free(v);
    mention_result_ranked(out, &ranked, MAX_ITEMS, loading, available);
    out->category = cat;
}

static bool fuzzy_hit(const char *query, const char *text, double *score) {
    tui_fuzzy_query_t *q = tui_fuzzy_query_new(query);
    bool ok = tui_fuzzy_query_match(q, text, score);
    tui_fuzzy_query_free(q);
    return ok;
}

/* ======================= models (sources/models.ts) ======================= */

typedef struct {
    ui_model_browser_t *b;
    int64_t at;
    strvec_t known;
    /* ModelItemRanker keys, per item */
    long *maff, *paff, *group;
    char **cid, **csel, **cprov;
} models_t;

static char *compact(const char *v) { /* compactModelSearchText */
    sb_t b = SB_INIT;
    for (const unsigned char *p = (const unsigned char *)(v ? v : ""); *p; p++)
        if (*p >= 0x80 || isalnum(*p)) sb_putc(&b, (char)tolower(*p));
    return sb_detach(&b);
}

static void models_drop(models_t *m) {
    if (!m->b) return;
    for (size_t i = 0; i < m->b->items.n; i++) free(m->cid[i]), free(m->csel[i]), free(m->cprov[i]);
    free(m->maff), free(m->paff), free(m->group), free(m->cid), free(m->csel), free(m->cprov);
    ui_model_browser_free(m->b);
    m->b = NULL;
    strvec_free(&m->known);
}

static const ui_role_assign_t *role_of(const ui_model_browser_t *b, const char *role) {
    for (size_t i = 0; i < b->nroles; i++)
        if (!strcmp(b->roles[i].role, role)) return &b->roles[i];
    return NULL;
}

static long index_of(const strvec_t *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i], s)) return (long)i;
    return LONG_MAX;
}

static void push_unique_lower(strvec_t *v, const char *s) {
    char *t = str_trim(s), *l = lower(t);
    free(t);
    if (*l && !strvec_contains(v, l)) strvec_push(v, l);
    free(l);
}

/* buildSessionModelScope + ModelItemRanker's query-independent keys (search affinity, order groups) */
static models_t *models_scope(models_t *m) {
    int64_t now = mono_ms();
    if (m->b && now - m->at < 2000) return m;
    models_drop(m);
    m->b = ui_session_model_browser();
    m->at = now;
    m->known = mr_known_roles();
    ui_model_browser_t *b = m->b;
    size_t n = b->items.n ? b->items.n : 1;
    m->maff = xcalloc(n, sizeof(long)), m->paff = xcalloc(n, sizeof(long)), m->group = xcalloc(n, sizeof(long));
    m->cid = xcalloc(n, sizeof(char *)), m->csel = xcalloc(n, sizeof(char *)), m->cprov = xcalloc(n, sizeof(char *));
    /* buildSearchAffinity(modelProviderOrder, roles, mruOrder) */
    strvec_t models = {0}, providers = {0};
    json_t *po = settings_get("modelProviderOrder"), *x;
    json_arr_foreach(po, i, x) if (json_is_str(x)) push_unique_lower(&providers, json_sv(x));
    static const char *const ROLE_IDS[] = {"default", "smol", "slow", "vision", "plan", "commit", "tiny", "memory",
                                           "task", "advisor", "widget", "image", "web", "speech", "dictation", "judge"};
    strvec_t seen_roles = {0}, prov_names = {0};
    VEC(int) prov_count = {0}, prov_first = {0};
    int role_index = 0;
    for (size_t pass = 0; pass < 2; pass++) {
        size_t cnt = pass == 0 ? ARRAY_LEN(ROLE_IDS) : b->nroles;
        for (size_t r = 0; r < cnt; r++) {
            const char *role = pass == 0 ? ROLE_IDS[r] : b->roles[r].role;
            if (strvec_contains(&seen_roles, role)) continue;
            strvec_push(&seen_roles, role);
            const ui_role_assign_t *a = role_of(b, role);
            if (a && a->model && !a->auto_selected) {
                char *sel = xasprintf("%s/%s", a->model->provider, a->model->id);
                push_unique_lower(&models, sel);
                free(sel);
                char *pl = lower(a->model->provider);
                long k = index_of(&prov_names, pl);
                if (k == LONG_MAX) {
                    strvec_push(&prov_names, pl);
                    vec_push(&prov_count, 1);
                    vec_push(&prov_first, role_index);
                } else
                    prov_count.v[k]++;
                free(pl);
            }
            role_index++;
        }
    }
    for (size_t i = 0; i < b->mru.n; i++) push_unique_lower(&models, b->mru.v[i]);
    size_t np = prov_names.n;
    size_t *order = xcalloc(np ? np : 1, sizeof *order);
    for (size_t i = 0; i < np; i++) order[i] = i;
    for (size_t a = 1; a < np; a++)
        for (size_t c = a; c > 0; c--) {
            size_t p = order[c - 1], q = order[c];
            int d = prov_count.v[q] - prov_count.v[p];
            if (!d) d = prov_first.v[p] - prov_first.v[q];
            if (d <= 0) break;
            order[c - 1] = q, order[c] = p;
        }
    for (size_t i = 0; i < np; i++) push_unique_lower(&providers, prov_names.v[order[i]]);
    free(order);
    for (size_t i = 0; i < b->mru.n; i++) {
        const char *s = strchr(b->mru.v[i], '/');
        if (s && s > b->mru.v[i]) {
            char *p = xstrndup(b->mru.v[i], (size_t)(s - b->mru.v[i]));
            push_unique_lower(&providers, p);
            free(p);
        }
    }
    strvec_free(&seen_roles);
    strvec_free(&prov_names);
    vec_free(&prov_count);
    vec_free(&prov_first);
    /* order groups: the display order without role rank, comparator-equal items sharing one */
    size_t *idx = xcalloc(n, sizeof *idx);
    for (size_t i = 0; i < b->items.n; i++) idx[i] = i;
    for (size_t a = 1; a < b->items.n; a++)
        for (size_t c = a; c > 0 && ui_model_order_cmp(b->items.v[idx[c - 1]].model, b->items.v[idx[c]].model, &b->mru) > 0; c--) {
            size_t t = idx[c - 1];
            idx[c - 1] = idx[c], idx[c] = t;
        }
    long g = 0;
    for (size_t i = 0; i < b->items.n; i++) {
        if (i > 0 && ui_model_order_cmp(b->items.v[idx[i - 1]].model, b->items.v[idx[i]].model, &b->mru) != 0) g++;
        m->group[idx[i]] = g;
    }
    free(idx);
    for (size_t i = 0; i < b->items.n; i++) {
        const ai_model_t *md = b->items.v[i].model;
        m->cid[i] = compact(md->id);
        m->csel[i] = compact(b->items.v[i].selector);
        m->cprov[i] = compact(md->provider);
        char *sl = lower(b->items.v[i].selector), *pl = lower(md->provider);
        m->maff[i] = index_of(&models, sl);
        m->paff[i] = index_of(&providers, pl);
        free(sl), free(pl);
    }
    strvec_free(&models);
    strvec_free(&providers);
    return m;
}

typedef struct {
    size_t i;
    int scope, tier;
    double score;
} rank_row_t;

static int search_tier(const char *q, const char *id, const char *sel) {
    if (!*q) return 2;
    if (!strcmp(q, id) || !strcmp(q, sel)) return 0;
    return strstr(id, q) || strstr(sel, q) ? 1 : 2;
}

/* parseProviderScopedQuery: the provider prefix before the first `/` (NULL when blank or spanning words) */
static char *scoped_provider(const char *query, const char **model) {
    char *t = str_trim(query);
    const char *slash = strchr(t, '/');
    if (!slash || slash == t) {
        free(t);
        return NULL;
    }
    char *prov = xstrndup(t, (size_t)(slash - t));
    char *key = compact(prov);
    bool ws = false;
    for (const char *p = prov; *p; p++) ws = ws || isspace((unsigned char)*p);
    *model = query + (strchr(query, '/') - query) + 1;
    free(prov), free(t);
    if (ws || !*key) {
        free(key);
        return NULL;
    }
    return key;
}

static bool is_free_model(const ai_model_t *m) { return ui_model_is_free(m); }

/* ModelItemRanker.rank: indices of matching items, best first */
static size_t *models_rank(models_t *m, const char *query, size_t *nout) {
    ui_model_browser_t *b = m->b;
    size_t n = b->items.n;
    char *tq = str_trim(query);
    size_t *out = xcalloc(n ? n : 1, sizeof *out);
    if (!*tq) {
        free(tq);
        for (size_t i = 0; i < n; i++) out[i] = i;
        *nout = n;
        return out;
    }
    free(tq);
    VEC(rank_row_t) rows = {0};
    bool *have = xcalloc(n ? n : 1, sizeof *have);
    const char *mpart = NULL;
    char *pkey = scoped_provider(query, &mpart);
    if (pkey) { /* #rankScoped */
        char *mkey = compact(mpart);
        for (size_t i = 0; i < n; i++) {
            int scope = !strcmp(m->cprov[i], pkey) ? 0 : str_starts(m->cprov[i], pkey) ? 1 : 2;
            if (scope == 2) continue;
            double score = 0;
            if (*mkey) {
                const ai_model_t *md = b->items.v[i].model;
                char *text = is_free_model(md) ? xasprintf("%s free", md->id) : xstrdup(md->id);
                bool ok = fuzzy_hit(mpart, text, &score);
                free(text);
                if (!ok) continue;
            }
            rank_row_t r = {i, scope, search_tier(mkey, m->cid[i], m->cid[i]), score};
            vec_push(&rows, r);
            have[i] = true;
        }
        free(mkey);
        free(pkey);
    }
    char *qkey = compact(query);
    tui_fuzzy_query_t *fq = tui_fuzzy_query_new(query);
    for (size_t i = 0; i < n; i++) {
        if (have[i]) continue;
        const ai_model_t *md = b->items.v[i].model;
        char *text = is_free_model(md) ? xasprintf("%s/%s free", md->provider, md->id) : xasprintf("%s/%s", md->provider, md->id);
        double score;
        bool ok = tui_fuzzy_query_match(fq, text, &score);
        free(text);
        if (!ok) continue;
        rank_row_t r = {i, 2, search_tier(qkey, m->cid[i], m->csel[i]), score};
        vec_push(&rows, r);
    }
    tui_fuzzy_query_free(fq);
    free(qkey);
    free(have);
    for (size_t a = 1; a < rows.n; a++)
        for (size_t c = a; c > 0; c--) {
            rank_row_t *x = &rows.v[c - 1], *y = &rows.v[c];
            double d = x->scope - y->scope;
            if (!d) d = x->tier - y->tier;
            if (!d) d = m->maff[x->i] < m->maff[y->i] ? -1 : m->maff[x->i] > m->maff[y->i];
            if (!d) d = m->paff[x->i] < m->paff[y->i] ? -1 : m->paff[x->i] > m->paff[y->i];
            if (!d) d = (double)(lround(x->score / 10) - lround(y->score / 10));
            if (!d) d = (double)(m->group[x->i] - m->group[y->i]);
            if (!d) d = x->score - y->score;
            if (d <= 0) break;
            rank_row_t t = *x;
            *x = *y, *y = t;
        }
    for (size_t i = 0; i < rows.n; i++) out[i] = rows.v[i].i;
    *nout = rows.n;
    vec_free(&rows);
    return out;
}

static char *context_short(int64_t tokens) { /* formatContextShort */
    if (tokens <= 0) return xstrdup("");
    if (tokens >= 1000000) {
        double v = tokens / 1e6;
        return v == floor(v) ? xasprintf("%.0fM", v) : xasprintf("%.1fM", v);
    }
    if (tokens >= 1000) return xasprintf("%.0fK", round(tokens / 1000.0));
    return xasprintf("%lld", (long long)tokens);
}

static char *display_name(const ai_model_t *md) { /* modelMentionDisplayName */
    char *t = str_trim(md->name ? md->name : "");
    char *src = *t ? t : xstrdup(md->id);
    if (src != t) free(t);
    sb_t b = SB_INIT;
    for (const char *p = src; *p; p++)
        if (*p != '"') sb_putc(&b, *p);
    free(src);
    return sb_detach(&b);
}

static void supported_efforts(const ai_model_t *md, strvec_t *out) { /* getSupportedEfforts */
    if (!md->reasoning) return;
    for (int e = EFFORT_MINIMAL; e <= EFFORT_PERSISTENT; e++)
        if (model_supports_effort(md, (ai_effort_t)e)) strvec_push(out, effort_name((ai_effort_t)e));
}

static mention_item_t *model_item(models_t *m, size_t i, int tier, const char *effort) {
    const ui_model_item_t *bi = &m->b->items.v[i];
    const ai_model_t *md = bi->model;
    char *name = display_name(md);
    char *canon = effort ? xasprintf("%s:%s", bi->selector, effort) : xstrdup(bi->selector);
    char *label = effort ? xasprintf("%s \xc2\xb7 %s", name, effort) : xstrdup(name);
    char *ctx = context_short(md->context_window), *price = ui_model_price(md, "\xc2\xb7");
    mention_item_t *it = mention_item_new(MCAT_MODELS, tier);
    it->value = xstrdup(canon);
    it->insert = xasprintf("^%s", canon);
    it->label = xstrdup(canon);
    it->description = label;
    it->glyph = xstrdup(tui_sym("mention.model"));
    it->id = xasprintf("model:%s", canon);
    it->plabel = xstrdup(name);
    it->pdetail = xstrdup(bi->selector);
    /* roleChipsFor: configured roles holding this model, at most two */
    size_t chips = 0;
    for (size_t r = 0; r < m->known.n && chips < 2; r++) {
        const ui_role_assign_t *a = role_of(m->b, m->known.v[r]);
        if (!a || a->auto_selected || a->model != md) continue;
        bool hidden = false;
        char *tag = ui_model_role_tag(a->role, &hidden);
        if (!hidden) {
            mention_item_chip(it, tag, true);
            vec_last(&it->chips).dot = mention_thinking_dot(a->level);
            chips++;
        }
        free(tag);
    }
    it->provider = xstrdup(md->provider);
    if (effort) {
        mention_item_chip(it, effort, true);
        vec_last(&it->chips).dot = mention_thinking_dot(effort);
    }
    if (*ctx) it->fact_meta = xstrdup(ctx);
    if (*price) it->fact_right = xstrdup(price);
    supported_efforts(md, &it->efforts);
    if (it->efforts.n) {
        it->effort_selector = xstrdup(bi->selector);
        it->effort_selected = xstrdup(effort ? effort : "auto");
    }
    free(name), free(canon), free(ctx), free(price);
    return it;
}

static int classify_model(models_t *m, const char *query, size_t i) {
    char *t = str_trim(query);
    if (!*t) {
        free(t);
        return MTIER_MEDIUM;
    }
    const ui_model_item_t *bi = &m->b->items.v[i];
    const ai_model_t *md = bi->model;
    const char *mpart = NULL;
    char *pkey = scoped_provider(t, &mpart);
    int tier;
    if (pkey) {
        char *cm = compact(mpart), *ci = compact(md->id);
        tier = !*cm || !strcmp(ci, cm) ? MTIER_EXACT : strstr(ci, cm) ? MTIER_STRONG : MTIER_MEDIUM;
        free(cm), free(ci), free(pkey), free(t);
        return tier;
    }
    char *qk = compact(t), *ik = compact(md->id), *sk = compact(bi->selector), *nk = compact(md->name ? md->name : "");
    char *lq = lower(t), *li = lower(md->id), *ln = lower(md->name ? md->name : "");
    char *d1 = xasprintf("-%s", lq), *d2 = xasprintf("/%s", lq), *d3 = xasprintf(" %s", lq);
    if (!strcmp(qk, ik) || !strcmp(qk, sk) || !strcmp(qk, nk)) tier = MTIER_EXACT;
    else if (str_starts(ik, qk) || str_starts(nk, qk) || strstr(li, d1) || strstr(li, d2) || strstr(ln, d3) ||
             str_starts(ln, lq))
        tier = MTIER_STRONG;
    else if (strstr(ik, qk) || strstr(sk, qk) || strstr(nk, qk)) tier = MTIER_MEDIUM;
    else tier = MTIER_WEAK;
    free(qk), free(ik), free(sk), free(nk), free(lq), free(li), free(ln), free(d1), free(d2), free(d3), free(t);
    return tier;
}

static void models_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    models_t *m = models_scope(s->ud);
    ui_model_browser_t *b = m->b;
    size_t n = b->items.n;
    if (!n) return; /* available: false */
    char *trimmed = str_trim(q->query);
    out->available = true;
    if (!*trimmed && !q->effort) {
        for (size_t i = 0; i < n && i < MAX_ITEMS; i++) vec_push(&out->items, model_item(m, i, MTIER_MEDIUM, NULL));
        out->best_tier = MTIER_MEDIUM;
        out->total = n;
        free(trimmed);
        return;
    }
    if (q->effort) { /* typed `:effort`, literal colon ids first */
        mention_items_t level = {0}, literal = {0};
        size_t nr = 0;
        size_t *ranked = *trimmed ? models_rank(m, trimmed, &nr) : NULL;
        size_t base_n = ranked ? nr : n;
        for (size_t k = 0; k < base_n && k < 3; k++) {
            size_t i = ranked ? ranked[k] : k;
            strvec_t efforts = {0};
            supported_efforts(b->items.v[i].model, &efforts);
            for (size_t e = 0; e < efforts.n; e++) {
                if (!str_starts(efforts.v[e], q->effort)) continue;
                int tier = !strcmp(efforts.v[e], q->effort) ? MTIER_EXACT : MIN(MTIER_STRONG, classify_model(m, trimmed, i));
                vec_push(&level, model_item(m, i, tier, efforts.v[e]));
            }
            strvec_free(&efforts);
        }
        free(ranked);
        char *full = xasprintf("%s:%s", trimmed, q->effort), *fl = lower(full);
        size_t nf = 0;
        size_t *fr = models_rank(m, full, &nf);
        for (size_t k = 0; k < nf && literal.n < MAX_ITEMS; k++) {
            char *sl = lower(b->items.v[fr[k]].selector);
            bool hit = strstr(sl, fl) != NULL;
            free(sl);
            if (hit) vec_push(&literal, model_item(m, fr[k], classify_model(m, full, fr[k]), NULL));
        }
        free(fr), free(fl), free(full);
        if (level.n || literal.n) {
            for (size_t i = 0; i < literal.n && out->items.n < MAX_ITEMS; i++) vec_push(&out->items, literal.v[i]);
            for (size_t i = 0; i < level.n; i++) {
                mention_item_t *it = level.v[i];
                bool dup = false;
                for (size_t k = 0; k < literal.n && !dup; k++) dup = !strcmp(literal.v[k]->value, it->value);
                for (size_t k = 0; k < n && !dup; k++) dup = !strcmp(b->items.v[k].selector, it->value);
                if (dup || out->items.n >= MAX_ITEMS) mention_item_unref(it);
                else vec_push(&out->items, it);
            }
            for (size_t i = out->items.n; i < literal.n; i++) mention_item_unref(literal.v[i]);
            vec_free(&level);
            vec_free(&literal);
            out->best_tier = mention_best_tier(&out->items);
            out->total = out->items.n;
            free(trimmed);
            return;
        }
        vec_free(&level);
        vec_free(&literal);
    }
    /* role aliases (`@slow`, `@smol`, …) name their model */
    char *lq = lower(trimmed);
    bool *role_hit = xcalloc(n, sizeof *role_hit);
    for (size_t r = 0; r < m->known.n; r++) {
        const ui_role_assign_t *a = role_of(b, m->known.v[r]);
        if (!a || !a->model) continue;
        bool hidden = false;
        char *tag = ui_model_role_tag(a->role, &hidden), *tl = lower(tag), *rl = lower(a->role);
        if (!hidden && (!strcmp(rl, lq) || !strcmp(tl, lq)))
            for (size_t i = 0; i < n; i++)
                if (b->items.v[i].model == a->model && !role_hit[i]) {
                    role_hit[i] = true;
                    vec_push(&out->items, model_item(m, i, MTIER_EXACT, NULL));
                    break;
                }
        free(tag), free(tl), free(rl);
    }
    bool expl = q->trigger == '^' || q->lock == MCAT_MODELS || strchr(trimmed, '/');
    char *qc = compact(trimmed);
    size_t nr = 0;
    size_t *ranked = models_rank(m, trimmed, &nr);
    for (size_t k = 0; k < nr && out->items.n < MAX_ITEMS; k++) {
        size_t i = ranked[k];
        if (role_hit[i]) continue;
        if (!expl && *qc) {
            char *nk = compact(b->items.v[i].model->name ? b->items.v[i].model->name : "");
            bool keep = strstr(m->cid[i], qc) || strstr(nk, qc);
            free(nk);
            if (!keep) continue;
        }
        int tier = classify_model(m, trimmed, i);
        if (!expl && tier >= MTIER_WEAK) continue;
        vec_push(&out->items, model_item(m, i, tier, NULL));
    }
    out->best_tier = mention_best_tier(&out->items);
    out->total = MAX(out->items.n, nr);
    free(ranked), free(qc), free(role_hit), free(lq), free(trimmed);
}

static bool models_async(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    return false; /* retryUnavailableDiscovery: omc's catalog loads before the composer */
}

/* hasProviderPrefix */
static bool models_known_provider(void *ud, const char *head) {
    models_t *m = models_scope(ud);
    char *key = compact(head);
    bool hit = false;
    for (size_t i = 0; *key && i < m->b->items.n && !hit; i++) hit = str_starts(m->cprov[i], key);
    free(key);
    return hit;
}

static void models_free(mention_source_t *s) {
    models_drop(s->ud);
    free(s->ud);
    free(s);
}

/* ======================= chat history (sources/sessions.ts) ======================= */

typedef struct {
    char *id, *title, *first;
    int64_t modified;
} sess_sum_t;

typedef struct {
    int refs;
    char *cwd;
    VEC(sess_sum_t) entries;
    int64_t loaded_at; /* 0: not a full refresh */
    int64_t dir_mtime; /* the session directory's mtime when the refresh that built it started (-1: none) */
} hist_snap_t;

typedef struct {
    pthread_mutex_t mu;
    int refs;
    hist_snap_t *snap;
    char *inflight; /* cwd being refreshed */
    ui_t *u;
} hist_t;

static void hsnap_unref(hist_snap_t *s) {
    if (!s || --s->refs > 0) return;
    for (size_t i = 0; i < s->entries.n; i++) free(s->entries.v[i].id), free(s->entries.v[i].title), free(s->entries.v[i].first);
    vec_free(&s->entries);
    free(s->cwd);
    free(s);
}

static void hist_unref(hist_t *h) {
    pthread_mutex_lock(&h->mu);
    bool last = --h->refs == 0;
    pthread_mutex_unlock(&h->mu);
    if (!last) return;
    hsnap_unref(h->snap);
    free(h->inflight);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

static const char *ui_cwd(ui_t *u) {
    app_t *a = u ? ui_view_app(u) : NULL;
    return a && a->cwd ? a->cwd : ".";
}

/* sessionDisplayName (title, first message, `Untitled · HH:MM`) */
static char *session_display(const session_info_t *s) {
    char *t = flatten(s->title);
    if (*t) return t;
    free(t);
    if (s->first_message && strcmp(s->first_message, "(no messages)")) {
        char *f = flatten(s->first_message);
        if (*f) return f;
        free(f);
    }
    time_t ts = (time_t)((s->created_ms ? s->created_ms : s->mtime_ms) / 1000);
    struct tm tm;
    localtime_r(&ts, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%I:%M %p", &tm);
    return xasprintf("Untitled \xc2\xb7 %s", buf);
}

static hist_snap_t *hist_load(const char *cwd) {
    char *dir = session_dir_for_cwd(cwd);
    int64_t mtime = fs_mtime_ms(dir); /* read before listing: a session created meanwhile still counts as a change */
    session_list_t l = {0};
    session_list(dir, &l);
    free(dir);
    hist_snap_t *s = xcalloc(1, sizeof *s);
    s->refs = 1;
    s->cwd = xstrdup(cwd);
    s->dir_mtime = mtime;
    for (size_t i = 0; i < l.n; i++) {
        const session_info_t *si = &l.v[i];
        if (!si->id) continue;
        bool dup = false;
        for (size_t k = 0; k < s->entries.n && !dup; k++) dup = !strcmp(s->entries.v[k].id, si->id);
        if (dup) continue;
        char *t = flatten(si->title), *fm = si->first_message && strcmp(si->first_message, "(no messages)") ? flatten(si->first_message) : xstrdup("");
        bool empty = si->message_count == 0 && !*t && !*fm;
        free(t);
        if (empty) {
            free(fm);
            continue;
        }
        char *title = session_display(si);
        if (!*title) {
            free(title), free(fm);
            continue;
        }
        if (utf8_strlen(fm) > 120) { /* slice(0, 120) */
            size_t bytes = 0, cps = 0;
            while (fm[bytes] && cps < 120) {
                uint32_t cp;
                bytes += (size_t)utf8_decode(fm + bytes, strlen(fm + bytes), &cp);
                cps++;
            }
            fm[bytes] = 0;
        }
        sess_sum_t e = {xstrdup(si->id), title, fm, si->mtime_ms};
        vec_push(&s->entries, e);
    }
    session_list_free(&l);
    for (size_t a = 1; a < s->entries.n; a++) /* newest first, stable */
        for (size_t b = a; b > 0 && s->entries.v[b - 1].modified < s->entries.v[b].modified; b--) {
            sess_sum_t t = s->entries.v[b - 1];
            s->entries.v[b - 1] = s->entries.v[b], s->entries.v[b] = t;
        }
    s->loaded_at = mono_ms();
    return s;
}

static void *hist_main(void *arg) {
    hist_t *h = arg;
    pthread_mutex_lock(&h->mu);
    char *cwd = xstrdup(h->inflight);
    pthread_mutex_unlock(&h->mu);
    hist_snap_t *s = hist_load(cwd);
    pthread_mutex_lock(&h->mu);
    if (h->inflight && !strcmp(h->inflight, cwd)) {
        hsnap_unref(h->snap);
        h->snap = s;
        free(h->inflight);
        h->inflight = NULL;
    } else
        hsnap_unref(s);
    pthread_mutex_unlock(&h->mu);
    free(cwd);
    notify();
    hist_unref(h);
    return NULL;
}

/* the snapshot of `cwd` (a reference, NULL when none) and whether it is fresh; starts a refresh when stale */
static hist_snap_t *hist_get(hist_t *h, const char *cwd, bool *fresh, bool *loading) {
    pthread_mutex_lock(&h->mu);
    hist_snap_t *s = h->snap && !strcmp(h->snap->cwd, cwd) ? h->snap : NULL;
    /* fresh for 30 s; past that, a listing whose session directory kept its mtime (nothing created, removed or
     * atomically rewritten) stays fresh up to 5 minutes: relisting a big bucket is what stalls typing (omp 864fa83d0f) */
    int64_t age = s && s->loaded_at ? mono_ms() - s->loaded_at : -1;
    *fresh = age >= 0 && age < 30000;
    if (!*fresh && age >= 0 && age < 300000 && s->dir_mtime >= 0) {
        char *dir = session_dir_for_cwd(cwd);
        *fresh = fs_mtime_ms(dir) == s->dir_mtime;
        free(dir);
    }
    if (!*fresh && !(h->inflight && !strcmp(h->inflight, cwd))) {
        free(h->inflight);
        h->inflight = xstrdup(cwd);
        h->refs++;
        if (!spawn_detached(hist_main, h)) {
            h->refs--;
            free(h->inflight);
            h->inflight = NULL;
        }
    }
    *loading = h->inflight && !strcmp(h->inflight, cwd);
    if (s) s->refs++;
    pthread_mutex_unlock(&h->mu);
    return s;
}

static mention_item_t *session_item(const sess_sum_t *e, int tier) {
    char *age = mention_short_age(e->modified);
    const char *detail = *e->first && strcmp(e->first, e->title) ? e->first : NULL;
    mention_item_t *it = mention_item_new(MCAT_CHAT, tier);
    char *glyph, *head;
    mention_session_head(e->title, &glyph, &head);
    it->value = xasprintf("session://%s", e->id);
    it->insert = xstrdup(it->value);
    it->label = xstrdup(head);
    it->description = xstrdup(age);
    it->glyph = glyph;
    it->id = xasprintf("session:%s", e->id);
    it->icon = "message";
    it->plabel = head;
    it->pdetail = detail ? xstrdup(detail) : xstrndup(e->id, 8);
    mention_item_badge(it, "history", "muted");
    it->fact_right = age;
    return it;
}

static void hist_query(ui_t *u, const mention_query_t *q, const hist_snap_t *snap, bool loading, mention_result_t *out) {
    const char *cur = u && u->app && u->app->session ? session_id(u->app->session) : NULL;
    bool expl = q->lock == MCAT_CHAT;
    size_t live = 0;
    for (size_t i = 0; i < snap->entries.n; i++) live += !cur || strcmp(snap->entries.v[i].id, cur);
    if (!live && !expl && !loading) return;
    char *trimmed = str_trim(q->query);
    if (!*trimmed) {
        for (size_t i = 0; i < snap->entries.n && out->items.n < MAX_ITEMS; i++)
            if (!cur || strcmp(snap->entries.v[i].id, cur)) vec_push(&out->items, session_item(&snap->entries.v[i], MTIER_MEDIUM));
        out->best_tier = out->items.n ? MTIER_MEDIUM : MTIER_NONE;
        out->total = live;
        out->loading = loading;
        out->available = live > 0 || expl;
        free(trimmed);
        return;
    }
    char *lq = lower(trimmed), *sp = xasprintf(" %s", lq);
    scoredv_t sc = {0};
    for (size_t i = 0; i < snap->entries.n; i++) {
        const sess_sum_t *e = &snap->entries.v[i];
        if (cur && !strcmp(e->id, cur)) continue;
        char *tl = lower(e->title), *il = lower(e->id);
        int tier = -1;
        double score = 0;
        if (!strcmp(tl, lq) || !strcmp(il, lq)) tier = MTIER_EXACT;
        else if (str_starts(tl, lq) || strstr(tl, sp) || (strlen(lq) >= 4 && str_starts(il, lq))) tier = MTIER_STRONG, score = 10;
        else if (strstr(tl, lq)) tier = MTIER_MEDIUM, score = 25;
        else if (expl) {
            char *hay = xasprintf("%s %s", e->title, e->first);
            double fs;
            if (fuzzy_hit(trimmed, hay, &fs)) tier = MTIER_WEAK, score = 60 + fs;
            free(hay);
        }
        free(tl), free(il);
        if (tier < 0) continue;
        scored_t s = {session_item(e, tier), 0, score, e->modified};
        vec_push(&sc, s);
    }
    scored_sort(&sc, false, true);
    scored_result(&sc, MCAT_CHAT, loading, live > 0 || expl, out);
    free(lq), free(sp), free(trimmed);
}

static void chat_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    hist_t *h = s->ud;
    bool fresh, loading;
    hist_snap_t *snap = hist_get(h, ui_cwd(h->u), &fresh, &loading);
    bool expl = q->lock == MCAT_CHAT;
    if (snap) hist_query(h->u, q, snap, !fresh && expl, out);
    else {
        out->loading = expl;
        out->available = expl;
    }
    hsnap_unref(snap);
}

static bool chat_async(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    hist_t *h = s->ud;
    bool fresh, loading;
    hist_snap_t *snap = hist_get(h, ui_cwd(h->u), &fresh, &loading);
    if (!snap) {
        out->loading = loading;
        out->available = q->lock == MCAT_CHAT;
        return loading;
    }
    hist_query(h->u, q, snap, !fresh && loading, out);
    hsnap_unref(snap);
    return true;
}

static void *hist_warm_main(void *arg) {
    hist_t *h = arg;
    pthread_mutex_lock(&h->mu);
    char *cwd = xstrdup(h->inflight);
    pthread_mutex_unlock(&h->mu);
    hist_snap_t *s = hist_load(cwd);
    s->loaded_at = 0; /* the warm publishes titles: only a query's refresh is fresh */
    pthread_mutex_lock(&h->mu);
    if (!h->snap || strcmp(h->snap->cwd, cwd)) {
        hsnap_unref(h->snap);
        h->snap = s;
        s = NULL;
    }
    if (h->inflight && !strcmp(h->inflight, cwd)) {
        free(h->inflight);
        h->inflight = NULL;
    }
    pthread_mutex_unlock(&h->mu);
    hsnap_unref(s);
    free(cwd);
    notify();
    hist_unref(h);
    return NULL;
}

static void chat_warm(mention_source_t *s) {
    hist_t *h = s->ud;
    const char *cwd = ui_cwd(h->u);
    pthread_mutex_lock(&h->mu);
    if (!(h->snap && !strcmp(h->snap->cwd, cwd)) && !h->inflight) {
        h->inflight = xstrdup(cwd);
        h->refs++;
        if (!spawn_detached(hist_warm_main, h)) {
            h->refs--;
            free(h->inflight);
            h->inflight = NULL;
        }
    }
    pthread_mutex_unlock(&h->mu);
}

static void chat_free(mention_source_t *s) {
    hist_unref(s->ud);
    free(s);
}

/* the title of a session by id (chips): this project's listing */
static char *session_title_of(hist_t *h, const char *id) {
    pthread_mutex_lock(&h->mu);
    char *t = NULL;
    for (size_t i = 0; h->snap && i < h->snap->entries.n && !t; i++)
        if (!strcmp(h->snap->entries.v[i].id, id)) t = xstrdup(h->snap->entries.v[i].title);
    pthread_mutex_unlock(&h->mu);
    return t;
}

/* ======================= Git refs (sources/vcs.ts) ======================= */

typedef struct {
    int refs;
    char *cwd, *head_key, *branch, *default_branch;
    strvec_t branches, shas, subjects, tags, dirty;
    int staged, unstaged;
    int64_t loaded_at;
} vsnap_t;

typedef struct {
    pthread_mutex_t mu;
    int refs;
    vsnap_t *snap;
    char *inflight;
    ui_t *u;
} vcs_t;

static void vsnap_unref(vsnap_t *s) {
    if (!s || --s->refs > 0) return;
    free(s->cwd), free(s->head_key), free(s->branch), free(s->default_branch);
    strvec_free(&s->branches), strvec_free(&s->shas), strvec_free(&s->subjects), strvec_free(&s->tags);
    strvec_free(&s->dirty);
    free(s);
}

static void vcs_unref(vcs_t *v) {
    pthread_mutex_lock(&v->mu);
    bool last = --v->refs == 0;
    pthread_mutex_unlock(&v->mu);
    if (!last) return;
    vsnap_unref(v->snap);
    free(v->inflight);
    pthread_mutex_destroy(&v->mu);
    free(v);
}

/* vcs.git(cwd): the repository's git dir (owned) or NULL */
static char *git_dir_of(const char *cwd) {
    char *d = path_abs(cwd, NULL);
    while (d) {
        char *g = path_join(d, ".git");
        struct stat st;
        if (stat(g, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                free(d);
                return g;
            }
            char *txt = fs_read(g, NULL);
            if (txt && str_starts(txt, "gitdir:")) {
                char *p = str_trim(txt + 7);
                char *r = path_is_absolute(p) ? xstrdup(p) : path_join(d, p);
                free(p), free(txt), free(g), free(d);
                return r;
            }
            free(txt);
        }
        free(g);
        if (path_is_root(d)) break;
        char *up = path_dirname(d);
        if (!strcmp(up, d)) {
            free(up);
            break;
        }
        free(d);
        d = up;
    }
    free(d);
    return NULL;
}

static char *read_trim(const char *path) {
    char *t = fs_read(path, NULL);
    if (!t) return NULL;
    char *r = str_trim(t);
    free(t);
    return r;
}

/* the object a ref names: its loose file in the git or common dir, else packed-refs */
static char *ref_sha(const char *gitdir, const char *ref) {
    char *common_file = path_join(gitdir, "commondir"), *common = read_trim(common_file);
    free(common_file);
    char *cdir = common ? (path_is_absolute(common) ? xstrdup(common) : path_join(gitdir, common)) : xstrdup(gitdir);
    free(common);
    const char *dirs[2] = {gitdir, cdir};
    char *sha = NULL;
    for (int k = 0; k < 2 && !sha; k++) {
        char *p = path_join(dirs[k], ref);
        sha = read_trim(p);
        free(p);
    }
    if (!sha) {
        char *pp = path_join(cdir, "packed-refs"), *txt = fs_read(pp, NULL);
        free(pp);
        for (char *line = txt ? strtok(txt, "\n") : NULL; line && !sha; line = strtok(NULL, "\n")) {
            char *sp = strchr(line, ' ');
            if (!sp || line[0] == '#' || line[0] == '^') continue;
            char *name = str_trim(sp + 1);
            if (!strcmp(name, ref)) sha = xstrndup(line, (size_t)(sp - line));
            free(name);
        }
        free(txt);
    }
    free(cdir);
    return sha;
}

/* headSync: the key of HEAD (kind:branch:commit) and its branch */
static char *head_key(const char *gitdir, char **branch) {
    *branch = NULL;
    char *hp = path_join(gitdir, "HEAD"), *head = read_trim(hp);
    free(hp);
    if (!head) return xstrdup("");
    char *key;
    if (str_starts(head, "ref:")) {
        char *ref = str_trim(head + 4);
        char *sha = ref_sha(gitdir, ref);
        if (str_starts(ref, "refs/heads/")) *branch = xstrdup(ref + 11);
        key = xasprintf("%s:%s:%s", sha ? "branch" : "unborn", *branch ? *branch : "", sha ? sha : "");
        free(sha), free(ref);
    } else
        key = xasprintf("detached::%s", head);
    free(head);
    return key;
}

static char *git_out(const char *cwd, const char *const *argv) { return proc_capture(argv, cwd, 15000); }

static void lines_of(const char *text, strvec_t *out) {
    if (!text || !*text) return;
    strvec_t l = str_split(text, "\n");
    for (size_t i = 0; i < l.n; i++)
        if (*l.v[i]) strvec_push(out, l.v[i]);
    strvec_free(&l);
}

/* localeCompare(b, a, undefined, {numeric: true, sensitivity: "base"}) of sortTagNames: digit runs by value */
static int natural_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *ea = a, *eb = b;
            while (*ea == '0') ea++;
            while (*eb == '0') eb++;
            const char *ra = ea, *rb = eb;
            while (isdigit((unsigned char)*ra)) ra++;
            while (isdigit((unsigned char)*rb)) rb++;
            if (ra - ea != rb - eb) return (ra - ea) < (rb - eb) ? -1 : 1;
            int c = strncmp(ea, eb, (size_t)(ra - ea));
            if (c) return c;
            a = ra, b = rb;
            continue;
        }
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca < cb ? -1 : 1;
        a++, b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

static void sort_tags(strvec_t *t) {
    for (size_t a = 1; a < t->n; a++)
        for (size_t b = a; b > 0; b--) {
            int c = natural_cmp(t->v[b], t->v[b - 1]); /* descending */
            if (!c) c = strcasecmp(t->v[b], t->v[b - 1]);
            if (c <= 0) break;
            char *x = t->v[b - 1];
            t->v[b - 1] = t->v[b], t->v[b] = x;
        }
}

static int strp_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static vsnap_t *vcs_load(const char *cwd, const char *gitdir) {
    vsnap_t *s = xcalloc(1, sizeof *s);
    s->refs = 1;
    s->cwd = xstrdup(cwd);
    const char *br[] = {"git", "for-each-ref", "--format=%(refname)", "refs/heads", NULL};
    char *o = git_out(cwd, br);
    strvec_t refs = {0};
    lines_of(o, &refs);
    free(o);
    for (size_t i = 0; i < refs.n; i++)
        if (str_starts(refs.v[i], "refs/heads/")) strvec_push(&s->branches, refs.v[i] + 11);
    strvec_free(&refs);
    xqsort(s->branches.v, s->branches.n, sizeof(char *), strp_cmp);
    const char *lg[] = {"git", "log", "-80", "--oneline", "--no-decorate", NULL};
    o = git_out(cwd, lg);
    strvec_t ls = {0};
    lines_of(o, &ls);
    free(o);
    for (size_t i = 0; i < ls.n; i++) { /* parseOnelines */
        char *sp = strchr(ls.v[i], ' ');
        if (!sp || sp == ls.v[i]) continue;
        char *sha = xstrndup(ls.v[i], (size_t)(sp - ls.v[i])), *st = str_trim(sha), *subj = str_trim(sp + 1);
        if (*st) {
            strvec_push(&s->shas, st);
            strvec_push(&s->subjects, subj);
        }
        free(sha), free(st), free(subj);
    }
    strvec_free(&ls);
    const char *tg[] = {"git", "for-each-ref", "--format=%(refname)", "refs/tags", NULL};
    o = git_out(cwd, tg);
    strvec_t tl = {0};
    lines_of(o, &tl);
    free(o);
    for (size_t i = 0; i < tl.n; i++)
        if (str_starts(tl.v[i], "refs/tags/") && tl.v[i][10] && !strvec_contains(&s->tags, tl.v[i] + 10))
            strvec_push(&s->tags, tl.v[i] + 10);
    strvec_free(&tl);
    sort_tags(&s->tags);
    const char *st[] = {"git", "status", "--porcelain", "--untracked-files=normal", NULL};
    o = git_out(cwd, st);
    strvec_t pl = o ? str_split(o, "\n") : (strvec_t){0};
    free(o);
    for (size_t i = 0; i < pl.n; i++) {
        const char *line = pl.v[i];
        if (strlen(line) < 4) continue;
        if (!str_starts(line, "??") && !str_starts(line, "!!")) { /* parsePorcelainCounts */
            if (line[0] != ' ') s->staged++;
            if (line[1] != ' ') s->unstaged++;
        }
        char *rest = str_trim(line + 3);
        if (*rest) { /* parsePorcelainDirtyPaths */
            const char *arrow = strstr(rest, " -> "), *fp = rest;
            for (const char *p = arrow; p; p = strstr(p + 1, " -> ")) arrow = p;
            if (arrow) fp = arrow + 4;
            size_t fl = strlen(fp);
            char *path = fl >= 2 && fp[0] == '"' && fp[fl - 1] == '"' ? xstrndup(fp + 1, fl - 2) : xstrdup(fp);
            for (char *p = path; *p; p++)
                if (*p == '\\') *p = '/';
            if (*path && !strvec_contains(&s->dirty, path)) strvec_push(&s->dirty, path);
            free(path);
        }
        free(rest);
    }
    strvec_free(&pl);
    /* defaultBranch: origin's then upstream's HEAD symref */
    static const char *const remotes[] = {"origin", "upstream"};
    for (size_t r = 0; r < 2 && !s->default_branch; r++) {
        char *ref = xasprintf("refs/remotes/%s/HEAD", remotes[r]);
        char *rp = path_join(gitdir, ref), *val = read_trim(rp);
        free(rp);
        if (!val) { /* a worktree reads it from the common dir */
            const char *sr[] = {"git", "symbolic-ref", "-q", ref, NULL};
            char *o2 = git_out(cwd, sr);
            if (o2 && *o2) val = xasprintf("ref: %s", o2);
            free(o2);
        }
        char *pre = xasprintf("refs/remotes/%s/", remotes[r]);
        if (val && str_starts(val, "ref:")) {
            char *target = str_trim(val + 4);
            if (str_starts(target, pre) && target[strlen(pre)]) s->default_branch = xstrdup(target + strlen(pre));
            free(target);
        }
        free(pre), free(val), free(ref);
    }
    char *branch;
    s->head_key = head_key(gitdir, &branch);
    s->branch = branch;
    s->loaded_at = mono_ms();
    return s;
}

static void *vcs_main(void *arg) {
    vcs_t *v = arg;
    pthread_mutex_lock(&v->mu);
    char *cwd = xstrdup(v->inflight);
    pthread_mutex_unlock(&v->mu);
    char *gd = git_dir_of(cwd);
    vsnap_t *s = gd ? vcs_load(cwd, gd) : NULL;
    free(gd);
    pthread_mutex_lock(&v->mu);
    if (s && v->inflight && !strcmp(v->inflight, cwd)) {
        vsnap_unref(v->snap);
        v->snap = s;
        s = NULL;
    }
    if (v->inflight && !strcmp(v->inflight, cwd)) {
        free(v->inflight);
        v->inflight = NULL;
    }
    pthread_mutex_unlock(&v->mu);
    vsnap_unref(s);
    free(cwd);
    notify();
    vcs_unref(v);
    return NULL;
}

/* the snapshot of `cwd` (a reference or NULL), whether it is fresh for the current HEAD, the repo's HEAD branch;
 * a stale one starts a background refresh. false: not a git repository. */
static bool vcs_get(vcs_t *v, const char *cwd, vsnap_t **out, bool *fresh, char **branch) {
    *out = NULL;
    *fresh = false;
    if (branch) *branch = NULL;
    char *gd = git_dir_of(cwd);
    if (!gd) return false;
    char *br;
    char *key = head_key(gd, &br);
    free(gd);
    pthread_mutex_lock(&v->mu);
    vsnap_t *s = v->snap && !strcmp(v->snap->cwd, cwd) ? v->snap : NULL;
    *fresh = s && (!*key || !strcmp(s->head_key, key)) && mono_ms() - s->loaded_at < 15000;
    if (!*fresh && !(v->inflight && !strcmp(v->inflight, cwd))) {
        free(v->inflight);
        v->inflight = xstrdup(cwd);
        v->refs++;
        if (!spawn_detached(vcs_main, v)) {
            v->refs--;
            free(v->inflight);
            v->inflight = NULL;
        }
    }
    if (s) s->refs++;
    *out = s;
    pthread_mutex_unlock(&v->mu);
    if (branch) *branch = br;
    else free(br);
    free(key);
    return true;
}

static strvec_t vcs_dirty(vcs_t *v, const char *cwd) {
    strvec_t d = {0};
    pthread_mutex_lock(&v->mu);
    if (v->snap && !strcmp(v->snap->cwd, cwd))
        for (size_t i = 0; i < v->snap->dirty.n; i++) strvec_push(&d, v->snap->dirty.v[i]);
    pthread_mutex_unlock(&v->mu);
    return d;
}

static mention_item_t *vcs_item(const char *url, const char *label, const char *detail, const char *sym, const char *icon, int tier,
                                const char *id) {
    mention_item_t *it = mention_item_new(MCAT_VCS, tier);
    it->value = xstrdup(url);
    it->insert = xstrdup(url);
    it->label = xstrdup(label);
    it->description = xstrdup(detail ? detail : "");
    it->glyph = xstrdup(tui_sym(sym));
    it->icon = icon;
    it->mono = strcmp(icon, "diff") != 0;
    it->id = xstrdup(id);
    it->plabel = xstrdup(label);
    it->pdetail = detail ? xstrdup(detail) : NULL;
    return it;
}

static mention_item_t *diff_item(int kind, const char *detail, int tier, const char *base) {
    static const char *const kinds[] = {"uncommitted", "staged", "branch"};
    char *url = kind == 0 ? xstrdup("git://diff") : kind == 1 ? xstrdup("git://diff/staged") : xasprintf("git://diff/%s", base);
    char *label = kind == 0 ? xstrdup("Uncommitted changes") : kind == 1 ? xstrdup("Staged changes") : xasprintf("Changes vs %s", base);
    char *id = xasprintf("vcs:diff:%s:%s", kinds[kind], base ? base : "");
    mention_item_t *it = vcs_item(url, label, detail, "mention.diff", "diff", tier, id);
    it->fact_right = xstrdup("diff");
    free(url), free(label), free(id);
    return it;
}

static mention_item_t *branch_item(const char *name, bool current, int tier) {
    char *url = xasprintf("git://branch/%s", name), *id = xasprintf("vcs:branch:%s", name);
    mention_item_t *it = vcs_item(url, name, current ? "current branch" : "branch", "mention.branch", "git-branch", tier, id);
    if (current) {
        it->dot = xstrdup("accent");
        mention_item_badge(it, "HEAD", "accent");
    }
    free(url), free(id);
    return it;
}

static mention_item_t *commit_item(const char *sha, const char *subject, int tier) {
    char *s7 = xstrndup(sha, 7);
    char *url = xasprintf("git://commit/%s", s7), *id = xasprintf("vcs:commit:%s", s7);
    mention_item_t *it = vcs_item(url, s7, subject, "mention.commit", "commit", tier, id);
    it->fact_right = xstrdup("commit");
    free(url), free(id), free(s7);
    return it;
}

static mention_item_t *tag_item(const char *name, int tier) {
    char *url = xasprintf("git://tag/%s", name), *id = xasprintf("vcs:tag:%s", name);
    mention_item_t *it = vcs_item(url, name, "tag", "mention.tag", "tag", tier, id);
    it->fact_right = xstrdup("tag");
    free(url), free(id);
    return it;
}

static bool hex_prefix(const char *t) {
    size_t n = strlen(t);
    if (n < 5 || n > 40) return false;
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)t[i])) return false;
    return true;
}

static bool wants_refs(int sub) {
    return sub == MSUB_NONE || sub == MSUB_BRANCH || sub == MSUB_COMMIT || sub == MSUB_TAG || sub == MSUB_DIFF;
}

static char *plural(int n, const char *w) { return xasprintf("%d %s%s", n, w, n == 1 ? "" : "s"); }

static void refs_query(const mention_query_t *q, const vsnap_t *s, bool loading, mention_result_t *out) {
    char *trimmed = str_trim(q->query), *lq = lower(trimmed);
    bool wb = !q->sub || q->sub == MSUB_BRANCH, wc = !q->sub || q->sub == MSUB_COMMIT, wt = !q->sub || q->sub == MSUB_TAG;
    bool wd = !q->sub || q->sub == MSUB_DIFF;
    /* diffRows */
    int dk[3];
    char *dd[3], *dkw[3];
    const char *dbase[3] = {0};
    int nd = 0;
    if (wd) {
        if (s->staged > 0 || s->unstaged > 0)
            dk[nd] = 0, dd[nd] = plural((int)s->dirty.n, "file"), dkw[nd++] = xstrdup("diff changes uncommitted working dirty");
        if (s->staged > 0) dk[nd] = 1, dd[nd] = plural(s->staged, "file"), dkw[nd++] = xstrdup("diff changes staged index cached");
        if (s->default_branch && s->branch && strcmp(s->branch, s->default_branch)) {
            dk[nd] = 2, dbase[nd] = s->default_branch, dd[nd] = xasprintf("%s since %s", s->branch, s->default_branch);
            dkw[nd++] = xasprintf("diff changes branch review pr %s", s->default_branch);
        }
    }
    if (!*trimmed) {
        for (int i = 0; i < nd; i++) vec_push(&out->items, diff_item(dk[i], dd[i], MTIER_MEDIUM, dbase[i]));
        if (wb) {
            size_t cap = q->sub == MSUB_BRANCH ? MAX_ITEMS : 3, k = 0;
            if (s->branch && k < cap) {
                vec_push(&out->items, branch_item(s->branch, true, MTIER_MEDIUM));
                k++;
            }
            for (size_t i = 0; i < s->branches.n && k < cap; i++)
                if (!s->branch || strcmp(s->branches.v[i], s->branch)) {
                    vec_push(&out->items, branch_item(s->branches.v[i], false, MTIER_MEDIUM));
                    k++;
                }
        }
        if (wc)
            for (size_t i = 0; i < s->shas.n && i < (q->sub == MSUB_COMMIT ? MAX_ITEMS : 3); i++)
                vec_push(&out->items, commit_item(s->shas.v[i], s->subjects.v[i], MTIER_MEDIUM));
        if (wt)
            for (size_t i = 0; i < s->tags.n && i < (q->sub == MSUB_TAG ? MAX_ITEMS : 2); i++)
                vec_push(&out->items, tag_item(s->tags.v[i], MTIER_MEDIUM));
        while (out->items.n > MAX_ITEMS) mention_item_unref(out->items.v[--out->items.n]);
        out->total = (size_t)nd + (wb ? s->branches.n : 0) + (wc ? s->shas.n : 0) + (wt ? s->tags.n : 0);
        out->best_tier = out->items.n ? MTIER_MEDIUM : MTIER_NONE;
        out->loading = loading;
        out->available = true;
    } else {
        bool looks_hex = hex_prefix(trimmed), looks_tag = (trimmed[0] == 'v' || trimmed[0] == 'V') && isdigit((unsigned char)trimmed[1]);
        bool looks_branch = strchr(trimmed, '/') != NULL;
        scoredv_t sc = {0};
        for (int i = 0; i < nd; i++) {
            char *words = xasprintf("%s %s", dkw[i], dd[i]), *wl = lower(words);
            strvec_t w = str_split(wl, " ");
            int tier = -1;
            for (size_t k = 0; k < w.n; k++)
                if (!strcmp(w.v[k], lq)) tier = MTIER_EXACT;
            for (size_t k = 0; k < w.n && tier < 0; k++)
                if (*w.v[k] && str_starts(w.v[k], lq)) tier = MTIER_STRONG;
            for (size_t k = 0; k < w.n && tier < 0 && q->sub == MSUB_DIFF; k++)
                if (strstr(w.v[k], lq)) tier = MTIER_MEDIUM;
            strvec_free(&w);
            free(words), free(wl);
            if (tier < 0) continue;
            scored_t e = {diff_item(dk[i], dd[i], tier, dbase[i]), 0, 0, 0};
            vec_push(&sc, e);
        }
        char *sl = xasprintf("/%s", lq), *dl = xasprintf("-%s", lq);
        if (wb)
            for (size_t i = 0; i < s->branches.n; i++) {
                const char *b = s->branches.v[i];
                char *bl = lower(b);
                int tier = -1;
                double score = 0;
                if (!strcmp(bl, lq)) tier = MTIER_EXACT;
                else if (str_starts(bl, lq) || strstr(bl, sl) || strstr(bl, dl)) tier = MTIER_STRONG, score = str_starts(bl, lq) ? 5 : 15;
                else if (strstr(bl, lq)) tier = MTIER_MEDIUM, score = 30;
                else {
                    double fs;
                    if (fuzzy_hit(trimmed, b, &fs)) tier = MTIER_WEAK, score = 60 + fs;
                }
                free(bl);
                if (tier < 0) continue;
                bool cur = s->branch && !strcmp(b, s->branch);
                scored_t e = {branch_item(b, cur, tier), looks_branch ? 0 : looks_hex || looks_tag ? 2 : 0, score + (cur ? -3 : 0), 0};
                vec_push(&sc, e);
            }
        if (wc)
            for (size_t i = 0; i < s->shas.n; i++) {
                char *shl = lower(s->shas.v[i]), *subl = lower(s->subjects.v[i]);
                int tier = -1;
                double score = (double)i * 0.1;
                if (!strcmp(shl, lq) || str_starts(shl, lq)) tier = !strcmp(shl, lq) || strlen(lq) >= 7 ? MTIER_EXACT : MTIER_STRONG;
                else if (str_starts(subl, lq)) tier = MTIER_STRONG, score += 12;
                else if (strstr(subl, lq)) tier = MTIER_MEDIUM, score += 25;
                else {
                    double fs;
                    if (fuzzy_hit(trimmed, s->subjects.v[i], &fs)) tier = MTIER_WEAK, score += 70 + fs;
                }
                free(shl), free(subl);
                if (tier < 0) continue;
                scored_t e = {commit_item(s->shas.v[i], s->subjects.v[i], tier), looks_hex ? 0 : 1, score, 0};
                vec_push(&sc, e);
            }
        if (wt)
            for (size_t i = 0; i < s->tags.n; i++) {
                char *tl = lower(s->tags.v[i]);
                int tier = -1;
                double score = 0;
                if (!strcmp(tl, lq)) tier = MTIER_EXACT;
                else if (str_starts(tl, lq)) tier = MTIER_STRONG, score = 8;
                else if (strstr(tl, lq)) tier = MTIER_MEDIUM, score = 28;
                else {
                    double fs;
                    if (fuzzy_hit(trimmed, s->tags.v[i], &fs)) tier = MTIER_WEAK, score = 65 + fs;
                }
                free(tl);
                if (tier < 0) continue;
                scored_t e = {tag_item(s->tags.v[i], tier), looks_tag ? 0 : 2, score, 0};
                vec_push(&sc, e);
            }
        free(sl), free(dl);
        scored_sort(&sc, true, false);
        scored_result(&sc, MCAT_VCS, loading, true, out);
    }
    for (int i = 0; i < nd; i++) free(dd[i]), free(dkw[i]);
    free(trimmed), free(lq);
}

static void refs_sync(vcs_t *v, const mention_query_t *q, mention_result_t *out) {
    const char *cwd = ui_cwd(v->u);
    if (!wants_refs(q->sub)) return;
    vsnap_t *s;
    bool fresh;
    char *branch;
    if (!vcs_get(v, cwd, &s, &fresh, &branch)) return;
    if (s) refs_query(q, s, !fresh, out);
    else { /* cold: the HEAD branch at once while the snapshot loads */
        vsnap_t cold = {0};
        cold.branch = branch;
        if (branch) strvec_push(&cold.branches, branch);
        refs_query(q, &cold, true, out);
        strvec_free(&cold.branches);
    }
    free(branch);
    vsnap_unref(s);
}

static bool refs_async(vcs_t *v, const mention_query_t *q, mention_result_t *out) {
    const char *cwd = ui_cwd(v->u);
    if (!wants_refs(q->sub)) return false;
    vsnap_t *s;
    bool fresh;
    char *branch;
    if (!vcs_get(v, cwd, &s, &fresh, &branch)) return false;
    free(branch);
    if (!s) return false;
    refs_query(q, s, !fresh, out);
    char *trimmed = str_trim(q->query);
    if (fresh && hex_prefix(trimmed) && (!q->sub || q->sub == MSUB_COMMIT)) {
        bool listed = false;
        char *lq = lower(trimmed);
        for (size_t i = 0; i < out->items.n && !listed; i++) {
            char *ll = lower(out->items.v[i]->label);
            listed = str_starts(out->items.v[i]->value, "git://commit/") && str_starts(ll, lq);
            free(ll);
        }
        free(lq);
        if (!listed) { /* commitDetails for a sha outside the recent 80 */
            char *rev = xasprintf("%s^{commit}", trimmed);
            const char *argv[] = {"git", "show", "-s", "--format=%H%n%B", rev, NULL};
            char *o = git_out(cwd, argv);
            char *nl = o ? strchr(o, '\n') : NULL;
            if (o && (nl ? (size_t)(nl - o) : strlen(o)) == 40) {
                char *sha = xstrndup(o, 40);
                char *body = nl ? xstrdup(nl + 1) : xstrdup("");
                char *bl = strchr(body, '\n');
                if (bl) *bl = 0;
                char *subj = str_trim(body);
                mention_items_t items = {0};
                vec_push(&items, commit_item(sha, subj, MTIER_EXACT));
                for (size_t i = 0; i < out->items.n; i++) {
                    if (items.n < MAX_ITEMS) vec_push(&items, out->items.v[i]);
                    else mention_item_unref(out->items.v[i]);
                }
                vec_free(&out->items);
                out->items = items;
                out->best_tier = MTIER_EXACT;
                out->total++;
                out->loading = false;
                free(sha), free(body), free(subj);
            }
            free(o), free(rev);
        }
    }
    free(trimmed);
    vsnap_unref(s);
    return true;
}

/* ======================= GitHub (sources/forge.ts) ======================= */

typedef struct {
    bool pr;
    int64_t number;
    char *title, *state, *author, *updated;
    int64_t fetched;
} forge_entry_t;

typedef struct {
    pthread_mutex_t mu;
    int refs;
    char *repo_cwd, *repo;  /* the repo resolved for repo_cwd ("" = none) */
    bool resolving;
    char *index_repo;       /* the repo the index holds */
    VEC(forge_entry_t) index;
    bool refreshing;
    char *search;           /* the live search running (query) */
    ui_t *u;
} forge_t;

static void forge_entries_free(forge_t *f) {
    for (size_t i = 0; i < f->index.n; i++)
        free(f->index.v[i].title), free(f->index.v[i].state), free(f->index.v[i].author), free(f->index.v[i].updated);
    vec_free(&f->index);
}

static void forge_unref(forge_t *f) {
    pthread_mutex_lock(&f->mu);
    bool last = --f->refs == 0;
    pthread_mutex_unlock(&f->mu);
    if (!last) return;
    forge_entries_free(f);
    free(f->repo_cwd), free(f->repo), free(f->index_repo), free(f->search);
    pthread_mutex_destroy(&f->mu);
    free(f);
}

/* resolveGithubCacheAuthKey: any token env var or a readable gh hosts.yml */
static bool gh_auth_present(void) {
    static const char *const vars[] = {"GH_TOKEN", "GITHUB_TOKEN", "GH_ENTERPRISE_TOKEN", "GITHUB_ENTERPRISE_TOKEN"};
    for (size_t i = 0; i < ARRAY_LEN(vars); i++) {
        const char *v = getenv(vars[i]);
        if (v && *v) return true;
    }
    const char *dir = getenv("GH_CONFIG_DIR"), *xdg = getenv("XDG_CONFIG_HOME");
    char *p = dir && *dir ? path_join(dir, "hosts.yml") : xdg && *xdg ? path_join3(xdg, "gh", "hosts.yml")
                                                                      : path_join3(home_dir() ? home_dir() : "", ".config/gh", "hosts.yml");
    char *t = fs_read(p, NULL);
    free(p);
    bool ok = t != NULL;
    free(t);
    return ok;
}

static void forge_upsert(forge_t *f, bool pr, const json_t *rows, int64_t now) {
    const json_t *r;
    json_arr_foreach(rows, i, r) {
        if (!json_is_num(json_get(r, "number"))) continue;
        double nd = json_get_num(r, "number", -1);
        if (nd <= 0 || nd != floor(nd)) continue;
        char *title = str_trim(json_get_str(r, "title") ? json_get_str(r, "title") : "");
        if (!*title) {
            free(title);
            continue;
        }
        const char *st = json_get_str(r, "state");
        char *state = json_get_bool(r, "isDraft", false) ? xstrdup("draft") : st ? lower(st) : xstrdup("open");
        const json_t *au = json_get(r, "author");
        const char *author = json_is_str(au) ? json_sv(au) : json_get_str(au, "login");
        forge_entry_t e = {pr, (int64_t)nd, title, state, xstrdup(author ? author : ""),
                           xstrdup(json_get_str(r, "updatedAt") ? json_get_str(r, "updatedAt") : ""), now};
        bool replaced = false;
        for (size_t k = 0; k < f->index.n && !replaced; k++)
            if (f->index.v[k].pr == pr && f->index.v[k].number == e.number) {
                forge_entry_t *o = &f->index.v[k];
                free(o->title), free(o->state), free(o->author), free(o->updated);
                *o = e;
                replaced = true;
            }
        if (!replaced) vec_push(&f->index, e);
    }
}

static json_t *gh_list(const char *cwd, const char *repo, bool pr, const char *search, int limit) {
    strvec_t args = {0};
    strvec_push(&args, pr ? "pr" : "issue");
    strvec_push(&args, "list");
    strvec_push(&args, "--repo");
    strvec_push(&args, repo);
    strvec_push(&args, "--state");
    strvec_push(&args, "all");
    if (search) {
        strvec_push(&args, "--search");
        strvec_push(&args, search);
    }
    strvec_push(&args, "--limit");
    strvec_push_own(&args, xasprintf("%d", limit));
    strvec_push(&args, "--json");
    strvec_push(&args, pr ? "number,title,state,isDraft,author,updatedAt" : "number,title,state,author,updatedAt");
    char *err = NULL;
    json_t *j = gh_json(cwd, &args, true, false, &err);
    free(err);
    strvec_free(&args);
    return json_is_arr(j) ? j : (json_free(j), NULL);
}

typedef struct {
    forge_t *f;
    char *cwd, *query;
    bool pr, issue;
} forge_job_t;

static void *forge_main(void *arg) {
    forge_job_t *j = arg;
    forge_t *f = j->f;
    pthread_mutex_lock(&f->mu);
    bool need_repo = !f->repo_cwd || strcmp(f->repo_cwd, j->cwd);
    pthread_mutex_unlock(&f->mu);
    if (need_repo) { /* tryResolveCurrentRepo */
        char *err = NULL, *repo = gh_default_repo(j->cwd, &err);
        free(err);
        pthread_mutex_lock(&f->mu);
        free(f->repo_cwd), free(f->repo);
        f->repo_cwd = xstrdup(j->cwd);
        f->repo = repo ? repo : xstrdup("");
        pthread_mutex_unlock(&f->mu);
    }
    pthread_mutex_lock(&f->mu);
    char *repo = xstrdup(f->repo ? f->repo : "");
    f->resolving = false;
    pthread_mutex_unlock(&f->mu);
    if (*repo && gh_auth_present()) {
        if (j->query) { /* Tier 2: the debounced live search */
            usleep(250 * 1000);
            pthread_mutex_lock(&f->mu);
            bool current = f->search && !strcmp(f->search, j->query);
            pthread_mutex_unlock(&f->mu);
            if (current) {
                json_t *prs = j->pr ? gh_list(j->cwd, repo, true, j->query, 10) : NULL;
                json_t *iss = j->issue ? gh_list(j->cwd, repo, false, j->query, 10) : NULL;
                pthread_mutex_lock(&f->mu);
                if (!f->index_repo || strcmp(f->index_repo, repo)) {
                    forge_entries_free(f);
                    free(f->index_repo);
                    f->index_repo = xstrdup(repo);
                }
                int64_t now = now_ms();
                if (prs) forge_upsert(f, true, prs, now);
                if (iss) forge_upsert(f, false, iss, now);
                if (f->search && !strcmp(f->search, j->query)) {
                    free(f->search);
                    f->search = NULL;
                }
                pthread_mutex_unlock(&f->mu);
                json_free(prs), json_free(iss);
            }
        } else { /* #refreshIndexIfStale */
            json_t *prs = gh_list(j->cwd, repo, true, NULL, 40), *iss = gh_list(j->cwd, repo, false, NULL, 40);
            pthread_mutex_lock(&f->mu);
            if (prs || iss) {
                if (!f->index_repo || strcmp(f->index_repo, repo)) {
                    forge_entries_free(f);
                    free(f->index_repo);
                    f->index_repo = xstrdup(repo);
                }
                int64_t now = now_ms();
                if (prs) forge_upsert(f, true, prs, now);
                if (iss) forge_upsert(f, false, iss, now);
            }
            pthread_mutex_unlock(&f->mu);
            json_free(prs), json_free(iss);
        }
    }
    pthread_mutex_lock(&f->mu);
    if (!j->query) f->refreshing = false;
    else if (f->search && !strcmp(f->search, j->query)) {
        free(f->search);
        f->search = NULL;
    }
    pthread_mutex_unlock(&f->mu);
    free(repo);
    notify();
    free(j->cwd), free(j->query);
    free(j);
    forge_unref(f);
    return NULL;
}

static bool forge_spawn(forge_t *f, const char *cwd, const char *query, bool pr, bool issue) {
    forge_job_t *j = xcalloc(1, sizeof *j);
    j->f = f;
    j->cwd = xstrdup(cwd);
    j->query = query ? xstrdup(query) : NULL;
    j->pr = pr, j->issue = issue;
    f->refs++;
    if (spawn_detached(forge_main, j)) return true;
    f->refs--;
    free(j->cwd), free(j->query), free(j);
    return false;
}

/* the index's freshness for `repo` (newest fetch), 0 when it holds none; caller holds mu */
static int64_t forge_fresh(forge_t *f, const char *repo) {
    if (!repo || !f->index_repo || strcmp(f->index_repo, repo)) return 0;
    int64_t m = 0;
    for (size_t i = 0; i < f->index.n; i++) m = MAX(m, f->index.v[i].fetched);
    return m;
}

static bool wants_github(int sub) { return sub == MSUB_NONE || sub == MSUB_PR || sub == MSUB_ISSUE || sub == MSUB_GITHUB; }

static mention_item_t *forge_item(const forge_entry_t *e, int tier) {
    char *url = xasprintf("%s://%lld", e->pr ? "pr" : "issue", (long long)e->number);
    char *label = xasprintf("#%lld", (long long)e->number), *id = xasprintf("vcs:%s", url);
    mention_item_t *it = vcs_item(url, label, e->title, e->pr ? "mention.pr" : "mention.issue", e->pr ? "pr" : "info", MTIER_MEDIUM, id);
    it->tier = tier;
    const char *st = e->state, *text, *tone;
    if (!strcmp(st, "open")) text = "open", tone = "success";
    else if (!strcmp(st, "merged")) text = "merged", tone = "accent";
    else if (!strcmp(st, "draft")) text = "draft", tone = "muted";
    else if (!strcmp(st, "closed")) text = "closed", tone = e->pr ? "error" : "muted";
    else text = *st ? st : "open", tone = "muted";
    it->tone = xstrdup(tone);
    mention_item_badge(it, text, tone);
    if (*e->author) it->fact_meta = xasprintf("@%s", e->author);
    struct tm tm = {0};
    if (*e->updated && strptime(e->updated, "%Y-%m-%dT%H:%M:%S", &tm)) {
        int64_t ms = (int64_t)timegm(&tm) * 1000;
        it->fact_right = mention_short_age(ms);
    }
    free(url), free(label), free(id);
    return it;
}

static mention_item_t *synthetic_item(bool pr, const char *number) {
    char *url = xasprintf("%s://%s", pr ? "pr" : "issue", number), *label = xasprintf("%s #%s", pr ? "PR" : "Issue", number);
    char *id = xasprintf("vcs:%s", url);
    mention_item_t *it = vcs_item(url, label, pr ? "GitHub pull request" : "GitHub issue", pr ? "mention.pr" : "mention.issue",
                                  pr ? "pr" : "info", MTIER_EXACT, id);
    free(url), free(label), free(id);
    return it;
}

static int updated_cmp(const forge_entry_t *a, const forge_entry_t *b) {
    int ao = strcmp(a->state, "open") ? 1 : 0, bo = strcmp(b->state, "open") ? 1 : 0;
    if (ao != bo) return ao - bo;
    int c = strcmp(b->updated, a->updated);
    if (c) return c;
    return a->number < b->number ? 1 : a->number > b->number ? -1 : 0;
}

/* #rankEntries over the index rows of `repo` (caller holds mu) */
static void forge_rank(forge_t *f, const mention_query_t *q, const char *repo, bool loading, mention_result_t *out) {
    char *t0 = str_trim(q->query);
    char *trimmed = xstrdup(t0[0] == '#' ? t0 + 1 : t0);
    free(t0);
    bool wp = !q->sub || q->sub == MSUB_PR || q->sub == MSUB_GITHUB, wi = !q->sub || q->sub == MSUB_ISSUE || q->sub == MSUB_GITHUB;
    VEC(forge_entry_t *) rows = {0};
    if (repo && f->index_repo && !strcmp(f->index_repo, repo)) {
        VEC(forge_entry_t *) ordered = {0}; /* readForgeIndexSync: updated desc, number desc */
        for (size_t i = 0; i < f->index.n; i++)
            if (f->index.v[i].pr ? wp : wi) vec_push(&ordered, &f->index.v[i]);
        for (size_t a = 1; a < ordered.n; a++)
            for (size_t b = a; b > 0; b--) {
                forge_entry_t *x = ordered.v[b - 1], *y = ordered.v[b];
                int c = strcmp(y->updated, x->updated);
                if (!c) c = y->number > x->number ? 1 : y->number < x->number ? -1 : 0;
                if (c <= 0) break;
                ordered.v[b - 1] = y, ordered.v[b] = x;
            }
        for (size_t i = 0; i < ordered.n; i++) vec_push(&rows, ordered.v[i]);
        vec_free(&ordered);
    }
    if (!*trimmed) {
        for (size_t a = 1; a < rows.n; a++)
            for (size_t b = a; b > 0 && updated_cmp(rows.v[b - 1], rows.v[b]) > 0; b--) {
                forge_entry_t *x = rows.v[b - 1];
                rows.v[b - 1] = rows.v[b], rows.v[b] = x;
            }
        for (size_t i = 0; i < rows.n && i < MAX_ITEMS; i++) vec_push(&out->items, forge_item(rows.v[i], MTIER_MEDIUM));
        out->best_tier = out->items.n ? MTIER_MEDIUM : MTIER_NONE;
        out->total = rows.n;
        out->loading = loading;
        out->available = true;
        vec_free(&rows);
        free(trimmed);
        return;
    }
    bool numeric = trimmed[0] >= '1' && trimmed[0] <= '9';
    for (const char *p = trimmed; *p && numeric; p++) numeric = isdigit((unsigned char)*p);
    char *lq = lower(trimmed);
    scoredv_t sc = {0};
    bool known = false;
    for (size_t i = 0; i < rows.n; i++) {
        forge_entry_t *e = rows.v[i];
        char *num = xasprintf("%lld", (long long)e->number), *tl = lower(e->title), *al = lower(e->author);
        int tier = -1;
        double score = 0;
        if (!strcmp(num, trimmed)) tier = MTIER_EXACT, known = true;
        else if (numeric && str_starts(num, trimmed)) tier = MTIER_STRONG, score = 5;
        else if (str_starts(tl, lq)) tier = MTIER_STRONG, score = 10;
        else if (strstr(tl, lq)) tier = MTIER_MEDIUM, score = 25;
        else if (*al && !strcmp(al, lq)) tier = MTIER_STRONG, score = 18;
        else {
            double fs;
            if (fuzzy_hit(trimmed, e->title, &fs)) tier = MTIER_WEAK, score = 60 + fs;
        }
        free(num), free(tl), free(al);
        if (tier < 0) continue;
        scored_t s = {forge_item(e, tier), 0, score + (!strcmp(e->state, "open") ? -4 : 0), 0};
        vec_push(&sc, s);
    }
    if (numeric && (q->trigger == '#' || q->sub == MSUB_GITHUB || q->sub == MSUB_PR || q->sub == MSUB_ISSUE)) {
        /* unshift PR then Issue: the Issue row ends up first */
        if (wp && !known) {
            scored_t s = {synthetic_item(true, trimmed), 0, -1, 0};
            vec_push(&sc, s);
            memmove(&sc.v[1], &sc.v[0], (sc.n - 1) * sizeof *sc.v);
            sc.v[0] = s;
        }
        if (wi && !known) {
            scored_t s = {synthetic_item(false, trimmed), 0, 0, 0};
            vec_push(&sc, s);
            memmove(&sc.v[1], &sc.v[0], (sc.n - 1) * sizeof *sc.v);
            sc.v[0] = s;
        }
    }
    scored_sort(&sc, false, false);
    scored_result(&sc, MCAT_VCS, loading, true, out);
    vec_free(&rows);
    free(lq), free(trimmed);
}

static void forge_sync(forge_t *f, const mention_query_t *q, mention_result_t *out) {
    const char *cwd = ui_cwd(f->u);
    if (!wants_github(q->sub)) return;
    bool expl = q->lock == MCAT_VCS;
    char *gd = git_dir_of(cwd);
    pthread_mutex_lock(&f->mu);
    bool known_here = f->repo_cwd && !strcmp(f->repo_cwd, cwd);
    const char *repo = known_here && *f->repo ? f->repo : NULL;
    if (!expl && ((known_here && !repo) || !gd)) {
        pthread_mutex_unlock(&f->mu);
        free(gd);
        return;
    }
    bool auth = gh_auth_present();
    int64_t fresh = repo && auth ? forge_fresh(f, repo) : 0;
    bool stale = !known_here || !fresh || now_ms() - fresh >= 120000;
    if (stale && gh_available() && gd && !f->refreshing && auth) {
        f->refreshing = true;
        if (!forge_spawn(f, cwd, NULL, false, false)) f->refreshing = false;
    }
    forge_rank(f, q, repo && auth ? repo : NULL, stale && expl, out);
    pthread_mutex_unlock(&f->mu);
    free(gd);
}

static bool forge_async(forge_t *f, const mention_query_t *q, mention_result_t *out) {
    const char *cwd = ui_cwd(f->u);
    if (!wants_github(q->sub) || !gh_available() || !gh_auth_present()) return false;
    char *gd = git_dir_of(cwd);
    if (!gd) return false;
    free(gd);
    bool expl = q->lock == MCAT_VCS;
    pthread_mutex_lock(&f->mu);
    const char *repo = f->repo_cwd && !strcmp(f->repo_cwd, cwd) && *f->repo ? f->repo : NULL;
    if (!repo) {
        bool pending = f->refreshing;
        pthread_mutex_unlock(&f->mu);
        if (!pending) return false;
        out->loading = expl;
        out->available = true;
        return expl;
    }
    if (!expl) {
        bool any = forge_fresh(f, repo) > 0;
        if (any) forge_rank(f, q, repo, false, out);
        pthread_mutex_unlock(&f->mu);
        return any;
    }
    forge_rank(f, q, repo, f->refreshing, out);
    char *t0 = str_trim(q->query);
    const char *trimmed = t0[0] == '#' ? t0 + 1 : t0;
    size_t real = 0;
    for (size_t i = 0; i < out->items.n; i++) real += !str_starts(out->items.v[i]->description, "GitHub ");
    if (!f->refreshing && strlen(trimmed) >= 2 && real < 5 && (!f->search || strcmp(f->search, trimmed))) {
        free(f->search);
        f->search = xstrdup(trimmed);
        bool wp = !q->sub || q->sub == MSUB_PR || q->sub == MSUB_GITHUB, wi = !q->sub || q->sub == MSUB_ISSUE || q->sub == MSUB_GITHUB;
        if (forge_spawn(f, cwd, trimmed, wp, wi)) out->loading = true;
        else {
            free(f->search);
            f->search = NULL;
        }
    } else if (f->search && !strcmp(f->search, trimmed))
        out->loading = true;
    free(t0);
    pthread_mutex_unlock(&f->mu);
    return true;
}

/* ======================= Git (sources/git.ts): refs + GitHub ======================= */

typedef struct {
    vcs_t *refs;
    forge_t *forge;
} git_src_t;

static void merge_into(mention_result_t *parts, size_t n, mention_result_t *out) {
    int best = MTIER_NONE;
    bool avail = false;
    for (size_t i = 0; i < n; i++) {
        for (size_t k = 0; k < parts[i].items.n; k++) vec_push(&out->items, parts[i].items.v[k]);
        vec_free(&parts[i].items);
        if (parts[i].best_tier < best) best = parts[i].best_tier;
        out->total += parts[i].total;
        out->loading = out->loading || parts[i].loading;
        avail = avail || parts[i].available;
    }
    out->best_tier = out->items.n ? best : MTIER_NONE;
    out->available = out->items.n > 0 || avail;
}

static void git_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    git_src_t *g = s->ud;
    mention_result_t parts[2];
    mention_result_init(&parts[0], MCAT_VCS);
    mention_result_init(&parts[1], MCAT_VCS);
    refs_sync(g->refs, q, &parts[0]);
    forge_sync(g->forge, q, &parts[1]);
    merge_into(parts, 2, out);
}

static bool git_async(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    git_src_t *g = s->ud;
    mention_result_t parts[2];
    mention_result_init(&parts[0], MCAT_VCS);
    mention_result_init(&parts[1], MCAT_VCS);
    if (!refs_async(g->refs, q, &parts[0])) {
        mention_result_free(&parts[0]);
        mention_result_init(&parts[0], MCAT_VCS);
        refs_sync(g->refs, q, &parts[0]);
    }
    if (!forge_async(g->forge, q, &parts[1])) {
        mention_result_free(&parts[1]);
        mention_result_init(&parts[1], MCAT_VCS);
        forge_sync(g->forge, q, &parts[1]);
    }
    merge_into(parts, 2, out);
    return true;
}

static void git_warm(mention_source_t *s) {
    git_src_t *g = s->ud;
    const char *cwd = ui_cwd(g->refs->u);
    vsnap_t *snap;
    bool fresh;
    if (vcs_get(g->refs, cwd, &snap, &fresh, NULL)) vsnap_unref(snap);
}

static void git_free(mention_source_t *s) {
    git_src_t *g = s->ud;
    vcs_unref(g->refs);
    forge_unref(g->forge);
    free(g);
    free(s);
}

/* ======================= MCP (sources/mcp.ts) ======================= */

static mention_item_t *mcp_item(const char *server, const char *uri, const char *label, const char *desc, int tier) {
    char *url = xasprintf("mcp://%s", uri);
    const char *detail = !strcmp(label, uri) ? desc : uri;
    char *id = xasprintf("mcp:%s:%s", server, uri);
    mention_item_t *it = mention_item_new(MCAT_MCP, tier);
    it->value = xstrdup(url);
    it->insert = url;
    it->label = xstrdup(label);
    it->description = xstrdup(detail);
    it->glyph = xstrdup(tui_sym("mention.integration"));
    it->icon = "link";
    it->id = id;
    it->plabel = xstrdup(label);
    it->pdetail = *detail ? xstrdup(detail) : NULL;
    it->fact_right = xstrdup(server);
    return it;
}

typedef struct {
    char *server, *uri, *label, *desc;
} mcp_ent_t;
typedef VEC(mcp_ent_t) mcp_ents_t;

static void mcp_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    ui_t *u = s->ud;
    mcp_manager_t *m = u && u->app ? u->app->mcp : NULL;
    bool expl = q->lock == MCAT_MCP;
    if (!m) return;
    json_t *names = mcp_connected_names(m), *nm;
    mcp_ents_t ents = {0};
    json_arr_foreach(names, i, nm) {
        json_t *cat = mcp_server_resources(m, json_sv(nm)), *r;
        json_arr_foreach(json_get(cat, "resources"), k, r) {
            const char *uri = json_get_str(r, "uri");
            if (!uri) continue;
            const char *t = json_get_str(r, "title") ? json_get_str(r, "title") : json_get_str(r, "name") ? json_get_str(r, "name") : uri;
            char *lt = str_trim(t);
            if (!*lt) {
                free(lt);
                lt = xstrdup(uri);
            }
            mcp_ent_t e = {xstrdup(json_sv(nm)), xstrdup(uri), lt, flatten(json_get_str(r, "description"))};
            vec_push(&ents, e);
        }
        json_free(cat);
    }
    json_free(names);
    char *trimmed = str_trim(q->query);
    if (!ents.n) out->available = expl;
    else if (!*trimmed) {
        for (size_t i = 0; i < ents.n && i < MAX_ITEMS; i++)
            vec_push(&out->items, mcp_item(ents.v[i].server, ents.v[i].uri, ents.v[i].label, ents.v[i].desc, MTIER_MEDIUM));
        out->best_tier = MTIER_MEDIUM;
        out->total = ents.n;
        out->available = true;
    } else {
        char *lq = lower(trimmed), *sp = xasprintf(" %s", lq);
        scoredv_t sc = {0};
        for (size_t i = 0; i < ents.n; i++) {
            char *ll = lower(ents.v[i].label), *ul = lower(ents.v[i].uri), *sl = lower(ents.v[i].server);
            int tier = -1;
            double score = 0;
            if (!strcmp(ll, lq) || !strcmp(ul, lq)) tier = MTIER_EXACT;
            else if (str_starts(ll, lq) || str_starts(ul, lq) || strstr(ll, sp)) tier = MTIER_STRONG, score = 10;
            else if (strstr(ll, lq) || strstr(ul, lq) || strstr(sl, lq)) tier = MTIER_MEDIUM, score = 25;
            else if (expl) {
                char *hay = xasprintf("%s %s %s", ents.v[i].label, ents.v[i].uri, ents.v[i].desc);
                double fs;
                if (fuzzy_hit(trimmed, hay, &fs)) tier = MTIER_WEAK, score = 60 + fs;
                free(hay);
            }
            free(ll), free(ul), free(sl);
            if (tier < 0) continue;
            scored_t e = {mcp_item(ents.v[i].server, ents.v[i].uri, ents.v[i].label, ents.v[i].desc, tier), 0, score, 0};
            vec_push(&sc, e);
        }
        scored_sort(&sc, false, false);
        scored_result(&sc, MCAT_MCP, false, true, out);
        free(lq), free(sp);
    }
    for (size_t i = 0; i < ents.n; i++) free(ents.v[i].server), free(ents.v[i].uri), free(ents.v[i].label), free(ents.v[i].desc);
    vec_free(&ents);
    free(trimmed);
}

/* ======================= SSH (sources/ssh.ts) ======================= */

typedef struct {
    ui_t *u;
    char *cwd;
    ssh_host_list_t hosts;
    int64_t at;
} ssh_src_t;

static void ssh_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    ssh_src_t *h = s->ud;
    const char *cwd = ui_cwd(h->u);
    if (!h->cwd || strcmp(h->cwd, cwd) || mono_ms() - h->at >= 60000) {
        ssh_host_list_free(&h->hosts);
        ssh_load_host_list(cwd, &h->hosts);
        free(h->cwd);
        h->cwd = xstrdup(cwd);
        h->at = mono_ms();
    }
    bool expl = q->lock == MCAT_SSH;
    if (!h->hosts.n) {
        out->available = expl;
        return;
    }
    char *trimmed = str_trim(q->query), *lq = lower(trimmed);
    char *dash = xasprintf("-%s", lq), *dot = xasprintf(".%s", lq);
    scoredv_t sc = {0};
    for (size_t i = 0; i < h->hosts.n; i++) {
        const ssh_host_info_t *hi = &h->hosts.v[i];
        char *nl = lower(hi->name), *addr = hi->user ? xasprintf("%s@%s", hi->user, hi->host) : xstrdup(hi->host);
        if (hi->port) {
            char *a = xasprintf("%s:%d", addr, hi->port);
            free(addr);
            addr = a;
        }
        char *al = lower(addr);
        int tier = -1;
        double score = 0;
        if (!*lq) tier = MTIER_MEDIUM;
        else if (!strcmp(nl, lq)) tier = MTIER_EXACT;
        else if (str_starts(nl, lq) || strstr(nl, dash) || strstr(nl, dot)) tier = MTIER_STRONG, score = 10;
        else if (expl && (strstr(nl, lq) || strstr(al, lq))) tier = MTIER_MEDIUM, score = 25;
        if (tier >= 0) {
            mention_item_t *it = mention_item_new(MCAT_SSH, tier);
            char *enc = url_encode(hi->name);
            it->value = xasprintf("ssh://%s/", enc);
            it->insert = xstrdup(it->value);
            free(enc);
            const char *detail = hi->desc ? hi->desc : !strcmp(addr, hi->name) ? "" : addr;
            it->label = xstrdup(hi->name);
            it->description = xstrdup(detail);
            it->glyph = xstrdup(tui_sym("mention.ssh"));
            it->icon = "host";
            it->mono = true;
            it->id = xasprintf("ssh:%s", hi->name);
            it->plabel = xstrdup(hi->name);
            it->pdetail = *detail ? xstrdup(detail) : NULL;
            scored_t e = {it, 0, score, 0};
            vec_push(&sc, e);
        }
        free(nl), free(addr), free(al);
    }
    scored_sort(&sc, false, false);
    scored_result(&sc, MCAT_SSH, false, true, out);
    free(trimmed), free(lq), free(dash), free(dot);
}

static void ssh_free(mention_source_t *s) {
    ssh_src_t *h = s->ud;
    ssh_host_list_free(&h->hosts);
    free(h->cwd);
    free(h);
    free(s);
}

/* ======================= wiring ======================= */

typedef struct {
    ui_t *u;
    vcs_t *refs;
    hist_t *hist;
    mention_source_t *files;
} host_t;

static host_t g_host;

static const char *files_cwd(void *ud) { return ui_cwd(((host_t *)ud)->u); }
static strvec_t files_dirty(void *ud) {
    host_t *h = ud;
    return vcs_dirty(h->refs, ui_cwd(h->u));
}

static bool known_dir_cb(void *ud, const char *head) { return mention_files_known_dir(ud, head); }

static mention_source_t *source_new(int id, const char *label, void *ud) {
    mention_source_t *s = xcalloc(1, sizeof *s);
    s->id = id;
    s->label = label;
    s->ud = ud;
    return s;
}

static char *chip_session_title(void *ud, const char *id) {
    host_t *h = ud;
    return h->hist ? session_title_of(h->hist, id) : NULL;
}

static char *chip_agent_label(void *ud, const char *id) {
    json_t *r = agents_get(id);
    const char *n = json_get_str(r, "displayName");
    char *out = n ? xstrdup(n) : NULL;
    json_free(r);
    return out;
}

static mention_chip_host_t g_chip_host = {NULL, chip_agent_label, chip_session_title, &g_host};

const mention_chip_host_t *ui_mention_chip_host(void) { return &g_chip_host; }

mention_engine_t *ui_mentions_new(ui_t *u) {
    mention_engine_t *e = mention_engine_new();
    g_host.u = u;
    vcs_t *refs = xcalloc(1, sizeof *refs);
    pthread_mutex_init(&refs->mu, NULL);
    refs->refs = 2; /* the git source and the files source's dirty hook */
    refs->u = u;
    g_host.refs = refs;
    mention_source_t *files = mention_files_source(files_cwd, files_dirty, NULL, &g_host);
    g_host.files = files;
    mention_engine_add(e, files);
    models_t *mm = xcalloc(1, sizeof *mm);
    mention_source_t *models = source_new(MCAT_MODELS, "Models", mm);
    models->query_sync = models_sync;
    models->query_async = models_async;
    models->free = models_free;
    mention_engine_add(e, models);
    hist_t *h = xcalloc(1, sizeof *h);
    pthread_mutex_init(&h->mu, NULL);
    h->refs = 2;
    h->u = u;
    g_host.hist = h;
    mention_source_t *chat = source_new(MCAT_CHAT, "Chat", h);
    chat->query_sync = chat_sync;
    chat->query_async = chat_async;
    chat->warm = chat_warm;
    chat->free = chat_free;
    mention_engine_add(e, chat);
    git_src_t *g = xcalloc(1, sizeof *g);
    g->refs = refs;
    g->forge = xcalloc(1, sizeof *g->forge);
    pthread_mutex_init(&g->forge->mu, NULL);
    g->forge->refs = 1;
    g->forge->u = u;
    mention_source_t *git = source_new(MCAT_VCS, "Git", g);
    git->query_sync = git_sync;
    git->query_async = git_async;
    git->warm = git_warm;
    git->free = git_free;
    mention_engine_add(e, git);
    mention_source_t *mcp = source_new(MCAT_MCP, "MCP", u);
    mcp->query_sync = mcp_sync;
    mention_engine_add(e, mcp);
    ssh_src_t *ss = xcalloc(1, sizeof *ss);
    ss->u = u;
    mention_source_t *ssh = source_new(MCAT_SSH, "SSH", ss);
    ssh->query_sync = ssh_sync;
    ssh->free = ssh_free;
    mention_engine_add(e, ssh);
    mention_engine_set_hints(e, models_known_provider, mm, known_dir_cb, files);
    pthread_mutex_lock(&g_notify_mu);
    g_notify_ui = u;
    pthread_mutex_unlock(&g_notify_mu);
    return e;
}

void ui_mentions_free(mention_engine_t *e) {
    pthread_mutex_lock(&g_notify_mu);
    g_notify_ui = NULL;
    pthread_mutex_unlock(&g_notify_mu);
    if (!e) return;
    mention_engine_free(e);
    vcs_unref(g_host.refs);
    hist_unref(g_host.hist);
    memset(&g_host, 0, sizeof g_host);
}
