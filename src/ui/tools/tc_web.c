/* tc_web.c - web_search (port of omp ui/tools/web-search.tsx and ui/styles/tools/web-search.ts): the query as the target, the
 * provider and source count as facts, the model as a badge; the answer as Markdown, then the sources, which carry their own
 * excerpts when there is no answer. */
#include "tui/termcaps.h"
#include "ui/tools/tc_common.h"

#include <ctype.h>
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

/* providerName: a provider id as omp's head reads it */
static char *provider_name(const char *id) {
    static const char *const NAMES[][2] = {{"openai", "OpenAI"}, {"xai", "xAI"}};
    if (!id || !*id) return xstrdup("Web");
    for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
        if (str_eq(id, NAMES[i][0])) return xstrdup(NAMES[i][1]);
    char *r = xstrdup(id);
    *r = (char)toupper((unsigned char)*r);
    return r;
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

/* most excerpt lines under a source when the provider returned no synthesized answer (PREVIEW_LIMITS.COLLAPSED_LINES) */
#define WS_EXCERPT_LINES 3
#define OUTPUT_COLLAPSED 3  /* result lines without an answer or sources, collapsed */
#define RESPONSE_LINES 6    /* lines of a plain-text result, collapsed */
#define COLLAPSED_SOURCES 8
#define QUERY_WIDTH 80
#define MIN_LINE 24         /* fewest cells of a source's row and of its title */
#define MIN_TITLE 12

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

/* `model @ provider (API)` */
static char *provider_line(const json_t *resp, const char *provider) {
    const char *auth = json_get_str(resp, "authMode"), *model = json_get_str(resp, "model");
    const char *how = str_eq(auth, "oauth") ? "OAuth" : str_eq(auth, "api_key") ? "API" : auth;
    sb_t b = SB_INIT;
    if (model) sb_appendf(&b, "%s @ ", model);
    sb_append(&b, provider);
    if (how && *how) sb_appendf(&b, " (%s)", how);
    return sb_detach(&b);
}

/* `in 5 · out 6`; NULL: nothing counted */
static char *usage_text(const json_t *usage) {
    static const char *const KEYS[][2] = {{"inputTokens", "in"}, {"outputTokens", "out"}, {"totalTokens", "total"}, {"searchRequests", "search"}};
    sb_t b = SB_INIT;
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++) {
        if (!json_get(usage, KEYS[i][0])) continue;
        char *n = json_dump(json_get(usage, KEYS[i][0]), 0);
        sb_appendf(&b, "%s%s %s", b.len ? " \xc2\xb7 " : "", KEYS[i][1], n);
        free(n);
    }
    return b.len ? sb_detach(&b) : NULL;
}

/* termSources' entry: {title, domain, date, excerpt, url} */
static json_t *term_source(const json_t *src, bool excerpts) {
    const char *t = json_get_str(src, "title"), *url = json_get_str(src, "url");
    char *tt = t ? str_trim(t) : xstrdup(""), *ut = url ? str_trim(url) : xstrdup(""), *domain = *ut ? tc_url_domain(url) : xstrdup("");
    char *title = tc_clean_text(*tt ? t : *ut ? url : "Untitled");
    /* formatAge: none while fresh (under a minute), then the published date stands in */
    int64_t secs = json_get_int(src, "ageSeconds", 0);
    char *age = secs >= 60 ? tc_format_age(secs) : xstrdup("");
    const char *date = *age ? age : json_get_str(src, "publishedDate");
    json_t *o = json_obj();
    json_set_str(o, "title", title);
    json_set_str(o, "domain", domain);
    if (date && *date) json_set_str(o, "date", date);
    if (*ut) json_set_str(o, "url", url);
    if (excerpts) {
        strvec_t ex = {0};
        ws_excerpt_lines(json_get_str(src, "snippet"), &ex);
        if (ex.n) json_set(o, "excerpt", tc_lines_json(&ex));
        strvec_free(&ex);
    }
    free(age), free(title), free(domain), free(ut), free(tt);
    return o;
}

static tui_node_t *source_row(const json_t *src, size_t index) {
    const char *url = json_get_str(src, "url"), *domain = json_get_str(src, "domain"), *date = json_get_str(src, "date");
    char *key = xasprintf("%zu:%s", index, url ? url : ""), *letter = pt_sanitize(domain);
    tui_node_t *row = tui_node_new("row"), *badge = tui_node_new("badge");
    tui_node_set_key(row, key);
    tui_node_set_str(row, "role", "omp.tool.source");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "baseline");
    tui_node_set_str(row, "href", url);
    letter[pt_cluster(letter, strlen(letter))] = 0;
    *letter = (char)toupper((unsigned char)*letter);
    tui_node_set_str(badge, "text", *letter ? letter : "?");
    if (*domain) tui_node_set_str(badge, "title", domain);
    tui_node_add(row, badge);
    json_t *link = tc_span(json_get_str(src, "title"), "link");
    if (url) json_set_str(link, "href", url);
    json_t *spans = json_arr();
    json_push(spans, link);
    tui_node_t *title = tc_spans_node(spans, NULL);
    tui_node_set_int(title, "lines", 2);
    tui_node_set_str(title, "truncate", "end");
    tui_node_add(row, title);
    if (*domain || date) {
        /* a relative age reads without its "ago" beside the domain */
        size_t n = date ? strlen(date) : 0;
        if (n > 4 && str_ends(date, " ago")) n -= 4;
        char *meta = xasprintf("%s%s%.*s", domain, *domain && date ? " \xc2\xb7 " : "", (int)n, date ? date : "");
        tui_node_t *m = tc_spans_node(tc_spans(meta, "muted"), NULL);
        tui_node_set_int(m, "lines", 1);
        tui_node_add(row, m);
        free(meta);
    }
    if (json_get(src, "excerpt")) {
        strvec_t ex = {0};
        tc_json_lines(json_get(src, "excerpt"), &ex);
        char *text = strvec_join(&ex, "\n");
        tui_node_t *e = tc_spans_role("omp.tool.excerpt", tc_spans(text, "muted"), "word");
        tui_node_set_int(e, "lines", WS_EXCERPT_LINES);
        tui_node_add(row, e);
        free(text);
        strvec_free(&ex);
    }
    free(letter), free(key);
    return row;
}

/* the result text's lines that say something */
static void fallback_lines(const char *text, strvec_t *out) {
    strvec_t all = {0};
    tc_split_lines(text, &all);
    for (size_t i = 0; i < all.n; i++) {
        char *l = tc_sanitize_line(all.v[i]);
        if (l[strspn(l, " \t")]) strvec_push_own(out, l);
        else free(l);
    }
    strvec_free(&all);
}

static void response_present(const tc_call_t *c, tc_view_t *v, const json_t *resp, const char *text) {
    json_t *term = tc_view_term(v);
    const json_t *sources = json_get_arr(resp, "sources"), *src, *q;
    const char *id = json_get_str(resp, "provider"), *model = json_get_str(resp, "model"), *answer = json_get_str(resp, "answer");
    const char *label = id && !str_eq(id, "none") ? provider_label(id) : "None", *query = json_get_str(c->args, "query");
    if (!query || !*query) {
        query = NULL;
        json_arr_foreach(json_get_arr(resp, "searchQueries"), i, q) if (!query) query = json_sv(q);
    }
    size_t n = json_len(sources);
    char *name = provider_name(id), *line = provider_line(resp, name), *shown = provider_line(resp, label), *usage = usage_text(json_get_obj(resp, "usage"));
    char *detail = usage ? xasprintf("%s\n%s", line, usage) : xstrdup(line), *trimmed = str_trim(answer ? answer : "");
    tc_head_str(v, "target", query);
    char *tally = tc_format_count("source", (int64_t)n), *meta = xasprintf("%s \xc2\xb7 %s", name, tally);
    tc_head_meta(v, meta);
    if (model) {
        json_t *badge = json_obj(), *badges = json_arr();
        json_set_str(badge, "text", model);
        json_set_str(badge, "title", detail);
        json_push(badges, badge);
        json_set(tc_view_head(v), "badges", badges);
    }
    if (!n) v->tone = "warning";
    tc_set_str(term, "query", query);
    json_set_str(term, "provider", label);
    json_set_str(term, "providerLine", shown);
    tc_set_str(term, "usage", usage);
    if (*trimmed) {
        tui_node_t *md = tc_text_node("md", answer);
        tui_node_set_key(md, "answer");
        tui_node_set_str(md, "title", detail);
        tc_view_add(v, md);
        json_set_bool(term, "answer", true);
    } else if (!n) {
        /* without a synthesized answer the raw text repeats the source listing: it shows only when there is none */
        strvec_t lines = {0};
        fallback_lines(text, &lines);
        json_set(term, "fallback", tc_lines_json(&lines));
        char *all = lines.n ? strvec_join(&lines, "\n") : xstrdup("No answer text returned");
        tc_view_add(v, tc_spans_node(tc_spans(all, "muted"), "word"));
        free(all);
        strvec_free(&lines);
    }
    if (n) {
        tui_node_t *col = tui_node_new("col");
        json_t *list = json_arr();
        tui_node_set_key(col, "sources");
        tui_node_set_str(col, "role", "omp.tool.sources");
        json_arr_foreach(sources, i, src) {
            json_t *s = term_source(src, !*trimmed);
            tui_node_add(col, source_row(s, i));
            json_push(list, s);
        }
        tc_view_add(v, col);
        json_set(term, "sources", list);
    } else tc_view_add(v, tc_spans_node(tc_spans("No sources returned", "muted"), "word"));
    free(meta), free(tally), free(trimmed), free(detail), free(usage), free(shown), free(line), free(name);
}

static bool web_present(const tc_call_t *c, tc_view_t *v) {
    json_t *term = tc_view_term(v);
    const char *query = json_get_str(c->args, "query"), *err = json_get_str(c->details, "error");
    const json_t *resp = json_get_obj(c->details, "response");
    tc_head_str(v, "title", "Web search");
    tc_head_str(v, "targetKind", "query");
    json_set_str(term, "look", "web_search");
    if (!c->has_result) {
        tc_head_str(v, "target", query);
        tc_set_str(term, "query", query);
        v->inline_ = 1;
        return true;
    }
    json_set_bool(term, "result", true);
    if (err) {
        const char *id = json_get_str(resp, "provider");
        char *name = provider_name(id), *flat = tc_clean_text(err);
        for (char *p = flat; *p; p++)
            if (*p == '\n') *p = ' ';
        tc_head_str(v, "target", query);
        tc_head_meta(v, name);
        v->tone = "error";
        tc_view_add(v, tc_spans_role("omp.tool.error", tc_spans(flat, "error"), "word"));
        if (id && !str_eq(id, "none")) json_set_str(term, "provider", provider_label(id));
        json_set_str(term, "message", err);
        free(flat), free(name);
        return true;
    }
    char *raw = tc_text_of(c->content), *text = str_trim(raw);
    if (resp) response_present(c, v, resp, text);
    else {
        tc_head_str(v, "target", query);
        v->tone = "warning";
        tc_view_add(v, tc_spans_node(tc_spans(*text ? text : "No response data", "muted"), "word"));
        json_set_str(term, "text", text);
    }
    free(text), free(raw);
    return true;
}

/* ---------- the look ---------- */

/* paintLines: `⚠ Response` + dim tree of the text's lines, blank ones included (6 collapsed), each hang-wrapped */
static void text_paint(const tc_facts_t *p, const char *text, strvec_t *out) {
    tui_paint_t *cx = p->cx;
    strvec_t lines = {0};
    if (*text) tc_split_lines(text, &lines);
    size_t shown = p->expanded ? lines.n : MIN(lines.n, (size_t)RESPONSE_LINES), hidden = lines.n - shown;
    char *icon = tc_status_icon(TC_ST_WARNING, -1);
    tc_push_wrapped(out, pt_fmt(cx, "%s %s%s", icon, pt_fg(cx, TUI_TC_DIM, "Response"), hidden ? pt_keep(cx, tc_expand_hint()) : ""), p->width);
    free(icon);
    /* each line hangs under its text beside the tree's trunk (omp fa91f73125) */
    const char *trunk = pt_fmt(cx, " %s  ", pt_fg(cx, TUI_TC_DIM, tc_sym("tree.vertical")));
    size_t n = shown + (hidden || !shown);
    for (size_t i = 0; i < n; i++) {
        bool last = i + 1 == n;
        const char *row;
        if (i < shown) row = pt_fg(cx, TUI_TC_DIM, pt_tabs(cx, pt_keep(cx, tc_trim_end(lines.v[i]))));
        else row = pt_fg(cx, TUI_TC_MUTED, hidden ? pt_fmt(cx, PT_ELLIPSIS " %zu more lines", hidden) : "No response data");
        const char *branch = pt_fmt(cx, " %s ", pt_fg(cx, TUI_TC_DIM, tc_sym(last ? "tree.last" : "tree.branch")));
        tc_wrap_prefixed(branch, last ? "    " : trunk, row, p->width, out);
    }
    strvec_free(&lines);
}

/* a source's title, linked, with its domain and date; the excerpt's lines under it (one while collapsed) */
static const char *source_item(const tc_facts_t *p, const json_t *src) {
    tui_paint_t *cx = p->cx;
    const char *domain = json_get_str(src, "domain"), *date = json_get_str(src, "date"), *url = json_get_str(src, "url"), *meta = "";
    if (*domain) meta = pt_fmt(cx, " %s", pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "(%s)", domain)));
    if (date) meta = pt_fmt(cx, "%s%s%s", meta, *domain ? pt_fg(cx, TUI_TC_DIM, " \xc2\xb7 ") : " ", pt_fg(cx, TUI_TC_MUTED, date));
    int room = MAX(MIN_LINE, p->width - 6);
    const char *title = pt_fg(cx, TUI_TC_ACCENT, pt_cut(cx, json_get_str(src, "title"), MAX(MIN_TITLE, room - tui_visible_width(meta)), NULL));
    const char *item = pt_fmt(cx, "%s%s", url ? pt_keep(cx, tc_hyperlink(url, title)) : title, meta);
    const json_t *excerpt = json_get(src, "excerpt");
    for (size_t i = 0; i < (p->expanded ? json_len(excerpt) : MIN(json_len(excerpt), (size_t)1)); i++)
        item = pt_fmt(cx, "%s\n%s", item, pt_fg(cx, TUI_TC_DIM, pt_cut(cx, json_sv(json_at(excerpt, i)), room, NULL)));
    return item;
}

static void response_paint(const tc_facts_t *p, tui_block_t *out) {
    tui_paint_t *cx = p->cx;
    const tui_node_t *n = p->node;
    const json_t *sources = tc_look_term(n, "sources"), *fallback = tc_look_term(n, "fallback"), *src;
    const char *query = tc_term_str(p, "query"), *usage = tc_term_str(p, "usage");
    bool answered = tc_term_flag(p, "answer");
    size_t nsrc = json_len(sources), ns = 0;
    int inner = tc_block_content_width(p->width, -1, -1);
    const char *meta[1] = {pt_keep(cx, tc_format_count("source", (int64_t)nsrc))};
    tc_status_line_t sl = {.icon = TC_ST_WARNING, .icon_override = nsrc ? pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.webSearch")) : NULL, .spinner = -1,
                           .title = "Web Search", .title_slot = -1, .description = tc_term_str(p, "provider"), .meta = meta, .nmeta = 1};
    char *header = tc_status_line(&sl);
    tc_section_t secs[4] = {0};
    if (query && *query)
        strvec_push(&secs[ns++].lines, pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_MUTED, "Query:"), pt_fg(cx, TUI_TC_TEXT, pt_cut(cx, query, QUERY_WIDTH, NULL))));
    if (answered || !nsrc) {
        strvec_t *lines = &secs[ns].lines;
        secs[ns++].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Answer");
        if (answered) {
            tui_md_opts_t mo;
            tui_md_opts_default(&mo);
            tui_md_render(pt_keep(cx, str_trim(pt_str(tc_look_at(n, 0), "text"))), inner, &mo, lines);
        }
        size_t total = json_len(fallback), shown = p->expanded ? total : MIN(total, (size_t)OUTPUT_COLLAPSED);
        for (size_t i = 0; i < shown; i++) strvec_push(lines, pt_fg(cx, TUI_TC_DIM, pt_cut(cx, json_sv(json_at(fallback, i)), inner, NULL)));
        if (shown < total) strvec_push(lines, pt_fg(cx, TUI_TC_MUTED, pt_keep(cx, tc_more_items((int64_t)(total - shown), "line"))));
        if (!lines->n) strvec_push(lines, pt_fg(cx, TUI_TC_MUTED, "No answer text returned"));
    }
    strvec_t items = {0}, *list = &secs[ns].lines;
    secs[ns++].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Sources");
    json_arr_foreach(sources, i, src) strvec_push(&items, source_item(p, src));
    if (items.n) tc_tree_list(&items, p->expanded, COLLAPSED_SOURCES, "source", list);
    else strvec_push(list, pt_fg(cx, TUI_TC_MUTED, "No sources returned"));
    strvec_free(&items);
    strvec_t *facts = &secs[ns].lines;
    secs[ns++].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Metadata");
    strvec_push(facts, pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_MUTED, "Provider:"), pt_fg(cx, TUI_TC_TEXT, tc_term_str(p, "providerLine"))));
    if (usage) strvec_push(facts, pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_MUTED, "Usage:"), pt_fg(cx, TUI_TC_TEXT, usage)));
    tc_block_t blk = {.header = header, .state = nsrc ? TC_STATE_SUCCESS : TC_STATE_WARNING, .sections = secs, .nsections = ns, .width = p->width,
                      .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, &out->rows);
    for (size_t i = 0; i < ns; i++) strvec_free(&secs[i].lines);
    free(header);
}

static void web_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *text = tc_term_str(&p, "text"), *error = tc_term_str(&p, "message"), *query = tc_term_str(&p, "query");
    if (text) {
        text_paint(&p, text, &out->rows);
        return;
    }
    if (tc_term_flag(&p, "result") && !error) {
        response_paint(&p, out);
        return;
    }
    tc_status_line_t sl = {.icon = error ? TC_ST_ERROR : TC_ST_PENDING, .spinner = -1, .title = "Web Search", .title_slot = -1,
                           .description = error ? tc_term_str(&p, "provider") : pt_cut(cx, query ? query : "", QUERY_WIDTH, NULL)};
    char *h = tc_status_line(&sl);
    if (error) {
        tc_section_t sec = {0};
        strvec_push(&sec.lines, pt_fg(cx, TUI_TC_ERROR, pt_fmt(cx, "Error: %s", pt_tabs(cx, error))));
        tc_block_t blk = {.header = h, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = p.width, .pad_left = -1, .pad_right = -1,
                          .border_slot = -1};
        tc_output_block(&blk, &out->rows);
        strvec_free(&sec.lines);
    } else tc_push_wrapped(&out->rows, h, p.width);
    free(h);
}

void tc_web_init(void) {
    static const tc_presenter_t WEB = {.present = web_present};
    static const tc_look_t LOOK = {.paint = web_paint, .margin = true};
    tc_presenter_define("web_search", &WEB);
    tc_look_define("web_search", &LOOK);
}
