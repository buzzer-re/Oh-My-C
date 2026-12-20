/* tc_files.c - read (grouped), write and edit cards (port of omp chat/read-tool-group.ts,
 * tools/write.ts, tools/edit.ts and chrome/diff.ts). */
#include "ui/tools/tc.h"

#include "core/fs.h"
#include "tui/components.h"
#include "tools/readsel.h"
#include "tools/outsink.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/markdown.h"

/* ---------- read group ---------- */


/* splitPathAndSel for filesystem paths (list colons folded: `a:20:40,85:100` shows `a` + `20-40,85-100`); an
 * internal URL keeps the simplified split: trailing `:sel` where sel is a line list / raw */
static void split_path_sel(const char *raw, char **path, char **sel) {
    if (!strstr(raw, "://")) {
        read_split_path_sel(raw, path, sel);
        return;
    }
    *path = xstrdup(raw);
    *sel = NULL;
}

bool tc_read_groupable(const json_t *args) {
    const char *p = json_get_str(args, "path");
    if (!p) p = json_get_str(args, "file_path");
    if (!p) return false;
    /* internal URL schemes render full cards in omp, unless their spec is compactTranscript (help://); filesystem /
     * external targets collapse */
    static const char *internal[] = {"skill://", "rule://", "agent://", "local://", "memory://", "omp://",
                                     "proc://", "cfg://", "mcp://", "pr://", "issue://", "jobs://"};
    for (size_t i = 0; i < ARRAY_LEN(internal); i++)
        if (str_starts(p, internal[i])) return false;
    return true;
}

static char *read_status_glyph(const tc_call_t *c) {
    if (!c->has_result || c->partial) return tc_status_icon(TC_ST_PENDING, -1);
    if (c->is_error) return tc_status_icon(TC_ST_ERROR, -1);
    if (c->details && json_get_obj(c->details, "suffixResolution")) return tc_status_icon(TC_ST_WARNING, -1);
    return tc_status_icon(TC_ST_SUCCESS, -1);
}

static bool read_ok(const tc_call_t *c) {
    return c->has_result && !c->partial && !c->is_error && !(c->details && json_get_obj(c->details, "suffixResolution"));
}

/* splitReadQuery: `data.json?q=.items` -> `?q=.items` (the query's start, NULL when none). URLs own their query
 * string and stay whole, as does a `?` inside a file name; READ_QUERY_RE: `?` + word chars + `=`. */
static const char *read_query_start(const char *p) {
    if (tc_is_url_like(p)) return NULL;
    bool long_path = str_starts(p, "\\\\");
    for (const char *q = strchr(p, '?'); q; q = strchr(q + 1, '?')) {
        if (q == p || (long_path && q == p + 2)) continue;
        const char *w = q + 1;
        while (isalnum((unsigned char)*w) || *w == '_') w++;
        if (w > q + 1 && *w == '=') return q;
    }
    return NULL;
}

/* displayInt: an integer sent as a number or a numeric string */
static bool display_int(const json_t *v, long long *out) {
    if (json_is_num(v)) {
        if (!v->is_int) return false;
        *out = (long long)v->u.num.i;
        return true;
    }
    const char *s = json_sv(v);
    if (!s) return false;
    char *e;
    while (isspace((unsigned char)*s)) s++;
    if (!isdigit((unsigned char)s[*s == '-'])) return false;
    *out = strtoll(s, &e, 10);
    while (isspace((unsigned char)*e)) e++;
    return !*e;
}

static const json_t *first_present(const json_t *o, const char *const *keys, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const json_t *v = json_get(o, keys[i]);
        if (!json_is_null(v)) return v;
    }
    return NULL;
}

/* `:start` with `-end` (none: open) */
static char *span_suffix(long long start, bool has_end, long long end) {
    return has_end ? xasprintf(":%lld-%lld", start, end) : xasprintf(":%lld-", start);
}

/* legacyRange: the `:start-end` the foreign range arguments read translates names ("" without them, or when the
 * path's selector already holds a range) */
static char *legacy_range(const json_t *args, const char *sel) {
    if (sel) {
        strvec_t toks = str_split(sel, ":");
        bool ranged = false;
        for (size_t i = 0; i < toks.n && !ranged; i++) {
            const char *t = toks.v[i];
            ranged = isdigit((unsigned char)t[t[0] == 'L' || t[0] == '-']);
        }
        strvec_free(&toks);
        if (ranged) return xstrdup("");
    }
    static const char *const tuple_keys[] = {"view_range", "viewRange", "line_range", "lineRange", "range", "lines"};
    const json_t *rr = first_present(args, tuple_keys, ARRAY_LEN(tuple_keys));
    long long s, e, l;
    if (json_is_str(rr)) {
        char *t = str_trim(json_sv(rr));
        if (*t) {
            char *r = xasprintf(":%s", t + (*t == ':'));
            free(t);
            return r;
        }
        free(t);
    }
    if (json_is_arr(rr) && json_len(rr) >= 1 && display_int(json_at(rr, 0), &s) && s > 0) {
        bool he = json_len(rr) >= 2 ? display_int(json_at(rr, 1), &e) : (e = s, true);
        return span_suffix(s, he && e > 0, e);
    }
    if (json_is_obj(rr)) {
        static const char *const sk[] = {"start", "start_line", "startLine", "from", "offset"};
        static const char *const ek[] = {"end", "end_line", "endLine", "to"};
        bool hs = display_int(first_present(rr, sk, ARRAY_LEN(sk)), &s);
        bool he = display_int(first_present(rr, ek, ARRAY_LEN(ek)), &e);
        bool hl = !he && display_int(json_get(rr, "limit"), &l);
        if (hs || he || hl) {
            if (!hs) s = 1;
            if (he) return span_suffix(s, e != -1, e);
            return span_suffix(s, hl && l > 0, s + l - 1);
        }
    }
    static const char *const sk[] = {"start_line", "startLine", "from"};
    static const char *const ek[] = {"end_line", "endLine", "to"};
    bool hs = display_int(first_present(args, sk, ARRAY_LEN(sk)), &s);
    bool he = display_int(first_present(args, ek, ARRAY_LEN(ek)), &e);
    if (hs || he) {
        if (!hs) s = 1;
        if (he) return span_suffix(s, e != -1, e);
        bool hl = display_int(json_get(args, "limit"), &l);
        return span_suffix(s, hl && l > 0, s + l - 1);
    }
    long long o;
    bool ho = display_int(json_get(args, "offset"), &o);
    bool hl = display_int(json_get(args, "limit"), &l);
    if (!ho && !hl) return xstrdup("");
    if (ho && o < 0 && !hl) return xasprintf(":%lld", o);
    if (!ho) o = 1;
    return hl && l > 0 ? xasprintf(":%lld-%lld", o, o + l - 1) : xasprintf(":%lld", o);
}

/* readPath: the single head and the tree rows paint a read's path alike: dim directory, the name in the file color
 * (a URL whole), muted selectors, then the notes (omp 3f9cb363cf) */
static char *read_path_display(const tc_call_t *c) {
    const char *raw = json_get_str(c->args, "path");
    if (!raw) raw = json_get_str(c->args, "file_path");
    const json_t *sr = c->details ? json_get_obj(c->details, "suffixResolution") : NULL;
    char *path, *sel;
    split_path_sel(raw ? raw : "", &path, &sel);
    if (sr && json_get_str(sr, "to")) {
        free(path);
        path = xstrdup(json_get_str(sr, "to"));
    }
    const char *qs = read_query_start(path);
    char *query = qs ? xstrdup(qs) : NULL;
    if (qs) path[qs - path] = 0;
    char *shown = tc_shorten_path(path);
    sb_t b = SB_INIT;
    if (!*shown) tc_fg_sb(&b, TUI_TC_TOOL_OUTPUT, "\xe2\x80\xa6");
    else if (tc_is_url_like(path)) tc_fg_sb(&b, TC_FILE_NAME_COLOR, shown);
    else {
        char *sp = tc_styled_path(shown);
        sb_append(&b, sp);
        free(sp);
    }
    /* a URL-shaped target links through urlHyperlinkAlways, so a transcript's URL stays clickable */
    if (*shown && tc_is_url_like(path)) {
        char *linked = tc_url_hyperlink_always(path, sb_cstr(&b));
        sb_clear(&b);
        sb_append(&b, linked);
        free(linked);
    }
    if (sel || query) {
        char *s = sel ? xasprintf("%s:%s", query ? query : "", sel) : xstrdup(query);
        tc_fg_sb(&b, TUI_TC_MUTED, s);
        free(s);
    }
    free(query);
    char *legacy = legacy_range(c->args, sel);
    if (*legacy) tc_fg_sb(&b, TUI_TC_MUTED, legacy);
    free(legacy);
    if (sr && json_get_str(sr, "from")) {
        char *f = tc_shorten_path(json_get_str(sr, "from"));
        char *t = xasprintf(" (corrected from %s)", f);
        tc_fg_sb(&b, TUI_TC_DIM, t);
        free(t);
        free(f);
    }
    int64_t conflicts = c->details ? json_get_int(c->details, "conflictCount", 0) : 0;
    if (conflicts > 0) {
        char *t = xasprintf("(%s %lld conflict%s)", tc_sym("status.warning"), (long long)conflicts, conflicts == 1 ? "" : "s");
        sb_putc(&b, ' ');
        tc_fg_sb(&b, TUI_TC_WARNING, t);
        free(t);
    }
    free(shown);
    free(path);
    free(sel);
    return sb_detach(&b);
}

void tc_render_read_group(const tc_call_t *calls, size_t n, int width, strvec_t *out) {
    char *title_b = tc_bold("Read");
    char *title = tc_fg(TUI_TC_TOOL_TITLE, title_b);
    /* the standard prose inset (terminalPaddingX: tui.tight drops it), the tree two cells further in (omp dd7aaca546);
     * wrapped rows hang under their text (omp fa91f73125) */
    int pad = tui_padding_x(1);
    char *bullet_prefix = xasprintf("%*s%s ", pad, "", tc_sym("format.bullet"));
    char *bullet_hang = xasprintf("%*s", tui_visible_width(bullet_prefix), "");
    if (n == 0) {
        tc_wrap_prefixed(bullet_prefix, bullet_hang, title, width, out);
    } else if (n == 1) {
        char *st = read_status_glyph(&calls[0]);
        char *pd = read_path_display(&calls[0]);
        char *prefix = xasprintf("%*s%s ", pad, "", st);
        char *hang = xasprintf("%*s", tui_visible_width(prefix), "");
        char *l = xasprintf("%s %s", title, pd);
        char *t = tc_trim_end(l);
        tc_wrap_prefixed(prefix, hang, t, width, out);
        free(t), free(l), free(hang), free(prefix), free(pd), free(st);
    } else {
        char *cnt = xasprintf(" (%zu)", n);
        char *dc = tc_fg(TUI_TC_DIM, cnt);
        char *head = xasprintf("%s%s", title, dc);
        tc_wrap_prefixed(bullet_prefix, bullet_hang, head, width, out);
        free(head);
        free(dc);
        free(cnt);
        const char *vertical = tc_sym("tree.vertical");
        for (size_t i = 0; i < n; i++) {
            bool end = i + 1 == n;
            const char *connector = end ? tc_sym("tree.last") : tc_sym("tree.branch");
            int cw = tui_visible_width(connector), vw = tui_visible_width(vertical);
            char *conn = tc_fg(TUI_TC_DIM, connector);
            char *prefix = xasprintf("%*s  %s ", pad, "", conn);
            char *cont = end ? xasprintf("%*s  %*s ", pad, "", cw, "") : xasprintf("%*s  %s%*s ", pad, "", vertical, MAX(0, cw - vw), "");
            char *pd = read_path_display(&calls[i]);
            char *st = read_ok(&calls[i]) ? xstrdup("") : read_status_glyph(&calls[i]);
            char *l = xasprintf("%s%s%s", st, *st ? " " : "", pd);
            char *t = tc_trim_end(l);
            tc_wrap_prefixed(prefix, cont, t, width, out);
            free(t), free(l), free(st), free(pd), free(cont), free(prefix), free(conn);
        }
    }
    free(bullet_hang);
    free(bullet_prefix);
    free(title);
    free(title_b);
}

/* displayContent.lineNumbers[i]: 0 for a null (elided) row */
static int64_t line_no_at(const json_t *nums, size_t i) {
    const json_t *v = json_at(nums, i);
    if (!json_is_num(v)) return 0;
    return v->is_int ? v->u.num.i : (int64_t)v->u.num.d;
}

/* isMarkdown: Markdown content, unless the call reads `raw` (the arg, or a `:raw` chunk of a filesystem path's selector;
 * splitTarget keeps an internal URL's selector inside its path, so `skill://x:raw` still draws as Markdown) */
static bool read_result_is_markdown(const tc_call_t *c, const char *raw) {
    if (!str_eq(json_get_str(c->details, "contentType"), "text/markdown") || json_get_bool(c->args, "raw", false)) return false;
    char *path = NULL, *sel = NULL;
    split_path_sel(raw, &path, &sel);
    free(path);
    if (!sel) return true;
    strvec_t chunks = str_split(sel, ":");
    free(sel);
    bool rawsel = false;
    for (size_t i = 0; i < chunks.n; i++)
        if (!strcasecmp(chunks.v[i], "raw")) rawsel = true;
    strvec_free(&chunks);
    return !rawsel;
}

/* readToolRenderer.renderResult for a read that renders full (an internal URL; a Markdown resource): a Markdown cell
 * for Markdown content, else a code cell numbered from details.displayContent, then an Output section with the
 * resolved path and the truncation warning. proc:// and cfg:// reads have their own cards upstream (not ported). */
static bool read_full_card(const tc_call_t *c, int width, strvec_t *out) {
    if (!c->has_result || c->partial) return false;
    const char *raw = json_get_str(c->args, "path");
    if (!raw) raw = json_get_str(c->args, "file_path");
    if (!raw || str_starts(raw, "proc://") || !strncasecmp(raw, "cfg:/", 5)) return false;
    if (c->is_error) {
        /* a failed full-card read: `✘ Read <path>` framing its message in the error color */
        if (tc_read_groupable(c->args)) return false;
        char *msg = tc_text_of(c->content);
        const char *m = *msg ? msg : "Unknown error";
        if (str_starts(m, "Error:")) m += 6 + strspn(m + 6, " \t");
        char *shown = tc_shorten_path(raw);
        char *t = xasprintf("Read %s", shown);
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = t, .title_slot = -1};
        char *header = tc_status_line(&sl);
        tc_section_t sec = {0};
        strvec_t rows = {0};
        tc_split_lines(m, &rows);
        for (size_t i = 0; i < rows.n; i++) {
            char *san = tc_sanitize_line(rows.v[i]);
            strvec_push_own(&sec.lines, tc_fg(TUI_TC_ERROR, san));
            free(san);
        }
        tc_block_t blk = {.header = header, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = width,
                          .pad_left = -1, .pad_right = -1, .border_slot = -1};
        tc_output_block(&blk, out);
        strvec_free(&rows);
        strvec_free(&sec.lines);
        free(header);
        free(t);
        free(shown);
        free(msg);
        return true;
    }
    bool md = read_result_is_markdown(c, raw);
    if (!md && tc_read_groupable(c->args)) return false;
    const json_t *d = c->details, *meta = json_get_obj(d, "meta"), *dc = json_get_obj(d, "displayContent");
    char *text = NULL;
    if (dc && json_get_str(dc, "text")) text = xstrdup(json_get_str(dc, "text"));
    else {
        /* stripOutputNotice, plus an in-body `[N more lines in … to continue]` continuation */
        char *all = tc_text_of(c->content);
        text = out_strip_notice(all, meta);
        free(all);
        char *nt = strstr(text, "\n[");
        while (nt) {
            char *next = strstr(nt + 2, "\n[");
            if (!next) break;
            nt = next;
        }
        if (nt && strstr(nt, " more lines in ") && str_ends(nt, " to continue]")) {
            *nt = 0;
            size_t l = strlen(text);
            while (l && text[l - 1] == '\n') text[--l] = 0;
        }
    }
    /* warning lines: the resolved path, the truncation notice */
    strvec_t warn = {0};
    const char *rp = json_get_str(d, "resolvedPath");
    if (rp) {
        char *sp = tc_shorten_path(rp);
        char *w = xasprintf("%sResolved path: %s%s", tc_sym("format.bracketLeft"), sp, tc_sym("format.bracketRight"));
        strvec_push_own(&warn, tc_fg(TUI_TC_DIM, w));
        free(w);
        free(sp);
    }
    if (json_get_obj(meta, "truncation")) {
        char *wt = out_format_warning(meta);
        if (wt) {
            char *w = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), wt, tc_sym("format.bracketRight"));
            strvec_push_own(&warn, tc_fg(TUI_TC_WARNING, w));
            free(w);
            free(wt);
        }
    }
    char *shown = tc_shorten_path(raw);
    char *t = xasprintf("Read %s", shown);
    char *icon = tc_status_icon(TC_ST_SUCCESS, -1);
    char *tt = tc_fg(TUI_TC_TOOL_TITLE, t);
    char *title = xasprintf("%s %s", icon, tt);
    int iw = tc_block_content_width(width, -1, -1);
    tc_section_t secs[2] = {0};
    if (md) {
        /* renderMarkdownCell: the Markdown wraps at the block's inner width; collapsed rows cap at 12 */
        char *trimmed = str_trim(text);
        if (*trimmed) {
            tui_md_opts_t mo;
            tui_md_opts_default(&mo);
            strvec_t all = {0};
            tui_md_render(text, MAX(20, iw), &mo, &all);
            size_t lim = c->expanded ? all.n : MIN(all.n, (size_t)12);
            for (size_t i = 0; i < lim; i++) strvec_push(&secs[0].lines, all.v[i]);
            if (all.n > lim) {
                char *mi = tc_more_items((int64_t)(all.n - lim), "line");
                char *hint = tc_expand_hint();
                char *hp = tui_strip_ansi(hint);
                char *m = xasprintf("%s %s", mi, hp);
                strvec_push_own(&secs[0].lines, tc_fg(TUI_TC_DIM, m));
                free(m);
                free(hp);
                free(hint);
                free(mi);
            }
            strvec_free(&all);
        }
        free(trimmed);
    } else {
        /* renderCodeCell: highlighted by the path's language, a dim `N ` gutter from displayContent, 12 rows collapsed */
        char *path = NULL, *sel = NULL;
        split_path_sel(raw, &path, &sel);
        char *norm = tc_replace_tabs(text);
        strvec_t rows = {0};
        tc_split_lines(norm, &rows);
        size_t maxl = c->expanded ? rows.n : MIN(rows.n, (size_t)12);
        size_t hidden = rows.n - maxl;
        sb_t vis = SB_INIT;
        for (size_t i = 0; i < maxl; i++) sb_appendf(&vis, "%s%s", i ? "\n" : "", rows.v[i]);
        strvec_t hl = {0};
        /* languageFromPath(splitTarget(raw).path): an internal URL keeps its `:sel` inside the path, so
         * `skill://x/run.py:2-3` has no language (the extension reads `py:2-3`) */
        tc_highlight(sb_cstr(&vis), tui_lang_from_path(path), &hl);
        const json_t *nums = json_get_arr(dc, "lineNumbers");
        int64_t start = dc ? json_get_int(dc, "startLine", 0) : 0;
        int64_t maxv = 0;
        for (size_t i = 0; i < maxl; i++) {
            int64_t n = nums ? line_no_at(nums, i) : dc && start ? start + (int64_t)i : 0;
            if (n > maxv) maxv = n;
        }
        int lnw = 0;
        if (maxv > 0) {
            char nb[24];
            lnw = MAX(2, snprintf(nb, sizeof nb, "%lld", (long long)maxv));
        }
        for (size_t i = 0; i < hl.n; i++) {
            if (!lnw) {
                strvec_push(&secs[0].lines, hl.v[i]);
                continue;
            }
            int64_t n = nums ? line_no_at(nums, i) : start + (int64_t)i;
            char *g = n > 0 ? xasprintf("%*lld ", lnw, (long long)n) : xasprintf("%*s ", lnw, "");
            char *gd = tc_fg(TUI_TC_DIM, g);
            /* wrapPrefixedLine: continuation rows hang under the gutter */
            strvec_t wl = {0};
            tui_wrap_text_with_ansi(hl.v[i], MAX(1, iw - (lnw + 1)), &wl);
            for (size_t k = 0; k < wl.n; k++) {
                if (k == 0) strvec_push_own(&secs[0].lines, xasprintf("%s%s", gd, wl.v[k]));
                else strvec_push_own(&secs[0].lines, xasprintf("%*s%s", lnw + 1, "", wl.v[k]));
            }
            if (!wl.n) strvec_push(&secs[0].lines, gd);
            strvec_free(&wl);
            free(gd);
            free(g);
        }
        if (hidden) {
            char *mi = tc_more_items((int64_t)hidden, "line");
            char *hint = tc_expand_hint();
            char *m = xasprintf("%*s%s %s", lnw ? lnw + 1 : 0, "", mi, hint);
            strvec_push_own(&secs[0].lines, tc_fg(TUI_TC_DIM, m));
            free(m);
            free(hint);
            free(mi);
        }
        strvec_free(&hl);
        sb_free(&vis);
        strvec_free(&rows);
        free(norm);
        free(path);
        free(sel);
    }
    size_t ns = 1;
    char *olabel = NULL;
    if (warn.n) {
        olabel = tc_fg(TUI_TC_TOOL_TITLE, "Output");
        secs[1].label = olabel;
        size_t lim = c->expanded ? warn.n : MIN(warn.n, (size_t)6);
        for (size_t i = 0; i < lim; i++) strvec_push(&secs[1].lines, warn.v[i]);
        ns = 2;
    }
    tc_block_t blk = {.header = title, .state = TC_STATE_SUCCESS, .sections = secs, .nsections = ns, .width = width,
                      .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, out);
    strvec_free(&secs[0].lines);
    strvec_free(&secs[1].lines);
    strvec_free(&warn);
    free(olabel);
    free(title);
    free(tt);
    free(icon);
    free(t);
    free(shown);
    free(text);
    return true;
}

void tc_read(const tc_call_t *c, int width, strvec_t *out) {
    if (read_full_card(c, width, out)) return;
    tc_render_read_group(c, 1, width, out);
}

/* ---------- write ---------- */

static char *count_suffix(int64_t n) {
    if (n <= 0) return xstrdup("");
    char *t = xasprintf(" \xc2\xb7 %lld line%s", (long long)n, n == 1 ? "" : "s");
    char *r = tc_fg(TUI_TC_DIM, t);
    free(t);
    return r;
}

static int64_t count_lines(const char *s) {
    if (!s || !*s) return 0;
    return (int64_t)str_count(s, "\n") + 1;
}

static char *strip_cr(const char *s) {
    sb_t b = SB_INIT;
    for (const char *p = s ? s : ""; *p; p++)
        if (*p != '\r') sb_putc(&b, *p);
    return sb_detach(&b);
}

/* wrapWritePreviewRows: wrap a `<dim gutter> body` row keeping the gutter aligned */
static void wrap_gutter_row(const char *line, int width, strvec_t *out) {
    /* gutter is "\e[..m  N \e[39m" */
    const char *p = line;
    if (*p == 0x1b) {
        const char *m = strchr(p, 'm');
        const char *g = m ? m + 1 : NULL;
        const char *gend = g ? strstr(g, "\x1b[39m") : NULL;
        if (g && gend) {
            bool ok = gend > g;
            for (const char *q = g; q < gend; q++)
                if (!(*q == ' ' || isdigit((unsigned char)*q))) ok = false;
            if (ok) {
                size_t plen = (size_t)(gend + 5 - line);
                int gw = (int)(gend - g);
                char *prefix = xstrndup(line, plen);
                strvec_t wl = {0};
                tui_wrap_text_with_ansi(gend + 5, MAX(1, width - gw), &wl);
                for (size_t i = 0; i < wl.n; i++) {
                    if (i == 0) strvec_push_own(out, xasprintf("%s%s", prefix, wl.v[i]));
                    else {
                        sb_t b = SB_INIT;
                        tui_sb_spaces(&b, gw);
                        sb_append(&b, wl.v[i]);
                        strvec_push_own(out, sb_detach(&b));
                    }
                }
                strvec_free(&wl);
                free(prefix);
                return;
            }
        }
    }
    strvec_push(out, line);
}

static void write_preview(const char *content, const char *lang, bool expanded, strvec_t *out) {
    char *norm = strip_cr(content);
    strvec_t raw = {0};
    tc_split_lines(norm, &raw);
    size_t total = raw.n;
    size_t maxl = expanded ? total : MIN(total, (size_t)6);
    sb_t vis = SB_INIT;
    for (size_t i = 0; i < maxl; i++) {
        if (i) sb_putc(&vis, '\n');
        sb_append(&vis, raw.v[i]);
    }
    strvec_t hl = {0};
    tc_highlight(sb_cstr(&vis), lang, &hl);
    char nb[24];
    int lnw = MAX(3, snprintf(nb, sizeof nb, "%zu", total));
    for (size_t i = 0; i < hl.n; i++) {
        char *g = xasprintf("%*zu ", lnw, i + 1);
        char *gd = tc_fg(TUI_TC_DIM, g);
        char *body = tc_replace_tabs(hl.v[i]);
        strvec_push_own(out, xasprintf("%s%s", gd, body));
        free(body);
        free(gd);
        free(g);
    }
    size_t hidden = total - maxl;
    if (!expanded && hidden > 0) {
        char *m = tc_more_items((int64_t)hidden, "line");
        char *hint = tc_expand_hint();
        char *line = xasprintf("%s %s", m, hint);
        strvec_push_own(out, tc_fg(TUI_TC_DIM, line));
        free(line);
        free(hint);
        free(m);
    }
    strvec_free(&hl);
    sb_free(&vis);
    strvec_free(&raw);
    free(norm);
}

/* ---------- URL write cards (write.tsx cardView + styles/tools/write.ts `write-card`) ---------- */

typedef enum { WC_NONE, WC_MESSAGE, WC_PROC, WC_CFG } wcard_t;

static const char *const CARD_SCHEMES[] = {"agent", "proc", "cfg"};

/* splitScheme: `scheme://rest` (scheme `[a-z][a-z0-9+.-]*`, any case); the rest, NULL when `raw` is no URL */
static const char *url_rest(const char *raw, size_t *scheme_len) {
    if (!isalpha((unsigned char)raw[0])) return NULL;
    size_t i = 1;
    while (isalnum((unsigned char)raw[i]) || raw[i] == '+' || raw[i] == '.' || raw[i] == '-') i++;
    if (strncmp(raw + i, "://", 3)) return NULL;
    *scheme_len = i;
    return raw + i + 3;
}

/* urlCard: result details name the card before the scheme does */
static wcard_t url_card(const char *raw, const json_t *details, const char **target) {
    size_t sl = 0;
    const char *rest = url_rest(raw, &sl);
    *target = rest ? rest : "";
    if (details) {
        if (json_get(details, "message")) return WC_MESSAGE;
        if (json_get(details, "proc")) return WC_PROC;
        if (json_get(details, "cfg")) return WC_CFG;
    }
    if (!rest) return WC_NONE;
    for (size_t k = 0; k < 3; k++)
        if (strlen(CARD_SCHEMES[k]) == sl && !strncasecmp(raw, CARD_SCHEMES[k], sl)) return (wcard_t)(WC_MESSAGE + k);
    return WC_NONE;
}

/* couldBecomeCardUrl: a streaming path that is, or could still become, a card URL */
static bool could_become_card_url(const char *raw) {
    size_t n = strlen(raw);
    for (size_t k = 0; k < 3; k++) {
        char prefix[16];
        size_t pl = (size_t)snprintf(prefix, sizeof prefix, "%s://", CARD_SCHEMES[k]);
        if (!strncasecmp(prefix, raw, MIN(n, pl))) return true;
    }
    return false;
}

/* resultText: every text block, joined by newlines */
static char *result_text(const json_t *content) {
    sb_t b = SB_INIT;
    const json_t *blk;
    json_arr_foreach(content, i, blk) {
        const char *t = str_eq(json_get_str(blk, "type"), "text") ? json_get_str(blk, "text") : NULL;
        if (!t) continue;
        if (b.len) sb_putc(&b, '\n');
        sb_append(&b, t);
    }
    return sb_detach(&b);
}

/* fg(slot, bracketed(s)): `⟦s⟧` */
static char *fg_bracketed(tui_tc_t slot, const char *s) {
    char *b = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), s, tc_sym("format.bracketRight")), *r = tc_fg(slot, b);
    free(b);
    return r;
}

static bool has_text(const char *s) { return strspn(s, " \t\r\n\v\f") != strlen(s); }

/* ErrorText as the card paints it: errorDetail of the cleaned, trimmed message */
static void card_error(const json_t *content, const char *fallback, strvec_t *rows) {
    char *t = result_text(content), *cl = tc_clean_text(*t ? t : fallback), *tr = str_trim(cl);
    strvec_push_own(rows, tc_error_detail(tr));
    free(tr), free(cl), free(t);
}

/* quoteRows: a message quoted behind a dim rail (the tree spine when receipt branches follow, else the quote
 * border); a peer message (`width` > 0) shows whole and wrapped once expanded, a process input keeps a fixed budget */
static void quote_rows(const char *body, bool spine, bool expanded, int width, strvec_t *rows) {
    char *clean = tc_clean_text(body);
    char *rail = tc_fg(TUI_TC_DIM, tc_sym(spine ? "tree.vertical" : "md.quoteBorder"));
    char *prefix = xasprintf("  %s ", rail);
    strvec_t lines = {0}, source = {0};
    tc_split_lines(clean, &lines);
    for (size_t i = 0; i < lines.n; i++)
        if (has_text(lines.v[i])) strvec_push(&source, lines.v[i]);
    bool whole = expanded && width > 0;
    size_t shown = whole ? source.n : MIN(source.n, (size_t)(expanded ? 12 : 3));
    size_t hidden = source.n - shown;
    int content = width > 0 ? MAX(1, width - 4) : 110, cap = MIN(110, content);
    bool cut = false;
    for (size_t i = 0; i < shown; i++) {
        char *tr = str_trim(source.v[i]), *text = tc_replace_tabs(tr);
        if (whole) {
            strvec_t wl = {0};
            tui_wrap_text_with_ansi(text, content, &wl);
            for (size_t k = 0; k < wl.n; k++) {
                char *d = tc_fg(TUI_TC_DIM, wl.v[k]);
                strvec_push_own(rows, xasprintf("%s%s", prefix, d));
                free(d);
            }
            strvec_free(&wl);
        } else {
            cut = cut || tui_visible_width(text) > cap;
            char *t = tui_truncate_to_width(text, cap, NULL), *d = tc_fg(TUI_TC_DIM, t);
            strvec_push_own(rows, xasprintf("%s%s", prefix, d));
            free(d), free(t);
        }
        free(text), free(tr);
    }
    if (hidden > 0 || cut) {
        char *marker = hidden > 0 ? xasprintf("\xe2\x80\xa6 +%zu more lines", hidden) : xstrdup("\xe2\x80\xa6");
        char *hint = expanded ? xstrdup("") : tc_expand_hint();
        char *t = xasprintf("%s%s%s", marker, expanded ? "" : " ", hint), *d = tc_fg(TUI_TC_DIM, t);
        strvec_push_own(rows, xasprintf("%s%s", prefix, d));
        free(d), free(t), free(hint), free(marker);
    }
    strvec_free(&source);
    strvec_free(&lines);
    free(prefix), free(rail), free(clean);
}

/* RECEIPT_TONE */
static tui_tc_t receipt_tone(const char *outcome) {
    return str_eq(outcome, "failed") ? TUI_TC_ERROR : str_eq(outcome, "revived") ? TUI_TC_WARNING : TUI_TC_SUCCESS;
}

/* receiptRows: `├─ to ⟦outcome⟧ — error`, eight while collapsed */
static void receipt_rows(const json_t *receipts, bool expanded, strvec_t *rows) {
    size_t total = json_len(receipts), shown = expanded ? total : MIN(total, (size_t)8);
    for (size_t i = 0; i < shown; i++) {
        const json_t *r = json_at(receipts, i);
        const char *outcome = json_get_str(r, "outcome") ? json_get_str(r, "outcome") : "";
        char *br = tc_fg(TUI_TC_DIM, tc_sym(i == shown - 1 && shown == total ? "tree.last" : "tree.branch"));
        char *to = tc_clean_text(json_get_str(r, "to") ? json_get_str(r, "to") : ""), *tos = tc_fg(TUI_TC_TOOL_OUTPUT, to);
        char *badge = fg_bracketed(receipt_tone(outcome), outcome);
        char *row = xasprintf("  %s %s %s", br, tos, badge);
        const char *err = json_get_str(r, "error");
        if (err && *err) {
            char *ce = tc_clean_text(err), *t = xasprintf("%s %s", tc_sym("format.dash"), ce), *e = tc_fg(TUI_TC_ERROR, t);
            char *joined = xasprintf("%s %s", row, e);
            free(row);
            row = joined;
            free(e), free(t), free(ce);
        }
        strvec_push_own(rows, row);
        free(badge), free(tos), free(to), free(br);
    }
    if (total > shown) {
        char *br = tc_fg(TUI_TC_DIM, tc_sym("tree.last"));
        char *t = xasprintf("\xe2\x80\xa6 %zu more recipients", total - shown), *m = tc_fg(TUI_TC_MUTED, t);
        strvec_push_own(rows, xasprintf("  %s %s", br, m));
        free(m), free(t), free(br);
    }
}

/* CancelledJobs + cancelledRows: `└─ ⏹ ⟦bash⟧ build-42 Build assets 2.0s ⟦cancelled⟧` */
static void cancelled_rows(const json_t *proc, strvec_t *rows) {
    const json_t *outcomes = json_get_arr(proc, "cancelled");
    if (!str_eq(json_get_str(proc, "op"), "cancel") || !json_len(outcomes)) return;
    size_t n = json_len(outcomes);
    for (size_t i = 0; i < n; i++) {
        const json_t *o = json_at(outcomes, i), *job = NULL, *x;
        const char *id = json_get_str(o, "id") ? json_get_str(o, "id") : "";
        const char *status = json_get_str(o, "status") ? json_get_str(o, "status") : "";
        json_arr_foreach(json_get_arr(proc, "jobs"), k, x) if (!job && str_eq(json_get_str(x, "id"), id)) job = x;
        char *br = tc_fg(TUI_TC_DIM, tc_sym(i == n - 1 ? "tree.last" : "tree.branch"));
        char *badge = fg_bracketed(str_eq(status, "cancelled") ? TUI_TC_WARNING : TUI_TC_ERROR, status);
        if (!job) {
            char *cid = tc_clean_text(id), *ids = tc_fg(TUI_TC_TOOL_OUTPUT, cid);
            strvec_push_own(rows, xasprintf("  %s %s %s", br, ids, badge));
            free(ids), free(cid);
        } else {
            const char *js = json_get_str(job, "status") ? json_get_str(job, "status") : "";
            tc_status_t st = str_eq(js, "cancelled") ? TC_ST_ABORTED
                             : str_eq(js, "failed")  ? TC_ST_ERROR
                             : str_eq(js, "running") ? TC_ST_RUNNING
                                                     : TC_ST_SUCCESS;
            char *icon = tc_status_icon(st, -1);
            tui_tc_t tslot = str_eq(js, "failed") ? TUI_TC_ERROR : str_eq(js, "cancelled") ? TUI_TC_WARNING : TUI_TC_ACCENT;
            char *type = fg_bracketed(tslot, json_get_str(job, "type") ? json_get_str(job, "type") : "job");
            char *cid = tc_clean_text(id), *ids = tc_fg(TUI_TC_TOOL_OUTPUT, cid);
            char *cl = tc_clean_text(json_get_str(job, "label") ? json_get_str(job, "label") : ""), *lab = tc_fg(TUI_TC_DIM, cl);
            char *dur = tc_format_duration(json_get_int(job, "durationMs", 0)), *durs = tc_fg(TUI_TC_DIM, dur);
            strvec_push_own(rows, xasprintf("  %s %s %s %s %s %s %s", br, icon, type, ids, lab, durs, badge));
            free(durs), free(dur), free(lab), free(cl), free(ids), free(cid), free(type), free(icon);
        }
        free(badge), free(br);
    }
}

/* the card's head: `icon title: description meta · meta ⟦badge⟧` (meta pre-styled, joined by a dim ` · `); takes `icon` */
static char *card_head(char *icon, const char *title, const char *description, const strvec_t *meta, const strvec_t *badges) {
    sb_t b = SB_INIT;
    sb_append(&b, icon);
    sb_putc(&b, ' ');
    tc_fg_sb(&b, TUI_TC_ACCENT, title);
    if (description && *description) {
        sb_append(&b, ": ");
        tc_fg_sb(&b, TUI_TC_MUTED, description);
    }
    if (meta->n) {
        char *sep = tc_fg(TUI_TC_DIM, " \xc2\xb7 ");
        sb_t m = SB_INIT;
        for (size_t i = 0; i < meta->n; i++) {
            if (i) sb_append(&m, sep);
            sb_append(&m, meta->v[i]);
        }
        sb_putc(&b, ' ');
        tc_fg_sb(&b, TUI_TC_DIM, sb_cstr(&m));
        sb_free(&m);
        free(sep);
    }
    for (size_t i = 0; i < badges->n; i++) {
        sb_putc(&b, ' ');
        sb_append(&b, badges->v[i]);
    }
    free(icon);
    return sb_detach(&b);
}

/* messageView: `✉ IRC ➤ recipient delivered`, the message quoted, receipts on branches */
static void message_card(const tc_call_t *c, const char *target, const char *body, int width, strvec_t *rows) {
    const json_t *d = c->has_result ? json_get_obj(c->details, "message") : NULL;
    const char *who = json_get_str(d, "toLabel");
    if (!who || !*who) who = json_get_str(d, "to");
    if (!who || !*who) who = *target ? target : "\xe2\x80\xa6";
    char *recipient = tc_clean_text(who);
    const json_t *receipts = json_get_arr(d, "receipts");
    size_t nr = json_len(receipts), delivered = 0;
    for (size_t i = 0; i < nr; i++)
        if (!str_eq(json_get_str(json_at(receipts, i), "outcome"), "failed")) delivered++;
    size_t failed = nr - delivered;
    strvec_t meta = {0}, badges = {0};
    if (str_eq(recipient, "all")) strvec_push_own(&meta, tc_fg(TUI_TC_DIM, "broadcast"));
    if (nr == 1) {
        const char *o = json_get_str(json_at(receipts, 0), "outcome") ? json_get_str(json_at(receipts, 0), "outcome") : "";
        strvec_push_own(&meta, tc_fg(receipt_tone(o), o));
    } else if (nr > 1) {
        char buf[48];
        if (delivered) snprintf(buf, sizeof buf, "%zu delivered", delivered), strvec_push_own(&meta, tc_fg(TUI_TC_SUCCESS, buf));
        if (failed) snprintf(buf, sizeof buf, "%zu failed", failed), strvec_push_own(&meta, tc_fg(TUI_TC_ERROR, buf));
    }
    bool error = c->is_error || (failed > 0 && delivered == 0);
    char *icon = !c->has_result ? tc_status_icon(TC_ST_PENDING, -1)
                 : error        ? tc_status_icon(TC_ST_ERROR, -1)
                                : tc_styled_sym("tool.irc", TUI_TC_ACCENT);
    char *title = xasprintf("IRC %s %s", tc_sym("nav.selected"), recipient);
    strvec_push_own(rows, card_head(icon, title, NULL, &meta, &badges));
    if (c->has_result && c->is_error && nr == 0) card_error(c->content, "Message delivery failed.", rows);
    else {
        bool spine = nr > 1 || failed > 0; /* the receipts list follows */
        if (has_text(body)) quote_rows(body, spine, c->expanded, width, rows);
        if (c->has_result && nr == 0) { /* NoteText */
            char *t = result_text(c->content), *cl = tc_clean_text(*t ? t : "No live peers to broadcast to.");
            char *m = tc_fg(TUI_TC_MUTED, cl);
            strvec_push_own(rows, xasprintf("  %s", m));
            free(m), free(cl), free(t);
        }
        if (spine) receipt_rows(receipts, c->expanded, rows);
    }
    free(title);
    strvec_free(&meta);
    free(recipient);
}

/* daemonFacts: a service's state and facts (`ready`, `pid 4123`, `up 13.2s`, `persistent`) */
static void daemon_facts(const json_t *daemon, strvec_t *meta) {
    const char *state = json_get_str(daemon, "state") ? json_get_str(daemon, "state") : "unknown";
    tui_tc_t tone = str_eq(state, "ready") || str_eq(state, "running") ? TUI_TC_SUCCESS
                    : str_eq(state, "failed")                         ? TUI_TC_ERROR
                                                                      : TUI_TC_WARNING;
    strvec_push_own(meta, tc_fg(tone, state));
    if (json_get(daemon, "pid")) strvec_push_own(meta, xasprintf("pid %lld", (long long)json_get_int(daemon, "pid", 0)));
    if (json_get(daemon, "startedAt")) {
        bool exited = json_get(daemon, "exitedAt") != NULL;
        int64_t end = exited ? json_get_int(daemon, "exitedAt", 0) : now_ms();
        char *dur = tc_format_duration(MAX(0, end - json_get_int(daemon, "startedAt", 0)));
        strvec_push_own(meta, xasprintf("%s %s", exited ? "ran" : "up", dur));
        free(dur);
    }
    if (json_get_bool(daemon, "detached", false)) strvec_push(meta, "detached");
    else if (json_get_bool(daemon, "persist", false)) strvec_push(meta, "persistent");
}

/* procView: `✔ Proc stdin|mode|kill <id>` with the service's facts, the input quoted, cancelled jobs */
static void proc_card(const tc_call_t *c, const char *target, const char *content, strvec_t *rows) {
    size_t tl = strlen(target), idl = tl;
    const char *action = "stdin";
    if (tl >= 5 && !strcmp(target + tl - 5, "/kill")) action = "kill", idl = tl - 5;
    else if (tl >= 5 && !strcmp(target + tl - 5, "/mode")) action = "mode", idl = tl - 5;
    char *id = xstrndup(target, idl), *shown = tc_clean_text(*id ? id : "\xe2\x80\xa6");
    const json_t *d = c->has_result && !c->is_error ? json_get_obj(c->details, "proc") : NULL;
    const json_t *daemon = json_get_obj(d, "daemon");
    strvec_t meta = {0}, badges = {0};
    if (daemon) daemon_facts(daemon, &meta);
    else if (str_eq(action, "mode") && content && *content) strvec_push_own(&meta, tc_clean_text(content));
    tc_status_t st = !c->has_result ? TC_ST_PENDING : c->is_error ? TC_ST_ERROR : str_eq(action, "kill") ? TC_ST_ABORTED : TC_ST_SUCCESS;
    char *title = xasprintf("Proc %s %s", action, shown);
    strvec_push_own(rows, card_head(tc_status_icon(st, -1), title, NULL, &meta, &badges));
    if (c->has_result && c->is_error) card_error(c->content, "Process operation failed.", rows);
    else {
        if (content && str_eq(action, "stdin") && has_text(content)) quote_rows(content, false, c->expanded, 0, rows);
        if (d) cancelled_rows(d, rows);
    }
    free(title);
    strvec_free(&meta);
    free(shown), free(id);
}

/* cfgView: `✔ Config: path ⟦persist⟧`, then `previous → value` */
static void cfg_card(const tc_call_t *c, const char *target, const char *content, strvec_t *rows) {
    const json_t *d = c->has_result ? json_get_obj(c->details, "cfg") : NULL;
    size_t tl = strlen(target);
    bool save_suffix = tl >= 5 && !strcmp(target + tl - 5, "/save");
    bool save = json_is_bool(json_get(d, "save")) ? json_get_bool(d, "save", false) : save_suffix;
    char *path;
    if (json_get_str(d, "path")) path = xstrdup(json_get_str(d, "path"));
    else {
        path = xstrndup(target, save_suffix ? tl - 5 : tl);
        for (char *p = path; *p; p++)
            if (*p == '/') *p = '.';
    }
    const char *outcome = json_get_str(d, "outcome");
    strvec_t meta = {0}, badges = {0};
    bool failed = c->has_result && c->is_error;
    if (!failed) {
        strvec_push_own(&badges, fg_bracketed(save ? TUI_TC_ACCENT : TUI_TC_MUTED, save ? "persist" : "session"));
        if (str_eq(outcome, "declined")) strvec_push_own(&badges, fg_bracketed(TUI_TC_WARNING, "declined"));
        if (str_eq(outcome, "unchanged")) strvec_push_own(&badges, fg_bracketed(TUI_TC_MUTED, "unchanged"));
        if (json_get(d, "presetEdit")) strvec_push_own(&badges, fg_bracketed(TUI_TC_WARNING, "preset edit"));
    }
    tc_status_t st = !c->has_result ? TC_ST_PENDING : failed ? TC_ST_ERROR : str_eq(outcome, "declined") ? TC_ST_WARNING : TC_ST_SUCCESS;
    strvec_push_own(rows, card_head(tc_status_icon(st, -1), "Config", path, &meta, &badges));
    if (failed) card_error(c->content, "Settings write failed.", rows);
    else {
        char *trimmed = content ? str_trim(content) : NULL;
        const char *nv = json_get_str(d, "value") ? json_get_str(d, "value") : trimmed ? trimmed : "\xe2\x80\xa6";
        /* looseSpans: a span's surrounding spaces stay unstyled */
        char *next = tc_clean_text(nv), *nt = str_trim(next), *ns = *nt ? tc_fg(TUI_TC_TOOL_OUTPUT, nt) : xstrdup("");
        char *arrow = tc_fg(TUI_TC_DIM, "\xe2\x86\x92");
        if (d) {
            char *prev = tc_clean_text(json_get_str(d, "previous") ? json_get_str(d, "previous") : "");
            char *pt = str_trim(prev), *ps = *pt ? tc_fg(TUI_TC_DIM, pt) : xstrdup("");
            strvec_push_own(rows, xasprintf("  %s %s %s", ps, arrow, ns));
            free(ps), free(pt), free(prev);
        } else strvec_push_own(rows, xasprintf("  %s %s", arrow, ns));
        if (json_get_str(d, "effective")) {
            char *eff = tc_clean_text(json_get_str(d, "effective"));
            char *t = xasprintf("still %s: a higher-precedence layer overrides the saved value", eff), *w = tc_fg(TUI_TC_WARNING, t);
            strvec_push_own(rows, xasprintf("  %s", w));
            free(w), free(t), free(eff);
        }
        free(arrow), free(ns), free(nt), free(next), free(trimmed);
    }
    strvec_free(&badges);
    free(path);
}

/* A write to an `agent://`, `proc://` or `cfg://` URL as its card. True when handled, with no rows while the path
 * streams in and could still become a card URL (only the label is known: the look draws nothing). */
static bool url_write_card(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *pv = json_get(c->args, "file_path");
    if (!json_is_str(pv)) pv = json_get(c->args, "path");
    const char *raw = json_sv(pv);
    if (!c->has_result && raw && !json_get(c->args, "content") && !c->args_complete && could_become_card_url(raw)) return true;
    const char *target;
    wcard_t kind = url_card(raw ? raw : "", c->has_result ? c->details : NULL, &target);
    if (kind == WC_NONE) return false;
    const char *content = json_get_str(c->args, "content");
    strvec_t rows = {0};
    if (kind == WC_MESSAGE) message_card(c, target, content ? content : "", width, &rows);
    else if (kind == WC_PROC) proc_card(c, target, content, &rows);
    else cfg_card(c, target, content, &rows);
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(out, tui_truncate_to_width(rows.v[i], width, NULL));
    strvec_free(&rows);
    return true;
}

void tc_write(const tc_call_t *c, int width, strvec_t *out) {
    if (url_write_card(c, width, out)) return;
    const char *raw = json_get_str(c->args, "path");
    if (!raw) raw = json_get_str(c->args, "file_path");
    if (!raw) raw = "";
    const char *content = json_get_str(c->args, "content");
    char *fp = tc_shorten_path(raw);
    const char *lang = *raw ? tui_lang_from_path(raw) : NULL;
    char *icon = tc_fg(TUI_TC_MUTED, tc_lang_icon(lang ? lang : (*raw ? "text" : NULL)));
    char *path = *fp ? tc_fg(TUI_TC_ACCENT, fp) : tc_fg(TUI_TC_TOOL_OUTPUT, "\xe2\x80\xa6");
    int cw = tc_block_content_width(width, -1, -1);
    strvec_t body = {0};
    char *header, *footer = NULL;
    tc_state_t state;
    int border = TUI_TC_BORDER_MUTED;
    if (!c->has_result) {
        char *desc = xasprintf("%s %s", icon, path);
        /* only a live spinner fills the icon slot, as in Edit's call card */
        tc_status_line_t sl = {.icon = c->spinner >= 0 ? TC_ST_RUNNING : TC_ST_NONE, .spinner = c->spinner, .title = "Write",
                               .title_slot = -1, .description = desc};
        header = tc_status_line(&sl);
        free(desc);
        if (content && *content) {
            /* formatStreamingContent: tail window of the streamed body */
            char *norm = strip_cr(content);
            strvec_t lines = {0};
            tc_split_lines(norm, &lines);
            size_t total = lines.n, start = c->expanded ? 0 : (total > 12 ? total - 12 : 0);
            sb_t vis = SB_INIT;
            for (size_t i = start; i < total; i++) {
                if (i > start) sb_putc(&vis, '\n');
                sb_append(&vis, lines.v[i]);
            }
            strvec_t hl = {0};
            tc_highlight(sb_cstr(&vis), lang, &hl);
            char nb[24];
            int lnw = MAX(3, snprintf(nb, sizeof nb, "%zu", total));
            if (start > 0) {
                char *t = xasprintf("\xe2\x80\xa6 (%zu earlier line%s)", start, start == 1 ? "" : "s");
                strvec_push_own(&body, tc_fg(TUI_TC_DIM, t));
                free(t);
            }
            for (size_t i = 0; i < hl.n; i++) {
                char *g = xasprintf("%*zu ", lnw, start + i + 1);
                char *gd = tc_fg(TUI_TC_DIM, g);
                char *b2 = tc_replace_tabs(hl.v[i]);
                strvec_push_own(&body, xasprintf("%s%s", gd, b2));
                free(b2);
                free(gd);
                free(g);
            }
            /* the label ends with the args: once the content is complete the write is just running */
            if (!c->args_complete) footer = tc_fg(TUI_TC_DIM, "streaming");
            strvec_free(&hl);
            sb_free(&vis);
            strvec_free(&lines);
            free(norm);
        }
        state = TC_STATE_PENDING;
    } else if (c->is_error) {
        char *desc = xasprintf("%s %s", icon, path);
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = "Write", .title_slot = -1, .description = desc};
        header = tc_status_line(&sl);
        free(desc);
        char *et = tc_text_of(c->content);
        char *ed = tc_error_detail(et);
        tc_split_lines(ed, &body);
        free(ed);
        free(et);
        state = TC_STATE_ERROR;
        border = TUI_TC_ERROR;
    } else {
        char *suffix = count_suffix(count_lines(content));
        char *exec = !c->partial && json_get_bool(c->details, "madeExecutable", false)
                         ? xasprintf("%s%s", tc_fg(TUI_TC_DIM, " \xc2\xb7 "), tc_fg(TUI_TC_SUCCESS, "made executable!"))
                         : xstrdup("");
        char *desc = xasprintf("%s %s%s%s", icon, path, suffix, exec);
        char *ov = c->partial ? NULL : tc_styled_sym("tool.write", TUI_TC_ACCENT);
        tc_status_line_t sl = {.icon = c->partial ? TC_ST_RUNNING : TC_ST_NONE, .icon_override = ov, .spinner = c->spinner,
                               .title = "Write", .title_slot = -1, .description = desc};
        header = tc_status_line(&sl);
        free(ov);
        free(desc);
        free(exec);
        free(suffix);
        strvec_t prev = {0};
        if (content) write_preview(content, lang, c->expanded, &prev);
        if (c->partial) {
            char *pt = tc_text_of(c->content);
            if (*pt) {
                char *t = tc_replace_tabs(pt);
                char *tr = tui_truncate_to_width(t, 110, NULL);
                strvec_push_own(&body, tc_fg(TUI_TC_MUTED, tr));
                free(tr);
                free(t);
            }
            free(pt);
        }
        for (size_t i = 0; i < prev.n; i++) strvec_push(&body, prev.v[i]);
        strvec_free(&prev);
        state = c->partial ? TC_STATE_PENDING : TC_STATE_SUCCESS;
    }
    while (body.n && !*body.v[0]) {
        free(body.v[0]);
        memmove(body.v, body.v + 1, (body.n - 1) * sizeof(char *));
        body.n--;
    }
    strvec_t wrapped = {0};
    for (size_t i = 0; i < body.n; i++) wrap_gutter_row(body.v[i], cw, &wrapped);
    tc_section_t sec = {.lines = wrapped};
    tc_block_t blk = {.header = header, .footer_meta = footer, .state = state, .sections = &sec, .nsections = wrapped.n ? 1 : 0,
                      .width = width, .pad_left = -1, .pad_right = -1, .border_slot = border};
    tc_output_block(&blk, out);
    strvec_free(&wrapped);
    strvec_free(&body);
    free(footer);
    free(header);
    free(path);
    free(icon);
    free(fp);
}

/* ---------- diff rendering (chrome/diff.ts) ---------- */

typedef struct {
    char prefix; /* '+', '-', ' ' */
    char *num;   /* may be "" */
    char *content;
} dline_t;

static bool parse_diff_line(const char *line, dline_t *d) {
    if (!line[0] || !strchr("+- ", line[0])) return false;
    const char *p = line + 1;
    const char *q = p;
    while (*q == ' ') q++;
    const char *digits = q;
    while (isdigit((unsigned char)*q)) q++;
    if (q > digits && *q == '|') {
        d->prefix = line[0];
        d->num = xstrndup(p, (size_t)(q - p));
        d->content = xstrdup(q + 1);
        return true;
    }
    /* legacy: "+123 content" or "+content" */
    q = p;
    while (*q == ' ') q++;
    digits = q;
    while (isdigit((unsigned char)*q)) q++;
    d->prefix = line[0];
    if (q > digits && *q == ' ') {
        d->num = xstrndup(p, (size_t)(q - p));
        d->content = xstrdup(q + 1);
    } else {
        d->num = xstrdup("");
        d->content = xstrdup(p);
    }
    return true;
}

static char *visualize_indent(const char *text) {
    size_t n = strspn(text, " \t");
    if (n == 0) return tc_replace_tabs(text);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '\t') sb_append(&b, "\x1b[2m \xe2\x86\x92 \x1b[22m");
        else sb_append(&b, "\x1b[2m\xc2\xb7\x1b[22m");
    }
    char *rest = tc_replace_tabs(text + n);
    sb_append(&b, rest);
    free(rest);
    return sb_detach(&b);
}

/* scripts written without spaces between words (Thai, Lao, Myanmar, Khmer, Tai, CJK, kana, Bopomofo, Yi): one token
 * per character (omp 7f55a89f5a is_unspaced_script) */
static bool unspaced_script(uint32_t cp) {
    return (cp >= 0x0E00 && cp <= 0x0EFF) || (cp >= 0x1000 && cp <= 0x109F) || (cp >= 0x1780 && cp <= 0x17FF) ||
           (cp >= 0x1950 && cp <= 0x19FF) || (cp >= 0x1A20 && cp <= 0x1AAF) || (cp >= 0x2E80 && cp <= 0x2FDF) ||
           (cp >= 0x3000 && cp <= 0x31FF) || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xA000 && cp <= 0xA4CF) || (cp >= 0xA9E0 && cp <= 0xA9FF) || (cp >= 0xAA60 && cp <= 0xAADF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF66 && cp <= 0xFF9F) || (cp >= 0x16FE0 && cp <= 0x16FFF) ||
           (cp >= 0x1AFF0 && cp <= 0x1B16F) || (cp >= 0x20000 && cp <= 0x3FFFF);
}

/* is_word_char for non-ASCII: letters, digits and in-word marks of spaced scripts. Without Unicode property tables the
 * punctuation, symbol and emoji blocks stand for the non-alphanumeric code points; ZWNJ/ZWJ join words */
static bool nonascii_word_char(uint32_t cp) {
    if (unspaced_script(cp)) return false;
    if (cp == 0x200C || cp == 0x200D) return true;
    if ((cp >= 0x80 && cp <= 0xBF && cp != 0xAA && cp != 0xB2 && cp != 0xB3 && cp != 0xB5 && cp != 0xB9 && cp != 0xBA) ||
        cp == 0xD7 || cp == 0xF7)
        return false;
    if ((cp >= 0x2000 && cp <= 0x2BFF) || (cp >= 0x2E00 && cp <= 0x2E7F) || (cp >= 0xFE10 && cp <= 0xFE1F) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
        (cp >= 0xFF3B && cp <= 0xFF40) || (cp >= 0xFF5B && cp <= 0xFF65) || (cp >= 0x1F000 && cp <= 0x1FAFF))
        return false;
    return true;
}

/* word tokens: runs of word chars, runs of whitespace, single punctuation and unspaced-script characters */
static void tokenize(const char *s, strvec_t *out) {
    const char *p = s;
    while (*p) {
        const char *q = p;
        unsigned char c = (unsigned char)*p;
        uint32_t cp;
        size_t cl = c >= 0x80 ? (size_t)utf8_decode(p, strlen(p), &cp) : 1;
        if (!cl) cl = 1;
        if (isspace(c)) {
            while (*q && isspace((unsigned char)*q)) q++;
        } else if (isalnum(c) || c == '_' || (c >= 0x80 && nonascii_word_char(cp))) {
            while (*q) {
                unsigned char d = (unsigned char)*q;
                if (d < 0x80) {
                    if (!(isalnum(d) || d == '_')) break;
                    q++;
                    continue;
                }
                uint32_t dc;
                size_t dl = (size_t)utf8_decode(q, strlen(q), &dc);
                if (!dl || !nonascii_word_char(dc)) break;
                q += dl;
            }
        } else q += cl;
        strvec_push_own(out, xstrndup(p, (size_t)(q - p)));
        p = q;
    }
}

/* diffWords treats whitespace as equal for matching: two tokens match when equal or both whitespace */
static bool tok_eq(const char *a, const char *b) {
    if (!strcmp(a, b)) return true;
    return isspace((unsigned char)a[0]) && isspace((unsigned char)b[0]);
}

/* withinWordBudget (omp 6d1f6ddfa6, 7f42c36046): an estimate of the changed tokens outside the identical ends; ASCII
 * word runs count once, other non-space code points one each. Past 128 the replacement is left unmarked. */
#define WORD_EDIT_BUDGET 128
static bool within_word_budget(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la + lb <= WORD_EDIT_BUDGET) return true;
    size_t end = MIN(la, lb), start = 0, suffix = 0;
    while (start < end && a[start] == b[start]) start++;
    while (suffix < end - start && a[la - 1 - suffix] == b[lb - 1 - suffix]) suffix++;
    if (la + lb - 2 * (start + suffix) <= WORD_EDIT_BUDGET) return true;
    int left = WORD_EDIT_BUDGET;
    const char *sides[2] = {a, b};
    size_t lens[2] = {la, lb};
    for (int s = 0; s < 2; s++) {
        const char *p = sides[s] + start, *e = sides[s] + lens[s] - suffix;
        while (p < e) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '_') {
                while (p < e && (isalnum((unsigned char)*p) || *p == '_')) p++;
            } else if (isspace(c)) {
                p++;
                continue;
            } else {
                uint32_t cp;
                int k = utf8_decode(p, (size_t)(e - p), &cp);
                p += k > 0 ? k : 1;
            }
            if (--left < 0) return false;
        }
    }
    return true;
}

/* changedWordRuns via token LCS: inverse on changed tokens (each side's first change keeps its leading whitespace
 * plain). Each side keeps its exact text; whitespace never counts as a change (diffWords). Identical sides and
 * replacements past the word budget stay unmarked. */
static void intra_line(const char *old_s, const char *new_s, char **rem, char **add) {
    if (!strcmp(old_s, new_s) || !within_word_budget(old_s, new_s)) {
        *rem = xstrdup(old_s);
        *add = xstrdup(new_s);
        return;
    }
    strvec_t a = {0}, b = {0};
    tokenize(old_s, &a);
    tokenize(new_s, &b);
    /* identical ends stay out of the LCS table */
    size_t pre = 0;
    while (pre < a.n && pre < b.n && tok_eq(a.v[pre], b.v[pre])) pre++;
    size_t suf = 0;
    while (suf < a.n - pre && suf < b.n - pre && tok_eq(a.v[a.n - 1 - suf], b.v[b.n - 1 - suf])) suf++;
    size_t n = a.n - pre - suf, m = b.n - pre - suf;
    if (n * m > 250000) {
        *rem = xstrdup(old_s);
        *add = xstrdup(new_s);
        strvec_free(&a);
        strvec_free(&b);
        return;
    }
    char **av = a.v + pre, **bv = b.v + pre;
    int *L = xcalloc((n + 1) * (m + 1), sizeof(int));
#define LL(i, j) L[(i) * (m + 1) + (j)]
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            LL(i, j) = tok_eq(av[i], bv[j]) ? LL(i + 1, j + 1) + 1 : MAX(LL(i + 1, j), LL(i, j + 1));
    sb_t rb = SB_INIT, ab = SB_INIT;
    for (size_t k = 0; k < pre; k++) {
        sb_append(&rb, a.v[k]);
        sb_append(&ab, b.v[k]);
    }
    bool first_r = true, first_a = true;
    size_t i = 0, j = 0;
    /* group consecutive removed/added tokens into parts like jsdiff */
    sb_t pr = SB_INIT, pa = SB_INIT;
#define FLUSH_PARTS()                                                         \
    do {                                                                      \
        if (pr.len) {                                                         \
            const char *v = sb_cstr(&pr);                                     \
            if (first_r) {                                                    \
                size_t ws = strspn(v, " \t");                                 \
                sb_appendn(&rb, v, ws);                                       \
                v += ws;                                                      \
                first_r = false;                                              \
            }                                                                 \
            if (*v) {                                                         \
                char *iv = tui_inverse(v);                                    \
                sb_append(&rb, iv);                                           \
                free(iv);                                                     \
            }                                                                 \
            sb_clear(&pr);                                                    \
        }                                                                     \
        if (pa.len) {                                                         \
            const char *v = sb_cstr(&pa);                                     \
            if (first_a) {                                                    \
                size_t ws = strspn(v, " \t");                                 \
                sb_appendn(&ab, v, ws);                                       \
                v += ws;                                                      \
                first_a = false;                                              \
            }                                                                 \
            if (*v) {                                                         \
                char *iv = tui_inverse(v);                                    \
                sb_append(&ab, iv);                                           \
                free(iv);                                                     \
            }                                                                 \
            sb_clear(&pa);                                                    \
        }                                                                     \
    } while (0)
    while (i < n || j < m) {
        if (i < n && j < m && tok_eq(av[i], bv[j])) {
            FLUSH_PARTS();
            sb_append(&rb, av[i]);
            sb_append(&ab, bv[j]);
            i++;
            j++;
        } else if (j < m && (i == n || LL(i, j + 1) >= LL(i + 1, j))) {
            sb_append(&pa, bv[j++]);
        } else {
            sb_append(&pr, av[i++]);
        }
    }
    FLUSH_PARTS();
#undef FLUSH_PARTS
#undef LL
    for (size_t k = a.n - suf; k < a.n; k++) sb_append(&rb, a.v[k]);
    for (size_t k = b.n - suf; k < b.n; k++) sb_append(&ab, b.v[k]);
    free(L);
    sb_free(&pr);
    sb_free(&pa);
    *rem = sb_detach(&rb);
    *add = sb_detach(&ab);
    strvec_free(&a);
    strvec_free(&b);
}

static char *code_frame(char marker, const char *num, const char *content, int lnw) {
    char *mt = marker == ' ' ? xstrdup("") : xasprintf("%c", marker);
    char *nt = str_trim(num);
    char *g = *mt && *nt ? xasprintf("%s%s", mt, nt) : *nt ? xstrdup(nt) : xstrdup(mt);
    char *r = xasprintf("%*s\xe2\x94\x82%s", lnw + 1, g, content);
    free(g);
    free(nt);
    free(mt);
    return r;
}

void tc_render_diff(const char *diff, const char *path, strvec_t *out) {
    strvec_t lines = {0};
    tc_split_lines(diff ? diff : "", &lines);
    int lnw = 3;
    VEC(dline_t) pl = {0};
    VEC(bool) okv = {0};
    for (size_t i = 0; i < lines.n; i++) {
        dline_t d = {0};
        bool ok = parse_diff_line(lines.v[i], &d);
        if (ok) {
            char *t = str_trim(d.num);
            lnw = MAX(lnw, (int)strlen(t));
            free(t);
        }
        vec_push(&pl, d);
        vec_push(&okv, ok);
    }
    /* context highlighting by language */
    const char *lang = path ? tui_lang_from_path(path) : NULL;
    char **ctx_hl = xcalloc(lines.n + 1, sizeof(char *));
    if (lang && strcmp(lang, "text")) {
        size_t i = 0;
        while (i < lines.n) {
            if (!okv.v[i] || pl.v[i].prefix != ' ' || !strcmp(pl.v[i].content, "...") || !strcmp(pl.v[i].content, "\xe2\x80\xa6")) {
                i++;
                continue;
            }
            size_t j = i;
            sb_t run = SB_INIT;
            while (j < lines.n && okv.v[j] && pl.v[j].prefix == ' ' && strcmp(pl.v[j].content, "...") &&
                   strcmp(pl.v[j].content, "\xe2\x80\xa6")) {
                if (j > i) sb_putc(&run, '\n');
                sb_append(&run, pl.v[j].content);
                j++;
            }
            if (tui_highlight_supported(lang)) {
                strvec_t hl = {0};
                tc_highlight(sb_cstr(&run), lang, &hl);
                for (size_t k = i; k < j && k - i < hl.n; k++) ctx_hl[k] = xstrdup(hl.v[k - i]);
                strvec_free(&hl);
            }
            sb_free(&run);
            i = j;
        }
    }
    char prev[32] = "";
    size_t i = 0;
    while (i < lines.n) {
        if (!okv.v[i]) {
            prev[0] = 0;
            char *t = str_trim(lines.v[i]);
            bool gap = !*t || !strcmp(t, "...") || !strcmp(t, "\xe2\x80\xa6");
            char *rt = tc_replace_tabs(lines.v[i]);
            strvec_push_own(out, tc_fg(TUI_TC_TOOL_DIFF_CONTEXT, gap ? "\xe2\x80\xa6" : rt));
            free(rt);
            free(t);
            i++;
            continue;
        }
        dline_t *d = &pl.v[i];
        if (d->prefix == '-') {
            size_t rs = i;
            while (i < lines.n && okv.v[i] && pl.v[i].prefix == '-') i++;
            size_t re = i, as = i;
            while (i < lines.n && okv.v[i] && pl.v[i].prefix == '+') i++;
            size_t ae = i;
            if (re - rs == 1 && ae - as == 1) {
                /* runs on each side's own text, tabs included, so the indent shows as written (omp 7f42c36046) */
                const char *ro = pl.v[rs].content, *ao = pl.v[as].content;
                char *rl, *al;
                intra_line(ro, ao, &rl, &al);
                char *rv = visualize_indent(rl), *av = visualize_indent(al);
                char *l1 = NULL, *l2 = NULL;
                /* line-number dedup (single-line replacement repeats N) */
                {
                    char *tn = str_trim(pl.v[rs].num);
                    if (!*tn) {
                        prev[0] = 0;
                        l1 = xasprintf("-%s", rv);
                    } else {
                        const char *dn = !strcmp(tn, prev) ? "" : tn;
                        l1 = code_frame('-', dn, rv, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    free(tn);
                    tn = str_trim(pl.v[as].num);
                    if (!*tn) {
                        prev[0] = 0;
                        l2 = xasprintf("+%s", av);
                    } else {
                        const char *dn = !strcmp(tn, prev) ? "" : tn;
                        l2 = code_frame('+', dn, av, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    free(tn);
                }
                strvec_push_own(out, tc_fg(TUI_TC_TOOL_DIFF_REMOVED, l1));
                strvec_push_own(out, tc_fg(TUI_TC_TOOL_DIFF_ADDED, l2));
                free(l1);
                free(l2);
                free(rv);
                free(av);
                free(rl);
                free(al);
            } else {
                for (size_t k = rs; k < ae; k++) {
                    char *v = visualize_indent(pl.v[k].content);
                    char *tn = str_trim(pl.v[k].num);
                    char *l;
                    if (!*tn) {
                        prev[0] = 0;
                        l = xasprintf("%c%s", pl.v[k].prefix, v);
                    } else {
                        l = code_frame(pl.v[k].prefix, !strcmp(tn, prev) ? "" : tn, v, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    strvec_push_own(out, tc_fg(pl.v[k].prefix == '-' ? TUI_TC_TOOL_DIFF_REMOVED : TUI_TC_TOOL_DIFF_ADDED, l));
                    free(l);
                    free(tn);
                    free(v);
                }
            }
            continue;
        }
        char *v = d->prefix == ' ' && ctx_hl[i] ? tc_replace_tabs(ctx_hl[i]) : visualize_indent(d->content);
        char *tn = str_trim(d->num);
        char *l;
        if (!*tn) {
            prev[0] = 0;
            l = xasprintf("%c%s", d->prefix, v);
        } else {
            l = code_frame(d->prefix, !strcmp(tn, prev) ? "" : tn, v, lnw);
            snprintf(prev, sizeof prev, "%s", tn);
        }
        strvec_push_own(out, tc_fg(d->prefix == '+' ? TUI_TC_TOOL_DIFF_ADDED : TUI_TC_TOOL_DIFF_CONTEXT, l));
        free(l);
        free(tn);
        free(v);
        i++;
    }
    for (size_t k = 0; k < pl.n; k++) {
        free(pl.v[k].num);
        free(pl.v[k].content);
        free(ctx_hl[k]);
    }
    free(ctx_hl);
    vec_free(&pl);
    vec_free(&okv);
    strvec_free(&lines);
}

/* ---------- edit ---------- */

static void diff_stats(const char *diff, int *added, int *removed, int *hunks) {
    strvec_t l = {0};
    tc_split_lines(diff, &l);
    *added = *removed = *hunks = 0;
    bool in = false;
    for (size_t i = 0; i < l.n; i++) {
        bool a = l.v[i][0] == '+', r = l.v[i][0] == '-';
        if (a) (*added)++;
        if (r) (*removed)++;
        if ((a || r) && !in) {
            (*hunks)++;
            in = true;
        } else if (!(a || r)) in = false;
    }
    strvec_free(&l);
}

static char *stats_suffix(const char *diff) {
    int a, r, h;
    diff_stats(diff, &a, &r, &h);
    if (!a && !r) return xstrdup("");
    sb_t b = SB_INIT;
    sb_putc(&b, ' ');
    tc_fg_sb(&b, TUI_TC_DIM, tc_sym("format.bracketLeft"));
    if (a) {
        char *t = xasprintf("+%d", a);
        tc_fg_sb(&b, TUI_TC_TOOL_DIFF_ADDED, t);
        free(t);
    }
    if (a && r) tc_fg_sb(&b, TUI_TC_DIM, "/");
    if (r) {
        char *t = xasprintf("-%d", r);
        tc_fg_sb(&b, TUI_TC_TOOL_DIFF_REMOVED, t);
        free(t);
    }
    tc_fg_sb(&b, TUI_TC_DIM, tc_sym("format.bracketRight"));
    return sb_detach(&b);
}

/* truncateEditTitlePath: middle ellipsis */
static char *mid_trunc(const char *s, int maxw) {
    int w = tui_visible_width(s);
    if (maxw < 0 || w <= maxw) return xstrdup(s);
    int cw = maxw - 1;
    if (cw <= 0) return xstrdup("\xe2\x80\xa6");
    int head = cw / 2, tail = cw - head;
    char *h = tui_slice_cols(s, 0, head), *t = tui_slice_cols(s, w - tail, tail);
    char *r = xasprintf("%s\xe2\x80\xa6%s", h, t);
    free(h);
    free(t);
    return r;
}

/* displayPath: an absolute path inside the working directory reads relative to it, anything else home-shortened */
static char *edit_display_path(const char *p, const char *cwd) {
    if (p && cwd && *cwd && path_is_absolute(p)) {
        char *rel = path_relative(cwd, p);
        bool inside = rel && *rel && strncmp(rel, "..", 2) && !path_is_absolute(rel);
        if (inside) return rel;
        free(rel);
    }
    return tc_shorten_path(p ? p : "");
}

static char *edit_header(int width, const char *cwd, const char *title, tc_status_t icon, const char *icon_override,
                         const char *raw_path, const char *rename, const char *suffix) {
    const char *lang = tui_lang_from_path(raw_path);
    char *ic = tc_fg(TUI_TC_MUTED, tc_lang_icon(lang ? lang : "text"));
    char *res = NULL;
    /* build; on overflow rebuild with the path middle-truncated to fit (renderEditHeader, headPath) */
    char *shown = edit_display_path(raw_path, cwd);
    char *tabs = tc_replace_tabs(shown);
    int budget = MAX(0, width - 4 - 1 - 2);
    int pathw = tui_visible_width(tabs);
    for (int attempt = 0; attempt < 2; attempt++) {
        int cap = -1;
        if (attempt == 1) {
            int overflow = tui_visible_width(res) - budget;
            free(res);
            res = NULL;
            int count = MAX(1, (*raw_path ? 1 : 0) + (rename ? 1 : 0));
            cap = MAX(1, (pathw - overflow) / count);
        }
        char *pd = *raw_path ? mid_trunc(tabs, cap) : xstrdup("\xe2\x80\xa6");
        sb_t d = SB_INIT;
        sb_append(&d, ic);
        sb_putc(&d, ' ');
        tc_fg_sb(&d, *raw_path ? TUI_TC_ACCENT : TUI_TC_TOOL_OUTPUT, pd);
        if (rename) {
            char *rs = edit_display_path(rename, cwd);
            char *rt = mid_trunc(rs, cap);
            sb_putc(&d, ' ');
            tc_fg_sb(&d, TUI_TC_DIM, "\xe2\x86\x92");
            sb_putc(&d, ' ');
            tc_fg_sb(&d, TUI_TC_ACCENT, rt);
            free(rt);
            free(rs);
        }
        tc_status_line_t sl = {.icon = icon, .icon_override = icon_override, .spinner = -1, .title = title, .title_slot = -1,
                               .description = sb_cstr(&d)};
        char *line = tc_status_line(&sl);
        res = xasprintf("%s%s", line, suffix ? suffix : "");
        free(line);
        sb_free(&d);
        free(pd);
        if (attempt == 0 && (tui_visible_width(res) - budget <= 0 || pathw <= 1)) break;
    }
    free(tabs);
    free(shown);
    free(ic);
    return res;
}

/* wrapEditRendererLine: wrap diff rows keeping the `N│` gutter */
static void wrap_edit_line(const char *line, int width, strvec_t *out) {
    if (!*line) {
        strvec_push(out, "");
        return;
    }
    /* leading SGR */
    const char *p = line;
    while (p[0] == 0x1b && p[1] == '[') {
        const char *m = p + 2;
        while (*m && (isdigit((unsigned char)*m) || *m == ';')) m++;
        if (*m != 'm') break;
        p = m + 1;
    }
    char *start = xstrndup(line, (size_t)(p - line));
    char *body = xstrdup(p);
    size_t bl = strlen(body);
    if (bl >= 5 && !strcmp(body + bl - 5, "\x1b[39m")) body[bl - 5] = 0;
    /* gutter: spaces, optional +/-, spaces, digits, then │ */
    const char *q = body;
    while (*q == ' ') q++;
    if (*q == '+' || *q == '-') q++;
    while (*q == ' ') q++;
    while (isdigit((unsigned char)*q)) q++;
    if (q == body || !str_starts(q, "\xe2\x94\x82")) {
        tui_wrap_text_with_ansi(line, MAX(1, width), out);
        free(start);
        free(body);
        return;
    }
    char *prefix = xstrndup(body, (size_t)(q - body) + 3);
    int pw = tui_visible_width(prefix);
    strvec_t wl = {0};
    tui_wrap_text_with_ansi(q + 3, MAX(1, width - pw), &wl);
    for (size_t i = 0; i < wl.n; i++) {
        if (i == 0) strvec_push_own(out, xasprintf("%s%s%s\x1b[27m\x1b[39m", start, prefix, wl.v[i]));
        else {
            sb_t b = SB_INIT;
            sb_append(&b, start);
            tui_sb_spaces(&b, MAX(0, pw - 1));
            sb_append(&b, "\xe2\x94\x82");
            sb_append(&b, wl.v[i]);
            sb_append(&b, "\x1b[27m\x1b[39m");
            strvec_push_own(out, sb_detach(&b));
        }
    }
    strvec_free(&wl);
    free(prefix);
    free(start);
    free(body);
}

/* truncateDiffByHunk (head mode) */
static char *truncate_diff(const char *diff, int max_hunks, int max_lines, int *hidden_hunks, int *hidden_lines) {
    strvec_t l = {0};
    tc_split_lines(diff, &l);
    int a, r, hunks;
    diff_stats(diff, &a, &r, &hunks);
    *hidden_hunks = *hidden_lines = 0;
    if ((int)l.n <= max_lines && hunks <= max_hunks) {
        strvec_free(&l);
        return xstrdup(diff);
    }
    /* keep whole segments until budget; change segments count toward hunks */
    strvec_t kept = {0};
    int kept_hunks = 0;
    size_t i = 0;
    while (i < l.n && (int)kept.n < max_lines) {
        bool ch = l.v[i][0] == '+' || l.v[i][0] == '-';
        size_t j = i;
        while (j < l.n && ((l.v[j][0] == '+' || l.v[j][0] == '-') == ch)) j++;
        if (ch) {
            if (kept_hunks >= max_hunks) break;
            kept_hunks++;
        }
        for (size_t k = i; k < j && (int)kept.n < max_lines; k++) strvec_push(&kept, l.v[k]);
        i = j;
    }
    *hidden_hunks = MAX(0, hunks - kept_hunks);
    *hidden_lines = MAX(0, (int)l.n - (int)kept.n);
    char *res = strvec_join(&kept, "\n");
    strvec_free(&kept);
    strvec_free(&l);
    return res;
}

void tc_edit(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *d = c->details;
    const char *detail_path = json_get_str(d, "path");
    const char *raw_path = json_get_str(d, "sourcePath");
    if (!raw_path) raw_path = json_get_str(c->args, "path");
    if (!raw_path) raw_path = json_get_str(c->args, "file_path");
    char *hl_path = NULL;
    if (!raw_path && detail_path) raw_path = detail_path;
    if (!raw_path) {
        /* the first `@@:open path` header of sloppy input, else the first `[PATH#TAG]` header of hashline input */
        const char *in = json_get_str(c->args, "input");
        while (in && (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n')) in++;
        if (in && str_starts(in, "@@:open ")) {
            const char *p = in + 8, *e = p + strcspn(p, "\r\n");
            while (p < e && (*p == ' ' || *p == '\t')) p++;
            while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
            hl_path = xstrndup(p, (size_t)(e - p));
        } else {
            const char *lb = in ? strchr(in, '[') : NULL;
            const char *hash = lb ? strpbrk(lb, "#]") : NULL;
            if (lb && hash) hl_path = xstrndup(lb + 1, (size_t)(hash - lb - 1));
        }
        raw_path = hl_path ? hl_path : "";
    }
    const char *op = json_get_str(c->args, "op");
    if (!op) op = json_get_str(d, "op");
    const char *rename = json_get_str(c->args, "rename");
    if (!rename) rename = json_get_str(d, "move");
    const char *title = str_eq(op, "create") ? "Create" : str_eq(op, "delete") ? "Delete" : "Edit";
    /* rejected operations beside applied ones: error-styled, but the diff landed */
    const char *rejected = json_get_str(d, "rejected");
    bool failed = c->is_error && !rejected;
    const char *diff = failed ? NULL : json_get_str(d, "diff");
    if (diff && !*diff) diff = NULL;

    if (c->has_result && !c->partial && !c->is_error && !diff && (str_eq(op, "delete") || rename)) {
        bool del = str_eq(op, "delete");
        char *ov = tc_styled_sym(del ? "tool.delete" : "tool.move", TUI_TC_ACCENT);
        char *h = edit_header(width, c->cwd, del ? "Delete" : "Move", TC_ST_NONE, ov, raw_path, rename, NULL);
        tc_push_wrapped(out, h, width);
        free(h);
        free(ov);
        free(hl_path);
        return;
    }
    if (!c->has_result) {
        /* pending call: only a live spinner fills the icon slot (a pending hourglass after it stops would read
         * as a step backwards while the edit executes); no body (omc has no streamed diff preview) */
        char *sp = c->spinner >= 0 ? xstrdup(tc_spinner_frame(c->spinner)) : NULL;
        char *h = edit_header(width, c->cwd, title, TC_ST_NONE, sp, raw_path, rename, NULL);
        free(sp);
        tc_block_t blk = {.header = h, .state = TC_STATE_PENDING, .width = width, .pad_left = 0, .pad_right = -1,
                          .border_slot = TUI_TC_BORDER_MUTED};
        tc_output_block(&blk, out);
        free(h);
        free(hl_path);
        return;
    }
    char *suffix = diff ? stats_suffix(diff) : xstrdup("");
    char *ov = !c->is_error && !c->partial ? tc_styled_sym("tool.edit", TUI_TC_ACCENT) : NULL;
    char *header = edit_header(width, c->cwd, title, c->is_error ? TC_ST_ERROR : TC_ST_SUCCESS, ov, raw_path, rename, suffix);
    int inner = MAX(1, width - 2);
    strvec_t body = {0};
    if (failed) {
        const char *et = json_get_str(d, "displayErrorText");
        char *t = et ? xstrdup(et) : json_get_str(d, "errorText") ? xstrdup(json_get_str(d, "errorText")) : tc_text_of(c->content);
        if (*t) {
            char *rt = tc_replace_tabs(t);
            strvec_t el = {0};
            tc_split_lines(rt, &el);
            for (size_t i = 0; i < el.n; i++) strvec_push_own(&body, tc_fg(TUI_TC_ERROR, el.v[i]));
            strvec_free(&el);
            free(rt);
        }
        free(t);
    } else if (diff) {
        int hh = 0, hl = 0;
        char *shown = c->expanded ? xstrdup(diff) : truncate_diff(diff, 8, 40, &hh, &hl);
        strvec_t rd = {0};
        tc_render_diff(shown, raw_path, &rd);
        strvec_t rows = {0};
        size_t complete = 0;
        for (size_t i = 0; i < rd.n; i++) {
            strvec_t w = {0};
            wrap_edit_line(rd.v[i], inner, &w);
            if (c->expanded || rows.n + w.n <= 40) {
                for (size_t k = 0; k < w.n; k++) strvec_push(&rows, w.v[k]);
                complete++;
                strvec_free(&w);
                continue;
            }
            for (size_t k = 0; rows.n < 40 && k < w.n; k++) strvec_push(&rows, w.v[k]);
            strvec_free(&w);
            break;
        }
        if (!c->expanded) hl += (int)(rd.n - complete);
        for (size_t i = 0; i < rows.n; i++) strvec_push(&body, rows.v[i]);
        if (!c->expanded && (hh > 0 || hl > 0)) {
            sb_t r = SB_INIT;
            if (hh > 0) sb_appendf(&r, "%d more hunks", hh);
            if (hl > 0) sb_appendf(&r, "%s%d more lines", hh > 0 ? ", " : "", hl);
            char *t = xasprintf("\xe2\x80\xa6 (%s) ", sb_cstr(&r));
            char *hint = tc_expand_hint();
            char *tt = xasprintf("%s%s", t, hint);
            strvec_push_own(&body, tc_fg(TUI_TC_TOOL_OUTPUT, tt));
            free(tt);
            free(hint);
            free(t);
            sb_free(&r);
        }
        strvec_free(&rows);
        strvec_free(&rd);
        free(shown);
    } else if (d && !str_eq(op, "delete") && !str_eq(op, "create") && !rename) {
        char *p = edit_display_path(detail_path ? detail_path : raw_path, c->cwd);
        char *t = *p ? xasprintf("No changes were made to %s.", p) : xstrdup("No changes were made.");
        strvec_push_own(&body, tc_fg(TUI_TC_DIM, t));
        free(t);
        free(p);
    }
    size_t diff_rows = diff ? body.n : 0;
    if (rejected) {
        char *rt = tc_replace_tabs(rejected);
        strvec_t el = {0};
        tc_split_lines(rt, &el);
        for (size_t i = 0; i < el.n; i++) strvec_push_own(&body, tc_fg(TUI_TC_ERROR, el.v[i]));
        strvec_free(&el);
        free(rt);
    }
    /* diff rows self-wrap; error/no-change rows wrap generically */
    strvec_t wrapped = {0};
    for (size_t i = 0; i < body.n; i++) {
        if (i < diff_rows) strvec_push(&wrapped, body.v[i]);
        else tui_wrap_text_with_ansi(body.v[i], inner, &wrapped);
    }
    while (wrapped.n && !*wrapped.v[0]) {
        free(wrapped.v[0]);
        memmove(wrapped.v, wrapped.v + 1, (wrapped.n - 1) * sizeof(char *));
        wrapped.n--;
    }
    tc_section_t sec = {.lines = wrapped};
    tc_block_t blk = {.header = header, .state = c->is_error ? TC_STATE_ERROR : c->partial ? TC_STATE_PENDING : TC_STATE_SUCCESS,
                      .sections = &sec, .nsections = wrapped.n ? 1 : 0, .width = width, .pad_left = 0, .pad_right = -1,
                      .border_slot = c->is_error ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&wrapped);
    strvec_free(&body);
    free(header);
    free(ov);
    free(suffix);
    free(hl_path);
}
