/* tc_common.c - see tc_common.h. */
#include "ui/tools/tc_common.h"

/* ---------- presenters ---------- */

json_t *tc_spans(const char *t, const char *style) {
    json_t *a = json_arr();
    json_push(a, tc_span(t, style));
    return a;
}

tui_node_t *tc_spans_role(const char *role, json_t *spans, const char *wrap) {
    tui_node_t *n = tc_spans_node(spans, wrap);
    if (role) tui_node_set_str(n, "role", role);
    return n;
}

static bool meta_key(const char *k) {
    for (size_t i = 0; tc_meta_keys[i]; i++)
        if (!strcmp(k, tc_meta_keys[i])) return true;
    return false;
}

json_t *tc_visible_args(const json_t *args) {
    json_t *out = NULL, *v;
    const char *k;
    json_obj_foreach(args, i, k, v) {
        if (meta_key(k)) continue;
        if (!out) out = json_obj();
        json_set(out, k, json_clone(v));
    }
    return out;
}

void tc_set_str(json_t *o, const char *key, const char *s) {
    if (s) json_set_str(o, key, s);
}

void tc_set_copy(json_t *o, const char *key, const json_t *v) {
    if (v) json_set(o, key, json_clone(v));
}

void tc_term_text(tc_view_t *v, const tui_node_t *n, char *text) {
    char *own = tc_node_plain(n);
    if (!text) json_set_bool(tc_view_term(v), "empty", true);
    else if (strcmp(own, text) != 0) json_set_str(tc_view_term(v), "text", text);
    free(own);
    free(text);
}

json_t *tc_lines_json(const strvec_t *lines) {
    json_t *a = json_arr();
    for (size_t i = 0; i < lines->n; i++) json_push_str(a, lines->v[i]);
    return a;
}

/* ---------- looks ---------- */

tc_facts_t tc_facts(tui_node_t *n, tui_paint_t *cx) {
    return (tc_facts_t){.node = n, .cx = cx, .width = tui_paint_width(cx), .active = tc_look_active(n),
                        .failed = tc_look_failed(n), .expanded = tc_look_expanded(n),
                        .spinner = tc_look_spinner(n, cx)};
}

const char *tc_term_str(const tc_facts_t *p, const char *key) { return json_sv(tc_look_term(p->node, key)); }
bool tc_term_flag(const tc_facts_t *p, const char *key) {
    const json_t *v = tc_look_term(p->node, key);
    return json_is_bool(v) && v->u.b;
}

void tc_json_lines(const json_t *arr, strvec_t *out) {
    const json_t *s;
    json_arr_foreach(arr, i, s) strvec_push(out, json_sv(s) ? json_sv(s) : "");
}

char *tc_node_plain(const tui_node_t *n) {
    const json_t *spans = pt_prop(n, "spans");
    return tc_plain_text(spans ? spans : pt_prop(n, "text"));
}

char *tc_body_text(const tc_facts_t *p) {
    const char *own = tc_term_str(p, "text");
    if (own) return xstrdup(own);
    return tc_term_flag(p, "empty") || !tc_look_count(p->node) ? NULL : tc_node_plain(tc_look_at(p->node, 0));
}

const char *tc_span_at(const json_t *spans, size_t i) {
    const char *t = i < json_len(spans) && json_is_arr(spans) ? json_get_str(json_at(spans, i), "t") : NULL;
    return t ? t : "";
}

/* ---------- registry ---------- */

void tc_agent_tools_init(void) {
    tc_todo_init();
    tc_think_init();
    tc_mcp_init();
    tc_goal_init();
    tc_debug_init();
    tc_resolve_init();
    tc_lsp_init();
    tc_web_init();
    tc_forge_init();
    tc_task_init();
    tc_wait_init();
    tc_ask_init();
    tc_irc_init();
}
