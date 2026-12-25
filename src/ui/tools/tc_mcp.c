/* tc_mcp.c - MCP tools (port of omp ui/tools/mcp.tsx and ui/styles/tools/mcp.ts): `server/tool` with a one-line summary of the
 * args; the result's JSON as a tree, other output as Markdown or raw text, the args in a folded section below. */
#include "tui/ansi.h"
#include "tui/markdown.h"
#include "ui/tools/tc_common.h"

/* characters of the head's args summary; body rows shown while collapsed / expanded */
#define SUMMARY_CHARS 160
#define COLLAPSED_LINES 4
#define EXPANDED_LINES 12
/* fewest cells a pending call's args summary gets */
#define SUMMARY_MIN 20
/* longer output is not tried as JSON */
#define JSON_MAX (1024 * 1024)

bool tc_mcp_markdown = true;

/* the output as one JSON object or array, else NULL */
static json_t *parse_json(const char *text) {
    if ((*text != '{' && *text != '[') || strlen(text) > JSON_MAX) return NULL;
    return json_parse_str(text);
}

/* the text blocks, a blank line between them, without trailing white space */
static char *output_text(const json_t *content) {
    sb_t b = SB_INIT;
    const json_t *blk;
    json_arr_foreach(content, i, blk) {
        const char *t = str_eq(json_get_str(blk, "type"), "text") ? json_get_str(blk, "text") : NULL;
        if (!t || !*t) continue;
        if (b.len) sb_append(&b, "\n\n");
        sb_append(&b, t);
    }
    char *r = tc_trim_end(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static bool mcp_present(const tc_call_t *c, tc_view_t *v) {
    json_t *term = tc_view_term(v), *args = tc_visible_args(c->args);
    const char *server = json_get_str(c->details, "serverName"), *tool = json_get_str(c->details, "mcpToolName");
    char *answered = server && tool ? xasprintf("%s/%s", server, tool) : NULL;
    tc_head_str(v, "title", c->has_result ? answered ? answered : "MCP" : c->label ? c->label : c->name);
    if (args) {
        char *summary = tc_args_summary(c->args, SUMMARY_CHARS);
        tc_head_str(v, "target", summary);
        free(summary);
    }
    tc_head_str(v, "targetKind", "text");
    json_set_str(term, "look", "mcp");
    if (c->has_result) {
        char *text = output_text(c->content);
        json_t *value = c->is_error ? NULL : parse_json(text);
        v->preview = tc_preview_lines(COLLAPSED_LINES);
        json_set_bool(term, "result", true);
        if (c->is_error) {
            v->tone = "error";
            tc_view_add(v, tc_spans_role("omp.tool.error", tc_spans(*text ? text : "Unknown error", "error"), "word"));
            json_set_str(term, "message", text);
        } else if (!*text) {
            tc_view_add(v, tc_spans_node(tc_spans("(no output)", "muted"), "word"));
        } else if (value) {
            tui_node_t *n = tui_node_new("json");
            tui_node_set(n, "value", value);
            tc_view_add(v, n);
        } else {
            char *raw = tc_result_text(c->content);
            tui_node_t *n = tc_text_node(tc_mcp_markdown ? "md" : "ansi", raw);
            char *shown = tc_trim_end(pt_str(n, "text"));
            tc_view_add(v, n);
            if (strcmp(shown, text) != 0) json_set_str(term, "text", text); /* a terminal keeps colors, and parts blocks */
            free(shown), free(raw);
        }
        free(text);
    }
    if (args) {
        json_set(term, "args", json_clone(args));
        tui_node_t *s = tui_node_new("section"), *n = tui_node_new("json");
        tui_node_set_key(s, "args");
        tui_node_set(s, "head", tc_spans("Args", "muted"));
        tui_node_set_bool(s, "collapsible", true);
        tui_node_set_bool(s, "collapsed", true);
        tui_node_set(n, "value", args);
        tui_node_add(s, n);
        tc_view_add(v, s);
    }
    free(answered);
    return true;
}

static void json_rows(tc_facts_t *p, const json_t *value, bool args, strvec_t *out) {
    strvec_t rows = {0};
    bool cut = false;
    tui_json_rows(value, p->expanded || args ? &TC_EXPANDED_JSON : &TC_COLLAPSED_JSON, args ? tc_meta_keys : NULL, &rows, &cut);
    /* cut to the width: a wrapped row would restart left of its gutter */
    for (size_t i = 0; i < rows.n; i++) strvec_push(out, pt_cut(p->cx, rows.v[i], p->width, NULL));
    strvec_free(&rows);
    if (!p->expanded) strvec_push_own(out, tc_expand_hint());
    else if (cut) strvec_push(out, pt_fg(p->cx, TUI_TC_DIM, PT_ELLIPSIS));
}

static void text_rows(tc_facts_t *p, const char *text, bool markdown, strvec_t *out) {
    strvec_t lines = {0};
    if (markdown) {
        tui_md_opts_t mo;
        tui_md_opts_default(&mo);
        mo.text_slot = TUI_TC_TOOL_OUTPUT;
        tui_md_render(text, p->width, &mo, &lines);
    } else {
        strvec_t raw = {0};
        tc_split_lines(text, &raw);
        for (size_t i = 0; i < raw.n; i++) {
            const char *t = pt_tabs(p->cx, raw.v[i]), *s = strstr(t, "\x1b[") ? t : pt_fg(p->cx, TUI_TC_TOOL_OUTPUT, t);
            strvec_push(&lines, p->expanded ? s : pt_cut(p->cx, s, p->width, NULL));
        }
        strvec_free(&raw);
    }
    tc_pane_t pane = {.lines = &lines, .expanded = p->expanded, .collapsed_max = COLLAPSED_LINES, .expanded_max = EXPANDED_LINES,
                      .style_plain = true, .hint_when_uncapped = true};
    tc_output_pane(&pane, out);
    strvec_free(&lines);
}

static void mcp_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *title = json_sv(tc_look_prop(n, "title")), *error = tc_term_str(&p, "message");
    const json_t *args = tc_look_term(n, "args");
    bool has_args = json_is_obj(args) && json_len(args) > 0;
    strvec_t rows = {0};
    if (!tc_term_flag(&p, "result")) {
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = title, .title_slot = -1};
        strvec_push_own(&rows, tc_status_line(&sl));
        char *summary = tc_json_inline(args, MAX(SUMMARY_MIN, p.width - tui_visible_width(tc_sym("tree.last")) - 2));
        if (*summary) /* it hangs under the branch */
            tc_wrap_prefixed(pt_fmt(cx, " %s ", pt_fg(cx, TUI_TC_DIM, tc_sym("tree.last"))), "    ", pt_fg(cx, TUI_TC_DIM, summary), p.width, &rows);
        free(summary);
    } else {
        tc_status_line_t sl = {.icon = p.active ? p.spinner >= 0 ? TC_ST_RUNNING : TC_ST_PENDING : TC_ST_ERROR, .spinner = p.spinner,
                               .icon_override = p.active || error ? NULL : pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.mcp")), .title = title, .title_slot = -1};
        strvec_push_own(&rows, tc_status_line(&sl));
        if (p.expanded && has_args) {
            strvec_push(&rows, pt_fg(cx, TUI_TC_DIM, "Args"));
            json_rows(&p, args, true, &rows);
            strvec_push(&rows, "");
        }
        const tui_node_t *body = tc_look_at(n, 0);
        const char *kind = tui_node_kind(body);
        if (error) {
            json_t *value = parse_json(error);
            if (!*error) strvec_push(&rows, pt_fg(cx, TUI_TC_DIM, "(no output)"));
            else if (value) json_rows(&p, value, false, &rows);
            else text_rows(&p, error, tc_mcp_markdown, &rows);
            json_free(value);
        } else if (str_eq(kind, "json")) json_rows(&p, pt_prop(body, "value"), false, &rows);
        else if (str_eq(kind, "text")) strvec_push(&rows, pt_fg(cx, TUI_TC_DIM, "(no output)"));
        else {
            char *text = tc_body_text(&p), *shown = tc_trim_end(text);
            text_rows(&p, shown, str_eq(kind, "md"), &rows);
            free(shown), free(text);
        }
    }
    for (size_t i = 0; i < rows.n; i++) tc_push_wrapped(&out->rows, rows.v[i], p.width);
    strvec_free(&rows);
}

void tc_mcp_init(void) {
    static const tc_presenter_t MCP = {.present = mcp_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = mcp_paint, .boxed = true, .animated = true};
    tc_presenter_define("mcp__", &MCP);
    tc_look_define("mcp", &LOOK);
}
