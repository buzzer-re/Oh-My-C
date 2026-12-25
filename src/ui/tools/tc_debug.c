/* tc_debug.c - debug (DAP) (port of omp ui/tools/debug.tsx and ui/styles/tools/debug.ts): `Debug: launch ./a.out` for a call;
 * a result is a card with the session snapshot and the debuggee's output. */
#include "tools/outsink.h"
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

/* output lines shown collapsed / expanded; rows a Tern terminal keeps of a folded body */
#define COLLAPSED_LINES 3
#define EXPANDED_LINES 12
#define OUTPUT_PREVIEW 12
#define EMPTY_PREVIEW 3
#define TARGET_WIDTH 60
#define LINE_WIDTH 110

/* sanitizeDebugArg: model-authored arg text is untrusted: strip ANSI escapes and control characters, then
 * singleLine (tab expansion, line-break runs collapsed to one space) */
static char *sanitize_arg(const char *v) {
    char *s = out_sanitize(v ? v : "", strlen(v ? v : ""), NULL);
    char *t = tc_replace_tabs(s);
    free(s);
    sb_t b = SB_INIT;
    for (const char *p = t; *p; p++) {
        if (*p == '\r' || *p == '\n') {
            while (p[1] == '\r' || p[1] == '\n') p++;
            sb_putc(&b, ' ');
        } else sb_putc(&b, *p);
    }
    free(t);
    return sb_detach(&b);
}

static char *action_label(const char *s) {
    char *r = xstrdup(s);
    for (char *p = r; *p; p++)
        if (*p == '_') *p = ' ';
    char *c = sanitize_arg(r);
    free(r);
    return c;
}

/* what the call is about: a program, `file:line`, an expression, ...; NULL: nothing named */
static char *call_target(const json_t *a) {
    static const char *const KEYS[] = {"function", "expression", "command", "memory_reference", "instruction_reference", "data_id", "name"};
    const char *program = json_get_str(a, "program"), *file = json_get_str(a, "file");
    if (program) return sanitize_arg(program);
    if (file && json_get(a, "line")) {
        char *f = sanitize_arg(file), *ln = json_dump(json_get(a, "line"), 0), *r = xasprintf("%s:%s", f, ln);
        free(ln), free(f);
        return r;
    }
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++)
        if (json_get_str(a, KEYS[i])) return sanitize_arg(json_get_str(a, KEYS[i]));
    return NULL;
}

/* a snapshot fact as `{label, value}`, none when undefined, null or empty */
static void add_fact(json_t *facts, const char *label, const json_t *v) {
    if (!v || json_is_null(v)) return;
    char *raw = json_is_str(v) ? xstrdup(json_sv(v)) : json_dump_js(v), *s = tc_clean_text(raw);
    if (*s) {
        json_t *f = json_obj();
        json_set_str(f, "label", label);
        json_set_str(f, "value", s);
        json_push(facts, f);
    }
    free(s), free(raw);
}

static json_t *session_facts(const json_t *snap) {
    static const char *const F[][2] = {{"Session", "id"},       {"Adapter", "adapter"},   {"Status", "status"},
                                       {"CWD", "cwd"},          {"Program", "program"},   {"Stop reason", "stopReason"},
                                       {"Frame", "frameName"},  {"Instruction pointer", "instructionPointerReference"}};
    json_t *facts = json_arr();
    for (size_t i = 0; i < ARRAY_LEN(F); i++) add_fact(facts, F[i][0], json_get(snap, F[i][1]));
    const char *path = json_get_str(json_get_obj(snap, "source"), "path");
    if (path && *path) {
        sb_t loc = SB_INIT;
        sb_append(&loc, path);
        const char *const AT[] = {"line", "column"};
        for (size_t i = 0; i < 2 && json_get(snap, AT[i]); i++) {
            char *n = json_dump_js(json_get(snap, AT[i]));
            sb_appendf(&loc, ":%s", n);
            free(n);
        }
        json_t *l = json_str_own(sb_detach(&loc));
        add_fact(facts, "Location", l);
        json_free(l);
    }
    add_fact(facts, "Exit code", json_get(snap, "exitCode"));
    return facts;
}

static bool debug_present(const tc_call_t *c, tc_view_t *v) {
    const char *act = c->has_result ? json_get_str(c->details, "action") : NULL;
    if (!act) act = json_get_str(c->args, "action");
    char *action = action_label(act ? act : c->has_result ? "debug" : "request"), *target = call_target(c->args);
    json_t *term = tc_view_term(v);
    json_set_str(term, "look", "debug");
    json_set_str(term, "action", action);
    v->label = tc_spans("Debug", "toolTitle strong");
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(action, "muted"));
    if (target) {
        json_push(v->label, tc_span(" ", NULL));
        json_push(v->label, tc_span(target, "muted"));
        json_set_str(term, "target", target);
    }
    free(target), free(action);
    if (!c->has_result) return true;
    json_set_bool(term, "result", true);
    char *text = tc_result_text(c->content), *output = tc_trim_end(text);
    const json_t *snap = json_get_obj(c->details, "snapshot");
    json_t *facts = snap ? session_facts(snap) : NULL;
    if (c->is_error) {
        char *t = str_trim(output);
        v->tone = "error";
        tc_view_add(v, tc_spans_role("omp.tool.error", tc_spans(*t ? t : "Debug failed", "error"), "word"));
        free(t);
    } else {
        v->preview = tc_preview_lines(*output ? OUTPUT_PREVIEW : EMPTY_PREVIEW);
        if (json_len(facts)) {
            tui_node_t *kv = tui_node_new("kv");
            json_t *items = json_arr(), *f;
            json_arr_foreach(facts, i, f) {
                json_t *it = json_obj();
                json_set(it, "k", tc_spans(json_get_str(f, "label"), "muted"));
                json_set_str(it, "v", json_get_str(f, "value"));
                json_push(items, it);
            }
            tui_node_set(kv, "items", items);
            tc_view_add(v, kv);
        }
        tc_view_add(v, *output ? tc_text_node("ansi", output) : tc_spans_node(tc_spans("No output", "muted"), "word"));
    }
    tc_term_text(v, v->body.v[v->body.n - 1], json_len(c->content) ? tc_text_of(c->content) : NULL);
    if (facts) json_set(term, "session", facts);
    free(output), free(text);
    return true;
}

static void debug_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *action = tc_term_str(&p, "action"), *target = tc_term_str(&p, "target");
    if (!tc_term_flag(&p, "result")) {
        const char *d = target ? pt_fmt(cx, "%s %s", action, pt_cut(cx, target, TARGET_WIDTH, NULL)) : action;
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "Debug", .title_slot = -1, .description = d};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(&out->rows, h, p.width);
        free(h);
        return;
    }
    char *icon = !p.active && !p.failed ? tc_styled_sym("tool.debug", TUI_TC_ACCENT) : tc_status_icon(p.active ? TC_ST_RUNNING : TC_ST_ERROR, p.spinner);
    tc_section_t secs[2] = {0};
    size_t ns = 0;
    const json_t *session = tc_look_term(n, "session"), *f;
    if (session) {
        secs[ns].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Session");
        json_arr_foreach(session, i, f) {
            const char *label = json_get_str(f, "label");
            strvec_push(&secs[ns].lines, pt_fmt(cx, "%s%s %s", label, str_eq(label, "Session") ? "" : ":", json_get_str(f, "value")));
        }
        ns++;
    }
    strvec_t all = {0}, *lines = &secs[ns].lines;
    /* the output is the last node, below the session's facts */
    const char *output = tc_term_str(&p, "text");
    if (!output && !tc_term_flag(&p, "empty")) output = pt_keep(cx, tc_node_plain(tc_look_at(n, tc_look_count(n) - 1)));
    secs[ns++].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Output");
    tc_split_lines(output ? pt_tabs(cx, output) : "No output", &all);
    size_t shown = MIN(all.n, (size_t)(p.expanded ? EXPANDED_LINES : COLLAPSED_LINES));
    for (size_t i = 0; i < shown; i++) strvec_push(lines, p.expanded ? all.v[i] : pt_cut(cx, all.v[i], LINE_WIDTH, NULL));
    if (all.n > shown) {
        const char *hint = p.expanded ? "" : pt_keep(cx, tc_expand_hint());
        strvec_push(lines, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, PT_ELLIPSIS " %zu more lines %s", all.n - shown, hint)));
    }
    strvec_free(&all);
    tc_block_t blk = {.header = pt_fmt(cx, "%s Debug %s", icon, action), .state = p.active ? TC_STATE_PENDING : p.failed ? TC_STATE_ERROR : TC_STATE_SUCCESS,
                      .sections = secs, .nsections = ns, .width = p.width, .no_bg = true, .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, &out->rows);
    for (size_t i = 0; i < ns; i++) strvec_free(&secs[i].lines);
    free(icon);
}

void tc_debug_init(void) {
    static const tc_presenter_t DEBUG = {.present = debug_present};
    static const tc_look_t LOOK = {.paint = debug_paint, .margin = true, .animated = true};
    tc_presenter_define("debug", &DEBUG);
    tc_look_define("debug", &LOOK);
}
