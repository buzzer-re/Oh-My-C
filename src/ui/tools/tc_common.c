/* tc_common.c - see tc_common.h. */
#include "ui/tools/tc_common.h"

#include "core/fs.h"

#include <ctype.h>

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

tui_node_t *tc_note(const char *message, const char *token) {
    char *t = tc_clean_text(message);
    tui_node_t *n = tc_spans_node(tc_spans(t, token), "word");
    free(t);
    return n;
}

tui_node_t *tc_error(const char *message) {
    char *c = tc_clean_text(message), *t = str_trim(c);
    tui_node_t *n;
    if (strchr(t, '\n') && (*t == '{' || *t == '[')) {
        n = tc_text_node("code", t);
        tui_node_set_str(n, "lang", "json");
        tui_node_set_str(n, "tone", "error");
        tui_node_set_str(n, "role", "omp.tool.error");
    } else n = tc_spans_role("omp.tool.error", tc_spans(t, "error"), "word");
    free(t);
    free(c);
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

char *tc_abs_href(const char *path) {
    if (!path || !path_is_absolute(path)) return NULL;
    sb_t b = SB_INIT;
    sb_append(&b, *path == '/' ? "file://" : "file:///"); /* a drive letter follows the third slash */
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (isalnum(*p) || strchr("/-_.~:", *p)) sb_putc(&b, (char)*p);
#ifdef _WIN32
        else if (*p == '\\') sb_putc(&b, '/');
#endif
        else sb_appendf(&b, "%%%02X", *p);
    }
    return sb_detach(&b);
}

tui_node_t *tc_file_row(const char *key, const char *path, int64_t count, const char *title) {
    size_t n = strlen(path), cut = n && path[n - 1] == '/' ? n - 1 : n;
    bool dir = cut < n;
    while (cut && path[cut - 1] != '/') cut--;
    json_t *spans = json_arr();
    if (cut) {
        char *d = xstrndup(path, cut);
        json_push(spans, tc_span(d, "dim"));
        free(d);
    }
    json_push(spans, tc_span(path + cut, "strong"));
    tui_node_t *row = tui_node_new("row"), *icon = tui_node_new("icon"), *text = tc_spans_node(spans, NULL), *badge = tui_node_new("badge");
    char *num = xasprintf("%lld", (long long)count);
    tui_node_set_key(row, key);
    tui_node_set_str(row, "role", "omp.tool.file");
    tui_node_set_str(icon, "name", dir ? "folder" : "file");
    tui_node_set_str(text, "title", path);
    tui_node_set_str(text, "truncate", "middle");
    tui_node_set_int(text, "lines", 1);
    tui_node_set_int(text, "shrink", 1);
    tui_node_set_str(badge, "text", num);
    tui_node_set_str(badge, "title", title);
    tui_node_add(row, icon);
    tui_node_add(row, text);
    tui_node_add(row, badge);
    free(num);
    return row;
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
