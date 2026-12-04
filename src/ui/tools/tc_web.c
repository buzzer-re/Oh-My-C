/* tc_web.c - web_search card (port of omp tools/web-search.ts). */
#include "ui/tools/tc.h"
#include "tui/termcaps.h"

#include <ctype.h>
#include <math.h>
#include <strings.h>

#include "tui/ansi.h"
#include "tui/markdown.h"
#include "text/regex.h"
#include <pthread.h>

static const char *const PROVIDER_LABELS[][2] = {
    {"parallel", "Parallel"},   {"perplexity", "Perplexity"}, {"gemini", "Gemini"},       {"anthropic", "Anthropic"},
    {"codex", "OpenAI Codex"},  {"openai", "OpenAI API"},     {"xai", "xAI"},             {"openrouter", "OpenRouter"},
    {"zai", "Z.AI"},            {"exa", "Exa"},               {"tinyfish", "TinyFish"},   {"jina", "Jina"},
    {"kagi", "Kagi"},           {"tavily", "Tavily"},         {"firecrawl", "Firecrawl"}, {"brave", "Brave"},
    {"deepseek", "DeepSeek"},   {"kimi", "Kimi"},             {"synthetic", "Synthetic"}, {"ollama", "Ollama"},
    {"searxng", "SearXNG"},     {"startpage", "Startpage"},   {"duckduckgo", "DuckDuckGo"}, {"ecosia", "Ecosia"},
    {"google", "Google"},       {"mojeek", "Mojeek"},         {"public", "Public Web"},
};

static const char *provider_label(const char *id) {
    for (size_t i = 0; i < ARRAY_LEN(PROVIDER_LABELS); i++)
        if (str_eq(id, PROVIDER_LABELS[i][0])) return PROVIDER_LABELS[i][1];
    return id ? id : "";
}

char *tc_url_domain(const char *url) {
    const char *p = strstr(url ? url : "", "://");
    if (!p) return xstrdup(url ? url : "");
    p += 3;
    const char *at = p;
    size_t n = strcspn(p, "/?#");
    const char *a = memchr(p, '@', n);
    if (a) {
        at = a + 1;
        n -= (size_t)(at - p);
    }
    char *host = xstrndup(at, n);
    char *colon = host[0] == '[' ? NULL : strrchr(host, ':');
    if (colon) *colon = 0;
    for (char *q = host; *q; q++)
        if (*q >= 'A' && *q <= 'Z') *q = (char)(*q - 'A' + 'a');
    if (str_starts(host, "www.")) memmove(host, host + 4, strlen(host + 4) + 1);
    return host;
}

char *tc_hyperlink(const char *url, const char *text) {
    if (!url || !tui_md_hyperlinks_supported() || !(str_starts(url, "http://") || str_starts(url, "https://") ||
                                                    str_starts(url, "www.")))
        return xstrdup(text);
    return xasprintf("\x1b]8;;%s%s\a%s" TUI_LINK_CLOSE, str_starts(url, "www.") ? "https://" : "", url, text);
}

/* urlHyperlinkAlways: an http(s) link past capability detection, plain only under an explicit `off` policy */
char *tc_url_hyperlink_always(const char *url, const char *text) {
    if (tui_hyperlinks_off() || !url) return xstrdup(text);
    bool www = !strncasecmp(url, "www.", 4);
    if (!www && strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) return xstrdup(text);
    return xasprintf("\x1b]8;;%s%s\a%s" TUI_LINK_CLOSE, www ? "https://" : "", url, text);
}

char *tc_format_age(int64_t secs) {
    if (secs <= 0) return xstrdup("");
    int64_t mins = secs / 60, hours = mins / 60, days = hours / 24, weeks = days / 7, months = days / 30, years = days / 365;
    if (years > 0) return xasprintf("%lldy ago", (long long)years);
    if (months > 0) return xasprintf("%lldmo ago", (long long)months);
    if (weeks > 0) return xasprintf("%lldw ago", (long long)weeks);
    if (days > 0) return xasprintf("%lldd ago", (long long)days);
    if (hours > 0) return xasprintf("%lldh ago", (long long)hours);
    if (mins > 0) return xasprintf("%lldm ago", (long long)mins);
    return xstrdup("just now");
}

/* paintLines: `⚠ Response` + dim tree of the text's lines, blank ones included (6 collapsed), each hang-wrapped */
static void fallback_text(const char *text, bool expanded, int width, strvec_t *out) {
    strvec_t lines = {0};
    if (*text) tc_split_lines(text, &lines);
    size_t shown = expanded ? lines.n : MIN(lines.n, 6);
    size_t remaining = lines.n - shown;
    char *icon = tc_status_icon(TC_ST_WARNING, -1);
    char *resp = tc_fg(TUI_TC_DIM, "Response");
    char *hint = !expanded && remaining > 0 ? tc_expand_hint() : xstrdup("");
    char *head = xasprintf("%s %s%s", icon, resp, hint);
    tc_push_wrapped(out, head, width);
    free(head);
    /* each line hangs under its text beside the tree's trunk (omp fa91f73125) */
    char *vert = tc_fg(TUI_TC_DIM, tc_sym("tree.vertical"));
    char *trunk = xasprintf(" %s  ", vert);
    free(vert);
#define WEB_ITEM(last, text)                                                                                           \
    do {                                                                                                               \
        char *br_ = tc_fg(TUI_TC_DIM, tc_sym((last) ? "tree.last" : "tree.branch"));                                  \
        char *pre_ = xasprintf(" %s ", br_);                                                                           \
        tc_wrap_prefixed(pre_, (last) ? "    " : trunk, (text), width, out);                                           \
        free(pre_);                                                                                                    \
        free(br_);                                                                                                     \
    } while (0)
    if (!shown) {
        char *m = tc_fg(TUI_TC_MUTED, "No response data");
        WEB_ITEM(true, m);
        free(m);
    }
    for (size_t i = 0; i < shown; i++) {
        bool last = i + 1 == shown && remaining == 0;
        char *te = tc_trim_end(lines.v[i]);
        char *clip = tc_replace_tabs(te);
        char *l = tc_fg(TUI_TC_DIM, clip);
        WEB_ITEM(last, l);
        free(l);
        free(clip);
        free(te);
    }
    if (!expanded && remaining > 0) {
        char *mi = xasprintf("\xe2\x80\xa6 %zu more lines", remaining);
        char *m = tc_fg(TUI_TC_MUTED, mi);
        WEB_ITEM(true, m);
        free(m);
        free(mi);
    }
#undef WEB_ITEM
    free(trunk);
    free(hint);
    free(resp);
    free(icon);
    strvec_free(&lines);
}

/* most excerpt lines under a source when the provider returned no synthesized answer (PREVIEW_LIMITS.COLLAPSED_LINES) */
#define WS_EXCERPT_LINES 3

static rx_t *g_ws_letnum;
static pthread_once_t g_ws_letnum_once = PTHREAD_ONCE_INIT;
static void ws_letnum_init(void) { g_ws_letnum = rx_compile("[\\p{L}\\p{N}]", 0, NULL); }

/* excerptLines: control characters and tabs removed, whitespace runs collapsed, lines without a letter or digit
 * dropped, capped at WS_EXCERPT_LINES */
static void ws_excerpt_lines(const char *snippet, strvec_t *out) {
    if (!snippet) return;
    pthread_once(&g_ws_letnum_once, ws_letnum_init);
    strvec_t raw = {0};
    tc_split_lines(snippet, &raw);
    for (size_t i = 0; i < raw.n && out->n < WS_EXCERPT_LINES; i++) {
        size_t rl = strlen(raw.v[i]);
        if (rl && raw.v[i][rl - 1] == '\r') raw.v[i][rl - 1] = 0; /* split(/\r?\n/) */
        char *san = tc_sanitize_line(raw.v[i]);
        sb_t b = SB_INIT;
        bool sp = false;
        for (const char *p = san; *p; p++) {
            if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\v' || *p == '\f' || *p == '\r') sp = true;
            else {
                if (sp && b.len) sb_putc(&b, ' ');
                sp = false;
                sb_putc(&b, *p);
            }
        }
        free(san);
        if (g_ws_letnum && b.len && rx_matches(g_ws_letnum, sb_cstr(&b))) strvec_push_own(out, sb_detach(&b));
        else sb_free(&b);
    }
    strvec_free(&raw);
}

static void ws_result(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *d = c->details;
    const char *err = json_get_str(d, "error");
    const json_t *resp = json_get_obj(d, "response");
    if (err) {
        const char *pv = json_get_str(resp, "provider");
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = "Web Search", .title_slot = -1,
                               .description = pv && !str_eq(pv, "none") ? provider_label(pv) : NULL};
        char *h = tc_status_line(&sl);
        char *t = tc_replace_tabs(err);
        char *e = xasprintf("Error: %s", t);
        tc_section_t sec = {0};
        strvec_push_own(&sec.lines, tc_fg(TUI_TC_ERROR, e));
        tc_block_t blk = {.header = h, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = width,
                          .pad_left = -1, .pad_right = -1, .border_slot = -1};
        tc_output_block(&blk, out);
        strvec_free(&sec.lines);
        free(e);
        free(t);
        free(h);
        return;
    }
    char *raw0 = tc_text_of(c->content);
    char *raw = str_trim(raw0);
    free(raw0);
    if (!resp) {
        fallback_text(raw, c->expanded, width, out);
        free(raw);
        return;
    }
    const json_t *sources = json_get_arr(resp, "sources");
    size_t nsrc = json_len(sources);
    const char *provider = json_get_str(resp, "provider");
    const char *answer = json_get_str(resp, "answer");
    char *ans = answer ? str_trim(answer) : xstrdup("");
    const char *plabel = provider && !str_eq(provider, "none") ? provider_label(provider) : "None";
    const char *q = json_get_str(c->args, "query");
    if (!q || !*q) {
        const json_t *sq = json_get_arr(resp, "searchQueries");
        json_t *e;
        q = NULL;
        json_arr_foreach(sq, i, e) if (!q && json_is_str(e)) q = json_sv(e);
    }
    char *qprev = q && *q ? tui_truncate_to_width(q, 80, NULL) : NULL;
    char *cnt = tc_format_count("source", (int64_t)nsrc);
    const char *meta[] = {cnt};
    char *ov = nsrc ? tc_styled_sym("tool.webSearch", TUI_TC_ACCENT) : NULL;
    tc_status_line_t sl = {.icon = TC_ST_WARNING, .icon_override = ov, .spinner = -1, .title = "Web Search", .title_slot = -1,
                           .description = plabel, .meta = meta, .nmeta = 1};
    char *header = tc_status_line(&sl);

    const char *auth = json_get_str(resp, "authMode");
    const char *auth_short = str_eq(auth, "oauth") ? "OAuth" : str_eq(auth, "api_key") ? "API" : auth;
    sb_t pi = SB_INIT;
    if (json_get_str(resp, "model")) sb_appendf(&pi, "%s @ %s", json_get_str(resp, "model"), plabel);
    else sb_append(&pi, plabel);
    if (auth_short && *auth_short) sb_appendf(&pi, " (%s)", auth_short);

    int cw = tc_block_content_width(width, -1, -1);
    tc_section_t secs[4] = {0};
    char *labels[3] = {tc_fg(TUI_TC_TOOL_TITLE, "Answer"), tc_fg(TUI_TC_TOOL_TITLE, "Sources"), tc_fg(TUI_TC_TOOL_TITLE, "Metadata")};
    size_t ns = 0;
    if (qprev) {
        char *a = tc_fg(TUI_TC_MUTED, "Query:"), *b = tc_fg(TUI_TC_TEXT, qprev);
        strvec_push_own(&secs[ns].lines, xasprintf("%s %s", a, b));
        free(a);
        free(b);
        ns++;
    }
    /* answer: without a synthesized answer the result text is the model-facing numbered listing of these same
     * sources, so each source shows its excerpt instead (omp e42b1f9e89) */
    bool excerpts = !*ans;
    if (!(excerpts && nsrc > 0)) {
        secs[ns].label = labels[0];
        if (excerpts) {
            strvec_t fb = {0}, all = {0};
            tc_split_lines(raw, &all);
            for (size_t i = 0; i < all.n; i++) {
                size_t rl = strlen(all.v[i]);
                if (rl && all.v[i][rl - 1] == '\r') all.v[i][rl - 1] = 0;
                char *l = tc_sanitize_line(all.v[i]);
                char *t = str_trim(l);
                if (*t) strvec_push_own(&fb, l);
                else free(l);
                free(t);
            }
            size_t shown = c->expanded ? fb.n : MIN(fb.n, 3); /* PREVIEW_LIMITS.OUTPUT_COLLAPSED */
            for (size_t i = 0; i < shown; i++) {
                char *tr = tui_truncate_to_width(fb.v[i], cw, NULL);
                strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_DIM, tr));
                free(tr);
            }
            if (shown < fb.n) {
                char *m = tc_more_items((int64_t)(fb.n - shown), "line");
                strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_MUTED, m));
                free(m);
            }
            strvec_free(&fb);
            strvec_free(&all);
        } else {
            tui_md_opts_t mo;
            tui_md_opts_default(&mo);
            tui_md_render(ans, cw, &mo, &secs[ns].lines);
        }
        if (!secs[ns].lines.n) strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_MUTED, "No answer text returned"));
        ns++;
    }
    /* sources */
    secs[ns].label = labels[1];
    {
        strvec_t items = {0};
        json_t *src;
        json_arr_foreach(sources, i, src) {
            const char *t = json_get_str(src, "title"), *url = json_get_str(src, "url");
            char *tt = t ? str_trim(t) : xstrdup(""), *ut = url ? str_trim(url) : xstrdup("");
            const char *title = *tt ? t : *ut ? url : "Untitled";
            char *domain = url && *url ? tc_url_domain(url) : xstrdup("");
            /* formatAge: none while fresh (under a minute), then the published date stands in */
            int64_t asecs = json_get_int(src, "ageSeconds", 0);
            char *age = asecs >= 60 ? tc_format_age(asecs) : xstrdup("");
            if (!*age && json_get_str(src, "publishedDate")) {
                free(age);
                age = xstrdup(json_get_str(src, "publishedDate"));
            }
            sb_t ms = SB_INIT;
            if (*domain) {
                char *dd = xasprintf("(%s)", domain);
                char *x = tc_fg(TUI_TC_DIM, dd);
                sb_appendf(&ms, " %s", x);
                free(x);
                free(dd);
            }
            if (*age) {
                if (ms.len) {
                    char *sep = tc_fg(TUI_TC_DIM, " \xc2\xb7 "); /* a literal ` · ` in every preset */
                    sb_append(&ms, sep);
                    free(sep);
                } else sb_putc(&ms, ' ');
                char *x = tc_fg(TUI_TC_MUTED, age);
                sb_append(&ms, x);
                free(x);
            }
            int line_budget = MAX(24, width - 6);
            int title_budget = MAX(12, line_budget - tui_visible_width(sb_cstr(&ms)));
            char *tr = tui_truncate_to_width(title, title_budget, NULL);
            char *ta = tc_fg(TUI_TC_ACCENT, tr);
            char *linked = url && *url ? tc_hyperlink(url, ta) : xstrdup(ta);
            sb_t item = SB_INIT;
            sb_appendf(&item, "%s%s", linked, sb_cstr(&ms));
            if (excerpts) {
                strvec_t ex = {0};
                ws_excerpt_lines(json_get_str(src, "snippet"), &ex);
                size_t exn = c->expanded ? ex.n : MIN(ex.n, 1);
                for (size_t k = 0; k < exn; k++) {
                    char *et = tui_truncate_to_width(ex.v[k], line_budget, NULL);
                    char *ef = tc_fg(TUI_TC_DIM, et);
                    sb_appendf(&item, "\n%s", ef);
                    free(ef);
                    free(et);
                }
                strvec_free(&ex);
            }
            strvec_push_own(&items, sb_detach(&item));
            free(linked);
            free(ta);
            free(tr);
            sb_free(&ms);
            free(age);
            free(domain);
            free(tt);
            free(ut);
        }
        if (items.n) tc_tree_list(&items, c->expanded, 8, "source", &secs[ns].lines);
        else strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_MUTED, "No sources returned"));
        strvec_free(&items);
    }
    ns++;
    /* metadata */
    secs[ns].label = labels[2];
    {
        char *a = tc_fg(TUI_TC_MUTED, "Provider:"), *b = tc_fg(TUI_TC_TEXT, sb_cstr(&pi));
        strvec_push_own(&secs[ns].lines, xasprintf("%s %s", a, b));
        free(a);
        free(b);
        const json_t *u = json_get_obj(resp, "usage");
        if (u) {
            strvec_t parts = {0};
            static const char *const UK[][2] = {{"inputTokens", "in"}, {"outputTokens", "out"}, {"totalTokens", "total"},
                                                {"searchRequests", "search"}};
            for (size_t k = 0; k < 4; k++)
                if (json_get(u, UK[k][0])) {
                    char *nv = json_dump(json_get(u, UK[k][0]), 0);
                    strvec_push_own(&parts, xasprintf("%s %s", UK[k][1], nv));
                    free(nv);
                }
            if (parts.n) {
                char *j = strvec_join(&parts, " \xc2\xb7 ");
                char *ua = tc_fg(TUI_TC_MUTED, "Usage:"), *ub = tc_fg(TUI_TC_TEXT, j);
                strvec_push_own(&secs[ns].lines, xasprintf("%s %s", ua, ub));
                free(ua);
                free(ub);
                free(j);
            }
            strvec_free(&parts);
        }
    }
    ns++;
    tc_block_t blk = {.header = header, .state = nsrc ? TC_STATE_SUCCESS : TC_STATE_WARNING, .sections = secs, .nsections = ns,
                      .width = width, .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, out);
    for (size_t i = 0; i < ns; i++) strvec_free(&secs[i].lines);
    for (int i = 0; i < 3; i++) free(labels[i]);
    sb_free(&pi);
    free(header);
    free(ov);
    free(cnt);
    free(qprev);
    free(ans);
    free(raw);
}

/* ---------- github (ui/tools/github.tsx githubPresenter + ui/styles/tools/github.ts paintGithub) ---------- */

/* forgeOpTitle("GitHub", op): a known title, else the op's `_` words capitalized (pr/prs/ci kept as acronyms) */
static char *gh_title(const char *op) {
    if (!op || !*op) return xstrdup("GitHub");
    static const char *const T[][2] = {{"pr_view", ""},           {"repo_view", "Repo"},     {"issue_view", "Issue"},
                                       {"pr_push", "PR Push"},    {"pr_diff", "PR Diff"},    {"pr_checkout", "PR Checkout"},
                                       {"run_watch", "Run Watch"}};
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (str_eq(op, T[i][0])) return *T[i][1] ? xasprintf("GitHub %s", T[i][1]) : xstrdup("GitHub");
    sb_t b = SB_INIT;
    strvec_t words = str_split(op, "_");
    for (size_t i = 0; i < words.n; i++) {
        if (i) sb_putc(&b, ' ');
        const char *w = words.v[i];
        if (str_eq(w, "pr")) sb_append(&b, "PR");
        else if (str_eq(w, "prs")) sb_append(&b, "PRs");
        else if (str_eq(w, "ci")) sb_append(&b, "CI");
        else if (*w) {
            sb_putc(&b, (char)toupper((unsigned char)*w));
            sb_append(&b, w + 1);
        }
    }
    strvec_free(&words);
    char *r = b.len ? xasprintf("GitHub %s", sb_cstr(&b)) : xstrdup("GitHub");
    sb_free(&b);
    return r;
}

/* String(value) of an arg (NULL when absent, null or empty) */
static char *gh_arg(const json_t *v) {
    if (!v || json_is_null(v)) return NULL;
    char *r = json_is_str(v) ? xstrdup(json_sv(v)) : json_dump_js(v);
    if (!*r) {
        free(r);
        return NULL;
    }
    return r;
}

/* callSubject joined ` · `: a watch's `#run` / branch / `current HEAD`, else the query and the repo (NULL: none) */
static char *gh_subject(const json_t *a, bool watch) {
    if (watch) {
        char *run = gh_arg(json_get(a, "run"));
        if (run) {
            char *r = xasprintf("#%s", run);
            free(run);
            return r;
        }
        char *br = gh_arg(json_get(a, "branch"));
        return br ? br : xstrdup("current HEAD");
    }
    strvec_t parts = {0};
    char *q = gh_arg(json_get(a, "query")), *repo = gh_arg(json_get(a, "repo"));
    if (q) strvec_push_own(&parts, q);
    if (repo) strvec_push_own(&parts, repo);
    char *r = parts.n ? strvec_join(&parts, " \xc2\xb7 ") : NULL;
    strvec_free(&parts);
    return r;
}

typedef enum { GH_SUCCESS, GH_RUNNING, GH_FAILURE, GH_PENDING } gh_state_t;

/* stateOf */
static gh_state_t gh_state(const json_t *o) {
    const char *status = json_get_str(o, "status"), *concl = json_get_str(o, "conclusion");
    if (str_eq(status, "in_progress")) return GH_RUNNING;
    if (!str_eq(status, "completed")) return GH_PENDING;
    return str_eq(concl, "success") || str_eq(concl, "skipped") || str_eq(concl, "neutral") ? GH_SUCCESS : GH_FAILURE;
}

/* statusText: `success`, `in progress`, `queued` */
static char *gh_status_text(const json_t *o) {
    const char *status = json_get_str(o, "status"), *concl = json_get_str(o, "conclusion");
    const char *v = str_eq(status, "completed") ? (concl ? concl : "completed") : status ? status : "queued";
    return str_replace(v, "_", " ");
}

static tui_tc_t gh_state_color(gh_state_t s) {
    return s == GH_SUCCESS ? TUI_TC_SUCCESS : s == GH_RUNNING ? TUI_TC_WARNING : s == GH_FAILURE ? TUI_TC_ERROR : TUI_TC_MUTED;
}

static char *gh_state_glyph(gh_state_t s) {
    switch (s) {
    case GH_SUCCESS: return tc_styled_sym("status.success", TUI_TC_SUCCESS);
    case GH_RUNNING: return tc_styled_sym("status.running", TUI_TC_ACCENT);
    case GH_FAILURE: return tc_styled_sym("status.error", TUI_TC_ERROR);
    default: return tc_styled_sym("status.pending", TUI_TC_MUTED);
    }
}

/* seconds(): `45s`, `2m30s` (NULL without a value) */
static char *gh_seconds(const json_t *v) {
    if (!json_is_num(v)) return NULL;
    double s = v->u.num.d;
    if (s < 60) return xasprintf("%.0fs", floor(s + 0.5));
    return xasprintf("%.0fm%.0fs", floor(s / 60), floor(fmod(s, 60) + 0.5));
}

static bool gh_blank(const char *l) {
    char *t = str_trim(l);
    bool b = !*t;
    free(t);
    return b;
}

static char *gh_trunc(const char *s, int w) { return tui_truncate_to_width(s, MAX(0, w), NULL); }

/* termJob + jobLines: the job row (duration on the right), then the folded summary or every step */
static void gh_job_lines(const json_t *job, int inner, bool expanded, strvec_t *out) {
    gh_state_t st = gh_state(job);
    tui_tc_t tone = gh_state_color(st);
    char *glyph = gh_state_glyph(st);
    char *nm = tc_replace_tabs(json_get_str(job, "name") ? json_get_str(job, "name") : "");
    char *tn = tc_fg(tone, nm);
    char *head = xasprintf("%s %s", glyph, tn);
    char *dur = gh_seconds(json_get(job, "durationSeconds"));
    if (dur) {
        char *d = tc_fg(tone, dur);
        int gap = inner - tui_visible_width(head) - tui_visible_width(d);
        char *h2 = gap >= 1 ? xasprintf("%s%*s%s", head, gap, "", d) : xasprintf("%s %s", head, d);
        free(head);
        head = h2;
        free(d);
    }
    strvec_push_own(out, gh_trunc(head, inner));
    const json_t *steps = json_get_arr(job, "steps");
    size_t n = json_len(steps);
    if (!expanded) {
        ssize_t running = -1, failed = -1;
        for (size_t i = 0; i < n; i++) {
            gh_state_t s = gh_state(json_at(steps, i));
            if (running < 0 && s == GH_RUNNING) running = (ssize_t)i;
            if (failed < 0 && s == GH_FAILURE) failed = (ssize_t)i;
        }
        char *summary = NULL;
        if (running >= 0 || failed >= 0) {
            const json_t *s = json_at(steps, (size_t)(running >= 0 ? running : failed));
            char *sn = tc_replace_tabs(json_get_str(s, "name") ? json_get_str(s, "name") : "");
            char *ss = gh_status_text(s);
            char *num = gh_arg(json_get(s, "number"));
            summary = running >= 0 ? xasprintf("%zd/%zu #%s %s \xc2\xb7 %s", running + 1, n, num ? num : "", sn, ss)
                                   : xasprintf("#%s %s \xc2\xb7 %s \xc2\xb7 %zd/%zu", num ? num : "", sn, ss, failed + 1, n);
            free(num);
            free(ss);
            free(sn);
        }
        if (summary) {
            char *arrow = tc_fg(TUI_TC_DIM, "\xe2\x86\xb3");
            char *lead = xasprintf("  %s %s ", arrow, glyph);
            char *eh = tc_expand_hint();
            char *hint = n > 1 ? xasprintf(" %s", eh) : xstrdup("");
            int room = MAX(0, inner - tui_visible_width(lead) - tui_visible_width(hint));
            char *ts = gh_trunc(summary, room);
            char *cs = tc_fg(tone, ts);
            char *l = xasprintf("%s%s%s", lead, cs, hint);
            strvec_push_own(out, gh_trunc(l, inner));
            free(l), free(cs), free(ts), free(hint), free(eh), free(lead), free(arrow), free(summary);
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            const json_t *s = json_at(steps, i);
            gh_state_t ss = gh_state(s);
            tui_tc_t stone = gh_state_color(ss);
            char *sg = gh_state_glyph(ss);
            char *num = gh_arg(json_get(s, "number"));
            char *lead = xasprintf("    %s #%s ", sg, num ? num : "");
            char *stt = gh_status_text(s);
            char *cst = tc_fg(stone, stt);
            sb_t tail = SB_INIT;
            sb_appendf(&tail, "  %s", cst);
            char *sd = gh_seconds(json_get(s, "durationSeconds"));
            if (sd) {
                char *md = tc_fg(TUI_TC_MUTED, sd);
                sb_appendf(&tail, "  %s", md);
                free(md);
            }
            int room = MAX(0, inner - tui_visible_width(lead) - tui_visible_width(sb_cstr(&tail)));
            char *sn = tc_replace_tabs(json_get_str(s, "name") ? json_get_str(s, "name") : "");
            char *tsn = gh_trunc(sn, room);
            char *csn = tc_fg(stone, tsn);
            char *l = xasprintf("%s%s%s", lead, csn, sb_cstr(&tail));
            strvec_push_own(out, gh_trunc(l, inner));
            free(l), free(csn), free(tsn), free(sn), free(sd), free(cst), free(stt), free(lead), free(num), free(sg);
            sb_free(&tail);
        }
    }
    free(dur);
    free(head);
    free(tn);
    free(nm);
    free(glyph);
}

/* termFailedLog + failedLogLines */
static void gh_failed_logs(const json_t *logs, int inner, bool expanded, strvec_t *out) {
    char *glyph = tc_styled_sym("status.error", TUI_TC_ERROR);
    json_t *e;
    json_arr_foreach(logs, i, e) {
        const char *wf = json_get_str(e, "workflowName");
        char *rid = gh_arg(json_get(e, "runId"));
        char *ctx;
        if (wf && *wf) {
            char *w0 = tc_clean_text(wf);
            ctx = xasprintf("%s  #%s", w0, rid ? rid : "undefined");
            free(w0);
        } else ctx = xasprintf("run #%s", rid ? rid : "undefined");
        char *jn = tc_clean_text(json_get_str(e, "jobName") ? json_get_str(e, "jobName") : "");
        char *ej = tc_fg(TUI_TC_ERROR, jn), *mc = tc_fg(TUI_TC_MUTED, ctx);
        char *row = xasprintf("%s %s  %s", glyph, ej, mc);
        strvec_push_own(out, gh_trunc(row, inner));
        free(row), free(mc), free(ej), free(jn), free(ctx), free(rid);
        const char *tail = json_get_str(e, "tail");
        if (!json_get_bool(e, "available", false) || !tail || !*tail) {
            const char *reason = json_get_str(e, "unavailableReason");
            char *rs = reason ? tc_sanitize_line(reason) : NULL;
            char *msg = rs && *rs ? xasprintf("  log tail unavailable: %s", rs) : xstrdup("  log tail unavailable");
            char *tr = gh_trunc(msg, MAX(8, inner));
            strvec_push_own(out, tc_fg(TUI_TC_DIM, tr));
            free(tr), free(msg), free(rs);
            continue;
        }
        char *tt = tc_clean_text(tail);
        strvec_t all = {0}, lines = {0};
        tc_split_lines(tt, &all);
        for (size_t k = 0; k < all.n; k++)
            if (*all.v[k]) strvec_push(&lines, all.v[k]);
        size_t shown = expanded ? lines.n : MIN((size_t)10, lines.n);
        for (size_t k = lines.n - shown; k < lines.n; k++) {
            char *tr = gh_trunc(lines.v[k], MAX(8, inner - 2));
            char *l = xasprintf("  %s", tr);
            strvec_push_own(out, tc_fg(TUI_TC_DIM, l));
            free(l), free(tr);
        }
        if (lines.n > shown) {
            char *m0 = xasprintf("\xe2\x80\xa6 %zu more log lines ", lines.n - shown);
            char *m = tc_fg(TUI_TC_DIM, m0), *h = tc_expand_hint();
            strvec_push_own(out, xasprintf("  %s%s", m, h));
            free(h), free(m), free(m0);
        }
        strvec_free(&all);
        strvec_free(&lines);
        free(tt);
    }
    free(glyph);
}

void tc_github(const tc_call_t *c, int width, strvec_t *out) {
    char *op = json_get_str(c->args, "op") ? str_trim(json_get_str(c->args, "op")) : NULL;
    char *title = gh_title(op);
    bool watch_call = str_eq(op, "run_watch");
    const json_t *watch = c->has_result ? json_get_obj(c->details, "watch") : NULL;
    bool running = c->partial;
    bool failed = c->has_result && c->is_error;
    char *ttl = tc_fg(failed && !running ? TUI_TC_ERROR : TUI_TC_ACCENT, title);
    if (!c->has_result) {
        char *subject = gh_subject(c->args, watch_call);
        char *glyph = c->spinner >= 0 ? xstrdup(tc_spinner_frame(c->spinner)) : tc_styled_sym("status.pending", TUI_TC_MUTED);
        sb_t h = SB_INIT;
        sb_appendf(&h, "%s %s", glyph, ttl);
        if (subject) {
            char *rs = tc_replace_tabs(subject);
            if (watch_call) {
                bool branch = !gh_arg(json_get(c->args, "run")) && json_get_str(c->args, "branch") && *json_get_str(c->args, "branch");
                char *m = branch ? xstrdup(rs) : tc_fg(TUI_TC_MUTED, subject);
                sb_appendf(&h, "  %s", m);
                free(m);
            } else {
                char *t = tui_truncate_to_width(rs, 80, NULL);
                char *d = tc_fg(TUI_TC_DIM, t);
                sb_appendf(&h, " %s", d);
                free(d);
                free(t);
            }
            free(rs);
        }
        tc_push_wrapped(out, sb_cstr(&h), width);
        if (watch_call) {
            char *w = tc_fg(TUI_TC_DIM, "waiting for workflow data...");
            tc_push_wrapped(out, w, width);
            free(w);
        }
        sb_free(&h);
        free(glyph);
        free(subject);
        free(ttl);
        free(title);
        free(op);
        return;
    }
    int inner = MAX(0, width - 4);
    char *subject = NULL;
    bool warn = false;
    strvec_t lines = {0};
    char *empty = NULL;
    if (watch) {
        /* watchView: the subject always reads `watching …` */
        const char *repo = json_get_str(watch, "repo") ? json_get_str(watch, "repo") : "";
        if (str_eq(json_get_str(watch, "mode"), "commit")) {
            const char *sha = json_get_str(watch, "headSha") ? json_get_str(watch, "headSha") : "";
            subject = xasprintf("watching %.12s on %s", sha, repo);
        } else {
            char *id = gh_arg(json_get(json_get_obj(watch, "run"), "id"));
            subject = xasprintf("watching run #%s on %s", id ? id : "?", repo);
            free(id);
        }
    } else {
        subject = gh_subject(c->args, false);
        sb_t tb = SB_INIT;
        const json_t *blk;
        bool any = false;
        json_arr_foreach(c->content, i, blk) if (str_eq(json_get_str(blk, "type"), "text") && json_get_str(blk, "text")) {
            if (any) sb_putc(&tb, '\n');
            sb_append(&tb, json_get_str(blk, "text"));
            any = true;
        }
        char *trimmed = str_trim(sb_cstr(&tb));
        if (*trimmed) {
            /* outputLines: no leading or trailing blank lines */
            strvec_t all = {0};
            tc_split_lines(sb_cstr(&tb), &all);
            size_t s = 0, e = all.n;
            while (s < e && gh_blank(all.v[s])) s++;
            while (e > s && gh_blank(all.v[e - 1])) e--;
            for (size_t i = s; i < e; i++) strvec_push(&lines, all.v[i]);
            strvec_free(&all);
        } else if (failed) empty = xstrdup("request failed");
        else {
            empty = xstrdup("no output");
            warn = true;
        }
        free(trimmed);
        sb_free(&tb);
    }
    char *glyph;
    if (running && watch && c->spinner >= 0) glyph = xstrdup(tc_spinner_frame(c->spinner));
    else if (failed) glyph = tc_styled_sym("status.error", TUI_TC_ERROR);
    else if (warn) glyph = tc_styled_sym("status.warning", TUI_TC_WARNING);
    else glyph = tc_styled_sym("tool.gh", TUI_TC_ACCENT);
    sb_t hb = SB_INIT;
    sb_appendf(&hb, "%s %s", glyph, ttl);
    if (subject) {
        char *rs = tc_replace_tabs(subject);
        char *d = tc_fg(TUI_TC_DIM, rs);
        sb_appendf(&hb, " %s", d);
        free(d);
        free(rs);
    }
    int border = failed ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED;
    tc_section_t secs[2];
    memset(secs, 0, sizeof secs);
    size_t ns = 0;
    if (watch) {
        const json_t *runs = json_get_arr(watch, "runs");
        json_t *one = NULL;
        if (!str_eq(json_get_str(watch, "mode"), "commit")) {
            one = json_arr();
            if (json_get_obj(watch, "run")) json_push(one, json_clone(json_get_obj(watch, "run")));
            runs = one;
        }
        json_t *run;
        json_arr_foreach(runs, i, run) {
            char *id = gh_arg(json_get(run, "id"));
            const char *wf = json_get_str(run, "workflowName");
            char *name0 = wf ? xstrdup(wf) : xasprintf("Run %s", id ? id : "undefined");
            char *name = tc_replace_tabs(name0);
            char *an = tc_fg(TUI_TC_ACCENT, name);
            char *hid = xasprintf("#%s", id ? id : "undefined");
            char *mid = tc_fg(TUI_TC_MUTED, hid);
            char *row = xasprintf("%s  %s", an, mid);
            strvec_push_own(&secs[0].lines, gh_trunc(row, inner));
            free(row), free(mid), free(hid), free(an), free(name), free(name0), free(id);
            json_t *job;
            json_arr_foreach(json_get_arr(run, "jobs"), k, job) gh_job_lines(job, inner, c->expanded, &secs[0].lines);
        }
        json_free(one);
        ns = 1;
        if (json_len(json_get_arr(watch, "failedLogs"))) {
            secs[1].label = "failed logs";
            gh_failed_logs(json_get_arr(watch, "failedLogs"), inner, c->expanded, &secs[1].lines);
            ns = 2;
        }
    } else if (lines.n <= 1 && !subject) {
        tc_push_wrapped(out, sb_cstr(&hb), width);
        char *row;
        if (lines.n) {
            char *r = tc_replace_tabs(lines.v[0]);
            row = tc_fg(TUI_TC_MUTED, r);
            free(r);
        } else row = tc_fg(TUI_TC_DIM, empty ? empty : "");
        tc_push_wrapped(out, row, width);
        free(row);
        goto done;
    } else {
        size_t hidden = c->expanded ? 0 : lines.n > 10 ? lines.n - 10 : 0;
        for (size_t i = 0; i < lines.n - hidden; i++) {
            char *r = tc_replace_tabs(lines.v[i]);
            char *col = tc_fg(failed ? TUI_TC_ERROR : TUI_TC_MUTED, r);
            strvec_push_own(&secs[0].lines, gh_trunc(col, inner));
            free(col);
            free(r);
        }
        if (hidden) {
            char *m0 = xasprintf("\xe2\x80\xa6 %zu more lines ", hidden);
            char *m = tc_fg(TUI_TC_DIM, m0), *h = tc_expand_hint();
            strvec_push_own(&secs[0].lines, xasprintf("%s%s", m, h));
            free(h), free(m), free(m0);
        }
        if (!secs[0].lines.n) strvec_push_own(&secs[0].lines, tc_fg(TUI_TC_DIM, empty ? empty : ""));
        ns = 1;
    }
    {
        tc_block_t blk = {.header = sb_cstr(&hb), .state = failed ? TC_STATE_ERROR : TC_STATE_SUCCESS, .sections = secs,
                          .nsections = ns, .width = width, .no_bg = true, .pad_left = -1, .pad_right = -1, .border_slot = border};
        tc_output_block(&blk, out);
    }
done:
    for (size_t i = 0; i < 2; i++) strvec_free(&secs[i].lines);
    sb_free(&hb);
    free(glyph);
    free(empty);
    strvec_free(&lines);
    free(subject);
    free(ttl);
    free(title);
    free(op);
}

void tc_web_search(const tc_call_t *c, int width, strvec_t *out) {
    if (c->has_result) {
        ws_result(c, width, out);
        return;
    }
    char *q = tui_truncate_to_width(json_get_str(c->args, "query") ? json_get_str(c->args, "query") : "", 80, NULL);
    tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "Web Search", .title_slot = -1, .description = q};
    char *h = tc_status_line(&sl);
    tc_push_wrapped(out, h, width);
    free(h);
    free(q);
}

/* ---------- gitlab (ui/tools/gitlab.tsx on the `github` terminal look, ui/styles/tools/github.ts) ---------- */

/* forgeOpTitle("GitLab", op, OP_TITLES, WORD_TITLES) (owned) */
static char *gl_title(const char *op) {
    static const char *const T[][2] = {
        {"repo_view", "Project"},           {"file_read", "File"},           {"issue_view", "Issue"},
        {"mr_create", "MR Create"},         {"mr_update", "MR Update"},      {"mr_checkout", "MR Checkout"},
        {"mr_push", "MR Push"},             {"mr_discussions", "MR Discussions"}, {"mr_note", "MR Note"},
        {"mr_discussion_resolve", "MR Resolve"}, {"search_mrs", "MR Search"}, {"search_issues", "Issue Search"},
        {"search_code", "Code Search"},     {"search_commits", "Commit Search"}, {"search_projects", "Project Search"},
        {"pipeline_list", "Pipelines"},     {"pipeline_view", "Pipeline"},   {"pipeline_watch", "Pipeline Watch"},
        {"job_log", "Job Log"},             {"job_retry", "Job Retry"},      {"ci_lint", "CI Lint"}};
    if (!op || !*op) return xstrdup("GitLab");
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (!strcmp(op, T[i][0])) return xasprintf("GitLab %s", T[i][1]);
    strvec_t words = str_split(op, "_");
    sb_t b = SB_INIT;
    for (size_t i = 0; i < words.n; i++) {
        const char *w = words.v[i];
        if (i) sb_putc(&b, ' ');
        if (!strcmp(w, "mr")) sb_append(&b, "MR");
        else if (!strcmp(w, "mrs")) sb_append(&b, "MRs");
        else if (!strcmp(w, "ci")) sb_append(&b, "CI");
        else if (*w) {
            sb_putc(&b, (char)toupper((unsigned char)*w));
            sb_append(&b, w + 1);
        }
    }
    strvec_free(&words);
    char *r = b.len ? xasprintf("GitLab %s", sb_cstr(&b)) : xstrdup("GitLab");
    sb_free(&b);
    return r;
}

/* formatWatchTarget: `#N`/`!N` from an id or a matching URL, else the trimmed value (owned) */
static char *gl_watch_target(const char *v, char prefix, const char *url_part) {
    char *t = str_trim(v);
    const char *d = (*t == '!' || *t == '#') ? t + 1 : t;
    if (*d && strspn(d, "0123456789") == strlen(d)) {
        char *r = xasprintf("%c%s", prefix, d);
        free(t);
        return r;
    }
    const char *m = strstr(t, url_part);
    if (m) {
        const char *n = m + strlen(url_part);
        size_t k = strspn(n, "0123456789");
        if (k) {
            char *r = xasprintf("%c%.*s", prefix, (int)k, n);
            free(t);
            return r;
        }
    }
    return t;
}

/* callSubject */
static void gl_subject(const json_t *a, const char *op, strvec_t *parts) {
    if (str_eq(op, "pipeline_watch")) {
        const char *p = json_get_str(a, "pipeline"), *mr = json_get_str(a, "mr"), *ref = json_get_str(a, "ref");
        if (p && *p) strvec_push_own(parts, gl_watch_target(p, '#', "/pipelines/"));
        else if (mr && *mr) strvec_push_own(parts, gl_watch_target(mr, '!', "/merge_requests/"));
        else strvec_push(parts, ref && *ref ? ref : "current branch");
        return;
    }
    const char *q = json_get_str(a, "query"), *path = json_get_str(a, "path"), *repo = json_get_str(a, "repo"), *group = json_get_str(a, "group");
    if (q && *q) strvec_push(parts, q);
    if (path && *path) strvec_push(parts, path);
    if (repo && *repo) strvec_push(parts, repo);
    else if (group && *group) strvec_push(parts, group);
}

typedef enum { GLS_SUCCESS, GLS_RUNNING, GLS_FAILURE, GLS_PENDING } gl_state_t;

static tui_tc_t gl_state_slot(gl_state_t s) {
    return s == GLS_SUCCESS ? TUI_TC_SUCCESS : s == GLS_RUNNING ? TUI_TC_WARNING : s == GLS_FAILURE ? TUI_TC_ERROR : TUI_TC_MUTED;
}

static char *gl_state_glyph(gl_state_t s) {
    switch (s) {
    case GLS_SUCCESS: return tc_styled_sym("status.success", TUI_TC_SUCCESS);
    case GLS_RUNNING: return tc_styled_sym("status.running", TUI_TC_ACCENT);
    case GLS_FAILURE: return tc_styled_sym("status.error", TUI_TC_ERROR);
    default: return tc_styled_sym("status.pending", TUI_TC_MUTED);
    }
}

/* jobStateOf */
static gl_state_t gl_job_state(const json_t *job) {
    const char *s = json_get_str(job, "status");
    if (str_eq(s, "success") || str_eq(s, "skipped") || str_eq(s, "manual")) return GLS_SUCCESS;
    if (str_eq(s, "failed") || str_eq(s, "canceled")) return json_get_bool(job, "allowFailure", false) ? GLS_PENDING : GLS_FAILURE;
    if (str_eq(s, "running")) return GLS_RUNNING;
    return GLS_PENDING;
}

/* seconds(): `Ns` under a minute, else `MmSs` (owned or NULL) */
static char *gl_seconds(const json_t *v) {
    if (!json_is_num(v)) return NULL;
    double d = v->is_int ? (double)v->u.num.i : v->u.num.d;
    if (d < 60) return xasprintf("%llds", (long long)floor(d + 0.5));
    return xasprintf("%lldm%llds", (long long)floor(d / 60), (long long)floor(fmod(d, 60) + 0.5));
}

/* the frame (frameRows) around `sections`, head in the top edge */
static void gl_frame(const char *head, tc_section_t *secs, size_t n, bool failed, int width, strvec_t *out) {
    tc_block_t blk = {.header = head, .state = TC_STATE_NONE, .sections = secs, .nsections = n, .width = width, .no_bg = true,
                      .pad_left = -1, .pad_right = -1, .border_slot = failed ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
}

/* watchView + paintGithub's run card */
static void gl_watch_card(const tc_call_t *c, const json_t *w, const char *title, const char *text, int width, strvec_t *out) {
    bool failed = c->is_error, running = c->partial;
    bool watching = str_eq(json_get_str(w, "state"), "watching");
    const json_t *pid = json_get(w, "pipelineId");
    const char *repo = json_get_str(w, "repo"), *sha = json_get_str(w, "headSha");
    char *pids = pid ? xasprintf("pipeline #%lld", (long long)json_get_int(w, "pipelineId", 0)) : xstrdup("pipeline");
    char *subject = sha && *sha ? xasprintf("%s on %s (%.12s)", pids, repo ? repo : "", sha) : xasprintf("%s on %s", pids, repo ? repo : "");
    free(pids);
    const json_t *jobs = json_get_arr(w, "jobs");
    char *ttl = tc_fg(failed && !running ? TUI_TC_ERROR : TUI_TC_ACCENT, title);
    char *dsub = tc_fg(TUI_TC_DIM, subject);
    int inner = MAX(0, width - 4);
    if (!watching && !json_len(jobs) && !pid) {
        /* no pipeline: the summary text as the card's lines */
        char *sh = tc_shorten_embedded_paths(text ? text : "");
        strvec_t raw = {0}, lines = {0};
        tc_split_lines(sh, &raw);
        for (size_t i = 0; i < raw.n; i++) strvec_push_own(&lines, tc_sanitize_line(raw.v[i]));
        size_t s = 0, e = lines.n;
        while (s < e && strspn(lines.v[s], " \t") == strlen(lines.v[s])) s++;
        while (e > s && strspn(lines.v[e - 1], " \t") == strlen(lines.v[e - 1])) e--;
        char *glyph = failed ? tc_styled_sym("status.error", TUI_TC_ERROR) : tc_styled_sym("status.warning", TUI_TC_WARNING);
        char *head = xasprintf("%s %s %s", glyph, ttl, dsub);
        tc_section_t sec = {0};
        size_t hidden = c->expanded ? 0 : (e - s > 10 ? e - s - 10 : 0);
        for (size_t i = s; i < e - hidden; i++) {
            char *col = tc_fg(failed ? TUI_TC_ERROR : TUI_TC_MUTED, lines.v[i]);
            strvec_push_own(&sec.lines, tui_truncate_to_width(col, inner, NULL));
            free(col);
        }
        if (hidden) {
            char *h = tc_expand_hint();
            char *m = xasprintf("\xe2\x80\xa6 %zu more lines ", hidden);
            char *dm = tc_fg(TUI_TC_DIM, m);
            strvec_push_own(&sec.lines, xasprintf("%s%s", dm, h));
            free(dm), free(m), free(h);
        }
        if (!sec.lines.n) strvec_push(&sec.lines, "");
        gl_frame(head, &sec, 1, failed, width, out);
        strvec_free(&sec.lines);
        free(head), free(glyph), free(sh);
        strvec_free(&raw);
        strvec_free(&lines);
        goto done;
    }
    {
        char *glyph = running ? tc_status_icon(TC_ST_RUNNING, c->spinner)
                              : failed ? tc_styled_sym("status.error", TUI_TC_ERROR) : tc_styled_sym("tool.gl", TUI_TC_ACCENT);
        char *head = xasprintf("%s %s %s", glyph, ttl, dsub);
        tc_section_t secs[2];
        memset(secs, 0, sizeof secs);
        size_t ns = 1;
        const char *ref = json_get_str(w, "ref"), *status = json_get_str(w, "status");
        char *rn = ref ? xasprintf("%s \xc2\xb7 %s", ref, status ? status : "unknown") : xstrdup(status ? status : "pipeline");
        char *rname = tc_sanitize_line(rn);
        free(rn);
        char *an = tc_fg(TUI_TC_ACCENT, rname);
        char *idn = xasprintf("#%lld", (long long)(pid ? json_get_int(w, "pipelineId", 0) : 0));
        char *mid = tc_fg(TUI_TC_MUTED, idn);
        char *rl = xasprintf("%s  %s", an, mid);
        strvec_push_own(&secs[0].lines, tui_truncate_to_width(rl, inner, NULL));
        free(rl), free(mid), free(idn), free(an), free(rname);
        for (size_t i = 0; i < json_len(jobs); i++) {
            const json_t *j = json_at(jobs, i);
            gl_state_t st = gl_job_state(j);
            tui_tc_t slot = gl_state_slot(st);
            char *nm0 = tc_sanitize_line(json_get_str(j, "name") ? json_get_str(j, "name") : "");
            char *nm = json_get_bool(j, "allowFailure", false) ? xasprintf("%s (allowed to fail)", nm0) : xstrdup(nm0);
            char *g = gl_state_glyph(st), *cn = tc_fg(slot, nm);
            char *hd = xasprintf("%s %s", g, cn);
            char *dur = gl_seconds(json_get(j, "durationSeconds"));
            if (dur) {
                char *cd = tc_fg(slot, dur);
                int gap = inner - tui_visible_width(hd) - tui_visible_width(cd);
                sb_t b = SB_INIT;
                sb_append(&b, hd);
                if (gap >= 1) tui_sb_spaces(&b, gap);
                else sb_putc(&b, ' ');
                sb_append(&b, cd);
                free(hd);
                hd = sb_detach(&b);
                free(cd);
            }
            strvec_push_own(&secs[0].lines, tui_truncate_to_width(hd, inner, NULL));
            free(hd), free(dur), free(cn), free(g), free(nm), free(nm0);
        }
        const json_t *logs = json_get_arr(w, "failedLogs");
        if (json_len(logs)) {
            secs[1].label = "failed logs";
            ns = 2;
            for (size_t i = 0; i < json_len(logs); i++) {
                const json_t *l = json_at(logs, i);
                char *jn = tc_sanitize_line(json_get_str(l, "jobName") ? json_get_str(l, "jobName") : "");
                const char *stage = json_get_str(l, "stage");
                char *stg = stage ? tc_sanitize_line(stage) : NULL;
                char *ctx = stg ? xasprintf("%s #%lld", stg, (long long)json_get_int(l, "jobId", 0))
                                : xasprintf("job #%lld", (long long)json_get_int(l, "jobId", 0));
                char *eg = tc_styled_sym("status.error", TUI_TC_ERROR), *ej = tc_fg(TUI_TC_ERROR, jn), *mc = tc_fg(TUI_TC_MUTED, ctx);
                char *row = xasprintf("%s %s  %s", eg, ej, mc);
                strvec_push_own(&secs[1].lines, tui_truncate_to_width(row, inner, NULL));
                free(row), free(mc), free(ej), free(eg), free(ctx), free(stg), free(jn);
                const char *tail = json_get_str(l, "tail");
                if (!json_get_bool(l, "available", false) || !tail || !*tail) {
                    const char *reason = json_get_str(l, "unavailableReason");
                    char *rs = NULL;
                    if (reason) {
                        char *r1 = tc_sanitize_line(reason);
                        for (char *p = r1; *p; p++)
                            if (*p == '\n' || *p == '\r') *p = ' ';
                        char *r2 = str_trim(r1);
                        rs = tc_shorten_embedded_paths(r2);
                        free(r1);
                        free(r2);
                    }
                    char *msg = rs && *rs ? xasprintf("  log tail unavailable: %s", rs) : xstrdup("  log tail unavailable");
                    char *tr = tui_truncate_to_width(msg, MAX(8, inner), NULL);
                    strvec_push_own(&secs[1].lines, tc_fg(TUI_TC_DIM, tr));
                    free(tr), free(msg), free(rs);
                    continue;
                }
                char *tt = tc_replace_tabs(tail);
                strvec_t all = {0}, lines = {0};
                tc_split_lines(tt, &all);
                for (size_t k = 0; k < all.n; k++)
                    if (*all.v[k]) strvec_push_own(&lines, tc_sanitize_line(all.v[k]));
                size_t shown = c->expanded ? lines.n : MIN((size_t)10, lines.n);
                for (size_t k = lines.n - shown; k < lines.n; k++) {
                    char *tr = tui_truncate_to_width(lines.v[k], MAX(8, inner - 2), NULL);
                    char *l2 = xasprintf("  %s", tr);
                    strvec_push_own(&secs[1].lines, tc_fg(TUI_TC_DIM, l2));
                    free(l2), free(tr);
                }
                if (lines.n > shown) {
                    char *h = tc_expand_hint();
                    char *m = xasprintf("\xe2\x80\xa6 %zu more log lines ", lines.n - shown);
                    char *dm = tc_fg(TUI_TC_DIM, m);
                    strvec_push_own(&secs[1].lines, xasprintf("  %s%s", dm, h));
                    free(dm), free(m), free(h);
                }
                strvec_free(&all);
                strvec_free(&lines);
                free(tt);
            }
        }
        gl_frame(head, secs, ns, failed, width, out);
        strvec_free(&secs[0].lines);
        strvec_free(&secs[1].lines);
        free(head);
        free(glyph);
    }
done:
    free(dsub);
    free(ttl);
    free(subject);
}

void tc_gitlab(const tc_call_t *c, int width, strvec_t *out) {
    char *op = json_get_str(c->args, "op") ? str_trim(json_get_str(c->args, "op")) : NULL;
    char *title = gl_title(op);
    strvec_t parts = {0};
    gl_subject(c->args, op, &parts);
    char *subject = parts.n ? strvec_join(&parts, " \xc2\xb7 ") : NULL;
    bool watch = str_eq(op, "pipeline_watch");
    int inner = MAX(0, width - 4);
    sb_t tb = SB_INIT;
    if (c->has_result) {
        json_t *blk;
        json_arr_foreach(c->content, i, blk) {
            const char *t = str_eq(json_get_str(blk, "type"), "text") ? json_get_str(blk, "text") : NULL;
            if (!t) continue;
            if (tb.len) sb_putc(&tb, '\n');
            sb_append(&tb, t);
        }
    }
    const json_t *w = c->has_result ? json_get_obj(c->details, "watch") : NULL;
    if (w) {
        gl_watch_card(c, w, title, sb_cstr(&tb), width, out);
    } else if (!c->has_result) {
        /* the call: one line (and the watch's wait text) */
        char *glyph = tc_status_icon(c->spinner >= 0 ? TC_ST_RUNNING : TC_ST_PENDING, c->spinner);
        char *ttl = tc_fg(TUI_TC_ACCENT, title);
        sb_t h = SB_INIT;
        sb_appendf(&h, "%s %s", glyph, ttl);
        if (subject) {
            if (watch) {
                bool branch = !json_get_str(c->args, "pipeline") && json_get_str(c->args, "ref") && *json_get_str(c->args, "ref");
                char *s = branch ? tc_replace_tabs(subject) : tc_fg(TUI_TC_MUTED, subject);
                sb_appendf(&h, "  %s", s);
                free(s);
            } else {
                char *rt = tc_replace_tabs(subject);
                char *tr = tui_truncate_to_width(rt, 80, NULL);
                char *d = tc_fg(TUI_TC_DIM, tr);
                sb_appendf(&h, " %s", d);
                free(d), free(tr), free(rt);
            }
        }
        tc_push_wrapped(out, sb_cstr(&h), width);
        if (watch) {
            char *wt = tc_fg(TUI_TC_DIM, "waiting for pipeline data...");
            tc_push_wrapped(out, wt, width);
            free(wt);
        }
        sb_free(&h);
        free(ttl);
        free(glyph);
    } else {
        bool failed = c->is_error;
        strvec_t lines = {0};
        const char *empty = NULL;
        bool warn_tone = false;
        if (failed) {
            char *sh = tc_shorten_embedded_paths(sb_cstr(&tb));
            strvec_t raw = {0};
            tc_split_lines(sh, &raw);
            for (size_t i = 0; i < raw.n; i++) {
                size_t n = strlen(raw.v[i]);
                if (n && raw.v[i][n - 1] == '\r') raw.v[i][n - 1] = 0;
                strvec_push_own(&lines, tc_sanitize_line(raw.v[i]));
            }
            strvec_free(&raw);
            free(sh);
        } else {
            char *rt = tc_replace_tabs(sb_cstr(&tb));
            char *trimmed = str_trim(rt);
            if (!*trimmed) {
                empty = "no output";
                warn_tone = true;
            } else {
                strvec_t raw = {0};
                tc_split_lines(rt, &raw);
                size_t s = 0, e = raw.n;
                while (s < e && strspn(raw.v[s], " \t\r\n\v\f") == strlen(raw.v[s])) s++;
                while (e > s && strspn(raw.v[e - 1], " \t\r\n\v\f") == strlen(raw.v[e - 1])) e--;
                for (size_t i = s; i < e; i++) strvec_push(&lines, raw.v[i]);
                strvec_free(&raw);
            }
            free(trimmed);
            free(rt);
        }
        char *glyph = failed ? tc_styled_sym("status.error", TUI_TC_ERROR)
                             : warn_tone ? tc_styled_sym("status.warning", TUI_TC_WARNING) : tc_styled_sym("tool.gl", TUI_TC_ACCENT);
        char *ttl = tc_fg(failed ? TUI_TC_ERROR : TUI_TC_ACCENT, title);
        if (lines.n <= 1 && !subject) {
            char *h = xasprintf("%s %s", glyph, ttl);
            tc_push_wrapped(out, h, width);
            free(h);
            char *l;
            if (lines.n) {
                char *rt = tc_replace_tabs(lines.v[0]);
                l = tc_fg(TUI_TC_MUTED, rt);
                free(rt);
            } else l = tc_fg(TUI_TC_DIM, empty ? empty : "");
            tc_push_wrapped(out, l, width);
            free(l);
        } else {
            char *rs = subject ? tc_replace_tabs(subject) : NULL;
            char *ds = rs ? tc_fg(TUI_TC_DIM, rs) : NULL;
            char *head = ds ? xasprintf("%s %s %s", glyph, ttl, ds) : xasprintf("%s %s", glyph, ttl);
            tc_section_t sec = {0};
            size_t hidden = c->expanded ? 0 : (lines.n > 10 ? lines.n - 10 : 0);
            for (size_t i = 0; i < lines.n - hidden; i++) {
                char *rt = tc_replace_tabs(lines.v[i]);
                char *col = tc_fg(failed ? TUI_TC_ERROR : TUI_TC_MUTED, rt);
                strvec_push_own(&sec.lines, tui_truncate_to_width(col, inner, NULL));
                free(col);
                free(rt);
            }
            if (hidden) {
                char *h = tc_expand_hint();
                char *m = xasprintf("\xe2\x80\xa6 %zu more lines ", hidden);
                char *dm = tc_fg(TUI_TC_DIM, m);
                strvec_push_own(&sec.lines, xasprintf("%s%s", dm, h));
                free(dm), free(m), free(h);
            }
            if (!sec.lines.n) strvec_push_own(&sec.lines, tc_fg(TUI_TC_DIM, empty ? empty : ""));
            gl_frame(head, &sec, 1, failed, width, out);
            strvec_free(&sec.lines);
            free(head);
            free(ds);
            free(rs);
        }
        free(ttl);
        free(glyph);
        strvec_free(&lines);
    }
    sb_free(&tb);
    free(subject);
    strvec_free(&parts);
    free(title);
    free(op);
}
