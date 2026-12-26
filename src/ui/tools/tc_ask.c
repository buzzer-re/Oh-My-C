/* tc_ask.c - ask (port of omp ui/tools/ask.tsx and ui/styles/tools/ask.ts): the form as it streams in, unanswerable, in a
 * pending frame; nothing in a terminal while the call waits, as the ask panel holds the form; then each question over its
 * answer (passwords masked) with the notes on its options in an outcome-tinted frame, or the fallback text. */
#include "text/htmlform.h"
#include "tools/outsink.h"
#include "tui/ansi.h"
#include "tui/native/backend.h"
#include "ui/tools/tc_common.h"

#include <ctype.h>
#include <math.h>

#define TIMED_OUT_NOTE "auto-selected after timeout \xe2\x80\x94 not a user choice"
#define NO_ANSWER "(no answer)"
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

/* the html of untrusted (streamed or model-mangled) call args as far as it can be parsed (owned); NULL until markup arrives */
static char *args_html(const json_t *args, bool streaming) {
    const char *html = json_get_str(args, "html");
    if (!html || !html[strspn(html, " \t\r\n\v\f")]) return NULL;
    return streaming ? streamed_html(html) : xstrdup(html);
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

void tc_form_title(const hf_spans_t *title, int width, strvec_t *out) { push_bold_wrapped(out, title, TUI_TC_TEXT, width); }

/* codeLines: indented two cells; a line wider than the room wraps under the indent, or is `cut` */
static void code_lines(const char *text, int width, bool cut, strvec_t *out) {
    char *s = sanitize(text);
    strvec_t ls = str_split(s, "\n");
    for (size_t i = 0; i < ls.n; i++) {
        char *c = tc_fg(TUI_TC_MD_CODE_BLOCK, ls.v[i]);
        strvec_t rows = {0};
        if (cut) strvec_push_own(&rows, tui_truncate_to_width(c, MAX(1, width - 2), "\xe2\x80\xa6"));
        else tc_push_wrapped(&rows, c, width - 2);
        for (size_t r = 0; r < rows.n; r++) strvec_push_own(out, xasprintf("  %s", rows.v[r]));
        strvec_free(&rows);
        free(c);
    }
    strvec_free(&ls);
    free(s);
}

void tc_form_block_lines(const hf_block_t *b, int width, strvec_t *out) {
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
    case HF_B_PRE: code_lines(b->text, width, false, out); break;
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
            tc_form_title(&sec->title, width, lines);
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
            if (blk->kind == HF_B_PRE && !form->cards.n) code_lines(blk->text, width, true, lines);
            else tc_form_block_lines(blk, width, lines);
            keep = blk->kind == HF_B_TEXT && lines->n - before <= CAPTION_MAX_ROWS ? KEEP_CAPTION : KEEP_NONE;
        }
    }
    for (size_t k = 0; k < form->cards.n; k++) { /* a deck's cards: their content over what the sides mean */
        const hf_card_t *c = &form->cards.v[k];
        PART(false);
        for (size_t b = 0; b < c->blocks.n; b++) tc_form_block_lines(&c->blocks.v[b], width, lines);
        char *no = sanitize(c->no), *yes = sanitize(c->yes), *left = xasprintf("\xe2\x86\x90 %s", no), *right = xasprintf("%s \xe2\x86\x92", yes),
             *red = tc_fg(TUI_TC_ERROR, left), *green = tc_fg(TUI_TC_SUCCESS, right);
        strvec_push_own(lines, xasprintf("%s   %s", red, green));
        free(no), free(yes), free(left), free(right), free(red), free(green);
    }
#undef PART
}

/* the draft form in a pending frame while the arguments stream, its last rows unless expanded */
static void draft_paint(const tc_facts_t *p, const char *html, strvec_t *out) {
    hf_form_t *form = hf_parse(html);
    tc_section_t sec = {0};
    draft_rows(form, tc_block_content_width(p->width, -1, -1), &sec.lines);
    tc_cap_preview(&sec.lines, p->expanded, PREVIEW_WINDOW_ROWS);
    tc_status_line_t sl = {.icon = TC_ST_RUNNING, .spinner = MAX(0, p->spinner), .title = "Ask", .title_slot = -1};
    char *h = tc_status_line(&sl);
    tc_block_t blk = {.header = h, .state = TC_STATE_PENDING, .sections = &sec, .nsections = 1, .width = p->width,
                      .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&sec.lines);
    free(h);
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

/* ---------- the presenter ---------- */

static void ask_head(tc_view_t *v, const char *question, size_t n, const char *noun) {
    char *q = question ? one_line(question) : NULL;
    tc_head_str(v, "title", "Ask");
    if (q && *q) tc_head_str(v, "target", q);
    tc_head_str(v, "targetKind", "text");
    if (n > 1) {
        char *t = tc_format_count(noun, (int64_t)n);
        tc_head_meta(v, t);
        free(t);
    }
    free(q);
}

/* the question of the first named field; `n` counts them */
static const char *first_question(const hf_form_t *form, size_t *n) {
    const char *first = NULL;
    *n = 0;
    for (size_t i = 0; form && i < form->fields.n; i++) {
        const hf_field_t *f = form->fields.v[i];
        if (!*f->name) continue;
        if (!(*n)++) first = f->question;
    }
    return first;
}

json_t *tc_form_spans(const hf_spans_t *spans) {
    static const char *const STYLE[] = {[HF_PLAIN] = NULL, [HF_CODE] = "code", [HF_STRONG] = "strong", [HF_EM] = "em", [HF_MARK] = "mark"};
    json_t *out = json_arr();
    for (size_t i = 0; i < spans->n; i++) json_push(out, tc_span(spans->v[i].text, STYLE[spans->v[i].style]));
    return out;
}

static tui_node_t *stack(const char *key, const char *role, const char *gap) {
    tui_node_t *n = tc_keyed(tui_node_new("col"), key, NULL);
    if (role) tui_node_set_str(n, "role", role);
    tui_node_set_str(n, "gap", gap);
    return n;
}

/* a draft field: its label over its options (preselected ones marked), or its answer well */
static tui_node_t *draft_field(const hf_field_t *f) {
    char *key = xasprintf("q%zu", f->index);
    tui_node_t *col = stack(key, "omp.ask.field", "xs");
    free(key);
    if (f->label.n) {
        json_t *label = tc_form_spans(&f->label);
        if (f->required) json_push(label, tc_span(" *", "error"));
        tui_node_add(col, tc_keyed(tc_spans_role("omp.ask.label", label, "word"), "label", NULL));
    }
    if (f->kind == HF_TEXT) {
        size_t chars = 0;
        for (const char *p = f->value ? f->value : ""; *p; p++) chars += ((unsigned char)*p & 0xC0) != 0x80;
        char *value = str_eq(f->type, "password") ? bullets(f->value ? f->value : "", chars) : hf_one_line(f->value);
        const char *hint = f->placeholder && *f->placeholder ? f->placeholder : "type your answer";
        tui_node_t *well = tc_spans_role("omp.ask.fold.well", *value ? tc_spans(value, "muted") : tc_spans(hint, "dim"), NULL);
        tui_node_set_int(well, "lines", 1);
        tui_node_set_str(well, "truncate", "end");
        tui_node_add(col, tc_keyed(well, "well", NULL));
        free(value);
        return col;
    }
    const char *role = f->multi ? "omp.ask.check" : "omp.ask.option";
    tui_node_t *list = tc_keyed(tui_node_new("list"), "options", NULL);
    tui_node_set_str(list, "role", "omp.ask.options");
    for (size_t i = 0; i < f->opts.n; i++) {
        const hf_option_t *o = &f->opts.v[i];
        char *id = xasprintf("o%zu", i);
        tui_node_t *item = tc_keyed(tui_node_new("item"), id, NULL);
        tui_node_set_str(item, "role", role);
        tui_node_set(item, "label", tc_form_spans(&o->label));
        if (o->disabled) tui_node_set_bool(item, "disabled", true);
        if (o->checked && f->multi) tui_node_set_str(item, "icon", "check");
        if (o->checked) tui_node_set_str(item, "tone", "accent");
        tui_node_add(list, item);
        free(id);
    }
    if (f->other) {
        tui_node_t *item = tc_keyed(tui_node_new("item"), "other", NULL);
        tui_node_set_str(item, "role", role);
        tui_node_set(item, "label", tc_spans("Other\xe2\x80\xa6", NULL));
        tui_node_add(list, item);
    }
    tui_node_add(col, list);
    return col;
}

static tui_node_t *form_table(const hf_block_t *b) {
    size_t width = 0;
    json_t *cols = json_arr(), *rows = json_arr();
    for (size_t r = 0; r < b->rows.n; r++) width = MAX(width, b->rows.v[r].n);
    for (size_t c = 0; c < width; c++) {
        json_t *col = json_obj();
        json_set(col, "id", json_str_own(xasprintf("c%zu", c)));
        json_set(col, "head", b->header_rows && c < b->rows.v[0].n ? tc_form_spans(&b->rows.v[0].v[c]) : json_arr());
        json_push(cols, col);
    }
    for (size_t r = b->header_rows; r < b->rows.n; r++) {
        json_t *row = json_obj(), *cells = json_obj();
        for (size_t c = 0; c < b->rows.v[r].n; c++) {
            char *id = xasprintf("c%zu", c);
            json_set(cells, id, tc_form_spans(&b->rows.v[r].v[c]));
            free(id);
        }
        json_set(row, "id", json_str_own(xasprintf("r%zu", r - b->header_rows)));
        json_set(row, "cells", cells);
        json_push(rows, row);
    }
    tui_node_t *n = tui_node_new("table");
    tui_node_set(n, "cols", cols);
    tui_node_set(n, "rows", rows);
    return n;
}

/* An `<svg>` as a fence Tern draws as it grows: `open`, the one the streaming args may still be writing, is an open fence
 * short of its end tags, so each update extends the last. */
static tui_node_t *draft_svg(const hf_block_t *b, bool open) {
    size_t n = strlen(b->markup);
    while (open && n) {
        size_t e = n;
        while (e && isspace((unsigned char)b->markup[e - 1])) e--;
        size_t at = e;
        while (at && b->markup[at - 1] != '<' && (at == e || b->markup[at - 1] != '>')) at--;
        if (!e || b->markup[e - 1] != '>' || at < 1 || b->markup[at - 1] != '<' || b->markup[at] != '/') break;
        n = at - 1;
    }
    while (open && n && isspace((unsigned char)b->markup[n - 1])) n--;
    char *text = xasprintf(open ? "```svg\n%.*s" : "```svg\n%.*s\n```", (int)n, b->markup);
    tui_node_t *md = tc_text_node("md", text);
    tui_node_set_bool(md, "stream", open);
    free(text);
    return md;
}

/* a draft content block; a picture is its stand-in */
static tui_node_t *draft_block(const hf_block_t *b, bool open) {
    tui_node_t *n;
    const char *role = "omp.ask.text";
    switch (b->kind) {
    case HF_B_LIST:
        n = tui_node_new("col");
        role = "omp.ask.bullets";
        tui_node_set_str(n, "gap", "xs");
        for (size_t i = 0; i < b->items.n; i++) {
            char *mark = b->ordered ? xasprintf("%zu.", i + 1) : xstrdup("\xe2\x80\xa2");
            json_t *spans = tc_spans(mark, "muted"), *item = tc_form_spans(&b->items.v[i]);
            json_push(spans, tc_span(" ", NULL));
            while (json_len(item)) json_push(spans, json_arr_remove(item, 0));
            tui_node_add(n, tc_spans_role("omp.ask.text", spans, "word"));
            json_free(item);
            free(mark);
        }
        break;
    case HF_B_PRE: {
        if (b->mermaid) {
            char *source = str_trim(b->text), *fence = xasprintf("```mermaid\n%s\n```", source);
            n = tc_text_node("md", fence);
            role = "omp.ask.figure";
            free(fence), free(source);
            break;
        }
        char *t = tc_replace_tabs(b->text);
        n = tc_text_node("code", t);
        role = "omp.ask.pre";
        tui_node_set_bool(n, "wrap", true);
        free(t);
        break;
    }
    case HF_B_TABLE:
        n = form_table(b);
        role = "omp.ask.table";
        break;
    case HF_B_SVG:
        n = draft_svg(b, open);
        role = "omp.ask.figure";
        break;
    case HF_B_IMAGE: {
        char *label = xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 loading\xe2\x80\xa6", b->alt ? b->alt : "");
        n = tc_spans_node(tc_spans(label, "muted"), NULL);
        tui_node_set_str(n, "truncate", "end");
        free(label);
        break;
    }
    default:
        n = tc_spans_node(tc_form_spans(&b->spans), "word");
        if (b->heading) role = "omp.ask.heading";
        break;
    }
    tui_node_set_str(n, "role", role);
    return n;
}

tui_node_t *tc_form_block(const hf_block_t *b) { return draft_block(b, false); }

/* a draft deck card: its content over its swipe directions */
static tui_node_t *draft_card(const hf_card_t *c, size_t k, const hf_block_t *open) {
    char *id = xasprintf("k%zu", k);
    tui_node_t *col = stack(id, "omp.ask.field", "xs");
    free(id);
    for (size_t b = 0; b < c->blocks.n; b++) {
        const hf_block_t *blk = &c->blocks.v[b];
        id = xasprintf("k%zu.%zu", k, b);
        tui_node_t *n = tc_keyed(draft_block(blk, blk == open), id, NULL);
        if (blk->kind != HF_B_SVG) tui_node_set_str(n, "motionKey", id);
        tui_node_add(col, n);
        free(id);
    }
    char *no = xasprintf("\xe2\x86\x90 %s", c->no), *yes = xasprintf("%s \xe2\x86\x92", c->yes);
    json_t *spans = tc_spans(no, "error");
    json_push(spans, tc_span("   ", "muted"));
    json_push(spans, tc_span(yes, "success"));
    tui_node_add(col, tc_keyed(tc_spans_role("omp.ask.text", spans, NULL), "swipe", NULL));
    free(no), free(yes);
    return col;
}

/* the form as it streams in: its sections in order (legends, content, fields), then its deck's cards; nothing is answerable */
static tui_node_t *draft_form(const hf_form_t *form, bool streaming) {
    tui_node_t *root = stack(NULL, NULL, "md");
    const hf_block_t *last_svg = NULL;
    for (size_t s = 0; s < form->sections.n; s++)
        for (size_t b = 0; b < form->sections.v[s].blocks.n; b++)
            if (form->sections.v[s].blocks.v[b].kind == HF_B_SVG) last_svg = &form->sections.v[s].blocks.v[b];
    for (size_t k = 0; k < form->cards.n; k++)
        for (size_t b = 0; b < form->cards.v[k].blocks.n; b++)
            if (form->cards.v[k].blocks.v[b].kind == HF_B_SVG) last_svg = &form->cards.v[k].blocks.v[b];
    for (size_t s = 0; s < form->sections.n; s++) {
        const hf_section_t *sec = &form->sections.v[s];
        char *key = xasprintf("s%zu", s);
        tui_node_t *col = stack(key, NULL, "sm");
        free(key);
        if (sec->title.n) tui_node_add(col, tc_keyed(tc_spans_role("omp.ask.legend", tc_form_spans(&sec->title), "word"), "legend", NULL));
        for (size_t b = 0; b < sec->blocks.n; b++) {
            const hf_block_t *blk = &sec->blocks.v[b];
            if (blk->kind == HF_B_FIELD) {
                tui_node_add(col, draft_field(blk->field));
                continue;
            }
            char *id = xasprintf("c%zu.%zu", s, b);
            tui_node_t *n = tc_keyed(draft_block(blk, streaming && blk == last_svg), id, NULL);
            if (blk->kind != HF_B_SVG) tui_node_set_str(n, "motionKey", id);
            tui_node_add(col, n);
            free(id);
        }
        tui_node_add(root, col);
    }
    for (size_t k = 0; k < form->cards.n; k++) tui_node_add(root, draft_card(&form->cards.v[k], k, streaming ? last_svg : NULL));
    return root;
}

/* deckHead: the form's text above the deck, else its first card's question, and how many cards; false without a deck */
static bool deck_head(tc_view_t *v, const hf_form_t *form) {
    if (!form || !form->cards.n) return false;
    strvec_t context = hf_form_context(form);
    char *question = hf_card_question(&form->cards.v[0]), *n = tc_format_count("card", (int64_t)form->cards.n);
    ask_head(v, context.n ? context.v[0] : question, 0, NULL);
    tc_head_meta(v, n);
    free(question), free(n);
    strvec_free(&context);
    return true;
}

static void call_view(const tc_call_t *c, tc_view_t *v) {
    char *html = args_html(c->args, !c->args_complete);
    hf_form_t *form = html ? hf_parse(html) : NULL;
    size_t n;
    const char *question = first_question(form, &n);
    if (!deck_head(v, form)) ask_head(v, question, n, "field");
    v->inline_ = 1;
    if (c->exec_started) tc_view_add(v, tc_spans_node(tc_spans("Waiting for your answer\xe2\x80\xa6", "muted"), NULL));
    else if (form && (form->sections.n || form->cards.n)) {
        tc_view_add(v, draft_form(form, !c->args_complete && !c->sealed));
        json_set_str(tc_view_term(v), "draft", html);
    }
    hf_form_free(form);
    free(html);
}

static tui_node_t *answer_section(size_t index, const char *question, const char *shown, const json_t *notes) {
    char *key = xasprintf("%zu", index);
    tui_node_t *sec = tc_keyed(tui_node_new("section"), key, NULL);
    const json_t *x;
    free(key);
    tui_node_add(sec, tc_spans_node(tc_spans(question, NULL), "word"));
    if (*shown) {
        tui_node_t *row = tui_node_new("row"), *icon = tui_node_new("icon");
        tui_node_set_str(row, "gap", "sm");
        tui_node_set_str(row, "align", "baseline");
        tui_node_set_str(row, "role", "omp.tool.answer");
        tui_node_set_str(icon, "name", "check");
        tui_node_set_str(icon, "tone", "success");
        tui_node_add(row, icon);
        tui_node_add(row, tc_spans_node(tc_spans(shown, "toolOutput"), "word"));
        tui_node_add(sec, row);
    } else tui_node_add(sec, tc_spans_role("omp.tool.answer.off", tc_spans(NO_ANSWER, "dim"), NULL));
    json_arr_foreach(notes, i, x) {
        json_t *spans = tc_spans("\xe2\x9c\x8e ", "dim");
        json_push(spans, tc_span(json_sv(x), "em"));
        tui_node_add(sec, tc_spans_role("omp.tool.answer.note", spans, "word"));
    }
    return sec;
}

/* `option: note` of the notes on the options of answer `name` to `question` (detailsNotes, notesForAnswer). `all`: those without a
 * chosen option's value too (a card's, an option left unchosen), and a note's line breaks. */
static json_t *answer_notes(const json_t *notes, const char *name, const char *question, bool all) {
    json_t *out = json_arr();
    const json_t *n;
    json_arr_foreach(notes, i, n) {
        const char *nn = json_get_str(n, "name"), *nq = json_get_str(n, "question"), *option = json_get_str(n, "option"), *text = json_get_str(n, "text");
        if (!nn || !nq || !option || !text || (!all && !json_is_str(json_get(n, "value"))) || !str_eq(nn, name) || !str_eq(nq, question)) continue;
        char *o = one_line(option), *t = all ? clean(text) : one_line(text);
        json_push(out, json_str_own(xasprintf("%s: %s", o, t)));
        free(t), free(o);
    }
    return out;
}

static void result_view(const tc_call_t *c, tc_view_t *v) {
    char *html = args_html(c->args, false);
    hf_form_t *form = html ? hf_parse(html) : NULL;
    bool all_notes = tui_native_rendering() || (form && form->cards.n);
    const json_t *answers = json_get_arr(c->details, "answers"), *a;
    json_t *term = tc_view_term(v);
    if (!answers) {
        char *all = tc_result_text(c->content), *clean_all = clean(all), *first = tc_text_of(c->content), *fallback = clean(first);
        size_t n;
        const char *question = first_question(form, &n);
        char *card = NULL;
        for (size_t i = 0; !question && !card && form && i < form->cards.n; i++)
            if (*form->cards.v[i].name) card = hf_card_question(&form->cards.v[i]);
        ask_head(v, question ? question : card, 0, NULL);
        free(card);
        v->tone = "warning";
        if (*clean_all) tc_view_add(v, tc_spans_node(tc_spans(clean_all, "muted"), "word"));
        json_set_str(term, "fallback", fallback);
        free(fallback), free(first), free(clean_all), free(all);
    } else {
        json_t *shown_answers = json_arr();
        const char *first = NULL;
        json_arr_foreach(answers, i, a) {
            const char *question = json_get_str(a, "question"), *answer = json_get_str(a, "answer"), *name = json_get_str(a, "name");
            if (!question || !answer) continue;
            if (!first) first = question;
            char *q = one_line(question), *shown = is_password(form, name ? name : "") ? bullets(answer, 12) : clean(answer);
            json_t *o = json_obj(), *notes = answer_notes(json_get_arr(c->details, "notes"), name ? name : "", question, all_notes);
            tc_view_add(v, answer_section(json_len(shown_answers), q, shown, notes));
            json_set_str(o, "question", q);
            json_set_str(o, "shown", shown);
            json_set(o, "notes", notes);
            json_push(shown_answers, o);
            free(shown), free(q);
        }
        if (!deck_head(v, form)) ask_head(v, first, json_len(shown_answers), "question");
        json_set(term, "answers", shown_answers);
        if (json_get_bool(c->details, "timedOut", false)) {
            v->tone = "warning";
            json_set_bool(term, "timedOut", true);
            tc_view_add(v, tc_spans_role("omp.tool.notice", tc_spans(TIMED_OUT_NOTE, "muted"), "word"));
        }
    }
    hf_form_free(form);
    free(html);
}

static bool ask_present(const tc_call_t *c, tc_view_t *v) {
    json_set_str(tc_view_term(v), "look", "ask");
    if (c->has_result) result_view(c, v);
    else call_view(c, v);
    return true;
}

/* ---------- the look ---------- */

static void answers_paint(const tc_facts_t *p, const json_t *answers, strvec_t *out) {
    tui_paint_t *cx = p->cx;
    int cw = tc_block_content_width(p->width, -1, -1);
    bool timed_out = tc_term_flag(p, "timedOut");
    tc_status_line_t sl = {.icon = TC_ST_WARNING, .icon_override = timed_out ? NULL : pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.ask")), .spinner = -1,
                           .title = "Ask", .title_slot = -1};
    char *h = tc_status_line(&sl);
    tc_section_t sec = {0};
    const json_t *a, *note;
    json_arr_foreach(answers, i, a) {
        strvec_t notes = {0};
        tc_wrap_prefixed(" ", " ", pt_fg(cx, TUI_TC_TEXT, json_get_str(a, "question")), cw, &sec.lines);
        answer_lines(json_get_str(a, "shown"), cw, p->expanded, &sec.lines);
        json_arr_foreach(json_get(a, "notes"), k, note) {
            const char *row = pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "\xe2\x9c\x8e %s", json_sv(note)));
            tc_wrap_prefixed("   ", "   ", pt_keep(cx, tc_italic(row)), cw, &notes);
        }
        cap_lines(&notes, p->expanded ? OUTPUT_EXPANDED : OUTPUT_COLLAPSED, "   ");
        for (size_t k = 0; k < notes.n; k++) strvec_push(&sec.lines, notes.v[k]);
        strvec_free(&notes);
    }
    if (timed_out) tc_wrap_prefixed(" ", " ", pt_fg(cx, TUI_TC_DIM, TIMED_OUT_NOTE), cw, &sec.lines);
    tc_block_t blk = {.header = h, .state = timed_out ? TC_STATE_WARNING : TC_STATE_SUCCESS, .sections = &sec, .nsections = sec.lines.n ? 1 : 0,
                      .width = p->width, .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&sec.lines);
    free(h);
}

/* nothing while the call waits: the ask panel holds the form */
static void ask_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *draft = tc_term_str(&p, "draft"), *fallback = tc_term_str(&p, "fallback");
    const json_t *answers = tc_look_term(n, "answers");
    if (draft) draft_paint(&p, draft, &out->rows);
    else if (answers) answers_paint(&p, answers, &out->rows);
    else if (fallback) {
        tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "Ask", .title_slot = -1};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(&out->rows, *fallback ? pt_fmt(cx, "%s\n%s", h, pt_fg(cx, TUI_TC_DIM, fallback)) : h, p.width);
        free(h);
    }
}

void tc_ask_init(void) {
    static const tc_presenter_t ASK = {.present = ask_present, .streams_body = true};
    static const tc_look_t LOOK = {.paint = ask_paint, .margin = true, .animated = true};
    tc_presenter_define("ask", &ASK);
    tc_look_define("ask", &LOOK);
}
