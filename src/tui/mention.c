/* mention.c - the unified mention palette engine (see mention.h). */
#include "tui/mention.h"
#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/symbols.h"
#include "tui/theme.h"
#include "tui/editor.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>

/* ---------- helpers ---------- */

bool mention_subseq(const char *q, const char *t) {
    size_t ql = strlen(q), qi = 0;
    if (!ql) return true;
    if (ql > strlen(t)) return false;
    for (size_t ti = 0; t[ti] && qi < ql; ti++)
        if (q[qi] == t[ti]) qi++;
    return qi == ql;
}

char *mention_short_age(int64_t ms) {
    int64_t sec = (now_ms() - ms) / 1000;
    if (sec < 0) sec = 0;
    if (sec < 60) return xasprintf("%llds", (long long)sec);
    if (sec < 3600) return xasprintf("%lldm", (long long)(sec / 60));
    if (sec < 86400) return xasprintf("%lldh", (long long)(sec / 3600));
    return xasprintf("%lldd", (long long)(sec / 86400));
}

/* TONE_COLORS of theme.ts */
static const char *tone_color(const char *t) {
    static const char *const map[][2] = {{"neutral", "text"}, {"accent", "accent"},   {"info", "accent"},
                                         {"success", "success"}, {"warning", "warning"}, {"pending", "warning"},
                                         {"error", "error"},   {"muted", "muted"},     {"user", "customMessageLabel"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(map[i][0], t)) return map[i][1];
    return NULL;
}

char *mention_style(const char *tokens, const char *text) {
    if (!tokens || !*tokens) return xstrdup(text);
    int color = -1, bg = -1;
    bool strong = false, em = false, under = false, inverse = false, faint = false;
    strvec_t parts = str_split(tokens, " ");
    for (size_t i = 0; i < parts.n; i++) {
        const char *t = parts.v[i];
        if (!*t) continue;
        if (!strcmp(t, "hide")) {
            strvec_free(&parts);
            return xstrdup("");
        }
        if (!strcmp(t, "strong")) strong = true;
        else if (!strcmp(t, "em")) em = true;
        else if (!strcmp(t, "underline")) under = true;
        else if (!strcmp(t, "inverse")) inverse = true;
        else if (!strcmp(t, "faint")) faint = true;
        else if (!strcmp(t, "mark")) bg = TUI_TC_SELECTED_BG;
        else {
            int slot = tui_theme_slot_from_name(t);
            const char *tc = slot < 0 ? tone_color(t) : NULL;
            if (slot < 0 && tc) slot = tui_theme_slot_from_name(tc);
            if (slot >= 0 && strstr(t, "Bg") && !tc) bg = slot;
            else if (slot >= 0) color = slot;
        }
    }
    strvec_free(&parts);
    char *out = xstrdup(text);
    /* attributes innermost first: italic, underline, inverse, faint, bold */
    char *(*wrap[])(const char *) = {tui_italic, tui_underline, tui_inverse, tui_dim, tui_bold};
    bool on[] = {em, under, inverse, faint, strong};
    for (size_t i = 0; i < 5; i++)
        if (on[i]) {
            char *w = wrap[i](out);
            free(out);
            out = w;
        }
    if (color >= 0) {
        char *w = tui_fgs(NULL, (tui_tc_t)color, out);
        free(out);
        out = w;
    }
    if (bg >= 0) {
        char *w = tui_bgs(NULL, (tui_tc_t)bg, out);
        free(out);
        out = w;
    }
    return out;
}

static char *lower_dup(const char *s) { return str_lower(s ? s : ""); }

static char *trim_dup(const char *s) { return str_trim(s ? s : ""); }

/* ---------- items and results ---------- */

mention_item_t *mention_item_new(int category, int tier) {
    mention_item_t *it = xcalloc(1, sizeof *it);
    it->refs = 1;
    it->category = category;
    it->tier = tier;
    it->append_space = true;
    return it;
}

mention_item_t *mention_item_ref(mention_item_t *it) {
    if (it) it->refs++;
    return it;
}

void mention_item_unref(mention_item_t *it) {
    if (!it || --it->refs > 0) return;
    free(it->value), free(it->insert), free(it->label), free(it->description), free(it->state), free(it->glyph);
    free(it->id), free(it->plabel), free(it->pdetail), free(it->dot), free(it->tone), free(it->provider);
    for (size_t i = 0; i < it->badges.n; i++) free(it->badges.v[i].text), free(it->badges.v[i].style);
    for (size_t i = 0; i < it->chips.n; i++) free(it->chips.v[i].text), free(it->chips.v[i].style), free(it->chips.v[i].dot);
    vec_free(&it->badges);
    vec_free(&it->chips);
    free(it->fact_meta), free(it->fact_right);
    free(it->effort_selector), free(it->effort_selected);
    strvec_free(&it->efforts);
    free(it);
}

void mention_item_badge(mention_item_t *it, const char *text, const char *style) {
    mention_tag_t t = {xstrdup(text), xstrdup(style ? style : "muted"), NULL};
    vec_push(&it->badges, t);
}

void mention_item_chip(mention_item_t *it, const char *text, bool on) {
    mention_tag_t t = {xstrdup(text), xstrdup(on ? "accent" : "muted"), NULL};
    vec_push(&it->chips, t);
}

char *mention_thinking_dot(const char *level) {
    if (!level || !*level || !strcmp(level, "auto") || !strcmp(level, "inherit")) return NULL;
    return xasprintf("thinking%c%s", toupper((unsigned char)level[0]), level + 1);
}

void mention_result_init(mention_result_t *r, int category) {
    memset(r, 0, sizeof *r);
    r->category = category;
    r->best_tier = MTIER_NONE;
}

void mention_result_free(mention_result_t *r) {
    for (size_t i = 0; i < r->items.n; i++) mention_item_unref(r->items.v[i]);
    vec_free(&r->items);
    memset(r, 0, sizeof *r);
}

void mention_result_push(mention_result_t *r, mention_item_t *it) { vec_push(&r->items, it); }

int mention_best_tier(const mention_items_t *items) {
    int best = MTIER_NONE;
    for (size_t i = 0; i < items->n; i++)
        if (items->v[i]->tier < best) best = items->v[i]->tier;
    return best;
}

void mention_result_ranked(mention_result_t *r, mention_items_t *ranked, size_t limit, bool loading, bool available) {
    for (size_t i = 0; i < ranked->n; i++) {
        if (i < limit) vec_push(&r->items, ranked->v[i]);
        else mention_item_unref(ranked->v[i]);
    }
    r->best_tier = mention_best_tier(&r->items);
    r->total = ranked->n;
    r->loading = loading;
    r->available = available;
    vec_free(ranked);
}

static void result_copy(mention_result_t *dst, const mention_result_t *src) {
    *dst = *src;
    memset(&dst->items, 0, sizeof dst->items);
    for (size_t i = 0; i < src->items.n; i++) vec_push(&dst->items, mention_item_ref(src->items.v[i]));
}

void mention_query_free(mention_query_t *q) {
    if (!q) return;
    free(q->prefix), free(q->query), free(q->raw_body), free(q->line_suffix), free(q->effort);
    free(q);
}

static mention_query_t *query_dup(const mention_query_t *q) {
    mention_query_t *c = xcalloc(1, sizeof *c);
    *c = *q;
    c->prefix = xstrdup(q->prefix);
    c->query = xstrdup(q->query);
    c->raw_body = xstrdup(q->raw_body);
    c->line_suffix = q->line_suffix ? xstrdup(q->line_suffix) : NULL;
    c->effort = q->effort ? xstrdup(q->effort) : NULL;
    return c;
}

/* ---------- styles and scopes (style.ts, scopes.ts) ---------- */

static const char *const CAT_SYMBOL[MCAT_N] = {"mention.file", "mention.model", "mention.session",
                                               "mention.git",  "mention.integration", "mention.ssh"};
static const char *const CAT_COLOR[MCAT_N] = {"statusLinePath",     "statusLineModel", "customMessageLabel",
                                              "statusLineGitClean", "syntaxType",      "mdLink"};
static const char *const CAT_ID[MCAT_N] = {"files", "models", "chat", "vcs", "integrations", "ssh"};
static const char *const SCOPE_LABEL[MCAT_N] = {"Files", "Models", "Chat", "Git", "Integrations", "SSH"};
/* the `@<namespace>:` token of each scope (Files has none); `@int:` Integrations (omp dbcf02bc87) holds the MCP
 * resources and the `media` eval prelude (omp's other two, computer use and the browser, are not in omc) */
static const char *const SCOPE_NS[MCAT_N] = {NULL, "m", "chat", "git", "int", "ssh"};
/* NAMESPACE_DETAILS */
static const char *const NS_DETAIL[MCAT_N] = {NULL,
                                              "Tag a model + thinking effort (or ^)",
                                              "Tag a live peer or a past conversation",
                                              "Tag a diff, branch, commit, tag, PR, or issue (or #123)",
                                              "Tag an MCP resource, or bring in media",
                                              "Tag an SSH host"};

const char *mention_category_color(int cat) { return cat >= 0 && cat < MCAT_N ? CAT_COLOR[cat] : NULL; }
const char *mention_category_symbol(int cat) { return cat >= 0 && cat < MCAT_N ? CAT_SYMBOL[cat] : NULL; }
const char *mention_category_id(int cat) { return cat >= 0 && cat < MCAT_N ? CAT_ID[cat] : NULL; }
const char *mention_scope_id(int scope) { return scope == MCAT_VCS ? "git" : mention_category_id(scope); }
const char *mention_scope_icon(int scope) {
    static const char *const ICON[MCAT_N] = {"file", "cpu", "message", "git-branch", "link", "host"};
    return scope >= 0 && scope < MCAT_N ? ICON[scope] : NULL;
}

/* splitMentionNamespace: the namespace category (MCAT_NONE when the body opens with none) and the rest */
static int split_namespace(const char *body, const char **rest) {
    *rest = body;
    const char *colon = strchr(body, ':');
    if (!colon || colon == body) return MCAT_NONE;
    size_t n = (size_t)(colon - body);
    for (int c = 1; c < MCAT_N; c++)
        if (strlen(SCOPE_NS[c]) == n && !strncasecmp(body, SCOPE_NS[c], n)) {
            *rest = colon + 1;
            return c;
        }
    return MCAT_NONE;
}

size_t mention_typed_part(char trigger, const char *prefix, char **typed) {
    const char *t = strchr(prefix, trigger);
    size_t from = t ? (size_t)(t - prefix) + 1 : 0;
    const char *body = prefix + from, *rest = body;
    if (trigger == '@') split_namespace(body, &rest);
    if (typed) *typed = xstrdup(rest);
    return from;
}

char *mention_scope_token(int scope, const char *typed) {
    const char *ns = scope > 0 && scope < MCAT_N ? SCOPE_NS[scope] : NULL;
    return ns ? xasprintf("@%s:%s", ns, typed) : xasprintf("@%s", typed);
}

bool mention_view_scope_entry(const mention_view_t *v) {
    return v->trigger == '@' && v->typed && !*v->typed && v->nscopes > 0;
}

/* ---------- parse (parse.ts) ---------- */

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

/* MODEL_MENTION_CONTEXT_RE: the `^…` token ending the text */
static const char *model_mention_start(const char *t) {
    size_t n = strlen(t), s = n;
    while (s > 0 && !is_space(t[s - 1])) s--;
    return s < n && t[s] == '^' ? t + s : NULL;
}

/* getGithubRefContext: `#<N>` / `pr #<N>` / `issue #<N>` ending the text */
static bool github_ref(const char *t, char **prefix, int *qualifier, char **number) {
    size_t n = strlen(t), d = n;
    while (d > 0 && isdigit((unsigned char)t[d - 1])) d--;
    if (d == n || t[d] < '1' || t[d] > '9' || d == 0 || t[d - 1] != '#') return false;
    size_t h = d - 1;
    /* (pr|pull|issue)\s+ before the `#`, itself after a boundary: the leftmost match wins */
    size_t w = h;
    while (w > 0 && is_space(t[w - 1])) w--;
    if (w < h) {
        static const char *const words[] = {"pr", "pull", "issue"};
        for (size_t k = 0; k < 3; k++) {
            size_t wl = strlen(words[k]);
            if (w < wl || strncasecmp(t + w - wl, words[k], wl)) continue;
            size_t ws = w - wl;
            if (ws > 0 && !is_space(t[ws - 1]) && !strchr("\"'`(<=", t[ws - 1])) continue;
            *prefix = xstrdup(t + ws);
            *qualifier = k == 2 ? MSUB_ISSUE : MSUB_PR;
            *number = xstrdup(t + d);
            return true;
        }
    }
    if (h > 0 && !is_space(t[h - 1]) && !strchr("\"'`(<=", t[h - 1])) return false;
    *prefix = xstrdup(t + h);
    *qualifier = MSUB_NONE;
    *number = xstrdup(t + d);
    return true;
}

static bool explicit_file_path(const char *t) {
    return t[0] == '/' || !strncmp(t, "./", 2) || !strncmp(t, "../", 3) || !strncmp(t, "~/", 2) ||
           (isalpha((unsigned char)t[0]) && t[1] == ':' && (t[2] == '\\' || t[2] == '/'));
}

/* FILE_LINE_SUFFIX_RE /^(.+)(:\d+(?:-\d*)?)$/: the suffix's offset, or -1 */
static long line_suffix_at(const char *t) {
    const char *c = strrchr(t, ':');
    if (!c || c == t) return -1;
    const char *p = c + 1;
    if (!isdigit((unsigned char)*p)) return -1;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '-') {
        p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    return *p ? -1 : (long)(c - t);
}

/* splitModelEffortSuffix: the offset of the effort colon, or -1 */
static long effort_colon(const char *body) {
    const char *c = strrchr(body, ':');
    if (!c || c == body) return -1;
    for (const char *p = c + 1; *p; p++)
        if (!isalpha((unsigned char)*p)) return -1;
    return (long)(c - body);
}

static bool hex_sha(const char *t) {
    size_t n = strlen(t);
    if (n < 7 || n > 40) return false;
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)t[i])) return false;
    return true;
}

static mention_query_t *query_new(char trigger, const char *prefix, const char *raw_body, const char *query, int lock) {
    mention_query_t *q = xcalloc(1, sizeof *q);
    q->trigger = trigger;
    q->prefix = xstrdup(prefix);
    q->raw_body = xstrdup(raw_body);
    q->query = xstrdup(query);
    q->lock = lock;
    return q;
}

struct mention_engine {
    mention_source_t *sources[MCAT_N];
    size_t nsources;
    bool (*known_provider)(void *ud, const char *head);
    void *pud;
    bool (*known_dir)(void *ud, const char *head);
    void *dud;
    char *last_prefix;
    mention_result_t last[MCAT_N];
    bool have_last;
    void (*notify)(void *ud);
    void *notify_ud;
    pthread_mutex_t mu;
};

static mention_query_t *parse_query(mention_engine_t *e, const char *t) {
    if (!t || !*t) return NULL;
    /* 1. `^model[:effort]` */
    const char *m = model_mention_start(t);
    if (m) {
        const char *raw = m + 1;
        long c = effort_colon(raw);
        char *base = c >= 0 ? xstrndup(raw, (size_t)c) : xstrdup(raw);
        mention_query_t *q = query_new('^', m, raw, base, MCAT_MODELS);
        if (c >= 0) q->effort = lower_dup(raw + c + 1);
        free(base);
        return q;
    }
    /* 2. `#<N>` / `pr #<N>` / `issue #<N>` */
    char *gp, *gn;
    int qual;
    if (github_ref(t, &gp, &qual, &gn)) {
        mention_query_t *q = query_new('#', gp, gn, gn, MCAT_VCS);
        q->sub = qual ? qual : MSUB_GITHUB;
        free(gp), free(gn);
        return q;
    }
    /* 3. `@…` */
    long at = tui_ac_at_prefix_start(t);
    if (at < 0) return NULL;
    const char *pre = t + at;
    bool quoted = pre[1] == '"';
    const char *raw = quoted ? pre + 2 : pre + 1;
    if (quoted) {
        mention_query_t *q = query_new('@', pre, raw, raw, MCAT_FILES);
        q->quoted = true;
        return q;
    }
    if (raw[0] == '#') {
        mention_query_t *q = query_new('@', pre, raw, raw + 1, MCAT_VCS);
        q->sub = MSUB_GITHUB;
        return q;
    }
    const char *rest;
    int ns = split_namespace(raw, &rest);
    if (ns != MCAT_NONE) {
        int sub = MSUB_NONE;
        if (ns == MCAT_VCS) { /* splitVcsSubKind */
            if (rest[0] == '#') sub = MSUB_GITHUB, rest++;
            else {
                const char *colon = strchr(rest, ':');
                if (colon && colon > rest) {
                    static const char *const kinds[] = {"branch", "commit", "tag", "diff", "pr", "issue", "github"};
                    size_t n = (size_t)(colon - rest);
                    for (int k = 0; k < 7; k++)
                        if (strlen(kinds[k]) == n && !strncasecmp(rest, kinds[k], n)) {
                            sub = MSUB_BRANCH + k;
                            rest = colon + 1;
                            break;
                        }
                }
            }
        }
        long c = ns == MCAT_MODELS ? effort_colon(rest) : -1;
        char *query = c >= 0 ? xstrndup(rest, (size_t)c) : xstrdup(rest);
        mention_query_t *q = query_new('@', pre, raw, query, ns);
        free(query);
        q->sub = sub;
        if (c >= 0) q->effort = lower_dup(rest + c + 1);
        return q;
    }
    long ls = line_suffix_at(raw);
    if (explicit_file_path(raw)) {
        char *query = ls >= 0 ? xstrndup(raw, (size_t)ls) : xstrdup(raw);
        mention_query_t *q = query_new('@', pre, raw, query, MCAT_FILES);
        if (ls >= 0) q->line_suffix = xstrdup(raw + ls);
        free(query);
        return q;
    }
    if (ls >= 0) {
        char *head = xstrndup(raw, (size_t)ls);
        if (strchr(head, '.') || strchr(head, '/')) {
            mention_query_t *q = query_new('@', pre, raw, head, MCAT_FILES);
            q->line_suffix = xstrdup(raw + ls);
            free(head);
            return q;
        }
        free(head);
    }
    int lock = MCAT_NONE;
    const char *slash = strchr(raw, '/');
    if (slash && slash > raw) {
        char *head = xstrndup(raw, (size_t)(slash - raw));
        bool prov = e && e->known_provider ? e->known_provider(e->pud, head) : false;
        bool dir = e && e->known_dir ? e->known_dir(e->dud, head) : false;
        if (prov && !dir) lock = MCAT_MODELS;
        else if (dir && !prov) lock = MCAT_FILES;
        free(head);
    } else if (hex_sha(raw))
        lock = MCAT_VCS;
    long c = lock == MCAT_NONE || lock == MCAT_MODELS ? effort_colon(raw) : -1;
    char *query = c >= 0 ? xstrndup(raw, (size_t)c) : xstrdup(raw);
    mention_query_t *q = query_new('@', pre, raw, query, lock);
    free(query);
    if (c >= 0) q->effort = lower_dup(raw + c + 1);
    return q;
}

/* ---------- engine ---------- */

mention_engine_t *mention_engine_new(void) {
    mention_engine_t *e = xcalloc(1, sizeof *e);
    pthread_mutex_init(&e->mu, NULL);
    return e;
}

static void forget_last(mention_engine_t *e) {
    for (int i = 0; i < MCAT_N; i++) mention_result_free(&e->last[i]);
    free(e->last_prefix);
    e->last_prefix = NULL;
    e->have_last = false;
}

void mention_engine_free(mention_engine_t *e) {
    if (!e) return;
    forget_last(e);
    for (size_t i = 0; i < e->nsources; i++)
        if (e->sources[i]->free) e->sources[i]->free(e->sources[i]);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

void mention_engine_add(mention_engine_t *e, mention_source_t *src) {
    if (e->nsources < MCAT_N) e->sources[e->nsources++] = src;
    else if (src->free) src->free(src);
}

mention_source_t *mention_engine_source(mention_engine_t *e, int id) {
    for (size_t i = 0; e && i < e->nsources; i++)
        if (e->sources[i]->id == id) return e->sources[i];
    return NULL;
}

void mention_engine_set_hints(mention_engine_t *e, bool (*known_provider)(void *ud, const char *head), void *pud,
                              bool (*known_dir)(void *ud, const char *head), void *dud) {
    e->known_provider = known_provider;
    e->pud = pud;
    e->known_dir = known_dir;
    e->dud = dud;
}

void mention_engine_warm(mention_engine_t *e) {
    for (size_t i = 0; e && i < e->nsources; i++)
        if (e->sources[i]->warm) e->sources[i]->warm(e->sources[i]);
}

void mention_engine_set_notify(mention_engine_t *e, void (*fn)(void *ud), void *ud) {
    pthread_mutex_lock(&e->mu);
    e->notify = fn;
    e->notify_ud = ud;
    pthread_mutex_unlock(&e->mu);
}

void mention_engine_notify(mention_engine_t *e) {
    if (!e) return;
    pthread_mutex_lock(&e->mu);
    void (*fn)(void *) = e->notify;
    void *ud = e->notify_ud;
    pthread_mutex_unlock(&e->mu);
    if (fn) fn(ud);
}

mention_query_t *mention_engine_parse(mention_engine_t *e, const char *before, int lock) {
    mention_query_t *q = parse_query(e, before);
    if (q && lock != MCAT_NONE && q->trigger == '@' && q->lock == MCAT_NONE) q->lock = lock;
    return q;
}

/* #collectSyncResults: every source's Tier 0 answer, with continuity over the last query's hits */
static void collect_sync(mention_engine_t *e, const mention_query_t *q, mention_result_t *res, bool *async_run) {
    bool continues = e->have_last && e->last_prefix &&
                     (str_starts(q->prefix, e->last_prefix) || str_starts(e->last_prefix, q->prefix));
    char *ql = lower_dup(q->query);
    for (size_t i = 0; i < e->nsources; i++) {
        mention_source_t *s = e->sources[i];
        mention_result_t r;
        mention_result_init(&r, s->id);
        s->query_sync(s, q, &r);
        r.category = s->id;
        if (continues && r.loading && s->id != MCAT_CHAT) {
            const mention_result_t *prev = &e->last[s->id];
            mention_items_t narrowed = {0};
            for (size_t k = 0; k < prev->items.n; k++) {
                mention_item_t *it = prev->items.v[k];
                char *ll = lower_dup(it->label), *dl = lower_dup(it->description);
                if (mention_subseq(ql, ll) || mention_subseq(ql, dl)) vec_push(&narrowed, mention_item_ref(it));
                free(ll), free(dl);
            }
            if (narrowed.n) {
                for (size_t k = 0; k < r.items.n; k++) mention_item_unref(r.items.v[k]);
                vec_free(&r.items);
                r.items = narrowed;
                r.best_tier = mention_best_tier(&r.items);
                r.total = narrowed.n;
            }
        }
        bool suppressed = q->lock != MCAT_NONE && q->lock != s->id;
        if (suppressed && r.loading) r.loading = false;
        async_run[s->id] = !suppressed && s->query_async && (r.available || q->lock == s->id) &&
                           (r.loading || s->id == MCAT_FILES || s->id == MCAT_MODELS || q->lock == s->id);
        mention_result_free(&res[s->id]);
        res[s->id] = r;
    }
    free(ql);
}

static void remember(mention_engine_t *e, const char *prefix, const mention_result_t *res) {
    forget_last(e);
    e->last_prefix = xstrdup(prefix);
    for (size_t i = 0; i < e->nsources; i++) result_copy(&e->last[e->sources[i]->id], &res[e->sources[i]->id]);
    e->have_last = true;
}

/* ---------- arbiter (arbiter.ts) ---------- */

#define FILES_WITH_OTHERS_CAP 6
#define SECONDARY_CATEGORY_CAP 2
#define TOTAL_MIXED_CAP 10

static int shown_count(size_t total) { return total > 0 && total <= 99 ? (int)total : 0; }

typedef struct {
    int group; /* category, or MCAT_NONE for "Categories" */
    const char *label;
    mention_items_t items; /* references */
    int count;
} section_t;
typedef VEC(section_t) sections_t;

static mention_item_t *namespace_item(int cat, size_t total) {
    mention_item_t *it = mention_item_new(cat, MTIER_MEDIUM);
    char *token = xasprintf("@%s:", SCOPE_NS[cat]);
    it->value = xstrdup(token);
    it->insert = xstrdup(token);
    it->append_space = false;
    it->is_ns = true;
    it->label = xstrdup(SCOPE_LABEL[cat]);
    it->description = xstrdup(NS_DETAIL[cat]);
    it->glyph = xstrdup(tui_sym(CAT_SYMBOL[cat]));
    it->id = xasprintf("ns:%s", CAT_ID[cat]);
    it->icon = mention_scope_icon(cat);
    it->plabel = xstrdup(SCOPE_LABEL[cat]);
    it->pdetail = xstrdup(NS_DETAIL[cat]);
    it->fact_meta = token;
    int shown = shown_count(total);
    if (shown) it->fact_right = xasprintf("%d", shown);
    return it;
}

static void section_push(sections_t *secs, int group, const char *label, const mention_items_t *src, size_t cap,
                         int count) {
    section_t s = {group, label, {0}, count};
    for (size_t i = 0; i < src->n && i < cap; i++) vec_push(&s.items, mention_item_ref(src->v[i]));
    vec_push(secs, s);
}

static int result_order_cmp(const mention_result_t *a, const mention_result_t *b) {
    if (a->best_tier != b->best_tier) return a->best_tier - b->best_tier;
    return a->category - b->category;
}

static void arbitrate(const mention_engine_t *e, const mention_query_t *q, mention_result_t *res, mention_snap_t *out) {
    memset(out, 0, sizeof *out);
    bool registered[MCAT_N] = {0};
    for (size_t i = 0; i < e->nsources; i++) registered[e->sources[i]->id] = true;
    char *trimmed = trim_dup(q->query);
    int listed = q->lock != MCAT_NONE ? q->lock : !*trimmed ? MCAT_FILES : MCAT_NONE;
    sections_t secs = {0};
    int locked = q->lock;
    if (listed != MCAT_NONE) {
        mention_result_t *r = registered[listed] ? &res[listed] : NULL;
        if (r && r->items.n) section_push(&secs, listed, SCOPE_LABEL[listed], &r->items, SIZE_MAX, shown_count(r->total));
    } else {
        char *lower = lower_dup(trimmed);
        mention_result_t *files = registered[MCAT_FILES] ? &res[MCAT_FILES] : NULL;
        bool files_strong = files && files->available && files->items.n && files->best_tier <= MTIER_MEDIUM;
        bool files_any = files && files->available && files->items.n;
        bool effort = q->effort != NULL;
        mention_result_t *strong[MCAT_N];
        size_t ns = 0;
        for (int c = 1; c < MCAT_N; c++) {
            if (!registered[c]) continue;
            mention_result_t *r = &res[c];
            if (r->available && r->items.n && (r->best_tier <= MTIER_STRONG || (effort && c == MCAT_MODELS)))
                strong[ns++] = r;
        }
        for (size_t a = 1; a < ns; a++) /* stable insertion sort */
            for (size_t b = a; b > 0; b--) {
                mention_result_t *x = strong[b - 1], *y = strong[b];
                int d;
                if (effort && x->category != MCAT_MODELS && y->category == MCAT_MODELS) d = 1;
                else if (effort && x->category == MCAT_MODELS && y->category != MCAT_MODELS) d = -1;
                else d = result_order_cmp(x, y);
                if (d <= 0) break;
                strong[b - 1] = y, strong[b] = x;
            }
        mention_items_t shortcuts = {0};
        for (int c = 1; c < MCAT_N; c++)
            if (registered[c] && str_starts(SCOPE_NS[c], lower)) vec_push(&shortcuts, namespace_item(c, res[c].total));
        mention_result_t *top = ns ? strong[0] : NULL;
        bool winner = top && ((effort && top->category == MCAT_MODELS) ||
                              (!files_strong && (ns == 1 || strong[1]->best_tier >= top->best_tier + 2)));
        if (winner) {
            locked = top->category;
            section_push(&secs, top->category, SCOPE_LABEL[top->category], &top->items, SIZE_MAX, shown_count(top->total));
        } else {
            size_t remaining = TOTAL_MIXED_CAP;
            if (files_any) {
                bool alone = ns == 0 && shortcuts.n == 0;
                size_t cap = alone ? SIZE_MAX : MIN(FILES_WITH_OTHERS_CAP, remaining);
                section_push(&secs, MCAT_FILES, "Files", &files->items, cap, shown_count(files->total));
                remaining -= MIN(cap, files->items.n);
            }
            for (size_t i = 0; i < ns && remaining > 0; i++) {
                size_t cap = MIN(files_any ? SECONDARY_CATEGORY_CAP : 5, remaining);
                section_push(&secs, strong[i]->category, SCOPE_LABEL[strong[i]->category], &strong[i]->items, cap,
                             shown_count(strong[i]->total));
                remaining -= MIN(cap, strong[i]->items.n);
            }
            if (shortcuts.n && remaining > 0)
                section_push(&secs, MCAT_NONE, "Categories", &shortcuts, MIN(3, remaining), 0);
            if (!secs.n) { /* the best weak hits */
                mention_result_t *fb[MCAT_N];
                size_t nf = 0;
                for (size_t i = 0; i < e->nsources; i++) {
                    mention_result_t *r = &res[e->sources[i]->id];
                    if (r->available && r->items.n) fb[nf++] = r;
                }
                for (size_t a = 1; a < nf; a++)
                    for (size_t b = a; b > 0 && result_order_cmp(fb[b - 1], fb[b]) > 0; b--) {
                        mention_result_t *t = fb[b - 1];
                        fb[b - 1] = fb[b], fb[b] = t;
                    }
                for (size_t i = 0; i < nf && i < 2; i++)
                    section_push(&secs, fb[i]->category, SCOPE_LABEL[fb[i]->category], &fb[i]->items, 4,
                                 shown_count(fb[i]->total));
            }
        }
        for (size_t i = 0; i < shortcuts.n; i++) mention_item_unref(shortcuts.v[i]);
        vec_free(&shortcuts);
        free(lower);
    }
    /* flatten: dedupe by picker id, group heads when mixed */
    strvec_t seen = {0};
    bool heads = secs.n > 1;
    for (size_t s = 0; s < secs.n; s++) {
        section_t *sec = &secs.v[s];
        size_t first = out->items.n;
        for (size_t i = 0; i < sec->items.n; i++) {
            mention_item_t *it = sec->items.v[i];
            if (strvec_contains(&seen, it->id)) continue;
            strvec_push(&seen, it->id);
            vec_push(&out->items, mention_item_ref(it));
        }
        if (out->items.n == first) continue;
        if (heads) {
            mention_row_t r = {true, -1, sec->group, xstrdup(sec->label), sec->count};
            vec_push(&out->view.order, r);
        }
        for (size_t i = first; i < out->items.n; i++) {
            mention_row_t r = {false, (int)i, MCAT_NONE, NULL, 0};
            vec_push(&out->view.order, r);
        }
    }
    strvec_free(&seen);
    for (size_t s = 0; s < secs.n; s++) {
        for (size_t i = 0; i < secs.v[s].items.n; i++) mention_item_unref(secs.v[s].items.v[i]);
        vec_free(&secs.v[s].items);
    }
    vec_free(&secs);
    mention_view_t *v = &out->view;
    for (size_t i = 0; i < e->nsources; i++) v->loading = v->loading || res[e->sources[i]->id].loading;
    for (int c = 0; c < MCAT_N; c++) {
        if (!registered[c]) continue;
        v->scopes[v->nscopes++] = (mention_scope_view_t){c, SCOPE_LABEL[c], shown_count(res[c].total)};
    }
    v->locked = locked;
    v->scope = q->lock != MCAT_NONE && registered[q->lock] ? q->lock : MCAT_NONE;
    mention_typed_part(q->trigger, q->prefix, &v->typed);
    v->query = xstrdup(q->query);
    v->prefix = xstrdup(q->prefix);
    v->trigger = q->trigger;
    out->q = query_dup(q);
    free(trimmed);
}

void mention_snap_free(mention_snap_t *s) {
    if (!s) return;
    for (size_t i = 0; i < s->items.n; i++) mention_item_unref(s->items.v[i]);
    vec_free(&s->items);
    for (size_t i = 0; i < s->view.order.n; i++) free(s->view.order.v[i].label);
    vec_free(&s->view.order);
    free(s->view.typed), free(s->view.query), free(s->view.prefix);
    mention_query_free(s->q);
    memset(s, 0, sizeof *s);
}

bool mention_engine_query(mention_engine_t *e, const char *before, int lock, mention_snap_t *sync, mention_snap_t *fin) {
    memset(sync, 0, sizeof *sync);
    memset(fin, 0, sizeof *fin);
    mention_query_t *q = mention_engine_parse(e, before, lock);
    if (!q) return false;
    mention_result_t res[MCAT_N];
    for (int i = 0; i < MCAT_N; i++) mention_result_init(&res[i], i);
    bool async_run[MCAT_N] = {0};
    collect_sync(e, q, res, async_run);
    arbitrate(e, q, res, sync);
    remember(e, q->prefix, res);
    bool any = false;
    for (int i = 0; i < MCAT_N; i++) any = any || async_run[i];
    sync->pending = any;
    if (!any) {
        arbitrate(e, q, res, fin);
    } else {
        /* queryAsync collects again (continuing from the frame just remembered), then each async source settles */
        collect_sync(e, q, res, async_run);
        remember(e, q->prefix, res);
        for (size_t i = 0; i < e->nsources; i++) {
            mention_source_t *s = e->sources[i];
            if (!async_run[s->id]) continue;
            mention_result_t r;
            mention_result_init(&r, s->id);
            if (s->query_async(s, q, &r)) {
                r.category = s->id;
                mention_result_free(&res[s->id]);
                res[s->id] = r;
            } else {
                mention_result_free(&r);
                res[s->id].loading = false;
            }
        }
        remember(e, q->prefix, res);
        arbitrate(e, q, res, fin);
    }
    for (int i = 0; i < MCAT_N; i++) mention_result_free(&res[i]);
    mention_query_free(q);
    return true;
}

char *mention_completion_text(const mention_item_t *it, const char *effort) {
    char *insert = it->effort_selector && effort
                       ? (!strcmp(effort, "auto") ? xasprintf("^%s", it->effort_selector)
                                                  : xasprintf("^%s:%s", it->effort_selector, effort))
                       : xstrdup(it->insert);
    bool space = it->append_space && !it->is_dir && !it->is_ns;
    char *r = xasprintf("%s%s", insert, space ? " " : "");
    free(insert);
    return r;
}

/* ---------- painter (popup.ts paintMentionPopup) ---------- */

static char *fg(const char *color, const char *text) { return mention_style(color, text); }

static void sb_fg(sb_t *b, const char *color, const char *text) {
    char *s = fg(color, text);
    sb_append(b, s);
    free(s);
}

/* paintMentionScopes: the scope strip set into a muted rule so it reads as a header (omp 406466678d): two rule cells,
 * `<glyph> Label` cells (the active one on the selection background), then the rule to the edge; overflow drops the
 * labels, then the last cells, keeping at least one closing rule cell */
static char *paint_scopes(const mention_view_t *v, int width) {
    const int lead = 2;
    int room = width - lead - 1;
    char *cells[MCAT_N] = {0};
    size_t n = v->nscopes;
    for (int form = 0; form < 2; form++) {
        int total = 0;
        for (size_t i = 0; i < n; i++) {
            free(cells[i]);
            int id = v->scopes[i].id;
            const char *glyph = tui_sym(CAT_SYMBOL[id]);
            if (!glyph || !*glyph) glyph = "\xc2\xb7";
            char *body = form == 0 ? xasprintf(" %s %s ", glyph, v->scopes[i].label) : xasprintf(" %s ", glyph);
            total += tui_visible_width(body);
            if (id == v->scope) {
                char *spec = xasprintf("%s strong", CAT_COLOR[id]);
                char *st = mention_style(spec, body);
                cells[i] = tui_bgs(NULL, TUI_TC_SELECTED_BG, st);
                free(st), free(spec);
            } else
                cells[i] = fg("dim", body);
            free(body);
        }
        if (total <= room) break;
    }
    while (n > 0) {
        int total = 0;
        for (size_t i = 0; i < n; i++) total += tui_visible_width(cells[i]);
        if (total <= room) break;
        free(cells[--n]);
        cells[n] = NULL;
    }
    const char *h = tui_sym("boxRound.horizontal");
    if (!h || !*h) h = "\xe2\x94\x80";
    sb_t b = SB_INIT, rule = SB_INIT;
    sb_repeat(&rule, h, lead);
    char *head = fg("borderMuted", sb_cstr(&rule));
    sb_append(&b, head);
    free(head);
    int strip = 0;
    for (size_t i = 0; i < n; i++) strip += tui_visible_width(cells[i]), sb_append(&b, cells[i]), free(cells[i]);
    for (size_t i = n; i < v->nscopes; i++) free(cells[i]);
    sb_clear(&rule);
    sb_repeat(&rule, h, MAX(1, width - lead - strip));
    char *tail = fg("borderMuted", sb_cstr(&rule));
    sb_append(&b, tail);
    free(tail);
    sb_free(&rule);
    char *r = tui_truncate_to_width(sb_cstr(&b), width, "");
    sb_free(&b);
    return r;
}

/* mentionTags: badges its detail does not already say, then chips */
static void tags_of(const mention_item_t *it, const char *detail, const mention_tag_t *chips, size_t nchips,
                    mention_tags_t *out) {
    char *dl = lower_dup(detail);
    for (size_t i = 0; i < it->badges.n; i++) {
        char *bl = lower_dup(it->badges.v[i].text);
        if (!strstr(dl, bl)) vec_push(out, it->badges.v[i]);
        free(bl);
    }
    free(dl);
    for (size_t i = 0; i < nchips; i++) vec_push(out, chips[i]);
}

static char *tag_text(const mention_tag_t *t, size_t n) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (i) sb_putc(&b, ' ');
        sb_append(&b, t[i].text);
    }
    return sb_detach(&b);
}

static char *spaces(int n) {
    if (n < 0) n = 0;
    char *s = xmalloc((size_t)n + 1);
    memset(s, ' ', (size_t)n);
    s[n] = 0;
    return s;
}

typedef struct {
    char *line;
    bool selected, header;
} painted_t;

static bool is_effort(const mention_item_t *it, const char *text) { return strvec_contains(&it->efforts, text); }

/* the chips a row shows: the selected model row's effort chips follow the override */
static mention_tag_t *row_chips(const mention_item_t *it, bool selected, const char *effort, size_t *n) {
    mention_tag_t *c = xcalloc(it->chips.n + 1, sizeof *c);
    size_t k = 0;
    bool override = selected && it->effort_selector && effort;
    for (size_t i = 0; i < it->chips.n; i++)
        if (!override || !is_effort(it, it->chips.v[i].text)) c[k++] = it->chips.v[i];
    if (override && strcmp(effort, "auto")) c[k++] = (mention_tag_t){(char *)effort, (char *)"accent", NULL};
    *n = k;
    return c;
}

bool mention_level_shown(const mention_snap_t *s, int selected, const char *effort) {
    if (selected < 0 || (size_t)selected >= s->items.n) return false;
    const mention_item_t *it = s->items.v[selected];
    if (!it->effort_selector || !it->efforts.n) return false;
    const char *p = s->view.prefix ? s->view.prefix : "";
    bool typed;
    if (p[0] == '^') typed = strchr(p + 1, ':') != NULL;
    else if (!strncasecmp(p, "@m:", 3) || !strncasecmp(p, "@model:", 7) || !strncasecmp(p, "@models:", 8))
        typed = strchr(strchr(p, ':') + 1, ':') != NULL;
    else typed = p[0] && strchr(p + 1, ':') != NULL;
    const char *active = effort ? effort : it->effort_selected;
    return typed || (active && strcmp(active, "auto"));
}

void mention_paint(const mention_snap_t *s, int selected, const char *effort, bool level, int max_lines, int width,
                   strvec_t *out) {
    const mention_view_t *v = &s->view;
    const char *mk = tui_sym("nav.cursor");
    char *marker = xasprintf("%s ", mk ? mk : ">");
    int mw = tui_visible_width(marker);
    char *blank = spaces(mw);
    bool strip = v->nscopes > 0;
    if (strip) strvec_push_own(out, paint_scopes(v, width));
    if (!s->items.n) {
        if (strip && !(v->loading)) {
            char *d = fg("dim", "No matching mentions");
            char *l = xasprintf("%s%s", blank, d);
            strvec_push_own(out, tui_truncate_to_width(l, width, ""));
            free(l), free(d);
        }
        free(marker), free(blank);
        return;
    }
    const mention_item_t *sel_it = selected >= 0 && (size_t)selected < s->items.n ? s->items.v[selected] : NULL;
    bool show_level = level && sel_it && sel_it->effort_selector && sel_it->efforts.n;
    int budget = MAX(3, max_lines - (strip ? 1 : 0) - (show_level ? 1 : 0));
    /* the full width, as the slash popup takes; an overflowing list keeps the last column for its scrollbar
     * (omp e31058a3fe) */
    int content = MAX(16, width - ((int)v->order.n > budget ? 1 : 0));
    /* aligned column widths over every item */
    int wglyph = 1, wlabel = 0, wdetail = 0, wtags = 0, wmeta = 0, wright = 0;
    size_t n = s->items.n;
    for (size_t i = 0; i < n; i++) {
        const mention_item_t *it = s->items.v[i];
        const char *g = it->glyph ? it->glyph : it->dot ? "\xe2\x97\x8f" : "\xc2\xb7";
        wglyph = MAX(wglyph, tui_visible_width(g));
        wlabel = MAX(wlabel, tui_visible_width(it->plabel ? it->plabel : ""));
        const char *d = it->pdetail ? it->pdetail : "";
        wdetail = MAX(wdetail, tui_visible_width(d));
        size_t nc;
        mention_tag_t *chips = row_chips(it, (int)i == selected, effort, &nc);
        mention_tags_t tags = {0};
        tags_of(it, d, chips, nc, &tags);
        char *tt = tag_text(tags.v, tags.n);
        wtags = MAX(wtags, tui_visible_width(tt));
        free(tt);
        vec_free(&tags);
        free(chips);
        if (it->fact_meta) wmeta = MAX(wmeta, tui_visible_width(it->fact_meta));
        if (it->fact_right) wright = MAX(wright, tui_visible_width(it->fact_right));
    }
    int prefix_w = mw + wglyph + 1;
    int fmeta = MIN(14, wmeta), fright = MIN(14, wright);
    int facts_total = (fmeta ? 2 + fmeta : 0) + (fright ? 2 + fright : 0);
    int tags_col = wtags > 0 ? MIN(18, wtags) : 0;
    int tags_total = tags_col ? 2 + tags_col : 0;
    int avail = MAX(10, content - 1 - prefix_w - facts_total - tags_total); /* one cell of end margin */
    int label_col = MIN(30, MAX(10, MIN(wlabel, avail * 55 / 100)));
    int rem = avail - label_col - 2;
    /* the detail column (else the label cell) takes the slack, so tags and facts end at the right edge */
    int detail_col = wdetail > 0 && rem >= 8 ? rem : 0;
    int label_span = detail_col > 0 ? label_col : avail;
    VEC(painted_t) painted = {0};
    for (size_t r = 0; r < v->order.n; r++) {
        const mention_row_t *row = &v->order.v[r];
        if (row->group) {
            sb_t b = SB_INIT;
            sb_append(&b, blank);
            if (row->cat >= 0) {
                const char *icon = tui_sym(CAT_SYMBOL[row->cat]);
                if (icon && *icon) {
                    sb_fg(&b, CAT_COLOR[row->cat], icon);
                    sb_putc(&b, ' ');
                }
            }
            char *head = row->count ? xasprintf("%s (%d)", row->label, row->count) : xstrdup(row->label);
            sb_fg(&b, "dim", head);
            free(head);
            char *l = sb_detach(&b);
            painted_t p = {tui_truncate_to_width(l, content, ""), false, true};
            free(l);
            vec_push(&painted, p);
            continue;
        }
        const mention_item_t *it = s->items.v[row->item];
        bool is_sel = row->item == selected;
        const char *gt = it->glyph ? it->glyph : it->dot ? "\xe2\x97\x8f" : "\xc2\xb7";
        char *gplain = tui_strip_ansi(gt);
        const char *gs = !it->glyph ? (it->dot ? it->dot : "muted") : it->dot ? it->dot : it->tone ? it->tone : CAT_COLOR[it->category];
        const char *label = it->plabel ? it->plabel : "";
        const char *detail = it->pdetail ? it->pdetail : "";
        size_t nc;
        mention_tag_t *chips = row_chips(it, is_sel, effort, &nc);
        mention_tags_t tags = {0};
        tags_of(it, detail, chips, nc, &tags);
        const char *rest = is_sel ? "accent" : "muted";
        char *gpad = spaces(MAX(1, wglyph - tui_visible_width(gplain) + 1));
        char *ls = tui_truncate_to_width(label, label_col, "\xe2\x80\xa6");
        bool right_cols = detail_col > 0 || tags_col > 0 || fmeta || fright;
        sb_t cell = SB_INIT;
        sb_append(&cell, ls);
        if (right_cols) {
            char *p = spaces(MAX(0, label_span - tui_visible_width(ls)));
            sb_append(&cell, p);
            free(p);
        }
        strvec_t trail = {0};
        if (detail_col > 0) {
            char *d = tui_truncate_to_width(detail, detail_col, "\xe2\x80\xa6");
            char *df = fg(rest, d), *p = spaces(MAX(0, detail_col - tui_visible_width(d)));
            strvec_push_own(&trail, xasprintf("%s%s", df, p));
            free(d), free(df), free(p);
        }
        if (tags_col > 0) {
            sb_t tb = SB_INIT;
            for (size_t i = 0; i < tags.n; i++) {
                if (i) sb_putc(&tb, ' ');
                char *st = mention_style(tags.v[i].style, tags.v[i].text);
                sb_append(&tb, st);
                free(st);
            }
            char *tj = sb_detach(&tb);
            char *t = tui_truncate_to_width(tj, tags_col, "\xe2\x80\xa6");
            char *p = spaces(MAX(0, tags_col - tui_visible_width(t)));
            strvec_push_own(&trail, xasprintf("%s%s", t, p));
            free(tj), free(t), free(p);
        }
        for (int k = 0; k < 2; k++) {
            int w = k == 0 ? fmeta : fright;
            if (!w) continue;
            const char *val = k == 0 ? it->fact_meta : it->fact_right;
            char *f = tui_truncate_to_width(val ? val : "", w, "");
            char *p = spaces(MAX(0, w - tui_visible_width(f))), *ff = fg(rest, f);
            strvec_push_own(&trail, xasprintf("%s%s", p, ff));
            free(f), free(p), free(ff);
        }
        char *tail = xstrdup("");
        if (trail.n) {
            char *j = strvec_join(&trail, "  ");
            char *t = xasprintf("  %s", j);
            size_t tl = strlen(t); /* trimEnd: blanks after the last escape sequence */
            while (tl && t[tl - 1] == ' ') t[--tl] = 0;
            free(tail);
            tail = t;
            free(j);
        }
        strvec_free(&trail);
        char *lc = sb_detach(&cell);
        sb_t b = SB_INIT;
        if (is_sel) sb_fg(&b, "accent", marker);
        else sb_append(&b, blank);
        char *gst = mention_style(gs, gplain);
        sb_append(&b, gst);
        free(gst);
        sb_append(&b, gpad);
        if (is_sel) sb_fg(&b, "accent", lc);
        else sb_append(&b, lc);
        sb_append(&b, tail);
        char *l = sb_detach(&b);
        painted_t p = {tui_truncate_to_width(l, content, ""), is_sel, false};
        vec_push(&painted, p);
        free(l), free(lc), free(tail), free(ls), free(gpad), free(gplain);
        vec_free(&tags);
        free(chips);
    }
    int total = (int)painted.n, sel_idx = 0;
    for (int i = 0; i < total; i++)
        if (painted.v[i].selected) sel_idx = i;
    int start = 0;
    if (total > budget) {
        start = MAX(0, MIN(sel_idx - budget / 2, total - budget));
        if (start > 0 && painted.v[start - 1].header && sel_idx == start) start--;
    }
    int len = MIN(budget, total - start);
    bool bar = total > budget;
    int thumb = bar ? MAX(1, budget * budget / total) : 0;
    int at = bar ? (int)lround((double)start / MAX(1, total - budget) * (len - thumb)) : 0;
    for (int i = 0; i < len; i++) {
        const char *line = painted.v[start + i].line;
        if (!bar) strvec_push(out, line);
        else {
            char *pad = spaces(MAX(0, content - tui_visible_width(line)));
            char *bs = fg(i >= at && i < at + thumb ? "accent" : "muted", i >= at && i < at + thumb ? "\xe2\x96\x88" : "\xe2\x94\x82");
            strvec_push_own(out, xasprintf("%s%s%s", line, pad, bs));
            free(pad), free(bs);
        }
    }
    for (size_t i = 0; i < painted.n; i++) free(painted.v[i].line);
    vec_free(&painted);
    if (show_level) { /* renderLevelFooter */
        const char *active = effort ? effort : sel_it->effort_selected ? sel_it->effort_selected : "auto";
        sb_t b = SB_INIT;
        sb_append(&b, "  ");
        sb_fg(&b, "muted", "Thinking:");
        sb_putc(&b, ' ');
        for (size_t i = 0; i <= sel_it->efforts.n; i++) {
            const char *id = i == 0 ? "auto" : sel_it->efforts.v[i - 1];
            const char *lab = i == 0 ? "default" : id;
            if (i) sb_putc(&b, ' ');
            if (!strcmp(id, active)) {
                char *t = xasprintf("[%s]", lab);
                sb_fg(&b, "accent", t);
                free(t);
            } else
                sb_fg(&b, "muted", lab);
        }
        sb_append(&b, "  ");
        sb_fg(&b, "dim", "\xe2\x87\xa7\xe2\x86\x90/\xe2\x86\x92");
        char *l = sb_detach(&b);
        strvec_push_own(out, tui_truncate_to_width(l, width, ""));
        free(l);
    }
    free(marker), free(blank);
}

/* ---------- files source (sources/files.ts) ---------- */

#define DIR_CACHE_TTL_MS 2000
#define DIR_CACHE_MAX 100
#define MAX_FILE_ITEMS 25
#define MAX_DIR_ITEMS 1000
#define FUZZY_POOL_MAX 120

typedef struct {
    char *name;
    bool dir;
} fent_t;
typedef VEC(fent_t) fents_t;

typedef struct {
    char *key;
    fents_t entries;
    int64_t at;
} dircache_t;

typedef struct {
    char *key;
    bool dir;
    int64_t at;
} topdir_t;

typedef struct {
    const char *(*cwd)(void *ud);
    strvec_t (*dirty)(void *ud);
    strvec_t (*recent)(void *ud);
    void *ud;
    VEC(dircache_t) dirs;  /* oldest first */
    VEC(topdir_t) tops;
    strvec_t pool_paths;   /* the rolling fuzzy pool, oldest first */
    mention_bools_t pool_dirs;
} files_src_t;

static const char *files_base(files_src_t *f) {
    const char *c = f->cwd ? f->cwd(f->ud) : NULL;
    return c && *c ? c : ".";
}

static void fents_free(fents_t *e) {
    for (size_t i = 0; i < e->n; i++) free(e->v[i].name);
    vec_free(e);
}

/* localeCompare-ish: case-insensitive, lowercase first on ties */
static int name_cmp(const char *a, const char *b) {
    int c = strcasecmp(a, b);
    return c ? c : -strcmp(a, b);
}

static int fent_cmp(const void *x, const void *y) {
    const fent_t *a = x, *b = y;
    if (a->dir != b->dir) return a->dir ? -1 : 1;
    return name_cmp(a->name, b->name);
}

static char *expand_home_path(const char *p) {
    const char *home = home_dir();
    if (!strcmp(p, "~")) return xstrdup(home ? home : "~");
    if (strncmp(p, "~/", 2) || !home) return xstrdup(p);
    char *j = path_join(home, p + 2);
    if (str_ends(p, "/") && !str_ends(j, "/")) {
        char *t = xasprintf("%s/", j);
        free(j);
        return t;
    }
    return j;
}

static bool abs_path(const char *p) {
    return p[0] == '/' || (isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\'));
}

/* #readDirCached */
static const fents_t *read_dir_cached(files_src_t *f, const char *dir) {
    int64_t now = mono_ms();
    for (size_t i = 0; i < f->dirs.n; i++)
        if (!strcmp(f->dirs.v[i].key, dir)) {
            if (now - f->dirs.v[i].at < DIR_CACHE_TTL_MS) return &f->dirs.v[i].entries;
            free(f->dirs.v[i].key);
            fents_free(&f->dirs.v[i].entries);
            memmove(&f->dirs.v[i], &f->dirs.v[i + 1], (f->dirs.n - i - 1) * sizeof *f->dirs.v);
            f->dirs.n--;
            break;
        }
    dirlist_t dl = {0};
    fents_t ents = {0};
    if (fs_list_dir(dir, &dl) == 0) {
        for (size_t i = 0; i < dl.n; i++) {
            dirent_info_t *e = &dl.v[i];
            if (!strcmp(e->name, ".git") || tui_os_junk_name(e->name)) continue;
            bool isdir = e->is_dir;
            if (e->is_link) {
                char *full = path_join(dir, e->name);
                struct stat st;
                bool ok = stat(full, &st) == 0;
                free(full);
                if (!ok) continue;
                isdir = S_ISDIR(st.st_mode);
            }
            fent_t fe = {xstrdup(e->name), isdir};
            vec_push(&ents, fe);
        }
        xqsort(ents.v, ents.n, sizeof *ents.v, fent_cmp);
    } else {
        dirlist_free(&dl);
        static const fents_t empty = {0};
        return &empty;
    }
    dirlist_free(&dl);
    dircache_t c = {xstrdup(dir), ents, now};
    vec_push(&f->dirs, c);
    if (f->dirs.n > DIR_CACHE_MAX) {
        free(f->dirs.v[0].key);
        fents_free(&f->dirs.v[0].entries);
        memmove(&f->dirs.v[0], &f->dirs.v[1], (f->dirs.n - 1) * sizeof *f->dirs.v);
        f->dirs.n--;
    }
    return &f->dirs.v[f->dirs.n - 1].entries;
}

/* the cached entries of `dir` while fresh, else NULL */
static const fents_t *cached_dir(files_src_t *f, const char *dir) {
    int64_t now = mono_ms();
    for (size_t i = 0; i < f->dirs.n; i++)
        if (!strcmp(f->dirs.v[i].key, dir)) return now - f->dirs.v[i].at < DIR_CACHE_TTL_MS ? &f->dirs.v[i].entries : NULL;
    return NULL;
}

bool mention_files_known_dir(void *src, const char *head) {
    files_src_t *f = ((mention_source_t *)src)->ud;
    if (!head || !*head) return false;
    const char *base = files_base(f);
    const fents_t *c = cached_dir(f, base);
    if (c) {
        for (size_t i = 0; i < c->n; i++)
            if (c->v[i].dir && !strcasecmp(c->v[i].name, head)) return true;
        return false;
    }
    char *key = xasprintf("%s%c%s", base, 1, head);
    int64_t now = mono_ms();
    for (size_t i = 0; i < f->tops.n; i++)
        if (!strcmp(f->tops.v[i].key, key) && now - f->tops.v[i].at < DIR_CACHE_TTL_MS) {
            free(key);
            return f->tops.v[i].dir;
        }
    char *p = path_join(base, head);
    struct stat st;
    bool dir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
    free(p);
    topdir_t t = {key, dir, now};
    vec_push(&f->tops, t);
    if (f->tops.n > DIR_CACHE_MAX) {
        free(f->tops.v[0].key);
        memmove(&f->tops.v[0], &f->tops.v[1], (f->tops.n - 1) * sizeof *f->tops.v);
        f->tops.n--;
    }
    return dir;
}

/* #isOutsideCwd */
static bool outside_cwd(files_src_t *f, const char *raw) {
    if (!*raw) return false;
    const char *base = files_base(f);
    char *target = raw[0] == '~' ? expand_home_path(raw) : abs_path(raw) ? xstrdup(raw) : path_join(base, raw);
    char *nt = path_normalize(target), *nb = path_normalize(base);
    size_t bl = strlen(nb);
    bool inside = !strcmp(nt, nb) || (!strncmp(nt, nb, bl) && (nt[bl] == '/' || (bl && nb[bl - 1] == '/')));
    free(target), free(nt), free(nb);
    return !inside;
}

static int classify_file(const char *query, const char *display, const char *base_name) {
    char *t = trim_dup(query);
    if (!*t) {
        free(t);
        return MTIER_MEDIUM;
    }
    char *q = lower_dup(t), *name = lower_dup(base_name), *full = lower_dup(display);
    free(t);
    const char *dot = strrchr(name, '.');
    char *stem = dot ? xstrndup(name, (size_t)(dot - name)) : xstrdup(name);
    int tier;
    char *dash = xasprintf("-%s", q), *us = xasprintf("_%s", q), *dt = xasprintf(".%s", q);
    if (!strcmp(name, q) || !strcmp(stem, q) || !strcmp(full, q)) tier = MTIER_EXACT;
    else if (str_starts(name, q) || str_starts(full, q) || strstr(name, dash) || strstr(name, us) || strstr(name, dt))
        tier = MTIER_STRONG;
    else if (strstr(name, q) || strstr(full, q)) tier = MTIER_MEDIUM;
    else tier = MTIER_WEAK;
    free(dash), free(us), free(dt), free(q), free(name), free(full), free(stem);
    return tier;
}

/* path.posix.basename / dirname */
static char *posix_base(const char *p) {
    const char *s = strrchr(p, '/');
    return xstrdup(s ? s + 1 : p);
}

static char *posix_dir(const char *p) {
    const char *s = strrchr(p, '/');
    if (!s) return xstrdup(".");
    if (s == p) return xstrdup("/");
    return xstrndup(p, (size_t)(s - p));
}

static mention_item_t *file_item(const char *display, bool dir, bool quoted, int tier, bool dirty, bool recent,
                                 const char *line_suffix) {
    char *clean = xstrdup(display);
    size_t cl = strlen(clean);
    if (cl > 1 && clean[cl - 1] == '/') clean[--cl] = 0;
    char *base = posix_base(clean);
    if (!*base) {
        free(base);
        base = xstrdup(clean);
    }
    char *parent = posix_dir(clean);
    char *completion = dir ? xasprintf("%s/", clean) : xstrdup(clean);
    char *with = !dir && line_suffix ? xasprintf("%s%s", completion, line_suffix) : xstrdup(completion);
    bool quotes = quoted || strchr(with, ' ');
    char *insert = !quotes ? xasprintf("@%s", with) : dir ? xasprintf("@\"%s", with) : xasprintf("@\"%s\"", with);
    mention_item_t *it = mention_item_new(MCAT_FILES, tier);
    it->value = xstrdup(insert);
    it->insert = insert;
    it->append_space = !dir;
    it->is_dir = dir;
    it->label = xasprintf("%s%s%s", base, dir ? "/" : "", !dir && line_suffix ? line_suffix : "");
    it->description = xstrdup(clean);
    it->state = dirty ? xstrdup("dirty") : recent ? xstrdup("recent") : NULL;
    it->glyph = xstrdup(tui_sym(dir ? "mention.folder" : "mention.file"));
    it->id = xasprintf("file:%s", completion);
    it->icon = dir ? "folder" : "file";
    it->mono = true;
    it->plabel = xstrdup(it->label);
    it->pdetail = xstrdup(!strcmp(parent, ".") ? "" : parent);
    if (dirty) it->dot = xstrdup("warning");
    if (dirty) it->fact_right = xstrdup("dirty");
    else if (recent) it->fact_right = xstrdup("recent");
    else if (dir) it->fact_right = xstrdup("dir");
    free(clean), free(base), free(parent), free(completion), free(with);
    return it;
}

typedef struct {
    char *search_dir, *search_prefix, *display_dir;
} dirtarget_t;

static void dirtarget_free(dirtarget_t *t) { free(t->search_dir), free(t->search_prefix), free(t->display_dir); }

static char *join_base(const char *base, const char *p) {
    return p[0] == '~' || abs_path(p) ? xstrdup(p) : path_join(base, p);
}

/* #resolveDirListingTarget */
static dirtarget_t dir_target(files_src_t *f, const char *raw) {
    const char *base = files_base(f);
    char *norm = xstrdup(raw);
    for (char *p = norm; *p; p++)
        if (*p == '\\') *p = '/';
    char *exp = norm[0] == '~' ? expand_home_path(norm) : xstrdup(norm);
    dirtarget_t t;
    bool root = !*norm || !strcmp(norm, "./") || !strcmp(norm, "../") || !strcmp(norm, "~") || !strcmp(norm, "~/") ||
                !strcmp(norm, "/");
    if (root || str_ends(norm, "/")) {
        t.search_dir = exp[0] == '~' || abs_path(exp) ? xstrdup(exp) : *exp ? path_join(base, exp) : xstrdup(base);
        t.search_prefix = xstrdup("");
        t.display_dir = xstrdup(!strcmp(norm, "~") ? "~/" : norm);
    } else {
        const char *slash = strrchr(norm, '/');
        if (!slash) {
            t.search_dir = xstrdup(base);
            t.search_prefix = xstrdup(norm);
            t.display_dir = xstrdup("");
        } else {
            t.display_dir = xstrndup(norm, (size_t)(slash - norm) + 1);
            t.search_prefix = xstrdup(slash + 1);
            const char *es = strrchr(exp, '/');
            char *ed = xstrndup(exp, es ? (size_t)(es - exp) + 1 : 0);
            t.search_dir = join_base(base, ed);
            free(ed);
        }
    }
    free(norm), free(exp);
    return t;
}

static void items_from_entries(const fents_t *ents, const dirtarget_t *t, const mention_query_t *q,
                               const strvec_t *dirty, const strvec_t *recent, mention_items_t *out) {
    char *lp = lower_dup(t->search_prefix);
    const char *tq = *t->search_prefix ? t->search_prefix : q->query;
    size_t added = 0;
    for (size_t i = 0; i < ents->n && added < MAX_DIR_ITEMS; i++) {
        char *ln = lower_dup(ents->v[i].name);
        bool ok = !*lp || str_starts(ln, lp);
        free(ln);
        if (!ok) continue;
        char *display = xasprintf("%s%s", t->display_dir, ents->v[i].name);
        vec_push(out, file_item(display, ents->v[i].dir, q->quoted, classify_file(tq, display, ents->v[i].name),
                                strvec_contains(dirty, display), strvec_contains(recent, display), q->line_suffix));
        added++;
        free(display);
    }
    free(lp);
}

static bool items_has(const mention_items_t *v, const char *id) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i]->id, id)) return true;
    return false;
}

/* stable sort by tier (and the dirty/recent boost when `boost`) */
static void sort_items(mention_items_t *v, bool boost) {
    for (size_t a = 1; a < v->n; a++)
        for (size_t b = a; b > 0; b--) {
            mention_item_t *x = v->v[b - 1], *y = v->v[b];
            int d = x->tier - y->tier;
            if (!d && boost) {
                int bx = str_eq(x->state, "dirty") ? 0 : str_eq(x->state, "recent") ? 1 : 2;
                int by = str_eq(y->state, "dirty") ? 0 : str_eq(y->state, "recent") ? 1 : 2;
                d = bx - by;
            }
            if (d <= 0) break;
            v->v[b - 1] = y, v->v[b] = x;
        }
}

static void files_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    files_src_t *f = s->ud;
    strvec_t dirty = f->dirty ? f->dirty(f->ud) : (strvec_t){0};
    strvec_t recent = f->recent ? f->recent(f->ud) : (strvec_t){0};
    char *trimmed = trim_dup(q->query);
    strvec_t seen = {0};
    mention_items_t items = {0};
    if (!outside_cwd(f, trimmed)) {
        char *lq = lower_dup(trimmed);
        for (size_t k = 0; k < dirty.n + recent.n && items.n < MAX_FILE_ITEMS; k++) {
            const char *rel = k < dirty.n ? dirty.v[k] : recent.v[k - dirty.n];
            char *norm = xstrdup(rel);
            for (char *p = norm; *p; p++)
                if (*p == '\\') *p = '/';
            char *ln = lower_dup(norm);
            bool skip = strvec_contains(&seen, norm) || (*lq && !mention_subseq(lq, ln));
            free(ln);
            if (!skip) {
                strvec_push(&seen, norm);
                char *bn = posix_base(norm);
                vec_push(&items, file_item(norm, false, q->quoted, classify_file(trimmed, norm, bn),
                                           strvec_contains(&dirty, norm), strvec_contains(&recent, norm), q->line_suffix));
                free(bn);
            }
            free(norm);
        }
        free(lq);
    }
    dirtarget_t t = dir_target(f, trimmed);
    const fents_t *cd = cached_dir(f, t.search_dir);
    if (cd) {
        mention_items_t dir_items = {0};
        items_from_entries(cd, &t, q, &dirty, &recent, &dir_items);
        for (size_t i = 0; i < dir_items.n; i++) {
            mention_item_t *it = dir_items.v[i];
            if (strvec_contains(&seen, it->id) || items.n >= MAX_DIR_ITEMS) {
                mention_item_unref(it);
                continue;
            }
            strvec_push(&seen, it->id);
            vec_push(&items, it);
        }
        vec_free(&dir_items);
    } else if (!*trimmed)
        read_dir_cached(f, files_base(f)); /* warm the root listing for the next frame */
    if (*trimmed && !outside_cwd(f, trimmed) && f->pool_paths.n && items.n < MAX_FILE_ITEMS) {
        char *lq = lower_dup(trimmed);
        for (size_t i = 0; i < f->pool_paths.n && items.n < MAX_FILE_ITEMS; i++) {
            const char *dp = f->pool_paths.v[i];
            bool dir = f->pool_dirs.v[i];
            char *id = xasprintf("file:%s%s", dp, dir ? "/" : "");
            char *ld = lower_dup(dp);
            bool skip = strvec_contains(&seen, id) || !mention_subseq(lq, ld);
            free(ld);
            if (!skip) {
                strvec_push(&seen, id);
                char *bn = posix_base(dp);
                vec_push(&items, file_item(dp, dir, q->quoted, classify_file(trimmed, dp, bn), strvec_contains(&dirty, dp),
                                           strvec_contains(&recent, dp), q->line_suffix));
                free(bn);
            }
            free(id);
        }
        free(lq);
    }
    sort_items(&items, false);
    out->items = items;
    out->best_tier = mention_best_tier(&items);
    out->total = items.n;
    out->loading = *trimmed || !cd;
    out->available = true;
    dirtarget_free(&t);
    strvec_free(&seen);
    free(trimmed);
    strvec_free(&dirty);
    strvec_free(&recent);
}

static void pool_add(files_src_t *f, const char *path, bool dir) {
    for (size_t i = 0; i < f->pool_paths.n; i++)
        if (!strcmp(f->pool_paths.v[i], path)) {
            free(f->pool_paths.v[i]);
            memmove(&f->pool_paths.v[i], &f->pool_paths.v[i + 1], (f->pool_paths.n - i - 1) * sizeof(char *));
            memmove(&f->pool_dirs.v[i], &f->pool_dirs.v[i + 1], (f->pool_dirs.n - i - 1) * sizeof(bool));
            f->pool_paths.n--, f->pool_dirs.n--;
            break;
        }
    strvec_push(&f->pool_paths, path);
    vec_push(&f->pool_dirs, dir);
    if (f->pool_paths.n > FUZZY_POOL_MAX) {
        free(f->pool_paths.v[0]);
        memmove(&f->pool_paths.v[0], &f->pool_paths.v[1], (f->pool_paths.n - 1) * sizeof(char *));
        memmove(&f->pool_dirs.v[0], &f->pool_dirs.v[1], (f->pool_dirs.n - 1) * sizeof(bool));
        f->pool_paths.n--, f->pool_dirs.n--;
    }
}

static bool git_component(const char *p) {
    for (const char *s = p; (s = strstr(s, ".git"));) {
        bool start = s == p || s[-1] == '/', end = s[4] == 0 || s[4] == '/';
        if (start && end) return true;
        s += 4;
    }
    return false;
}

static bool files_async(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    files_src_t *f = s->ud;
    const char *base = files_base(f);
    strvec_t dirty = f->dirty ? f->dirty(f->ud) : (strvec_t){0};
    strvec_t recent = f->recent ? f->recent(f->ud) : (strvec_t){0};
    char *trimmed = trim_dup(q->query);
    dirtarget_t t = dir_target(f, trimmed);
    bool listing = !*trimmed || outside_cwd(f, trimmed);
    static const fents_t none = {0};
    const fents_t *ents = listing || !*t.search_prefix ? read_dir_cached(f, t.search_dir) : &none;
    mention_items_t items = {0};
    if (listing || ents->n) {
        mention_items_t dir_items = {0};
        items_from_entries(ents, &t, q, &dirty, &recent, &dir_items);
        size_t nents = ents->n;
        mention_result_t base_res;
        mention_result_init(&base_res, MCAT_FILES);
        if (!*trimmed) files_sync(s, q, &base_res);
        mention_items_t all = {0};
        for (size_t i = 0; i < base_res.items.n; i++) vec_push(&all, mention_item_ref(base_res.items.v[i]));
        for (size_t i = 0; i < dir_items.n; i++) vec_push(&all, dir_items.v[i]);
        vec_free(&dir_items);
        mention_result_free(&base_res);
        for (size_t i = 0; i < all.n; i++) {
            if (items_has(&items, all.v[i]->id) || items.n >= MAX_DIR_ITEMS) mention_item_unref(all.v[i]);
            else vec_push(&items, all.v[i]);
        }
        vec_free(&all);
        out->items = items;
        out->best_tier = mention_best_tier(&items);
        out->total = MAX(items.n, nents);
    } else {
        char *search = xstrdup(base), *fq = xstrdup(trimmed), *display_base = xstrdup("");
        const char *ls = strrchr(trimmed, '/');
        if (ls && ls > trimmed) {
            char *cb = xstrndup(trimmed, (size_t)(ls - trimmed) + 1);
            char *cd = path_join(base, cb);
            struct stat st;
            if (stat(cd, &st) == 0 && S_ISDIR(st.st_mode)) {
                free(search), free(fq), free(display_base);
                search = cd;
                cd = NULL;
                display_base = cb;
                cb = NULL;
                fq = xstrdup(ls + 1);
            }
            free(cb), free(cd);
        }
        strvec_t paths = {0};
        mention_bools_t dirs = {0};
        tui_ac_fuzzy_find(search, fq, 60, &paths, &dirs);
        char *lf = lower_dup(fq);
        for (size_t i = 0; i < paths.n && items.n < MAX_FILE_ITEMS; i++) {
            char *norm = xstrdup(paths.v[i]);
            size_t nl = strlen(norm);
            if (nl && norm[nl - 1] == '/') norm[--nl] = 0;
            for (char *p = norm; *p; p++)
                if (*p == '\\') *p = '/';
            char *ln = lower_dup(norm);
            bool skip = git_component(norm) || (*lf && !mention_subseq(lf, ln));
            free(ln);
            char *display = xasprintf("%s%s", display_base, norm);
            char *id = xasprintf("file:%s%s", display, dirs.v[i] ? "/" : "");
            if (!skip && !items_has(&items, id)) {
                pool_add(f, display, dirs.v[i]);
                char *bn = posix_base(display);
                vec_push(&items, file_item(display, dirs.v[i], q->quoted, classify_file(trimmed, display, bn),
                                           strvec_contains(&dirty, display), strvec_contains(&recent, display),
                                           q->line_suffix));
                free(bn);
            }
            free(id), free(display), free(norm);
        }
        free(lf);
        if (!items.n) items_from_entries(read_dir_cached(f, t.search_dir), &t, q, &dirty, &recent, &items);
        sort_items(&items, true);
        out->items = items;
        out->best_tier = mention_best_tier(&items);
        out->total = MAX(items.n, paths.n);
        strvec_free(&paths);
        vec_free(&dirs);
        free(search), free(fq), free(display_base);
    }
    out->loading = false;
    out->available = true;
    dirtarget_free(&t);
    free(trimmed);
    strvec_free(&dirty);
    strvec_free(&recent);
    return true;
}

static void files_warm(mention_source_t *s) {
    files_src_t *f = s->ud;
    read_dir_cached(f, files_base(f));
}

static void files_free(mention_source_t *s) {
    files_src_t *f = s->ud;
    for (size_t i = 0; i < f->dirs.n; i++) free(f->dirs.v[i].key), fents_free(&f->dirs.v[i].entries);
    vec_free(&f->dirs);
    for (size_t i = 0; i < f->tops.n; i++) free(f->tops.v[i].key);
    vec_free(&f->tops);
    strvec_free(&f->pool_paths);
    vec_free(&f->pool_dirs);
    free(f);
    free(s);
}

mention_source_t *mention_files_source(const char *(*cwd)(void *ud), strvec_t (*dirty)(void *ud),
                                       strvec_t (*recent)(void *ud), void *ud) {
    files_src_t *f = xcalloc(1, sizeof *f);
    f->cwd = cwd;
    f->dirty = dirty;
    f->recent = recent;
    f->ud = ud;
    mention_source_t *s = xcalloc(1, sizeof *s);
    s->id = MCAT_FILES;
    s->label = "Files";
    s->ud = f;
    s->query_sync = files_sync;
    s->query_async = files_async;
    s->warm = files_warm;
    s->free = files_free;
    return s;
}

/* splitCardTitle: `<icon> <CODE>: <title>` with a 1-8 character non-ASCII icon */
static bool split_card(const char *title, char **icon, char **code, char **rest) {
    const char *sp = strchr(title, ' ');
    if (!sp || sp == title) return false;
    size_t cps = 0;
    for (const char *p = title; p < sp;) {
        uint32_t cp;
        int k = utf8_decode(p, (size_t)(sp - p), &cp);
        if (cp < 0x80 || isspace((unsigned char)*p) || ++cps > 8) return false;
        p += k;
    }
    const char *c = sp + 1, *ce = c;
    while (*ce && ((*ce >= 'A' && *ce <= 'Z') || isdigit((unsigned char)*ce))) ce++;
    if (ce == c || ce - c > 6 || ce[0] != ':' || ce[1] != ' ' || !ce[2] || isspace((unsigned char)ce[2])) return false;
    *icon = xstrndup(title, (size_t)(sp - title));
    *code = xstrndup(c, (size_t)(ce - c));
    *rest = xstrdup(ce + 2);
    return true;
}

/* sessionMentionHead: a card title's own icon leads `CODE: title`, else the session glyph leads the title */
void mention_session_head(const char *title, char **glyph, char **label) {
    char *icon, *code, *rest;
    if (split_card(title, &icon, &code, &rest)) {
        *glyph = icon;
        *label = xasprintf("%s: %s", code, rest);
        free(code), free(rest);
    } else {
        *glyph = xstrdup(tui_sym("mention.session"));
        *label = xstrdup(title);
    }
}

/* ---------- chips (mention-chips.ts) ---------- */

bool mention_local_draft(const char *text) {
    if (!text) return false;
    while (is_space(*text)) text++;
    if (text[0] == '!') return true;
    if (text[0] != '$' || text[1] == '{') return false;
    size_t sig = text[1] == '$' ? 2 : 1;
    char next = text[sig];
    return !next || next == ' ' || next == '\t' || next == '\n' || next == '\r';
}

static bool url_delim(char c) { return is_space(c) || strchr("\"'`()<>", c) != NULL; }

static bool all_digits_pos(const char *s) {
    if (!*s || *s < '1' || *s > '9') return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s)) return false;
    return true;
}

static char *pct_decode_dup(const char *s, size_t n, bool *ok) {
    sb_t b = SB_INIT;
    *ok = true;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%') {
            if (i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
                char hex[3] = {s[i + 1], s[i + 2], 0};
                sb_putc(&b, (char)strtol(hex, NULL, 16));
                i += 2;
                continue;
            }
            *ok = false;
        }
        sb_putc(&b, s[i]);
    }
    return sb_detach(&b);
}

/* formatMentionChip: the label, style and fallback label (NULL: none) of a mention URL, false when it draws none */
static bool format_chip(const char *url, const mention_chip_host_t *h, char **label, char **style, char **fallback) {
    *fallback = NULL;
    const char *git = "statusLineGitClean strong";
    if (str_starts(url, "agent://")) {
        const char *rest = url + 8;
        if (!*rest || !strcmp(rest, "all")) return false;
        const char *slash = strchr(rest, '/');
        char *first = slash ? xstrndup(rest, (size_t)(slash - rest)) : xstrdup(rest);
        bool numeric = *first != 0;
        for (const char *p = first; *p; p++)
            if (!isdigit((unsigned char)*p)) numeric = false;
        if (numeric) {
            long pid = strtol(first, NULL, 10);
            const char *sub = slash ? slash + 1 : NULL;
            if (sub && strchr(sub, '/')) {
                free(first);
                return false;
            }
            char *resolved = h && h->peer_label ? h->peer_label(h->ud, pid, sub) : NULL;
            char *base = resolved && *resolved ? xstrdup(resolved)
                         : sub                 ? xasprintf("pid %ld/%s", pid, sub)
                                               : xasprintf("pid %ld", pid);
            const char *glyph = tui_sym("mention.peer");
            *label = xasprintf("%s %s", glyph, base);
            if (resolved && *resolved) *fallback = xasprintf("%s %s #%ld", glyph, base, pid);
            *style = xstrdup("customMessageLabel strong");
            free(base), free(resolved), free(first);
            return true;
        }
        if (slash) {
            free(first);
            return false;
        }
        char *local = h && h->agent_label ? h->agent_label(h->ud, first) : NULL;
        *label = xasprintf("%s %s", tui_sym("mention.agent"), local && *local ? local : first);
        *style = xstrdup("statusLineSubagents strong");
        free(local), free(first);
        return true;
    }
    if (str_starts(url, "session://")) {
        const char *id = url + 10;
        if (!*id || strchr(id, '/')) return false;
        char *title = h && h->session_title ? h->session_title(h->ud, id) : NULL;
        char *flat = NULL;
        if (title) { /* replace(/\s+/g, " ").trim() */
            sb_t b = SB_INIT;
            bool sp = false;
            for (const char *p = title; *p; p++) {
                if (is_space(*p)) sp = b.len > 0;
                else {
                    if (sp) sb_putc(&b, ' ');
                    sp = false;
                    sb_putc(&b, *p);
                }
            }
            flat = sb_detach(&b);
        }
        char *hg, *head;
        char *src = flat && *flat ? xstrdup(flat) : xstrndup(id, 8);
        mention_session_head(src, &hg, &head);
        free(src);
        char *shorter;
        if (utf8_strlen(head) > 32) { /* slice(0, 31) + "…" (UTF-16 units; ASCII titles in practice) */
            size_t bytes = 0, cps = 0;
            while (head[bytes] && cps < 31) {
                uint32_t cp;
                bytes += (size_t)utf8_decode(head + bytes, strlen(head + bytes), &cp);
                cps++;
            }
            shorter = xasprintf("%.*s\xe2\x80\xa6", (int)bytes, head);
        } else
            shorter = xstrdup(head);
        *label = xasprintf("%s %s", hg, shorter);
        if (flat && *flat) *fallback = xasprintf("%s %s (%.6s)", hg, shorter, id);
        *style = xstrdup("customMessageLabel strong");
        free(hg), free(head), free(shorter), free(flat), free(title);
        return true;
    }
    if (!strcmp(url, "git://diff") || str_starts(url, "git://diff/")) {
        const char *target = url + 10;
        if (*target == '/') target++;
        char *l = !*target ? xstrdup("uncommitted")
                  : !strcmp(target, "staged") || !strcmp(target, "unstaged") ? xstrdup(target)
                                                                             : xasprintf("vs %s", target);
        *label = xasprintf("%s %s", tui_sym("mention.diff"), l);
        *style = xstrdup(git);
        free(l);
        return true;
    }
    if (str_starts(url, "mcp://")) {
        const char *uri = url + 6;
        if (!*uri) return false;
        char *u = xstrdup(uri);
        size_t n = strlen(u);
        while (n && u[n - 1] == '/') u[--n] = 0;
        const char *tail = strrchr(u, '/');
        tail = tail ? tail + 1 : u;
        const char *glyph = tui_sym("mention.integration");
        *label = xasprintf("%s %s", glyph, *tail ? tail : uri);
        *fallback = xasprintf("%s %s", glyph, uri);
        *style = xstrdup("syntaxType strong");
        free(u);
        return true;
    }
    if (!strcmp(url, MENTION_MEDIA_URL)) {
        *label = xasprintf("%s %s", tui_sym("icon.camera"), MENTION_MEDIA_LABEL);
        *style = xstrdup("syntaxType strong");
        return true;
    }
    if (str_starts(url, "ssh://")) {
        const char *rest = url + 6;
        const char *slash = strchr(rest, '/');
        size_t hl = slash ? (size_t)(slash - rest) : strlen(rest);
        bool ok;
        char *host = pct_decode_dup(rest, hl, &ok);
        if (!ok) {
            free(host);
            host = xstrndup(rest, hl);
        }
        if (!*host) {
            free(host);
            return false;
        }
        const char *rp = slash ? slash + 1 : "";
        *label = *rp ? xasprintf("%s %s:%s", tui_sym("mention.ssh"), host, rp) : xasprintf("%s %s", tui_sym("mention.ssh"), host);
        *style = xstrdup("mdLink strong");
        free(host);
        return true;
    }
    static const struct {
        const char *pre, *sym;
        bool number;
    } kinds[] = {{"git://branch/", "mention.branch", false}, {"git://commit/", "mention.commit", false},
                 {"git://tag/", "mention.tag", false},       {"pr://", "mention.pr", true},
                 {"issue://", "mention.issue", true}};
    for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++) {
        if (!str_starts(url, kinds[k].pre)) continue;
        const char *v = url + strlen(kinds[k].pre);
        if (!*v) return false;
        if (kinds[k].number && !all_digits_pos(v)) return false;
        if (k == 1) *label = xasprintf("%s %.7s", tui_sym(kinds[k].sym), v);
        else if (kinds[k].number) *label = xasprintf("%s #%s", tui_sym(kinds[k].sym), v);
        else *label = xasprintf("%s %s", tui_sym(kinds[k].sym), v);
        *style = xstrdup(git);
        return true;
    }
    return false;
}

static const char *const CHIP_SCHEMES[] = {"agent://", "session://", "git://", "pr://", "issue://", "mcp://", "ssh://", "help://"};

void mention_chips_free(mention_chips_t *c) {
    for (size_t i = 0; i < c->n; i++) free(c->v[i].label), free(c->v[i].url), free(c->v[i].style);
    vec_free(c);
}

/* trimTokenPunctuation: the end of p[0..n) without trailing prose punctuation and closers; a closer the token itself
 * opened stays (`git://diff/stash@{0}`, `ssh://[::1]`) (omp c94a106bd2) */
static size_t trim_token_punctuation(const char *p, size_t n) {
    size_t end = n;
    while (end > 0 && strchr(".,;:!?)]}\"'`", p[end - 1])) {
        char c = p[end - 1], opener = c == ')' ? '(' : c == ']' ? '[' : c == '}' ? '{' : 0;
        if (opener) {
            int depth = 0;
            for (size_t i = 0; i < end; i++) depth += p[i] == opener ? 1 : p[i] == c ? -1 : 0;
            if (depth >= 0) break;
        }
        end--;
    }
    return end;
}

void mention_url_chips(const char *text, const mention_chip_host_t *host,
                       bool (*taken)(void *ud, const char *label, const char *url), void *tud, mention_chips_t *out) {
    memset(out, 0, sizeof *out);
    if (!text || !strstr(text, "://") || mention_local_draft(text)) return;
    size_t n = strlen(text);
    strvec_t given_labels = {0}, given_urls = {0};
    for (size_t i = 0; i < n;) {
        bool boundary = i == 0 || url_delim(text[i - 1]) || text[i - 1] == '=';
        size_t sl = 0;
        if (boundary)
            for (size_t k = 0; k < sizeof CHIP_SCHEMES / sizeof *CHIP_SCHEMES; k++)
                if (!strncmp(text + i, CHIP_SCHEMES[k], strlen(CHIP_SCHEMES[k]))) sl = strlen(CHIP_SCHEMES[k]);
        if (!sl) {
            i++;
            continue;
        }
        size_t end = i + sl;
        while (end < n && !url_delim(text[end])) end++;
        if (end == i + sl) {
            i++;
            continue;
        }
        size_t core_end = i + trim_token_punctuation(text + i, end - i);
        char *core = xstrndup(text + i, core_end - i);
        char *label = NULL, *style = NULL, *fallback = NULL;
        if (format_chip(core, host, &label, &style, &fallback)) {
            bool ok = true;
            for (int attempt = 0; attempt < 2; attempt++) {
                bool tk = false;
                for (size_t g = 0; g < given_labels.n; g++)
                    if (!strcmp(given_labels.v[g], label) && strcmp(given_urls.v[g], core)) tk = true;
                if (!tk && taken) tk = taken(tud, label, core);
                if (!tk) break;
                if (attempt == 0 && fallback) {
                    free(label);
                    label = fallback;
                    fallback = NULL;
                } else {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                strvec_push(&given_labels, label);
                strvec_push(&given_urls, core);
                mention_chip_t c = {i, core_end, end, label, core, style};
                vec_push(out, c);
                label = style = core = NULL;
            }
        }
        free(label), free(style), free(fallback), free(core);
        i = end;
    }
    strvec_free(&given_labels);
    strvec_free(&given_urls);
}
