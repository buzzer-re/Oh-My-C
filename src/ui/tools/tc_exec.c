/* tc_exec.c - the runs a user types: `!cmd`, `$ code` (`!!`, `$$` when the model does not see them); omp
 * ui/transcript/exec-run.tsx and ui/styles/transcript/exec-run.ts. */
#include "ui/tools/tc_view.h"

#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/markdown.h"
#include "tui/motion.h"
#include "tui/term/painters.h"
#include "ui/tools/tc_run.h"

#define PREVIEW_ROWS 20 /* output rows of a collapsed run */
#define PREVIEW_LINES 10 /* the same in a Tern terminal */

static json_t *badge(const char *text, const char *tone, const char *title) {
    json_t *b = json_obj();
    json_set_str(b, "text", text);
    json_set_str(b, "tone", tone);
    if (title) json_set_str(b, "title", title);
    return b;
}

static void paint_exec(tui_node_t *n, tui_paint_t *cx, tui_block_t *out);

tui_node_t *tc_describe_bang(const tc_bang_t *b) {
    static bool ready;
    if (!ready) {
        ready = true;
        tui_painter_define_role("tool", "omp.bash", false, paint_exec);
        tui_painter_define_role("tool", "omp.eval", false, paint_exec);
    }
    const char *source = b->command ? b->command : "";
    bool failed = !b->running && !b->cancelled && b->exit_code != 0;
    tc_run_state_t state = b->running ? TC_RUN_RUNNING : b->cancelled ? TC_RUN_CANCELLED : failed ? TC_RUN_FAILED : TC_RUN_DONE;
    json_t *props = json_obj(), *badges = json_arr(), *term = json_obj();
    json_set_str(props, "role", b->python ? "omp.eval" : "omp.bash");
    json_set_str(props, "name", b->python ? "eval" : "bash");
    json_set_str(props, "title", b->python ? "Python" : "Bash");
    json_set(props, "command", json_str_own(pt_sanitize(source)));
    json_push(badges, badge("you", "user", NULL));
    if (b->exclude) json_push(badges, badge("not sent", "muted", "Not sent to the model"));
    json_set(props, "badges", badges);
    json_set_str(props, "status", b->running ? "running" : b->cancelled ? "cancelled" : failed ? "error" : "done");
    if (b->elapsed_ms > 0 || b->running) json_set_int(props, b->running ? "age" : "took", b->elapsed_ms);
    if (failed) json_set_int(props, "exit", b->exit_code);
    if (b->cancelled) json_set_str(props, "note", "cancelled");
    json_set_str(props, "frame", "card");
    json_set_bool(props, "collapsible", true);
    json_set_bool(props, "collapsed", !b->expanded);
    json_set_str(props, "preview", "children");
    json_set_bool(term, "expanded", b->expanded);
    json_set_bool(term, "spinning", b->running);
    if (b->exclude) json_set_bool(term, "excluded", true);
    json_set(props, "term", term);
    tui_node_t *n = tui_node_new("tool"), *run = tc_run_box("run", state);
    tui_node_set_props(n, props);
    tui_node_add(run, tc_run_input(source, b->python ? "omp.tool.eval.input" : "omp.tool.bash.command", b->python ? "python" : "bash", !b->python));
    if (b->output && *b->output)
        tui_node_add(run, tc_run_output(b->output, b->python ? "omp.tool.eval.output" : "omp.tool.bash.output", PREVIEW_LINES, "output"));
    tui_node_add(run, tc_run_foot(&(tc_run_foot_t){.state = state, .exit_code = b->exit_code,
                                                   .elapsed_ms = b->elapsed_ms > 0 || b->running ? b->elapsed_ms : -1}));
    tui_node_add(n, run);
    return n;
}

/* ---------- look ---------- */

/* DynamicBorder.render: a rule, with a pre-styled label after a short lead (`─── label ────`) */
static char *frame_rule(tui_tc_t key, int width, const char *label) {
    const char *h = tc_sym("boxRound.horizontal");
    int cells = MAX(1, width), hw = MAX(1, tui_visible_width(h));
    /* the label sits between single spaces and leaves at least one rule cell after it */
    int lead_w = 3 * hw, room = cells - lead_w - 3;
    sb_t b = SB_INIT;
    if (!label || !*label || room < 1) {
        sb_t r = SB_INIT;
        for (int i = 0; i < cells; i++) sb_append(&r, h);
        tc_fg_sb(&b, key, sb_cstr(&r));
        sb_free(&r);
        return sb_detach(&b);
    }
    char *fit = tui_truncate_to_width(label, room, NULL);
    sb_t r = SB_INIT;
    for (int i = 0; i < 3; i++) sb_append(&r, h);
    tc_fg_sb(&b, key, sb_cstr(&r));
    sb_appendf(&b, " %s ", fit);
    sb_clear(&r);
    int rest = cells - lead_w - tui_visible_width(fit) - 2;
    for (int i = 0; i < rest; i++) sb_append(&r, h);
    tc_fg_sb(&b, key, sb_cstr(&r));
    sb_free(&r);
    free(fit);
    return sb_detach(&b);
}

/* the bold `$ command`, or `>>> ` before the first highlighted code line and a 4-space continuation before the rest */
static void prompt_rows(tui_paint_t *cx, tui_tc_t key, bool python, const char *source, int width, strvec_t *rows) {
    if (!python) {
        char *bold = tc_bold(pt_fmt(cx, "$ %s", source));
        tc_push_wrapped(rows, pt_fg(cx, key, bold), width);
        free(bold);
        return;
    }
    char *mark = tc_bold(">>>");
    strvec_t code = {0};
    tui_highlight_code(source, "python", tui_theme(), &code);
    for (size_t i = 0; i < code.n; i++)
        tc_push_wrapped(rows, pt_fmt(cx, "%s%s%s", pt_fg(cx, key, i ? "    " : mark), i ? "" : " ", code.v[i]), width);
    strvec_free(&code);
    free(mark);
}

/* a blank row and the output's tail; returns the lines a collapsed run hides */
static size_t output_rows(tui_paint_t *cx, const char *text, bool expanded, int width, strvec_t *rows) {
    strvec_t lines = {0}, wrapped = {0};
    tc_split_lines(text, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        char *l = tc_sanitize_line(lines.v[i]);
        tc_push_wrapped(&wrapped, pt_fg(cx, TUI_TC_MUTED, l), width);
        free(l);
    }
    strvec_push(rows, "");
    /* the collapsed cap counts wrapped rows */
    for (size_t i = !expanded && wrapped.n > PREVIEW_ROWS ? wrapped.n - PREVIEW_ROWS : 0; i < wrapped.n; i++) strvec_push(rows, wrapped.v[i]);
    size_t hidden = !expanded && lines.n > PREVIEW_ROWS ? lines.n - PREVIEW_ROWS : 0;
    strvec_free(&wrapped);
    strvec_free(&lines);
    return hidden;
}

/* what the bottom rule carries: the spinner until the run settles, then its exit code or that it was cancelled */
static const char *state_label(tui_node_t *n, tui_paint_t *cx, tui_tc_t key) {
    const char *status = pt_str(n, "status");
    if (str_eq(status, "running"))
        return pt_fmt(cx, "%s %s", pt_fg(cx, key, tc_spinner_frame(tc_look_spinner(n, cx))),
                      pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "Running" PT_ELLIPSIS " (%s to cancel)", tc_sym("key.esc"))));
    if (str_eq(status, "cancelled")) return pt_fg(cx, TUI_TC_WARNING, "cancelled");
    return str_eq(status, "error") ? pt_fg(cx, TUI_TC_ERROR, pt_fmt(cx, "exit %lld", (long long)json_get_int(tui_node_props(n), "exit", 0))) : NULL;
}

/* Between two rules in the run's mode color (dim when the model does not see it): the prompt, then the output's tail. */
static void paint_exec(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    bool python = str_eq(pt_str(n, "name"), "eval"), expanded = tc_look_expanded(n);
    tui_tc_t key = pt_term(n, "excluded") ? TUI_TC_DIM : python ? TUI_TC_PYTHON_MODE : TUI_TC_BASH_MODE;
    int width = tui_paint_width(cx), pad = tui_padding_x(1), inner = MAX(1, width - 2 * pad); /* tui.tight (omp dd598b052d) */
    const tui_node_t *run = tui_node_at(n, 0), *input = tc_look_find(run, "input"), *output = tc_look_find(run, "output");
    strvec_t rows = {0};
    prompt_rows(cx, key, python, tc_look_text(input), inner, &rows);
    size_t hidden = output ? output_rows(cx, tc_look_text(output), expanded, inner, &rows) : 0;
    if (hidden && !tc_look_active(n)) {
        char *k = tc_expand_key();
        strvec_push(&rows, "");
        strvec_push(&rows, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, PT_ELLIPSIS " %zu more lines (%s to expand)", hidden, k)));
        free(k);
    }
    strvec_push_own(&out->rows, frame_rule(key, width, NULL));
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(&out->rows, *rows.v[i] ? xasprintf("%*s%s", pad, "", rows.v[i]) : xstrdup(""));
    strvec_push_own(&out->rows, frame_rule(key, width, state_label(n, cx, key)));
    strvec_free(&rows);
}

void tc_render_bang(const tc_bang_t *b, int width, strvec_t *out) {
    static tui_paint_env_t *env;
    if (!env) env = tui_paint_env_new();
    tui_paint_env_set_now(env, (int64_t)MAX(0, b->spinner) * TUI_DEFAULT_SPINNER_INTERVAL_MS);
    tui_node_t *n = tc_describe_bang(b);
    const tui_block_t *blk = tui_paint_node(env, n, MAX(1, width), -1);
    for (size_t i = 0; i < blk->rows.n; i++) strvec_push(out, blk->rows.v[i]);
    tui_node_unref(n);
}
