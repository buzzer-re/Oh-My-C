/* tc_ask.c - ask card (port of omp coding-agent src/ui/styles/tools/ask.ts: the form as it streams in, in a pending
 * frame; answered questions in an outcome-tinted frame, or the fallback text; nothing while the call waits, as the ask
 * panel holds the form). */
#include "ui/tools/tc.h"

#include "text/htmlform.h"
#include "tools/outsink.h"
#include "tui/ansi.h"

#include <ctype.h>
#include <math.h>

#define TIMED_OUT_NOTE "auto-selected after timeout \xe2\x80\x94 not a user choice"
#define NO_ANSWER "(no answer)"
#define COLLAPSED_ITEMS 8
#define COLLAPSED_LINES 3
#define EXPANDED_LINES 12
#define OUTPUT_COLLAPSED 3
#define OUTPUT_EXPANDED 10
#define PREVIEW_WINDOW_ROWS 20 /* frame.ts: a collapsed draft's tail */
#define CAPTION_MAX_ROWS 4     /* a text block of at most this many rows before a field is its caption */

/* wrapPrefixedLine */
void tc_wrap_prefixed(const char *prefix, const char *cont, const char *content, int width, strvec_t *out) {
    int pw = tui_visible_width(prefix), cwd = tui_visible_width(cont);
    if (width <= MAX(pw, cwd)) {
        char *j = xasprintf("%s%s", prefix, content);
        tc_push_wrapped(out, j, width);
        free(j);
        return;
    }
    strvec_t rows = {0};
    tui_wrap_text_with_ansi(content, width - MAX(pw, cwd), &rows);
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(out, xasprintf("%s%s", i ? cont : prefix, rows.v[i]));
    strvec_free(&rows);
}

/* clean (cleanText): model-authored text made safe for a terminal row (no escapes or control characters, tabs expanded) */
char *tc_clean_text(const char *s) {
    size_t n = 0;
    char *a = out_sanitize(s ? s : "", strlen(s ? s : ""), &n);
    char *r = tc_replace_tabs(a);
    free(a);
    return r;
}

#define clean tc_clean_text

static char *one_line(const char *s) {
    char *c = clean(s), *r = hf_one_line(c);
    free(c);
    return r;
}


static char *spaces(int n) { return xasprintf("%*s", MAX(0, n), ""); }

/* capLines: `lines` capped at `limit`, a dim `… N more lines` row standing in for the rest */
static void cap_lines(strvec_t *lines, size_t limit, const char *indent) {
    if (lines->n <= limit) return;
    size_t more = lines->n - limit;
    while (lines->n > limit) free(lines->v[--lines->n]);
    char *cnt = tc_format_count("more line", (int64_t)more), *t = xasprintf("\xe2\x80\xa6 %s", cnt), *d = tc_fg(TUI_TC_DIM, t);
    strvec_push_own(lines, xasprintf("%s%s", indent, d));
    free(cnt), free(t), free(d);
}

/* ---------- form blocks shared with the ask panel (styles/forms/html-form.ts) ---------- */

char *tc_form_sanitize(const char *s) {
    char *t = tui_replace_tabs(s ? s : "");
    sb_t b = SB_INIT;
    for (const char *p = t; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c < 0x20 && c != '\n') || c == 0x7f) continue;
        sb_putc(&b, *p);
    }
    free(t);
    return sb_detach(&b);
}

#define sanitize tc_form_sanitize

/* truncateToWidth (Ellipsis.Unicode): the native truncation resets before the ellipsis only when it copied SGR codes,
 * so a plain string's ellipsis keeps the color it is wrapped in */
char *tc_form_trunc(const char *s, int w, const char *ellipsis) {
    char *r = tui_truncate_to_width(s, MAX(0, w), ellipsis);
    if (s && !strchr(s, '\x1b')) {
        char *at = strstr(r, TUI_RESET);
        if (at) memmove(at, at + strlen(TUI_RESET), strlen(at + strlen(TUI_RESET)) + 1);
    }
    return r;
}

static char *trunc_to(const char *s, int w) { return tc_form_trunc(s, w, NULL); }

static char *fg_bold(tui_tc_t slot, const char *s) {
    char *f = tc_fg(slot, s), *b = tui_bold(f);
    free(f);
    return b;
}

/* table.ts fitColumns: columns shrink to `available` cells proportional to their longest word, then grow toward their
 * natural width */
static void fit_columns(const int *natural, const int *words, size_t count, int available, int *out) {
    int *min = xcalloc(count + 1, sizeof *min);
    long min_total = 0;
    for (size_t i = 0; i < count; i++) min_total += (min[i] = words[i]);
    if (min_total > available) {
        int spare = available - (int)count;
        for (size_t i = 0; i < count; i++) min[i] = 1;
        if (spare > 0) {
            long weight = 0, given = 0;
            for (size_t i = 0; i < count; i++) weight += MAX(0, words[i] - 1);
            for (size_t i = 0; i < count; i++) {
                int grow = weight > 0 ? (int)floor((double)MAX(0, words[i] - 1) / (double)weight * spare) : 0;
                min[i] += grow;
                given += grow;
            }
            for (size_t i = 0; given < spare && i < count; i++, given++) min[i]++;
        }
        min_total = 0;
        for (size_t i = 0; i < count; i++) min_total += min[i];
    }
    long potential = 0;
    for (size_t i = 0; i < count; i++) potential += MAX(0, natural[i] - min[i]);
    long extra = MAX(0, available - min_total), sum = 0;
    for (size_t i = 0; i < count; i++) {
        out[i] = min[i] + (potential > 0 ? (int)floor((double)MAX(0, natural[i] - min[i]) / (double)potential * extra) : 0);
        sum += out[i];
    }
    long remaining = available - sum;
    while (remaining > 0) {
        bool grew = false;
        for (size_t i = 0; i < count && remaining > 0; i++)
            if (out[i] < natural[i]) {
                out[i]++;
                remaining--;
                grew = true;
            }
        if (!grew) break;
    }
    free(min);
}

/* table.ts longestWord: the widest whitespace-separated word, capped at 30 cells */
static int longest_word(const char *s) {
    int best = 0;
    for (const char *p = s; *p;) {
        while (*p && isspace((unsigned char)*p)) p++;
        const char *e = p;
        while (*e && !isspace((unsigned char)*e)) e++;
        if (e > p) best = MAX(best, tui_visible_width_n(p, (size_t)(e - p)));
        p = e;
    }
    return MIN(best, 30);
}

/* the table block (omp 1984760ff6, #21176): columns take their widest line when the table fits, else shrink toward
 * their longest word as markdown tables do; each cell wraps in its column (keeping <br> breaks), a row is as tall as
 * its tallest cell, columns sit two cells apart and the last one is not padded */
void tc_form_table(const hf_block_t *blk, int width, strvec_t *out) {
    size_t count = 0;
    for (size_t r = 0; r < blk->rows.n; r++) count = MAX(count, blk->rows.v[r].n);
    VEC(char **) cells = {0};
    int *natural = xcalloc(count + 1, sizeof *natural), *words = xcalloc(count + 1, sizeof *words),
        *w = xcalloc(count + 1, sizeof *w);
    for (size_t c = 0; c < count; c++) words[c] = 1;
    for (size_t r = 0; r < blk->rows.n; r++) {
        char **row = xcalloc(count + 1, sizeof *row);
        for (size_t c = 0; c < count; c++) {
            if (c < blk->rows.v[r].n) {
                char *t = hf_spans_text(&blk->rows.v[r].v[c]);
                row[c] = sanitize(t);
                free(t);
            } else row[c] = xstrdup("");
            strvec_t ls = str_split(row[c], "\n");
            for (size_t k = 0; k < ls.n; k++) natural[c] = MAX(natural[c], tui_visible_width(ls.v[k]));
            strvec_free(&ls);
            words[c] = MAX(words[c], longest_word(row[c]));
        }
        vec_push(&cells, row);
    }
    int gap = 2, available = width - gap * (int)(count ? count - 1 : 0), total = 0;
    for (size_t c = 0; c < count; c++) total += natural[c];
    if (total <= available) memcpy(w, natural, count * sizeof *w);
    else fit_columns(natural, words, count, available, w);
    sb_t rule = SB_INIT;
    sb_repeat(&rule, "\xe2\x94\x80", width);
    for (size_t r = 0; r < cells.n; r++) {
        bool head = r < blk->header_rows;
        strvec_t *stacks = xcalloc(count + 1, sizeof *stacks);
        size_t height = 1;
        for (size_t c = 0; c < count; c++) {
            strvec_t hard = str_split(cells.v[r][c], "\n");
            for (size_t k = 0; k < hard.n; k++) {
                strvec_t wrapped = {0};
                tui_wrap_text_with_ansi(hard.v[k], MAX(1, w[c]), &wrapped);
                if (!wrapped.n) strvec_push(&stacks[c], "");
                for (size_t q = 0; q < wrapped.n; q++) strvec_push(&stacks[c], wrapped.v[q]);
                strvec_free(&wrapped);
            }
            if (!hard.n) strvec_push(&stacks[c], "");
            while (stacks[c].n > 1 && !*stacks[c].v[stacks[c].n - 1]) free(stacks[c].v[--stacks[c].n]);
            strvec_free(&hard);
            height = MAX(height, stacks[c].n);
        }
        for (size_t l = 0; l < height; l++) {
            sb_t line = SB_INIT;
            for (size_t c = 0; c < count; c++) {
                const char *t = l < stacks[c].n ? stacks[c].v[l] : "";
                char *fit = tui_visible_width(t) > MAX(1, w[c]) ? trunc_to(t, MAX(1, w[c])) : xstrdup(t);
                char *cell = head ? fg_bold(TUI_TC_TEXT, fit) : tc_fg(TUI_TC_MUTED, fit);
                sb_append(&line, cell);
                if (c + 1 < count) sb_appendf(&line, "%*s", MAX(0, w[c] - tui_visible_width(fit)) + gap, "");
                free(cell);
                free(fit);
            }
            char *clipped = tui_visible_width(sb_cstr(&line)) > width ? tui_truncate_to_width(sb_cstr(&line), width, "") : NULL;
            if (clipped) {
                strvec_push_own(out, clipped);
                sb_free(&line);
            } else strvec_push_own(out, sb_detach(&line));
        }
        if (blk->header_rows && r == blk->header_rows - 1) strvec_push_own(out, tc_fg(TUI_TC_DIM, sb_cstr(&rule)));
        for (size_t c = 0; c < count; c++) strvec_free(&stacks[c]);
        free(stacks);
        for (size_t c = 0; c < count; c++) free(cells.v[r][c]);
        free(cells.v[r]);
    }
    sb_free(&rule);
    free(cells.v);
    free(w);
    free(natural);
    free(words);
}

/* streamedHtml: the html of arguments still streaming, cut before an unfinished tag and a trailing partial entity
 * (`&#?\w*$`) */
static char *streamed_html(const char *html) {
    const char *open = strrchr(html, '<'), *close = strrchr(html, '>');
    size_t n = open && (!close || open > close) ? (size_t)(open - html) : strlen(html), e = n;
    while (e && (isalnum((unsigned char)html[e - 1]) || html[e - 1] == '_')) e--;
    if (e && html[e - 1] == '#') e--;
    if (e && html[e - 1] == '&') n = e - 1;
    return xstrndup(html, n);
}

/* the form in untrusted (streamed or model-mangled) call args; NULL until markup arrives */
static hf_form_t *args_form(const json_t *args, bool streaming) {
    const char *html = json_get_str(args, "html");
    if (!html) return NULL;
    char *t = str_trim(html);
    bool blank = !*t;
    free(t);
    if (blank) return NULL;
    if (!streaming) return hf_parse(html);
    char *cut = streamed_html(html);
    hf_form_t *f = hf_parse(cut);
    free(cut);
    return f;
}

/* styled: spans over the `base` color (code keeps the markdown code color); `flat` puts hard breaks on one line */
static char *styled(const hf_spans_t *spans, tui_tc_t base, bool flat) {
    sb_t out = SB_INIT;
    for (size_t i = 0; i < spans->n; i++) {
        char *t = sanitize(spans->v[i].text), *s, *f;
        for (char *p = t; flat && *p; p++)
            if (*p == '\n') *p = ' ';
        switch (spans->v[i].style) {
        case HF_CODE: s = tc_fg(TUI_TC_MD_CODE, t); break;
        case HF_STRONG: s = fg_bold(base, t); break;
        case HF_EM:
            f = tc_fg(base, t);
            s = tc_italic(f);
            free(f);
            break;
        case HF_MARK:
            f = tc_fg(base, t);
            s = xasprintf("\x1b[7m%s\x1b[27m", f);
            free(f);
            break;
        default: s = tc_fg(base, t); break;
        }
        sb_append(&out, s);
        free(s), free(t);
    }
    return sb_detach(&out);
}

static void push_bold_wrapped(strvec_t *out, const hf_spans_t *spans, tui_tc_t base, int width) {
    char *s = styled(spans, base, false), *b = tui_bold(s);
    tc_push_wrapped(out, b, width);
    free(s), free(b);
}

/* draftFieldLines: a draft field's label over its options (preselected ones marked), or its answer well */
static void draft_field_lines(const hf_field_t *f, int width, strvec_t *out) {
    if (f->label.n) {
        char *l = styled(&f->label, TUI_TC_TEXT, false);
        if (f->required) {
            char *e = tc_fg(TUI_TC_ERROR, " *"), *j = xasprintf("%s%s", l, e);
            free(l), free(e);
            l = j;
        }
        tc_push_wrapped(out, l, width);
        free(l);
    }
    if (f->kind == HF_TEXT) {
        char *value;
        if (str_eq(f->type, "password")) {
            sb_t b = SB_INIT;
            for (const char *p = f->value ? f->value : ""; *p; p++)
                if (((unsigned char)*p & 0xC0) != 0x80) sb_append(&b, "\xe2\x80\xa2");
            value = sb_detach(&b);
        } else {
            char *one = hf_one_line(f->value);
            value = sanitize(one);
            free(one);
        }
        char *ph = sanitize(f->placeholder && *f->placeholder ? f->placeholder : "type your answer");
        char *shown = *value ? tc_fg(TUI_TC_MUTED, value) : tc_fg(TUI_TC_DIM, ph), *row = xasprintf("  %s", shown);
        strvec_push_own(out, tui_truncate_to_width(row, width, "\xe2\x80\xa6"));
        free(value), free(ph), free(shown), free(row);
        return;
    }
    for (size_t i = 0; i < f->opts.n; i++) {
        const hf_option_t *o = &f->opts.v[i];
        char *label = styled(&o->label, o->disabled ? TUI_TC_DIM : o->checked ? TUI_TC_MUTED : TUI_TC_TEXT, true);
        const char *sym = f->multi ? (o->checked ? "\xe2\x98\x91" : "\xe2\x98\x90") : o->checked ? "\xe2\x97\x89" : "\xe2\x97\x8b";
        char *glyph = tc_fg(o->checked ? TUI_TC_SUCCESS : TUI_TC_DIM, sym);
        strvec_t rows = {0};
        tc_push_wrapped(&rows, label, MAX(1, width - 4));
        for (size_t k = 0; k < rows.n; k++) strvec_push_own(out, k ? xasprintf("    %s", rows.v[k]) : xasprintf("  %s %s", glyph, rows.v[k]));
        strvec_free(&rows);
        free(label), free(glyph);
    }
    if (f->other) {
        char *glyph = tc_fg(TUI_TC_DIM, f->multi ? "\xe2\x98\x90" : "\xe2\x97\x8b"), *o = tc_fg(TUI_TC_TEXT, "Other: "),
             *d = tc_fg(TUI_TC_DIM, "type your own");
        strvec_push_own(out, xasprintf("  %s %s%s", glyph, o, d));
        free(glyph), free(o), free(d);
    }
}

/* blockLines without media: a context block's rows; a picture stays its loading stand-in */
static void draft_block_lines(const hf_block_t *b, int width, strvec_t *out) {
    switch (b->kind) {
    case HF_B_TEXT:
        if (b->heading) push_bold_wrapped(out, &b->spans, TUI_TC_TEXT, width);
        else {
            char *s = styled(&b->spans, TUI_TC_MUTED, false);
            tc_push_wrapped(out, s, width);
            free(s);
        }
        break;
    case HF_B_LIST:
        for (size_t i = 0; i < b->items.n; i++) {
            char *bullet = b->ordered ? xasprintf("%zu. ", i + 1) : xstrdup("\xe2\x80\xa2 ");
            int bw = tui_visible_width(bullet);
            char *s = styled(&b->items.v[i], TUI_TC_MUTED, false), *lead = tc_fg(TUI_TC_ACCENT, bullet);
            strvec_t rows = {0};
            tc_push_wrapped(&rows, s, MAX(1, width - bw));
            for (size_t k = 0; k < rows.n; k++) strvec_push_own(out, k ? xasprintf("%*s%s", bw, "", rows.v[k]) : xasprintf("%s%s", lead, rows.v[k]));
            strvec_free(&rows);
            free(bullet), free(s), free(lead);
        }
        break;
    case HF_B_PRE: { /* codeLines */
        char *s = sanitize(b->text);
        strvec_t ls = str_split(s, "\n");
        for (size_t i = 0; i < ls.n; i++) {
            char *c = tc_fg(TUI_TC_MD_CODE_BLOCK, ls.v[i]), *t = tui_truncate_to_width(c, MAX(1, width - 2), "\xe2\x80\xa6");
            strvec_push_own(out, xasprintf("  %s", t));
            free(c), free(t);
        }
        strvec_free(&ls);
        free(s);
        break;
    }
    case HF_B_TABLE: tc_form_table(b, width, out); break;
    case HF_B_IMAGE:
    case HF_B_SVG: {
        char *alt = sanitize(b->alt), *plain = xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 loading\xe2\x80\xa6", alt),
             *t = tc_form_trunc(plain, width, "\xe2\x80\xa6");
        strvec_push_own(out, tc_fg(TUI_TC_DIM, t));
        free(alt), free(plain), free(t);
        break;
    }
    case HF_B_FIELD: break;
    }
}

/* draftRows: the draft form's rows, parted as the ask panel parts them */
static void draft_rows(const hf_form_t *form, int width, strvec_t *lines) {
    enum { KEEP_NONE, KEEP_TITLE, KEEP_CAPTION } keep; /* what the next row hangs under */
#define PART(tight) \
    do { \
        if (lines->n && !(tight)) strvec_push(lines, ""); \
    } while (0)
    for (size_t s = 0; s < form->sections.n; s++) {
        const hf_section_t *sec = &form->sections.v[s];
        keep = KEEP_NONE;
        if (sec->title.n) {
            PART(false);
            push_bold_wrapped(lines, &sec->title, TUI_TC_TEXT, width);
            keep = KEEP_TITLE;
        }
        for (size_t b = 0; b < sec->blocks.n; b++) {
            const hf_block_t *blk = &sec->blocks.v[b];
            if (blk->kind == HF_B_FIELD) {
                PART(keep != KEEP_NONE);
                keep = KEEP_NONE;
                draft_field_lines(blk->field, width, lines);
                continue;
            }
            PART(keep == KEEP_TITLE);
            size_t before = lines->n;
            draft_block_lines(blk, width, lines);
            keep = blk->kind == HF_B_TEXT && lines->n - before <= CAPTION_MAX_ROWS ? KEEP_CAPTION : KEEP_NONE;
        }
    }
#undef PART
}

/* the draft form in a pending frame while the arguments stream, its last rows unless expanded */
static void ask_draft(const tc_call_t *c, int width, strvec_t *out) {
    hf_form_t *form = args_form(c->args, !c->args_complete);
    if (!form) return;
    if (form->sections.n) {
        tc_section_t sec = {0};
        draft_rows(form, tc_block_content_width(width, -1, -1), &sec.lines);
        tc_cap_preview(&sec.lines, c->expanded, PREVIEW_WINDOW_ROWS);
        tc_status_line_t sl = {.icon = TC_ST_RUNNING, .spinner = MAX(0, c->spinner), .title = "Ask", .title_slot = -1};
        char *h = tc_status_line(&sl);
        tc_block_t blk = {.header = h, .state = TC_STATE_PENDING, .sections = &sec, .nsections = 1, .width = width,
                          .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_BORDER_MUTED};
        tc_output_block(&blk, out);
        strvec_free(&sec.lines);
        free(h);
    }
    hf_form_free(form);
}

static char *bullets(const char *s, size_t cap) {
    size_t n = MIN(hf_utf16_len(s), cap);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) sb_append(&b, "\xe2\x80\xa2");
    return sb_detach(&b);
}

/* answerLines: a success check before the answer with continuation rows beneath it, or a dim placeholder */
static void answer_lines(const char *shown, int width, bool expanded, strvec_t *out) {
    if (!*shown) {
        char *d = tc_fg(TUI_TC_DIM, NO_ANSWER);
        strvec_push_own(out, xasprintf("   %s", d));
        free(d);
        return;
    }
    char *ic = tc_status_icon(TC_ST_SUCCESS, -1), *prefix = xasprintf(" %s ", ic), *ind = spaces(tui_visible_width(prefix));
    strvec_t rows = {0}, parts = {0};
    tc_split_lines(shown, &parts);
    for (size_t i = 0; i < parts.n; i++) {
        char *t = tc_fg(TUI_TC_TOOL_OUTPUT, parts.v[i]);
        tc_wrap_prefixed(i ? ind : prefix, ind, t, width, &rows);
        free(t);
    }
    cap_lines(&rows, expanded ? OUTPUT_EXPANDED : OUTPUT_COLLAPSED, ind);
    for (size_t i = 0; i < rows.n; i++) strvec_push(out, rows.v[i]);
    strvec_free(&rows), strvec_free(&parts);
    free(ic), free(prefix), free(ind);
}

static bool is_password(const hf_form_t *form, const char *name) {
    for (size_t i = 0; form && i < form->fields.n; i++) {
        const hf_field_t *f = form->fields.v[i];
        if (f->kind == HF_TEXT && str_eq(f->type, "password") && *f->name && str_eq(f->name, name)) return true;
    }
    return false;
}

static void ask_result(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *answers = json_get_arr(c->details, "answers");
    if (!answers) {
        char *t0 = tc_text_of(c->content), *t = clean(t0);
        tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "Ask", .title_slot = -1};
        char *h = tc_status_line(&sl);
        char *td = *t ? tc_fg(TUI_TC_DIM, t) : NULL;
        char *all = td ? xasprintf("%s\n%s", h, td) : xstrdup(h);
        tc_push_wrapped(out, all, width);
        free(all), free(td), free(h), free(t), free(t0);
        return;
    }
    int cw = tc_block_content_width(width, -1, -1);
    bool timed_out = json_get_bool(c->details, "timedOut", false);
    hf_form_t *form = args_form(c->args, false);
    char *ov = timed_out ? NULL : tc_styled_sym("tool.ask", TUI_TC_ACCENT);
    tc_status_line_t sl = {.icon = TC_ST_WARNING, .icon_override = ov, .spinner = -1, .title = "Ask", .title_slot = -1};
    char *h = tc_status_line(&sl);
    tc_section_t sec = {0};
    const json_t *a;
    json_arr_foreach(answers, i, a) {
        const char *q = json_get_str(a, "question"), *ans = json_get_str(a, "answer");
        if (!q || !ans) continue;
        const char *name = json_get_str(a, "name");
        char *ql = one_line(q), *qt = tc_fg(TUI_TC_TEXT, ql);
        tc_wrap_prefixed(" ", " ", qt, cw, &sec.lines);
        char *shown = is_password(form, name ? name : "") ? bullets(ans, 12) : clean(ans);
        answer_lines(shown, cw, c->expanded, &sec.lines);
        free(ql), free(qt), free(shown);
        /* notes on the selected options of this answer (detailsNotes / notesForAnswer) */
        strvec_t note_lines = {0};
        const json_t *nt;
        json_arr_foreach(json_get_arr(c->details, "notes"), j, nt) {
            const char *nn = json_get_str(nt, "name"), *nq = json_get_str(nt, "question"),
                       *no = json_get_str(nt, "option"), *nx = json_get_str(nt, "text");
            if (!nn || !nq || !no || !nx || !json_is_str(json_get(nt, "value"))) continue;
            if (!str_eq(nn, name ? name : "") || !str_eq(nq, q)) continue;
            char *ol = one_line(no), *xl = one_line(nx), *label = xasprintf("\xe2\x9c\x8e %s: %s", ol, xl);
            char *m = tc_fg(TUI_TC_MUTED, label), *it = tc_italic(m);
            tc_wrap_prefixed("   ", "   ", it, cw, &note_lines);
            free(ol), free(xl), free(label), free(m), free(it);
        }
        cap_lines(&note_lines, c->expanded ? OUTPUT_EXPANDED : OUTPUT_COLLAPSED, "   ");
        for (size_t k = 0; k < note_lines.n; k++) strvec_push(&sec.lines, note_lines.v[k]);
        strvec_free(&note_lines);
    }
    if (timed_out) {
        char *d = tc_fg(TUI_TC_DIM, TIMED_OUT_NOTE);
        tc_wrap_prefixed(" ", " ", d, cw, &sec.lines);
        free(d);
    }
    tc_block_t blk = {.header = h, .state = timed_out ? TC_STATE_WARNING : TC_STATE_SUCCESS, .sections = &sec,
                      .nsections = sec.lines.n ? 1 : 0, .width = width, .pad_left = -1, .pad_right = -1,
                      .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&sec.lines);
    free(h), free(ov);
    hf_form_free(form);
}

void tc_ask(const tc_call_t *c, int width, strvec_t *out) {
    if (c->has_result) ask_result(c, width, out);
    else if (!c->exec_started) ask_draft(c, width, out);
}
