/* tc_find.c - find, the semantic search (port of omp ui/tools/find.tsx and ui/styles/tools/find.ts). */
#include "ui/tools/tc_files.h"

#include <math.h>

#include "core/fs.h"

#include "tui/ansi.h"
#include "tui/markdown.h"
#include "tui/term/painters.h"

static tui_tc_t score_color(double p) { return p >= 0.7 ? TUI_TC_SUCCESS : p >= 0.4 ? TUI_TC_WARNING : TUI_TC_MUTED; }

/* renderProgressBar(value, width) with filled/empty glyphs */
char *tc_progress_bar(double frac, int width, tui_tc_t filled_slot, tui_tc_t empty_slot) {
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    int f = (int)floor(frac * width + 0.5);
    sb_t a = SB_INIT, e = SB_INIT;
    for (int i = 0; i < f; i++) sb_append(&a, tc_sym("progress.filled"));
    for (int i = f; i < width; i++) sb_append(&e, tc_sym("progress.empty"));
    char *fa = tc_fg(filled_slot, sb_cstr(&a)), *ea = tc_fg(empty_slot, sb_cstr(&e));
    char *r = xasprintf("%s%s", fa, ea);
    free(fa);
    free(ea);
    sb_free(&a);
    sb_free(&e);
    return r;
}

static char *quote_query(const char *q) { return q ? xasprintf("\"%s\"", q) : NULL; }

static int cmp_range(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    double px = json_get_num(x, "p", 0), py = json_get_num(y, "p", 0);
    if (px != py) return px < py ? 1 : -1;
    double sx = json_get_num(x, "start", 0), sy = json_get_num(y, "start", 0);
    return sx < sy ? -1 : sx > sy;
}

static char *render_hit(const json_t *hit, int range_limit) {
    double score = json_get_num(hit, "contentScore", 0);
    const char *rel = json_get_str(hit, "rel") ? json_get_str(hit, "rel") : "";
    char *g = tc_progress_bar(score, 6, score_color(score), TUI_TC_DIM);
    char sc[32];
    snprintf(sc, sizeof sc, "%.2f", score);
    char *scs = tc_fg(score_color(score), sc);
    /* URL hits show whole in the file-name color; file hits get the dim directory */
    char *rl = tc_is_url_like(rel) ? tc_fg(TC_FILE_NAME_COLOR, rel) : tc_styled_path(rel);
    char *cov = json_get_bool(hit, "truncated", false)
                    ? xasprintf("%lld lines judged, partial", (long long)json_get_int(hit, "linesSeen", 0))
                    : xasprintf("%lld lines judged", (long long)json_get_int(hit, "linesSeen", 0));
    char *covd = tc_fg(TUI_TC_DIM, cov);
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s %s %s %s", g, scs, rl, covd);
    const json_t *ranges = json_get_arr(hit, "ranges");
    size_t nr = json_len(ranges);
    const json_t **rv = xcalloc(nr ? nr : 1, sizeof *rv);
    for (size_t i = 0; i < nr; i++) rv[i] = json_at(ranges, i);
    xqsort(rv, nr, sizeof *rv, cmp_range);
    size_t shown = MIN(nr, (size_t)range_limit);
    const char *lang = tui_lang_from_path(rel);
    for (size_t i = 0; i < shown; i++) {
        int64_t s = json_get_int(rv[i], "start", 0), e = json_get_int(rv[i], "end", 0);
        char *span = s == e ? xasprintf(":%lld", (long long)s) : xasprintf(":%lld-%lld", (long long)s, (long long)e);
        char *ref = tc_fg(TUI_TC_MUTED, span);
        char *sn0 = str_trim(json_get_str(rv[i], "snippet") ? json_get_str(rv[i], "snippet") : "");
        char *src = tc_replace_tabs(sn0);
        char *snip;
        if (lang && strcmp(lang, "text")) { /* omp isHighlightLanguage: grammars omc lacks come back plain, like syntect plain text */
            strvec_t hl = {0};
            tc_highlight(src, lang, &hl);
            snip = strvec_join(&hl, "\n");
            strvec_free(&hl);
        } else snip = tc_fg(TUI_TC_TOOL_OUTPUT, src);
        char *br = tc_fg(TUI_TC_DIM, tc_sym(i + 1 == shown ? "tree.last" : "tree.branch"));
        char pp[32];
        snprintf(pp, sizeof pp, "%.2f", json_get_num(rv[i], "p", 0));
        char *ppd = tc_fg(TUI_TC_DIM, pp);
        sb_appendf(&b, "\n  %s %s %s %s", br, ref, ppd, snip);
        free(ppd);
        free(br);
        free(snip);
        free(src);
        free(sn0);
        free(ref);
        free(span);
    }
    free(rv);
    free(covd);
    free(cov);
    free(rl);
    free(scs);
    free(g);
    return sb_detach(&b);
}

/* find.tsx formatTokens: `1.2K`, `950`, `3.4M` */
static char *find_tokens(double n) {
    if (n >= 1000000) return xasprintf("%.1fM", n / 1000000);
    if (n >= 1000) return xasprintf("%.1fK", n / 1000);
    return xasprintf("%.0f", n);
}

/* the call's keywords, only as a list of strings (model args reach the preview unchecked); NULL: none */
static char *call_keywords(const json_t *args) {
    const json_t *kw = json_get_arr(args, "grep_keywords"), *e;
    strvec_t k = {0};
    json_arr_foreach(kw, i, e) if (json_is_str(e)) strvec_push(&k, json_sv(e));
    char *joined = k.n && k.n == json_len(kw) ? strvec_join(&k, " ") : NULL;
    strvec_free(&k);
    return joined;
}

static void find_head(tc_view_t *v, const json_t *args) {
    tc_head_str(v, "title", "Find");
    tc_head_str(v, "target", json_get_str(args, "query") ? json_get_str(args, "query") : "");
    tc_head_str(v, "targetKind", "query");
}

static json_t *head_meta_span(tc_view_t *v, const char *text, const char *style) {
    json_t *head = tc_view_head(v), *meta = json_get_arr(head, "meta"), *spans = json_arr(), *span = tc_span(text, style);
    if (!meta) json_set(head, "meta", meta = json_arr());
    json_push(spans, span);
    json_push(meta, spans);
    return span;
}

static const char *score_tone(double p) { return p >= 0.7 ? "success" : p >= 0.4 ? "warning" : "muted"; }

/* the native link of a hit's file; virtual documents have none */
static char *hit_href(const char *cwd, const char *rel) {
    if (!cwd || tc_is_url_like(rel)) return NULL;
    char *abs = path_is_absolute(rel) ? xstrdup(rel) : path_join(cwd, rel), *href = tc_file_href(abs);
    free(abs);
    return href;
}

static tui_node_t *hit_node(const json_t *hit, const char *cwd, size_t ranges) {
    const char *rel = json_get_str(hit, "rel") ? json_get_str(hit, "rel") : "", *tone;
    double score = json_get_num(hit, "contentScore", 0);
    char num[32], *href = hit_href(cwd, rel), *title, *judged;
    snprintf(num, sizeof num, "%.2f", score);
    tone = score_tone(score);
    tui_node_t *col = tc_keyed(tui_node_new("col"), rel, "omp.tool.find.hit");
    tui_node_set_str(col, "gap", "xs");
    tui_node_t *row = tc_keyed(tui_node_new("row"), "hit", "omp.tool.file"), *bar = tui_node_new("progress");
    json_t *max = json_obj();
    json_set_int(max, "w", 40);
    title = xasprintf("score %s", num);
    tui_node_set(bar, "value", json_num(score));
    tui_node_set_str(bar, "tone", tone);
    tui_node_set_str(bar, "title", title);
    tui_node_set(bar, "max", max);
    tui_node_add(row, bar);
    tui_node_t *path = tc_spans_node(tc_path_spans(rel, href), NULL);
    tui_node_set(path, "title", json_str_own(pt_sanitize(rel)));
    tui_node_set_str(path, "truncate", "middle");
    tui_node_set_int(path, "lines", 1);
    tui_node_set_int(path, "shrink", 1);
    tui_node_add(row, path);
    json_t *facts = json_arr();
    judged = xasprintf(" \xc2\xb7 %lld lines judged%s", (long long)json_get_int(hit, "linesSeen", 0),
                       json_get_bool(hit, "truncated", false) ? ", partial" : "");
    json_push(facts, tc_span(num, tone));
    json_push(facts, tc_span(judged, "muted"));
    tui_node_t *seen = tc_spans_node(facts, NULL);
    tui_node_set_str(seen, "truncate", "end");
    tui_node_set_int(seen, "lines", 1);
    tui_node_set_int(seen, "shrink", 1);
    tui_node_add(row, seen);
    tui_node_add(col, row);
    const json_t *all = json_get_arr(hit, "ranges"), *r;
    json_arr_foreach(all, i, r) {
        if (i >= ranges) break;
        int64_t start = json_get_int(r, "start", 0);
        char key[48], p[32];
        snprintf(key, sizeof key, "%lld-%lld", (long long)start, (long long)json_get_int(r, "end", 0));
        snprintf(p, sizeof p, "%.2f", json_get_num(r, "p", 0));
        tui_node_t *code = tc_numbered_code(json_get_str(r, "snippet") ? json_get_str(r, "snippet") : "", start, NULL, rel);
        tui_node_set_str(tc_keyed(code, key, NULL), "title", p);
        tui_node_add(col, code);
    }
    free(judged);
    free(title);
    free(href);
    return col;
}

/* an unranked literal match */
static tui_node_t *lexical_node(const json_t *m, const char *cwd) {
    const char *rel = json_get_str(m, "rel") ? json_get_str(m, "rel") : "";
    int64_t line = json_get_int(m, "line", 0);
    char *key = xasprintf("%s:%lld", rel, (long long)line), *href = hit_href(cwd, rel);
    tui_node_t *col = tc_keyed(tui_node_new("col"), key, "omp.tool.search.file");
    tui_node_t *code = tc_numbered_code(json_get_str(m, "snippet") ? json_get_str(m, "snippet") : "", line, NULL, rel);
    tui_node_set_str(col, "gap", "xs");
    tui_node_add(col, tc_path_row(NULL, rel, href, NULL, NULL));
    tui_node_set_bool(code, "wrap", true);
    tui_node_add(col, code);
    free(href);
    free(key);
    return col;
}

static void failure_note(tc_view_t *v, const char *text, size_t *n) {
    char key[24];
    snprintf(key, sizeof key, "fail%zu", (*n)++);
    tc_view_add(v, tc_keyed(tc_note_node(text, "warning"), key, "omp.tool.notice"));
}

static void find_warnings(tc_view_t *v, const json_t *d) {
    const json_t *stats = json_get_obj(d, "stats"), *late = json_get_obj(d, "timeout");
    static const char *const LOST[][2] = {{"failed", "failed"}, {"expired", "ran out of time"}};
    char line[96];
    for (size_t i = 0; i < ARRAY_LEN(LOST); i++) {
        int64_t n = json_get_int(stats, LOST[i][0], 0);
        if (n <= 0) continue;
        snprintf(line, sizeof line, "%lld/%lld requests %s", (long long)n, (long long)json_get_int(stats, "requests", 0), LOST[i][1]);
        head_meta_span(v, line, "warning");
    }
    if (!late) return;
    snprintf(line, sizeof line, "timed out, %lld/%lld passages verified", (long long)json_get_int(late, "verified", 0),
             (long long)json_get_int(late, "passages", 0));
    head_meta_span(v, line, "warning");
}

/* what the search cost, on hover over the foot */
static char *find_stats(const json_t *d) {
    const json_t *stats = json_get_obj(d, "stats");
    strvec_t f = {0};
    if (stats) {
        char *n = tc_count_text(json_get_int(stats, "filesRead", 0), "file");
        strvec_push_own(&f, xasprintf("%s read", n));
        free(n);
    }
    if (json_get(d, "threshold")) strvec_push_own(&f, xasprintf("\xcf\x84 %.2f", json_get_num(d, "threshold", 0)));
    if (stats) {
        char *tok = find_tokens(json_get_num(stats, "inputTokens", 0) + json_get_num(stats, "outputTokens", 0));
        strvec_push_own(&f, xasprintf("%s tokens", tok));
        free(tok);
        strvec_push_own(&f, xasprintf("$%.4f", json_get_num(stats, "cost", 0)));
    }
    if (json_get(d, "elapsedMs")) strvec_push_own(&f, xasprintf("%.1fs", json_get_num(d, "elapsedMs", 0) / 1000.0));
    char *all = strvec_join(&f, " \xc2\xb7 ");
    strvec_free(&f);
    return all;
}

#define FIND_COLLAPSED_HITS 5
#define FIND_RANGES 3

static bool find_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"query", "grep_keywords", "path", NULL};
    static const char *const DETAILS[] = {"query", "hits", "stats", "threshold", "elapsedMs", "timeout", "lexicalFallback", "keywords", NULL};
    const json_t *d = c->has_result ? c->details : NULL, *hits = json_get_arr(d, "hits"), *lexical = json_get_arr(d, "lexicalFallback"), *e;
    char *text = tc_text_of(c->content);
    tc_term_call(v, c, ARGS, DETAILS);
    find_head(v, c->args);
    if (*text && (c->is_error || c->partial || !d)) json_set_str(tc_view_term(v), "text", text);
    if (c->has_result && c->is_error && !json_len(lexical)) {
        tc_inline_error(v, *text ? text : "Unknown error");
        free(text);
        return true;
    }
    if (!hits || c->partial) {
        bool live = c->has_result && c->partial && !c->sealed;
        if (hits) {
            /* its hits are not final */
        } else if (live && *text) {
            json_set_str(head_meta_span(v, text, "muted"), "fx", "shimmer");
        } else {
            char *kw = call_keywords(c->args);
            const char *path = json_get_str(c->args, "path");
            if (kw) tc_head_meta(v, kw);
            if (path && *path) {
                char *in = xasprintf("in %s", path);
                tc_head_meta(v, in);
                free(in);
            }
            free(kw);
        }
        free(text);
        return true;
    }
    const json_t *stats = json_get_obj(d, "stats"), *failures = json_get_arr(stats, "failures");
    const char *cwd = json_get_str(d, "cwd"), *scope = json_get_str(d, "scopePath");
    size_t nh = json_len(hits), nfail = 0, shown = c->expanded ? nh : MIN(nh, FIND_COLLAPSED_HITS);
    if (!nh) {
        tc_head_meta(v, str_eq(json_get_str(d, "coverage"), "unavailable") ? "unavailable" : "0 hits");
        v->tone = c->is_error ? "error" : "warning";
        if (json_len(lexical))
            tc_view_add(v, tc_keyed(tc_note_node("Unranked literal keyword matches (not semantically judged)", "muted"), NULL, "omp.tool.notice"));
        json_arr_foreach(lexical, i, e) tc_view_add(v, lexical_node(e, cwd));
    } else {
        char *a = tc_count_text((int64_t)nh, "hit"), *b = tc_count_text(json_get_int(stats, "filesRead", 0), "file");
        char *counts = xasprintf("%s \xc2\xb7 %s", a, b);
        tc_head_meta(v, counts);
        free(counts);
        free(b);
        free(a);
        if (scope && *scope) {
            char *in = xasprintf("in %s", scope);
            tc_head_meta(v, in);
            free(in);
        }
        v->preview = tc_preview_lines(12);
        for (size_t i = 0; i < shown; i++) tc_view_add(v, hit_node(json_at(hits, i), cwd, c->expanded ? FIND_RANGES : 1));
    }
    find_warnings(v, d);
    if (c->is_error) {
        char *line = xstrndup(text, strcspn(text, "\n"));
        if (*line) failure_note(v, line, &nfail);
        free(line);
    }
    json_arr_foreach(failures, i, e) if (json_is_str(e)) failure_note(v, json_sv(e), &nfail);
    if (nh) {
        strvec_t foot = {0}, words = {0};
        if (nh > shown) strvec_push_own(&foot, xasprintf("%zu more hits", nh - shown));
        json_arr_foreach(json_get_arr(d, "keywords"), i, e) if (json_is_str(e)) strvec_push(&words, json_sv(e));
        if (words.n) {
            char *j = strvec_join(&words, ", ");
            strvec_push_own(&foot, xasprintf("keywords: %s", j));
            free(j);
        }
        strvec_free(&words);
        tui_node_t *n = tc_notes_foot(&foot, NULL);
        if (n) tui_node_set(n, "title", json_str_own(find_stats(d)));
        tc_view_add(v, n);
    }
    free(text);
    return true;
}

static void paint_find(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details;
    const char *text = c->text ? c->text : "";
    const char *aq = json_get_str(c->args, "query");
    if (!c->has_result || (!c->is_error && (c->partial || !d))) {
        strvec_t meta = {0};
        if (!c->has_result) {
            char *kw = call_keywords(c->args);
            if (kw) strvec_push_own(&meta, kw);
            if (json_get_str(c->args, "path") && *json_get_str(c->args, "path"))
                strvec_push_own(&meta, xasprintf("in %s", json_get_str(c->args, "path")));
        } else if (*text) strvec_push(&meta, text);
        char *q = quote_query(aq ? aq : json_get_str(d, "query"));
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = c->spinner, .title = "Find", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = q, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        free(h);
        free(q);
        strvec_free(&meta);
        return;
    }
    if (c->is_error) {
        char *e = tc_error_message(*text ? text : "Unknown error");
        tc_push_wrapped(out, e, width);
        free(e);
        return;
    }
    const json_t *hits = json_get_arr(d, "hits"), *stats = json_get_obj(d, "stats");
    size_t nh = json_len(hits);
    char *desc = quote_query(json_get_str(d, "query"));
    /* find.tsx (omp 19.2): the result head names no scope; the time is elapsedMs in seconds with one decimal */
    char cost[48], thr[32];
    snprintf(cost, sizeof cost, "$%.4f", json_get_num(stats, "cost", 0));
    snprintf(thr, sizeof thr, "\xcf\x84 %.2f", json_get_num(d, "threshold", 0));
    char *dur = json_get(d, "elapsedMs") ? xasprintf("%.1fs", json_get_num(d, "elapsedMs", 0) / 1000.0) : NULL;
    int64_t failed = json_get_int(stats, "failed", 0);
    char *failed_s = NULL;
    if (failed > 0) {
        char *f = xasprintf("%lld/%lld requests failed", (long long)failed, (long long)json_get_int(stats, "requests", 0));
        failed_s = tc_fg(TUI_TC_WARNING, f);
        free(f);
    }
    /* details.timeout: the call's deadline cut verification short */
    char *timeout_s = NULL;
    const json_t *tmo = json_get_obj(d, "timeout");
    if (tmo) {
        char *f = xasprintf("timed out, %lld/%lld passages verified", (long long)json_get_int(tmo, "verified", 0), (long long)json_get_int(tmo, "passages", 0));
        timeout_s = tc_fg(TUI_TC_WARNING, f);
        free(f);
    }
    if (nh == 0) {
        strvec_t meta = {0};
        strvec_push(&meta, "0 hits");
        if (stats) strvec_push(&meta, cost);
        if (dur) strvec_push(&meta, dur);
        if (failed_s) strvec_push(&meta, failed_s);
        if (timeout_s) strvec_push(&meta, timeout_s);
        tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "Find", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = desc, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        const json_t *fallback = json_get_arr(d, "lexicalFallback");
        char *em = tc_empty_message(json_len(fallback) ? "Unranked literal keyword matches (not semantically judged)"
                                                       : "No relevant passages found");
        sb_t b = SB_INIT;
        sb_appendf(&b, "%s\n%s", h, em);
        const json_t *lm;
        json_arr_foreach(fallback, i, lm) { /* every judge request failed: the literal keyword lines */
            char *loc = xasprintf("%s:%lld", json_get_str(lm, "rel") ? json_get_str(lm, "rel") : "", (long long)json_get_int(lm, "line", 0));
            char *ps = tc_styled_path(loc), *sn = tc_replace_tabs(json_get_str(lm, "snippet") ? json_get_str(lm, "snippet") : "");
            char *so = tc_fg(TUI_TC_TOOL_OUTPUT, sn);
            sb_appendf(&b, "\n  %s %s", ps, so);
            free(loc), free(ps), free(sn), free(so);
        }
        json_t *f;
        json_arr_foreach(json_get_arr(stats, "failures"), i, f) if (json_is_str(f)) {
            char *w = tc_fg(TUI_TC_WARNING, json_sv(f));
            sb_appendf(&b, "\n%s", w);
            free(w);
        }
        tc_push_wrapped(out, sb_cstr(&b), width);
        sb_free(&b);
        free(em);
        free(h);
        strvec_free(&meta);
    } else {
        strvec_t meta = {0};
        strvec_push_own(&meta, tc_format_count("hit", (int64_t)nh));
        if (stats) {
            int64_t fr = json_get_int(stats, "filesRead", 0);
            strvec_push_own(&meta, xasprintf("%lld %s read", (long long)fr, fr == 1 ? "file" : "files"));
        }
        if (json_get(d, "threshold")) strvec_push(&meta, thr);
        if (stats) {
            char *tok = find_tokens(json_get_num(stats, "inputTokens", 0) + json_get_num(stats, "outputTokens", 0));
            strvec_push_own(&meta, xasprintf("%s tokens", tok));
            free(tok);
            strvec_push(&meta, cost);
        }
        if (dur) strvec_push(&meta, dur);
        if (failed_s) strvec_push(&meta, failed_s);
        if (timeout_s) strvec_push(&meta, timeout_s);
        char *ov = tc_fg(TUI_TC_TOOL_TITLE, tc_sym("icon.search"));
        tc_status_line_t sl = {.icon_override = ov, .spinner = -1, .title = "Find", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = desc, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        strvec_t items = {0}, rows = {0};
        for (size_t i = 0; i < nh; i++) strvec_push_own(&items, render_hit(json_at(hits, i), c->expanded ? 3 : 1));
        tc_tree_list_ex(&items, c->expanded, 5, c->expanded ? -1 : 12, "hit", &rows);
        if (c->expanded) {
            strvec_t kw = {0};
            json_t *e;
            json_arr_foreach(json_get_arr(d, "keywords"), i, e) if (json_is_str(e)) strvec_push(&kw, json_sv(e));
            char *kj = strvec_join(&kw, ", ");
            char *kl = xasprintf("keywords: %s", kj);
            strvec_push_own(&rows, tc_fg(TUI_TC_DIM, kl));
            free(kl);
            free(kj);
            strvec_free(&kw);
            json_arr_foreach(json_get_arr(stats, "failures"), i, e) if (json_is_str(e)) strvec_push_own(&rows, tc_fg(TUI_TC_WARNING, json_sv(e)));
        }
        tc_fit_headered(h, &rows, width, out);
        strvec_free(&rows);
        strvec_free(&items);
        free(h);
        free(ov);
        strvec_free(&meta);
    }
    free(failed_s);
    free(timeout_s);
    free(dur);
    free(desc);
}

void tc_find_init(void) {
    static const tc_presenter_t PRESENTER = {.present = find_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = paint_find, .animated = true, .inset = true};
    tc_presenter_define("find", &PRESENTER);
    tc_look_define("find", &LOOK);
}
