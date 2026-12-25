/* tc_write.c - `write`: a file's content as numbered code, or, for `agent://`, `proc://` and `cfg://` URLs, a peer message,
 * process input or a setting change (omp ui/tools/write.tsx and ui/styles/tools/write.ts). */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/lang.h"
#include "tui/term/painters.h"

#define SOURCE_LINES 8  /* lines of a folded file in a Tern terminal */
#define FIGURE_LINES 26 /* the same when the file is drawn as a figure */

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

static bool has_text(const char *s) { return strspn(s, " \t\r\n\v\f") != strlen(s); }

static char *strip_cr(const char *s) {
    sb_t b = SB_INIT;
    for (const char *p = s ? s : ""; *p; p++)
        if (*p != '\r') sb_putc(&b, *p);
    return sb_detach(&b);
}

/* `…/kill`, `…/mode`: what a write to a process does; *id its name (owned) */
static const char *proc_action(const char *target, char **id) {
    size_t n = strlen(target);
    const char *end = n >= 5 ? target + n - 5 : "";
    bool kill = !strcmp(end, "/kill"), mode = !strcmp(end, "/mode");
    *id = xstrndup(target, kill || mode ? n - 5 : n);
    return kill ? "kill" : mode ? "mode" : "stdin";
}

/* the dotted setting a `cfg://` target names (owned) */
static char *cfg_path(const json_t *d, const char *target) {
    if (json_get_str(d, "path")) return xstrdup(json_get_str(d, "path"));
    size_t n = strlen(target);
    char *path = xstrndup(target, str_ends(target, "/save") ? n - 5 : n);
    for (char *p = path; *p; p++)
        if (*p == '/') *p = '.';
    return path;
}

static bool cfg_saved(const json_t *d, const char *target) {
    return json_is_bool(json_get(d, "save")) ? json_get_bool(d, "save", false) : str_ends(target, "/save");
}

static size_t delivered_of(const json_t *receipts) {
    size_t n = 0;
    const json_t *r;
    json_arr_foreach(receipts, i, r) n += !str_eq(json_get_str(r, "outcome"), "failed");
    return n;
}

/* ---------- presenter: URL writes ---------- */

/* toolHead: the title, then each fact after a space */
static void label_start(tc_view_t *v, const char *title) {
    v->label = json_arr();
    json_push(v->label, tc_span(title, "toolTitle strong"));
}

static void label_add(tc_view_t *v, const char *fact, const char *style) {
    if (!fact || !*fact) return;
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(fact, style));
}

static json_t *one_span(const char *t, const char *style) {
    json_t *spans = json_arr();
    json_push(spans, tc_span(t, style));
    return spans;
}

static void add_quote(tc_view_t *v, const char *body) {
    if (!body || !has_text(body)) return;
    char *clean = tc_clean_text(body);
    tc_view_add(v, tc_keyed(tc_spans_node(one_span(clean, "muted"), "word"), NULL, "omp.tool.proc.preview"));
    free(clean);
}

static void add_error(const tc_call_t *c, tc_view_t *v, const char *fallback) {
    char *t = tc_result_text(c->content);
    tc_view_add(v, tc_error_node(*t ? t : fallback));
    v->tone = "error";
    free(t);
}

static const char *receipt_style(const char *outcome) {
    return str_eq(outcome, "failed") ? "error" : str_eq(outcome, "revived") ? "warning" : "success";
}

static tui_node_t *receipt_item(const json_t *r) {
    const char *to = json_get_str(r, "to") ? json_get_str(r, "to") : "", *outcome = json_get_str(r, "outcome") ? json_get_str(r, "outcome") : "";
    const char *error = json_get_str(r, "error");
    char *name = tc_clean_text(to);
    tui_node_t *item = tc_keyed(tui_node_new("item"), to, NULL);
    tui_node_set(item, "label", one_span(name, "toolOutput"));
    tui_node_set(item, "value", one_span(outcome, receipt_style(outcome)));
    if (error && *error) {
        char *t = tc_clean_text(error);
        tui_node_set(item, "detail", one_span(t, "error"));
        free(t);
    }
    tui_node_set_str(item, "tone", receipt_style(outcome));
    free(name);
    return item;
}

static void present_message(const tc_call_t *c, tc_view_t *v, const char *target, const char *body) {
    const json_t *d = c->has_result ? json_get_obj(c->details, "message") : NULL, *receipts = json_get_arr(d, "receipts"), *r;
    const char *who = json_get_str(d, "toLabel");
    if (!who || !*who) who = json_get_str(d, "to");
    if (!who || !*who) who = *target ? target : PT_ELLIPSIS;
    size_t n = json_len(receipts), delivered = delivered_of(receipts), failed = n - delivered;
    char *to = tc_clean_text(who);
    label_start(v, "IRC");
    label_add(v, to, "accent");
    if (str_eq(to, "all")) label_add(v, "broadcast", "muted");
    if (n == 1) label_add(v, json_get_str(json_at(receipts, 0), "outcome"), receipt_style(json_get_str(json_at(receipts, 0), "outcome")));
    char num[48];
    if (n > 1 && delivered) snprintf(num, sizeof num, "%zu delivered", delivered), label_add(v, num, "success");
    if (n > 1 && failed) snprintf(num, sizeof num, "%zu failed", failed), label_add(v, num, "error");
    free(to);
    if (c->is_error && n == 0) {
        add_error(c, v, "Message delivery failed.");
        return;
    }
    if (c->is_error || (failed && !delivered)) v->tone = "error";
    add_quote(v, body);
    if (c->has_result && n == 0) {
        char *t = tc_result_text(c->content);
        tc_view_add(v, tc_note_node(*t ? t : "No live peers to broadcast to.", "muted"));
        free(t);
    }
    if (n > 1 || failed) {
        tui_node_t *list = tc_keyed(tui_node_new("list"), NULL, "omp.tool.irc.receipts");
        json_arr_foreach(receipts, i, r) tui_node_add(list, receipt_item(r));
        tc_view_add(v, list);
    }
}

/* daemonFacts: a service's state and facts (`ready`, `pid 4123`, `up 13.2s`, `persistent`) */
static void daemon_facts(const json_t *daemon, strvec_t *facts) {
    strvec_push(facts, json_get_str(daemon, "state") ? json_get_str(daemon, "state") : "unknown");
    if (json_get(daemon, "pid")) strvec_push_own(facts, xasprintf("pid %lld", (long long)json_get_int(daemon, "pid", 0)));
    if (json_get(daemon, "startedAt")) {
        bool exited = json_get(daemon, "exitedAt") != NULL;
        int64_t end = exited ? json_get_int(daemon, "exitedAt", 0) : now_ms();
        char *dur = fmt_duration(MAX(0, end - json_get_int(daemon, "startedAt", 0)));
        strvec_push_own(facts, xasprintf("%s %s", exited ? "ran" : "up", dur));
        free(dur);
    }
    if (json_get_bool(daemon, "detached", false)) strvec_push(facts, "detached");
    else if (json_get_bool(daemon, "persist", false)) strvec_push(facts, "persistent");
}

static const json_t *job_by_id(const json_t *proc, const char *id) {
    const json_t *x;
    json_arr_foreach(json_get_arr(proc, "jobs"), k, x) if (str_eq(json_get_str(x, "id"), id)) return x;
    return NULL;
}

static void add_cancelled(const json_t *proc, tc_view_t *v) {
    const json_t *outcomes = json_get_arr(proc, "cancelled"), *o;
    if (!str_eq(json_get_str(proc, "op"), "cancel") || !json_len(outcomes)) return;
    tui_node_t *list = tc_keyed(tui_node_new("list"), NULL, "omp.tool.proc.cancelled");
    json_arr_foreach(outcomes, i, o) {
        const char *id = json_get_str(o, "id") ? json_get_str(o, "id") : "", *status = json_get_str(o, "status") ? json_get_str(o, "status") : "";
        const char *tone = str_eq(status, "cancelled") ? "warning" : "error";
        const json_t *job = job_by_id(proc, id);
        char *name = tc_clean_text(id);
        json_t *label = json_arr();
        tui_node_t *item = tc_keyed(tui_node_new("item"), id, NULL);
        if (job) {
            char *what = tc_clean_text(json_get_str(job, "label") ? json_get_str(job, "label") : "");
            json_push(label, tc_span(json_get_str(job, "type") ? json_get_str(job, "type") : "job", "accent"));
            json_push(label, tc_span(" ", NULL));
            tui_node_set(item, "detail", one_span(what, "muted"));
            tui_node_set_str(item, "tone", tone);
            free(what);
        }
        json_push(label, tc_span(name, "toolOutput"));
        tui_node_set(item, "label", label);
        tui_node_set(item, "value", one_span(status, tone));
        tui_node_add(list, item);
        free(name);
    }
    tc_view_add(v, list);
}

static void present_proc(const tc_call_t *c, tc_view_t *v, const char *target, const char *content) {
    char *id;
    const char *action = proc_action(target, &id);
    char *title = xasprintf("Proc %s", action), *shown = tc_clean_text(*id ? id : PT_ELLIPSIS);
    const json_t *d = c->has_result && !c->is_error ? json_get_obj(c->details, "proc") : NULL, *daemon = json_get_obj(d, "daemon");
    label_start(v, title);
    label_add(v, shown, "accent");
    if (daemon) {
        strvec_t facts = {0};
        daemon_facts(daemon, &facts);
        char *all = strvec_join(&facts, " \xc2\xb7 ");
        label_add(v, all, "muted");
        free(all);
        strvec_free(&facts);
    } else if (str_eq(action, "mode") && content) {
        char *mode = tc_clean_text(content);
        label_add(v, mode, "muted");
        free(mode);
    }
    if (c->is_error) {
        add_error(c, v, "Process operation failed.");
    } else {
        if (c->has_result && str_eq(action, "kill")) v->tone = "warning";
        if (str_eq(action, "stdin")) add_quote(v, content);
        add_cancelled(d, v);
    }
    free(shown);
    free(title);
    free(id);
}

static void present_cfg(const tc_call_t *c, tc_view_t *v, const char *target, const char *content) {
    const json_t *d = c->has_result ? json_get_obj(c->details, "cfg") : NULL;
    const char *outcome = json_get_str(d, "outcome");
    char *path = cfg_path(d, target);
    bool saved = cfg_saved(d, target);
    label_start(v, "Config");
    label_add(v, path, "muted");
    free(path);
    if (c->is_error) {
        add_error(c, v, "Settings write failed.");
        return;
    }
    label_add(v, saved ? "persist" : "session", saved ? "accent strong" : "muted");
    if (str_eq(outcome, "declined")) label_add(v, "declined", "warning strong"), v->tone = "warning";
    if (str_eq(outcome, "unchanged")) label_add(v, "unchanged", "muted");
    if (json_get(d, "presetEdit")) label_add(v, "preset edit", "warning strong");
    char *trimmed = str_trim(content ? content : ""), *prev = tc_clean_text(json_get_str(d, "previous") ? json_get_str(d, "previous") : "");
    char *next = tc_clean_text(json_get_str(d, "value") ? json_get_str(d, "value") : content ? trimmed : PT_ELLIPSIS);
    json_t *change = json_arr();
    if (d) json_push(change, tc_span(prev, "dim"));
    json_push(change, tc_span(d ? " \xe2\x86\x92 " : "\xe2\x86\x92 ", "dim"));
    json_push(change, tc_span(next, "toolOutput"));
    tc_view_add(v, tc_spans_node(change, "word"));
    if (json_get_str(d, "effective")) {
        char *eff = tc_clean_text(json_get_str(d, "effective"));
        char *t = xasprintf("still %s: a higher-precedence layer overrides the saved value", eff);
        tc_view_add(v, tc_spans_node(one_span(t, "warning"), "word"));
        free(t);
        free(eff);
    }
    free(next);
    free(prev);
    free(trimmed);
}

/* a write to `agent://`, `proc://` or `cfg://`, or a path streaming in that could still become one; false: a file */
static bool present_card(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"path", "file_path", "content", NULL}, *const DETAILS[] = {"message", "proc", "cfg", NULL};
    const json_t *pv = json_get(c->args, "file_path");
    if (!json_is_str(pv)) pv = json_get(c->args, "path");
    const char *raw = json_sv(pv), *content = json_get_str(c->args, "content"), *target;
    if (!c->has_result && raw && !json_get(c->args, "content") && !c->args_complete && could_become_card_url(raw)) {
        /* only the tool's label until the URL says which card it is; a terminal draws nothing yet */
        v->label = one_span(c->label ? c->label : "Write", "toolTitle");
        json_set_str(tc_view_term(v), "look", "write-card");
        return true;
    }
    wcard_t kind = url_card(raw ? raw : "", c->has_result ? c->details : NULL, &target);
    if (kind == WC_NONE) return false;
    tc_term_call(v, c, ARGS, DETAILS);
    json_set_str(v->term, "look", "write-card");
    json_set_int(v->term, "card", kind);
    json_set_str(v->term, "target", target);
    if (c->has_result) json_set(v->term, "text", json_str_own(tc_result_text(c->content)));
    if (kind == WC_MESSAGE) present_message(c, v, target, content);
    else if (kind == WC_PROC) present_proc(c, v, target, content);
    else present_cfg(c, v, target, content);
    return true;
}

/* ---------- presenter: files ---------- */

/* the fence language of a written file that is drawn as a figure; NULL: none */
static const char *figure_lang(const char *path, const char *content) {
    static const char *const FENCES[][2] = {{"svg", "svg"}, {"mmd", "mermaid"}, {"mermaid", "mermaid"}, {"obj", "obj"}, {"ply", "ply"},
                                            {"wrl", "wrl"}, {"vrml", "vrml"}, {"x3dv", "x3dv"}, {"stl", "stl"}, {"gltf", "gltf"},
                                            {"usda", "usda"}, {"usd", "usd"}};
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/') || !has_text(content)) return NULL;
    for (size_t i = 0; i < ARRAY_LEN(FENCES); i++)
        if (!strcasecmp(dot + 1, FENCES[i][0])) return FENCES[i][1];
    return NULL;
}

static void add_source(const tc_call_t *c, tc_view_t *v, const char *path, const char *content) {
    const char *fence = figure_lang(path, content);
    bool closed = c->has_result || c->args_complete;
    if (fence && (closed || strcmp(fence, "mermaid") != 0)) {
        char *text = xasprintf("```%s\n%s%s", fence, content, !closed ? "" : str_ends(content, "\n") ? "```" : "\n```");
        tui_node_t *figure = tc_keyed(tc_text_node("md", text), "figure", "omp.tool.write.figure");
        tui_node_set_bool(figure, "stream", !closed);
        tc_view_add(v, figure);
        free(text);
    }
    tui_node_t *source = tc_keyed(tc_text_node("code", content), "source", NULL);
    if (*path) tui_node_set(source, "path", json_str_own(pt_sanitize(path)));
    tui_node_set_bool(source, "numbers", true);
    tui_node_set_bool(source, "wrap", true);
    tc_view_add(v, source);
    json_free(v->preview);
    v->preview = tc_preview_lines(fence ? FIGURE_LINES : SOURCE_LINES);
}

static bool write_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"path", "file_path", NULL}, *const DETAILS[] = {"madeExecutable", NULL};
    if (present_card(c, v)) return true;
    const char *path = tc_path_arg(c->args) ? tc_path_arg(c->args) : "";
    char *content = strip_cr(json_get_str(c->args, "content")), *shown = tc_display_path(path, c->cwd);
    tc_term_call(v, c, ARGS, DETAILS);
    json_set_str(v->term, "look", "write");
    json_set_str(tc_view_head(v), "title", "Write");
    if (*path) {
        char *clean = tc_clean_text(shown);
        tc_head_str(v, "target", clean);
        free(clean);
    }
    json_set_str(v->head, "targetKind", "path");
    char *href = c->has_result ? tc_file_href(json_get_str(c->details, "resolvedPath")) : NULL;
    if (href) json_set_str(v->head, "href", href);
    if (*content) {
        char *lines = tc_count_text((int64_t)str_count(content, "\n") + 1, "line");
        tc_head_meta(v, lines);
        free(lines);
    } else if (json_get_str(c->args, "content")) {
        json_set_bool(v->term, "empty", true);
    }
    if (c->has_result && !c->partial && json_get_bool(c->details, "madeExecutable", false)) {
        json_t *badges = json_arr(), *b = json_obj();
        json_set_str(b, "text", "executable");
        json_set_str(b, "tone", "success");
        json_push(badges, b);
        json_set(v->head, "badges", badges);
    }
    char *text = c->has_result ? tc_text_of(c->content) : xstrdup("");
    if (*text && (c->is_error || c->partial)) json_set_str(v->term, "text", text);
    if (c->has_result && c->is_error) {
        add_error(c, v, "");
    } else {
        if (c->has_result && c->partial && *text) {
            tui_node_t *progress = tc_spans_node(one_span(text, "muted"), NULL);
            tui_node_set_str(progress, "truncate", "end");
            tc_view_add(v, progress);
        }
        if (*content) add_source(c, v, path, content);
    }
    free(text);
    free(href);
    free(shown);
    free(content);
    return true;
}

/* ---------- look: URL writes ---------- */

/* fg(slot, bracketed(s)): `⟦s⟧` */
static char *fg_bracketed(tui_tc_t slot, const char *s) {
    char *b = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), s, tc_sym("format.bracketRight")), *r = tc_fg(slot, b);
    free(b);
    return r;
}

/* ErrorText as the card paints it: errorDetail of the cleaned, trimmed message */
static void card_error(const char *text, const char *fallback, strvec_t *rows) {
    char *cl = tc_clean_text(text && *text ? text : fallback), *tr = str_trim(cl);
    strvec_push_own(rows, tc_error_detail(tr));
    free(tr);
    free(cl);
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
            char *dur = fmt_duration(json_get_int(job, "durationMs", 0)), *durs = tc_fg(TUI_TC_DIM, dur);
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
    if (c->has_result && c->is_error && nr == 0) card_error(c->text, "Message delivery failed.", rows);
    else {
        bool spine = nr > 1 || failed > 0; /* the receipts list follows */
        if (has_text(body)) quote_rows(body, spine, c->expanded, width, rows);
        if (c->has_result && nr == 0) { /* NoteText */
            char *cl = tc_clean_text(c->text && *c->text ? c->text : "No live peers to broadcast to.");
            char *m = tc_fg(TUI_TC_MUTED, cl);
            strvec_push_own(rows, xasprintf("  %s", m));
            free(m), free(cl);
        }
        if (spine) receipt_rows(receipts, c->expanded, rows);
    }
    free(title);
    strvec_free(&meta);
    free(recipient);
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
    if (daemon) {
        const char *state = json_get_str(daemon, "state");
        bool up = str_eq(state, "ready") || str_eq(state, "running");
        daemon_facts(daemon, &meta);
        char *first = meta.v[0];
        meta.v[0] = tc_fg(up ? TUI_TC_SUCCESS : str_eq(state, "failed") ? TUI_TC_ERROR : TUI_TC_WARNING, first);
        free(first);
    }
    else if (str_eq(action, "mode") && content && *content) strvec_push_own(&meta, tc_clean_text(content));
    tc_status_t st = !c->has_result ? TC_ST_PENDING : c->is_error ? TC_ST_ERROR : str_eq(action, "kill") ? TC_ST_ABORTED : TC_ST_SUCCESS;
    char *title = xasprintf("Proc %s %s", action, shown);
    strvec_push_own(rows, card_head(tc_status_icon(st, -1), title, NULL, &meta, &badges));
    if (c->has_result && c->is_error) card_error(c->text, "Process operation failed.", rows);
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
    if (failed) card_error(c->text, "Settings write failed.", rows);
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

static void paint_card(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *kind = tc_look_term(n, "card");
    if (!kind) return; /* the URL is still streaming in */
    tc_call_t c = tc_look_call(n, cx);
    const char *target = json_sv(tc_look_term(n, "target")), *content = json_get_str(c.args, "content");
    int width = tui_paint_width(cx);
    strvec_t rows = {0};
    if (kind->u.num.i == WC_MESSAGE) message_card(&c, target, content ? content : "", width, &rows);
    else if (kind->u.num.i == WC_PROC) proc_card(&c, target, content, &rows);
    else cfg_card(&c, target, content, &rows);
    for (size_t i = 0; i < rows.n; i++) pt_row(out, pt_cut(cx, rows.v[i], width, NULL));
    strvec_free(&rows);
}

/* ---------- look: files ---------- */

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

static void paint_write(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    const tui_node_t *source = tc_look_find(n, "source");
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const char *raw = json_get_str(c->args, "path");
    if (!raw) raw = json_get_str(c->args, "file_path");
    if (!raw) raw = "";
    const char *content = source ? tc_look_text(source) : tc_look_term(n, "empty") ? "" : NULL;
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
        char *ed = tc_error_detail(c->text);
        tc_split_lines(ed, &body);
        free(ed);
        state = TC_STATE_ERROR;
        border = TUI_TC_ERROR;
    } else {
        char *suffix = count_suffix(count_lines(content));
        char *exec = !c->partial && json_get_bool(c->details, "madeExecutable", false)
                         ? xasprintf("%s%s", pt_fg(cx, TUI_TC_DIM, " \xc2\xb7 "), pt_fg(cx, TUI_TC_SUCCESS, "made executable!"))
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
            if (c->text) {
                char *t = tc_replace_tabs(c->text);
                char *tr = tui_truncate_to_width(t, 110, NULL);
                strvec_push_own(&body, tc_fg(TUI_TC_MUTED, tr));
                free(tr);
                free(t);
            }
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

void tc_write_init(void) {
    static const tc_presenter_t PRESENTER = {.present = write_present, .streams_body = true};
    static const tc_look_t FILE_LOOK = {.paint = paint_write, .margin = true, .animated = true}, CARD_LOOK = {.paint = paint_card};
    tc_presenter_define("write", &PRESENTER);
    tc_look_define("write", &FILE_LOOK);
    tc_look_define("write-card", &CARD_LOOK);
}
