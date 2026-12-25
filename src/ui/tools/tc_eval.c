/* tc_eval.c - `eval`: notebook cells run in a kernel (omp ui/tools/eval.tsx, ui/styles/tools/eval.ts and code-cell.ts). Each cell
 * is one run box; the terminal frames each as a code cell. Not ported: status events (helper calls, agent and mcp progress
 * rows), json/table/markdown views, and the display re-indenter (eval-format) that normalizes oddly indented model code. */
#include "ui/tools/tc_view.h"

#include <math.h>

#include "tui/ansi.h"
#include "tui/color.h"
#include "tui/term/painters.h"
#include "ui/tools/tc_run.h"

#define OUTPUT_ROWS 10 /* rows of a collapsed output (DEFAULT_PREVIEW_LINES) */

/* ---------- presenter ---------- */

static const char *lang_of(const json_t *cell) { return str_eq(json_get_str(cell, "language"), "js") ? "js" : "python"; }

static bool has_text(const char *s) { return s && s[strspn(s, " \t\r\n\v\f")]; }

/* the head: a single cell's title (else "Eval"), a badge per language, `background`, the cell count */
static void eval_head(tc_view_t *v, const json_t *const *cells, size_t n, const json_t *details) {
    json_t *badges = json_arr();
    char *title = n == 1 && json_get_str(cells[0], "title") ? str_trim(json_get_str(cells[0], "title")) : xstrdup("");
    tc_head_str(v, "title", *title ? title : "Eval");
    free(title);
    for (size_t i = 0; i < n; i++) {
        bool known = false;
        for (size_t k = 0; k < i; k++) known |= str_eq(lang_of(cells[k]), lang_of(cells[i]));
        if (known) continue;
        json_t *b = json_obj();
        json_set_str(b, "text", lang_of(cells[i]));
        json_push(badges, b);
    }
    const json_t *job = json_get_obj(details, "async");
    if (str_eq(json_get_str(job, "state"), "running")) {
        json_t *b = json_obj();
        json_set_str(b, "text", "background");
        json_set(b, "title", json_str_own(xasprintf("Backgrounded as job %s", json_get_str(job, "jobId"))));
        json_push(badges, b);
    }
    if (json_len(badges)) json_set(tc_view_head(v), "badges", badges);
    else json_free(badges);
    if (n > 1) {
        char *count = xasprintf("%zu cells", n);
        tc_head_meta(v, count);
        free(count);
    }
    v->preview = json_str("children");
}

/* one cell's box without its foot, and its facts for the look */
static tui_node_t *cell_box(tc_view_t *v, const json_t *cell, size_t i, size_t n, const char *output, tc_run_state_t state) {
    char key[32];
    const char *title = json_get_str(cell, "title"), *code = json_get_str(cell, "code");
    json_t *facts = json_obj(), *cells = json_get_arr(tc_view_term(v), "cells");
    if (!cells) json_set(tc_view_term(v), "cells", cells = json_arr());
    json_push(cells, facts);
    if (title) json_set_str(facts, "title", title);
    snprintf(key, sizeof key, "cell-%zu", i);
    tui_node_t *box = tc_run_box(key, state);
    if (n > 1) {
        json_t *spans = json_arr();
        char *at = xasprintf("%zu/%zu", i + 1, n), *t = title ? str_trim(title) : xstrdup(""), *named = xasprintf(" %s", t);
        json_push(spans, tc_span(at, "muted"));
        if (*t) json_push(spans, tc_span(named, "toolTitle"));
        tui_node_t *caption = tc_spans_node(spans, NULL);
        tui_node_set_key(caption, "caption");
        tui_node_set_str(caption, "role", "omp.run.caption");
        tui_node_add(box, caption);
        free(named);
        free(t);
        free(at);
    }
    if (has_text(code)) tui_node_add(box, tc_run_input(code, "omp.tool.eval.input", str_eq(lang_of(cell), "js") ? "javascript" : "python", false));
    else if (code && *code) json_set_str(facts, "code", code);
    if (has_text(output)) tui_node_add(box, tc_run_output(output, "omp.tool.eval.output", OUTPUT_ROWS, "output"));
    else if (output && *output) json_set_str(facts, "output", output);
    tc_view_add(v, box);
    return box;
}

/* the call's cells: `cells`, else the arguments as one */
static size_t arg_cells(const json_t *args, const json_t ***out) {
    const json_t *arr = json_get_arr(args, "cells"), *cell;
    VEC(const json_t *) cells = {0};
    json_arr_foreach(arr, i, cell) if (json_is_obj(cell)) vec_push(&cells, cell);
    if (!arr && json_get_str(args, "code")) vec_push(&cells, args);
    *out = cells.v;
    return cells.n;
}

static void set_facts(const json_t *d, tc_run_foot_t *foot) {
    if (json_get_str(d, "notice")) strvec_push(&foot->facts, json_get_str(d, "notice"));
    foot->meta = json_get_obj(d, "meta");
}

static tc_run_state_t cell_state(const char *status) {
    return str_eq(status, "running") || str_eq(status, "pending") ? TC_RUN_RUNNING : str_eq(status, "error") ? TC_RUN_FAILED : TC_RUN_DONE;
}

/* a result that says how each cell went */
static void present_cells(const tc_call_t *c, tc_view_t *v, const json_t *cells) {
    size_t n = json_len(cells), last = n;
    const json_t *const *list = (const json_t *const *)cells->u.arr.items, *cell;
    int64_t earlier = 0;
    json_arr_foreach(cells, i, cell) if (!str_eq(json_get_str(cell, "status"), "pending")) last = i;
    json_arr_foreach(cells, i, cell) {
        const char *status = json_get_str(cell, "status") ? json_get_str(cell, "status") : "complete";
        tc_run_state_t state = cell_state(status);
        tui_node_t *box = cell_box(v, cell, i, n, json_get_str(cell, "output"), state);
        json_t *facts = json_at(json_get_arr(v->term, "cells"), i);
        json_set_str(facts, "status", status);
        int64_t took = json_get(cell, "durationMs") ? json_get_int(cell, "durationMs", 0) : -1;
        if (took >= 0) json_set_int(facts, "durationMs", took);
        if (!str_eq(status, "pending")) {
            tc_run_foot_t foot = {.state = state, .exit_code = json_get_int(cell, "exitCode", 0), .elapsed_ms = took};
            if (state == TC_RUN_RUNNING) foot.elapsed_ms = c->elapsed_ms < 0 ? -1 : MAX(0, c->elapsed_ms - earlier);
            if (i == last) set_facts(c->details, &foot);
            tui_node_add(box, tc_run_foot(&foot));
        }
        earlier += MAX(0, took);
    }
    eval_head(v, list, n, c->details);
}

static bool eval_present(const tc_call_t *c, tc_view_t *v) {
    const json_t *d = c->details, *results = json_get_arr(d, "cells"), **cells;
    json_t *term = tc_view_term(v);
    /* tools/eval.ts `intent`: the title, else the language */
    const char *title = json_get_str(c->args, "title");
    tc_head_str(v, "intent", title && *title ? title : str_eq(lang_of(c->args), "js") ? "running javascript" : "running python");
    if (c->has_result) {
        const json_t *job = json_get_obj(d, "async");
        if (json_get_str(d, "notice")) json_set_str(term, "notice", json_get_str(d, "notice"));
        if (str_eq(json_get_str(job, "state"), "running")) json_set_str(term, "jobId", json_get_str(job, "jobId") ? json_get_str(job, "jobId") : "");
        json_set_str(term, "phase", json_len(results) ? "cells" : "output");
        if (json_len(results)) {
            present_cells(c, v, results);
            return true;
        }
    }
    size_t n = arg_cells(c->args, &cells);
    if (!c->has_result) {
        for (size_t i = 0; i < n; i++) {
            tui_node_t *box = cell_box(v, cells[i], i, n, NULL, TC_RUN_RUNNING);
            if (i == 0 && c->exec_started)
                tui_node_add(box, tc_run_foot(&(tc_run_foot_t){.state = c->sealed ? TC_RUN_CANCELLED : TC_RUN_RUNNING, .elapsed_ms = c->elapsed_ms}));
        }
    } else { /* the call's output belongs to its last cell */
        json_t *blank = n ? NULL : json_obj();
        tc_run_foot_t foot = {.state = c->partial ? TC_RUN_RUNNING : c->is_error ? TC_RUN_FAILED : TC_RUN_DONE,
                              .elapsed_ms = c->partial ? c->elapsed_ms : c->has_took ? c->took_ms : -1};
        char *raw = tc_text_of(c->content), *output = tc_trim_end(raw);
        for (size_t i = 0; i + 1 < n; i++) cell_box(v, cells[i], i, n, NULL, TC_RUN_DONE);
        tui_node_t *box = cell_box(v, n ? cells[n - 1] : blank, n ? n - 1 : 0, n, output, foot.state);
        set_facts(d, &foot);
        tui_node_add(box, tc_run_foot(&foot));
        json_free(blank);
        free(output);
        free(raw);
    }
    eval_head(v, cells, n, d);
    free(cells);
    return true;
}

/* ---------- look ---------- */

typedef struct {
    const char *code, *title, *output;
    const char *status; /* pending running complete error */
    int64_t duration;   /* < 0: none */
} cell_t;

static char *py_icon(void) {
    const char *icon = tc_lang_icon("python");
    if (!*icon) return xstrdup("");
    char buf[48];
    const char *seq = tui_rgb_fg(tui_theme(), 0x3776ab, buf, sizeof buf);
    return xasprintf("%s%s\x1b[39m", seq, icon);
}

/* renderCodeCell */
static void code_cell(const cell_t *cl, int index, int total, int spinner, bool expanded, int code_max, int width,
                      const strvec_t *output, strvec_t *out) {
    strvec_t parts = {0};
    strvec_push_own(&parts, py_icon());
    const char *st = cl->status;
    tc_status_t s = str_eq(st, "complete") ? TC_ST_SUCCESS : str_eq(st, "error") ? TC_ST_ERROR : str_eq(st, "running") ? TC_ST_RUNNING
                                                                                                                 : TC_ST_PENDING;
    char *ic = tc_status_icon(s, str_eq(st, "running") ? spinner : -1);
    if (str_eq(st, "pending") || str_eq(st, "running")) {
        char *m = tc_fg(TUI_TC_MUTED, st);
        strvec_push_own(&parts, xasprintf("%s %s", ic, m));
        free(m);
        free(ic);
    } else strvec_push_own(&parts, ic);
    if (total > 1) {
        char b[32];
        snprintf(b, sizeof b, "[%d/%d]", index + 1, total);
        strvec_push_own(&parts, tc_fg(TUI_TC_ACCENT, b));
    }
    if (cl->title && *cl->title) strvec_push_own(&parts, tc_fg(TUI_TC_TOOL_TITLE, cl->title));
    char *title = strvec_join(&parts, " ");
    char *meta = NULL;
    if (cl->duration >= 0) {
        char *d = fmt_duration(cl->duration);
        char *p = xasprintf("(%s)", d);
        meta = tc_fg(TUI_TC_DIM, p);
        free(p);
        free(d);
    }
    char *code = tc_replace_tabs(cl->code ? cl->code : "");
    strvec_t raw = {0};
    tc_split_lines(code, &raw);
    size_t maxl = expanded ? raw.n : MIN(raw.n, (size_t)MAX(0, code_max));
    size_t hidden = raw.n - maxl;
    bool tail = !expanded && hidden > 0;
    size_t start = tail ? raw.n - maxl : 0;
    sb_t vis = SB_INIT;
    for (size_t i = start; i < start + maxl; i++) {
        if (i > start) sb_putc(&vis, '\n');
        sb_append(&vis, raw.v[i]);
    }
    tc_section_t secs[2] = {0};
    if (hidden) {
        char *hint = tc_expand_hint();
        char *e = xasprintf("\xe2\x80\xa6 %zu earlier line%s %s", hidden, hidden == 1 ? "" : "s", hint);
        strvec_push_own(&secs[0].lines, tc_fg(TUI_TC_DIM, e));
        free(e);
        free(hint);
    }
    tc_highlight(sb_cstr(&vis), "python", &secs[0].lines);
    size_t ns = 1;
    if (output && output->n) {
        secs[1].label = tc_fg(TUI_TC_TOOL_TITLE, "Output");
        for (size_t i = 0; i < output->n; i++) strvec_push(&secs[1].lines, output->v[i]);
        ns = 2;
    }
    tc_state_t state = str_eq(st, "complete") ? TC_STATE_SUCCESS : str_eq(st, "error") ? TC_STATE_ERROR
                       : str_eq(st, "running")                         ? TC_STATE_RUNNING
                                                                        : TC_STATE_PENDING;
    tc_block_t blk = {.header = title, .header_meta = meta, .state = state, .sections = secs, .nsections = ns, .width = width,
                      .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, out);
    free((char *)secs[1].label);
    strvec_free(&secs[0].lines);
    strvec_free(&secs[1].lines);
    sb_free(&vis);
    strvec_free(&raw);
    free(code);
    free(meta);
    free(title);
    strvec_free(&parts);
}

/* formatCellOutputLines: styled lines, visual tail window of `preview` rows */
static void cell_output(const char *output, bool err, bool expanded, int preview, int width, strvec_t *out) {
    if (!output || !*output) return;
    strvec_t lines = {0}, styled = {0};
    tc_split_lines(output, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        char *t = tc_replace_tabs(lines.v[i]);
        strvec_push_own(&styled, tc_fg(err ? TUI_TC_ERROR : TUI_TC_TOOL_OUTPUT, t));
        free(t);
    }
    int iw = tc_block_content_width(width, -1, -1);
    if (expanded) {
        for (size_t i = 0; i < styled.n; i++) strvec_push(out, styled.v[i]);
    } else {
        strvec_t vis = {0};
        for (size_t i = 0; i < styled.n; i++) tui_wrap_text_with_ansi(styled.v[i], MAX(1, iw), &vis);
        size_t hidden = vis.n > (size_t)preview ? vis.n - (size_t)preview : 0;
        for (size_t i = hidden; i < vis.n; i++) strvec_push(out, vis.v[i]);
        if (hidden) {
            char *k = tc_expand_key();
            char *t = xasprintf("\xe2\x80\xa6 %zu more lines (%s to expand)", hidden, k);
            free(k);
            strvec_push_own(out, tc_fg(TUI_TC_DIM, t));
            free(t);
        }
        strvec_free(&vis);
    }
    strvec_free(&styled);
    strvec_free(&lines);
}

static cell_t cell_of(const tui_node_t *n, size_t i) {
    const tui_node_t *box = tc_look_at(n, i), *input = tc_look_find(box, "input"), *output = tc_look_find(box, "output");
    const json_t *facts = json_at(tc_look_term(n, "cells"), i);
    return (cell_t){.code = input ? tc_look_text(input) : json_get_str(facts, "code") ? json_get_str(facts, "code") : "",
                    .title = json_get_str(facts, "title"),
                    .output = output ? tc_look_text(output) : json_get_str(facts, "output"),
                    .status = json_get_str(facts, "status"),
                    .duration = json_get_int(facts, "durationMs", -1)};
}

/* the text of a result without per-cell details, its tail while collapsed */
static void output_rows(tui_paint_t *cx, const char *text, bool expanded, int preview, strvec_t *out) {
    int width = tui_paint_width(cx);
    strvec_t lines = {0}, rows = {0};
    tc_split_lines(text, &lines);
    if (!expanded) strvec_push(&rows, "");
    for (size_t i = 0; i < lines.n; i++) tc_push_wrapped(&rows, pt_fg(cx, TUI_TC_TOOL_OUTPUT, lines.v[i]), width);
    size_t skipped = !expanded && rows.n > (size_t)preview ? rows.n - (size_t)preview : 0;
    if (skipped) {
        char *k = tc_expand_key();
        const char *t = pt_fmt(cx, PT_ELLIPSIS " (%zu earlier lines, showing %zu of %zu) (%s to expand)", skipped, rows.n - skipped, rows.n, k);
        free(k);
        strvec_push(out, "");
        strvec_push(out, pt_cut(cx, pt_fg(cx, TUI_TC_DIM, t), width, NULL));
    }
    for (size_t i = skipped; i < rows.n; i++) strvec_push(out, rows.v[i]);
    strvec_free(&rows);
    strvec_free(&lines);
}

static void note_row(tui_paint_t *cx, const char *before, const json_t *note, strvec_t *out) {
    if (note)
        strvec_push(out, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%s%s%s%s", tc_sym("format.bracketLeft"), before, json_sv(note), tc_sym("format.bracketRight"))));
}

static void paint_eval(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), window = tc_look_window(), preview = MIN(OUTPUT_ROWS, window), spinner = tc_look_spinner(n, cx);
    bool expanded = tc_look_expanded(n);
    const char *phase = json_sv(tc_look_term(n, "phase"));
    size_t count = json_len(tc_look_term(n, "cells"));
    if (!phase && !count) { /* no code yet */
        char *bold = xasprintf("\x1b[1m%s " PT_ELLIPSIS "\x1b[22m", pt_fg(cx, TUI_TC_ACCENT, ">>>"));
        tc_push_wrapped(&out->rows, pt_fg(cx, TUI_TC_TOOL_TITLE, bold), width);
        free(bold);
        return;
    }
    if (str_eq(phase, "output")) {
        cell_t last = cell_of(n, count - 1);
        if (last.output && *last.output) output_rows(cx, last.output, expanded, preview, &out->rows);
    } else {
        for (size_t i = 0; i < count; i++) {
            cell_t cell = cell_of(n, i);
            strvec_t lines = {0};
            if (!phase) cell.status = spinner >= 0 ? "running" : "pending";
            cell_output(cell.output, str_eq(cell.status, "error"), expanded, preview, width, &lines);
            code_cell(&cell, (int)i, (int)count, spinner, expanded, window, width, &lines, &out->rows);
            strvec_free(&lines);
            if (i + 1 < count) strvec_push(&out->rows, "");
        }
    }
    note_row(cx, "", tc_look_term(n, "notice"), &out->rows);
    note_row(cx, "Backgrounded: ", tc_look_term(n, "jobId"), &out->rows);
}

void tc_eval_init(void) {
    static const tc_presenter_t PRESENTER = {.present = eval_present};
    static const tc_look_t LOOK = {.paint = paint_eval, .margin = true, .animated = true};
    tc_presenter_define("eval", &PRESENTER);
    tc_look_define("eval", &LOOK);
}
