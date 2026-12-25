/* tc_files.c - see tc_files.h. */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "core/fs.h"
#include "tools/outsink.h"
#include "tui/term/painters.h"

/* ---------- paths ---------- */

char *tc_file_href(const char *path) {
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

char *tc_display_path(const char *path, const char *cwd) {
    if (path && cwd && *cwd && path_is_absolute(path)) {
        char *rel = path_relative(cwd, path);
        bool inside = rel && *rel && strncmp(rel, "..", 2) && !path_is_absolute(rel);
        if (inside) return rel;
        free(rel);
    }
    return tc_shorten_path(path ? path : "");
}

/* the last `depth` parts of `parts` */
static char *tail_of(const strvec_t *parts, size_t depth) {
    strvec_t part = {.v = parts->v + (parts->n - MIN(depth, parts->n)), .n = MIN(depth, parts->n)};
    return strvec_join(&part, "/");
}

char *tc_file_names(const strvec_t *paths) {
    size_t n = 0;
    strvec_t *files = xcalloc(paths->n + 1, sizeof *files), labels = {0}, names = {0};
    size_t *depth = xcalloc(paths->n + 1, sizeof *depth);
    for (size_t i = 0; i < paths->n; i++) {
        bool known = false;
        for (size_t k = 0; k < i; k++) known |= !strcmp(paths->v[k], paths->v[i]);
        if (known) continue;
        for (const char *p = paths->v[i]; *p;) {
            size_t len = strcspn(p, "/\\");
            if (len) strvec_push_own(&files[n], xstrndup(p, len));
            p += len + strspn(p + len, "/\\");
        }
        if (!files[n].n) strvec_push(&files[n], paths->v[i]);
        depth[n++] = 1;
    }
    for (bool grew = true; grew;) { /* as many parent directories as set a name apart from the others' */
        grew = false;
        strvec_free(&labels);
        for (size_t i = 0; i < n; i++) strvec_push_own(&labels, tail_of(&files[i], depth[i]));
        for (size_t i = 0; i < n; i++) {
            bool same = false;
            for (size_t k = 0; k < n; k++) same |= k != i && !strcmp(labels.v[k], labels.v[i]);
            if (same && depth[i] < files[i].n) depth[i]++, grew = true;
        }
    }
    for (size_t i = 0; i < labels.n; i++)
        if (!strvec_contains(&names, labels.v[i])) strvec_push(&names, labels.v[i]);
    if (names.n > 4) {
        size_t more = names.n - 3;
        while (names.n > 3) free(vec_pop(&names));
        strvec_push_own(&names, xasprintf("%zu more files", more));
    }
    char *out = strvec_join(&names, ", ");
    for (size_t i = 0; i < n; i++) strvec_free(&files[i]);
    strvec_free(&names);
    strvec_free(&labels);
    free(depth);
    free(files);
    return out;
}

/* where the last segment starts; a directory keeps its slash on the name */
static size_t name_at(const char *path) {
    size_t n = strlen(path);
    if (n && path[n - 1] == '/') n--;
    while (n && path[n - 1] != '/') n--;
    return n;
}

static bool is_dir(const char *path) { return *path && path[strlen(path) - 1] == '/'; }

json_t *tc_path_spans(const char *path, const char *href) {
    size_t cut = name_at(path);
    json_t *spans = json_arr(), *name = tc_span(path + cut, "strong");
    if (cut) {
        char *dir = xstrndup(path, cut);
        json_push(spans, tc_span(dir, "dim"));
        free(dir);
    }
    if (href) json_set_str(name, "href", href);
    json_push(spans, name);
    return spans;
}

/* ---------- body nodes ---------- */

tui_node_t *tc_keyed(tui_node_t *n, const char *key, const char *role) {
    if (key) tui_node_set_key(n, key);
    if (role) tui_node_set_str(n, "role", role);
    return n;
}

void tc_add(tui_node_t *parent, tui_node_t *child) {
    if (child) tui_node_add(parent, child);
}

static tui_node_t *file_icon(const char *path) {
    tui_node_t *icon = tui_node_new("icon");
    tui_node_set_str(icon, "name", is_dir(path) ? "folder" : "file");
    return icon;
}

tui_node_t *tc_path_row(const char *key, const char *path, const char *href, const char *badge, const char *badge_title) {
    tui_node_t *row = tc_keyed(tui_node_new("row"), key, "omp.tool.file"), *text = tc_spans_node(tc_path_spans(path, href), NULL);
    tui_node_add(row, file_icon(path));
    tui_node_set(text, "title", json_str_own(pt_sanitize(path)));
    tui_node_set_str(text, "truncate", "middle");
    tui_node_set_int(text, "lines", 1);
    tui_node_set_int(text, "shrink", 1);
    tui_node_add(row, text);
    if (badge) {
        tui_node_t *b = tui_node_new("badge");
        tui_node_set(b, "text", json_str_own(pt_sanitize(badge)));
        if (badge_title) tui_node_set_str(b, "title", badge_title);
        tui_node_add(row, b);
    }
    return row;
}

tui_node_t *tc_path_chip(const char *path, const char *href) {
    tui_node_t *row = tc_keyed(tui_node_new("row"), path, "omp.tool.chip");
    json_t *spans = json_arr(), *name = tc_span(path + name_at(path), "strong");
    if (href) json_set_str(name, "href", href);
    json_push(spans, name);
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "center");
    tui_node_set(row, "title", json_str_own(pt_sanitize(path)));
    tui_node_add(row, file_icon(path));
    tui_node_add(row, tc_spans_node(spans, "none"));
    return row;
}

tui_node_t *tc_numbered_code(const char *text, int64_t start, const json_t *nums, const char *path) {
    strvec_t lines = str_split(text, "\n");
    json_t *kept = json_arr();
    sb_t body = SB_INIT;
    int64_t first = 0, last = 0;
    bool run = true;
    if (json_len(nums) != lines.n) nums = NULL;
    for (size_t i = 0; i < lines.n; i++) {
        const json_t *at = nums ? json_at(nums, i) : NULL;
        if (nums && !json_is_num(at)) continue;
        int64_t n = nums ? json_d2i(at->u.num.d) : start + (int64_t)i;
        if (!json_len(kept)) first = n;
        else run = run && n == last + 1, sb_putc(&body, '\n');
        json_push(kept, json_int(last = n));
        sb_append(&body, lines.v[i]);
    }
    strvec_free(&lines);
    tui_node_t *n = NULL;
    if (json_len(kept)) {
        char key[32];
        snprintf(key, sizeof key, "c%lld", (long long)first);
        n = tc_keyed(tc_text_node("code", sb_cstr(&body)), key, NULL);
        if (run) tui_node_set_int(n, "start", first);
        else tui_node_set(n, "nums", kept), kept = NULL;
        tui_node_set_bool(n, "numbers", true);
        if (path && *path) tui_node_set(n, "path", json_str_own(pt_sanitize(path)));
    }
    json_free(kept);
    sb_free(&body);
    return n;
}

static tui_node_t *styled_text(const char *text, const char *style, const char *role) {
    json_t *spans = json_arr();
    json_push(spans, tc_span(text, style));
    return tc_keyed(tc_spans_node(spans, "word"), NULL, role);
}

tui_node_t *tc_error_node(const char *message) {
    char *clean = tc_clean_text(message), *t = str_trim(clean);
    tui_node_t *n;
    if (strchr(t, '\n') && (*t == '{' || *t == '[')) {
        n = tc_keyed(tc_text_node("code", t), NULL, "omp.tool.error");
        tui_node_set_str(n, "lang", "json");
        tui_node_set_str(n, "tone", "error");
    } else {
        n = styled_text(t, "error", "omp.tool.error");
    }
    free(t);
    free(clean);
    return n;
}

tui_node_t *tc_note_node(const char *message, const char *style) {
    char *clean = tc_clean_text(message);
    tui_node_t *n = styled_text(clean, style, NULL);
    free(clean);
    return n;
}

tui_node_t *tc_notes_foot(strvec_t *notes, const json_t *meta) {
    char *notice = out_format_warning(meta);
    if (notice) strvec_push(notes, notice);
    tui_node_t *n = NULL;
    if (notes->n) {
        char *all = strvec_join(notes, " \xc2\xb7 ");
        n = tc_keyed(styled_text(all, "muted", NULL), "foot", notice ? "omp.tool.notice" : "omp.tool.stats");
        free(all);
    }
    free(notice);
    strvec_free(notes);
    return n;
}

void tc_inline_error(tc_view_t *v, const char *message) {
    json_t *head = tc_view_head(v), *meta = json_get_arr(head, "meta"), *spans = json_arr();
    char *line = xasprintf("\xe2\x80\x94 %.*s", (int)strcspn(message, "\n"), message);
    if (!meta) json_set(head, "meta", meta = json_arr());
    json_push(spans, tc_span(line, "muted"));
    json_push(meta, spans);
    free(line);
    v->tone = "error";
    if (strchr(message, '\n')) tc_view_add(v, styled_text(message, "error", "omp.tool.error"));
}

void tc_head_badge(tc_view_t *v, const char *text, const char *tone) {
    json_t *b = json_obj(), *badges = json_arr();
    json_set_str(b, "text", text);
    json_set_str(b, "tone", tone);
    json_push(badges, b);
    json_set(tc_view_head(v), "badges", badges);
}

char *tc_count_text(int64_t n, const char *noun) {
    return xasprintf("%lld %s%s", (long long)n, noun, n == 1 ? "" : noun[strlen(noun) - 1] == 'h' ? "es" : "s");
}

/* ---------- from presenter to look ---------- */

static json_t *copy_of(const json_t *from, const char *const *keys) {
    if (!json_is_obj(from) || !*keys) return NULL;
    json_t *out = json_obj();
    for (; *keys; keys++) {
        const json_t *val = json_get(from, *keys);
        if (val) json_set(out, *keys, json_clone(val));
    }
    return out;
}

void tc_term_call(tc_view_t *v, const tc_call_t *c, const char *const *args, const char *const *details) {
    json_t *term = tc_view_term(v), *a = copy_of(c->args, args), *d = c->has_result ? copy_of(c->details, details) : NULL;
    if (a) json_set(term, "args", a);
    if (d) json_set(term, "details", d);
    if (c->has_result) json_set_bool(term, "result", true);
    if (c->args_complete) json_set_bool(term, "argsComplete", true);
    if (c->cwd) json_set_str(term, "cwd", c->cwd);
}

tc_call_t tc_look_call(const tui_node_t *n, tui_paint_t *cx) {
    return (tc_call_t){.name = tc_look_str(n, "name"), .args = tc_look_term(n, "args"), .details = tc_look_term(n, "details"),
                       .text = json_sv(tc_look_term(n, "text")), .has_result = tc_look_term(n, "result") != NULL,
                       .partial = tc_look_active(n), .is_error = tc_look_failed(n), .expanded = tc_look_expanded(n),
                       .spinner = tc_look_spinner(n, cx), .cwd = json_sv(tc_look_term(n, "cwd")),
                       .args_complete = tc_look_term(n, "argsComplete") != NULL, .elapsed_ms = -1};
}

const char *tc_path_arg(const json_t *args) {
    const char *p = json_get_str(args, "file_path");
    return p ? p : json_get_str(args, "path");
}
