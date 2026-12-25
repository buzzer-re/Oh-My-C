/* tc_view.c - see tc_view.h (omp ui/tools/{contract,registry}.ts, ui/transcript/tool-block.tsx toolNodeProps and
 * ui/styles/tools/{look,block}.ts). */
#include "ui/tools/tc_common.h"

#include <time.h>

#include "img/img.h"
#include "tools/jobtext.h"
#include "tui/components.h"
#include "tui/motion.h"
#include "tui/native/connection.h"
#include "tui/term/painters.h"
#include "tui/termcaps.h"

#define DEFAULT_PREVIEW_LINES 10 /* lines a collapsed body shows when the view sets no clamp */

/* ---------- registry ---------- */

static hmap_t g_presenters, g_looks; /* name -> tc_presenter_t / tc_look_t (static) */

static void paint_tool_block(tui_node_t *n, tui_paint_t *cx, tui_block_t *out);
static void paint_command(tui_node_t *n, tui_paint_t *cx, tui_block_t *out);

static void tools_ready(void) {
    static bool done;
    if (done) return;
    done = true;
    tui_painter_define_role("tool", "omp.tool", true, paint_tool_block);
    tui_painter_define_role("col", TC_COMMAND_ROLE, false, paint_command);
    tc_tools_init();
}

void tc_presenter_define(const char *tool, const tc_presenter_t *p) { hmap_put(&g_presenters, tool, (void *)p); }
void tc_look_define(const char *look, const tc_look_t *l) { hmap_put(&g_looks, look, (void *)l); }

static const void *find_tool(const hmap_t *m, const char *tool) {
    const void *own = tool ? hmap_get(m, tool) : NULL;
    return own || !tool || strncmp(tool, "mcp__", 5) != 0 ? own : hmap_get(m, "mcp__");
}

const tc_presenter_t *tc_presenter_for(const char *tool) {
    tools_ready();
    return find_tool(&g_presenters, tool);
}

const tc_presenter_t *tc_presenter_of(const tc_call_t *c) {
    if (!c->unregistered) {
        const tc_presenter_t *own = tc_presenter_for(c->name);
        if (own) return own;
    }
    return tc_presenter_for("default");
}

const tc_look_t *tc_look_for(const tui_node_t *tool) {
    tools_ready();
    const json_t *look = tc_look_term(tool, "look");
    const tc_look_t *l = find_tool(&g_looks, json_is_str(look) ? look->u.str.s : tc_look_str(tool, "name"));
    return l ? l : hmap_get(&g_looks, "default");
}

/* ---------- for presenters ---------- */

void tc_view_add(tc_view_t *v, tui_node_t *n) {
    if (n) vec_push(&v->body, n);
}

json_t *tc_view_head(tc_view_t *v) { return v->head ? v->head : (v->head = json_obj()); }
json_t *tc_view_term(tc_view_t *v) { return v->term ? v->term : (v->term = json_obj()); }

void tc_text_source(tui_node_t *n, const char *source) {
    const char *text = pt_str(n, "text");
    if (strcmp(text ? text : "", source) == 0) return;
    json_t *term = json_obj();
    json_set_str(term, "source", source);
    tui_node_set(n, "term", term);
}

tui_node_t *tc_text_node(const char *kind, const char *text) {
    tui_node_t *n = tui_node_new(kind);
    tui_node_set(n, "text", json_str_own(strcmp(kind, "ansi") == 0 ? utf8_sanitize(text, strlen(text)) : pt_sanitize(text)));
    tc_text_source(n, text);
    return n;
}

void tc_head_str(tc_view_t *v, const char *prop, const char *s) {
    if (s) json_set(tc_view_head(v), prop, json_str_own(pt_sanitize(s)));
}

void tc_head_meta(tc_view_t *v, const char *s) {
    json_t *head = tc_view_head(v), *meta = json_get_arr(head, "meta");
    if (!meta) json_set(head, "meta", meta = json_arr());
    json_push(meta, json_str_own(pt_sanitize(s)));
}

json_t *tc_span(const char *t, const char *style) {
    json_t *s = json_obj();
    json_set(s, "t", json_str_own(pt_sanitize(t)));
    if (style) json_set_str(s, "s", style);
    return s;
}

tui_node_t *tc_spans_node(json_t *spans, const char *wrap) {
    tui_node_t *n = tui_node_new("text");
    tui_node_set(n, "spans", spans);
    if (wrap) tui_node_set_str(n, "wrap", wrap);
    return n;
}

char *tc_plain_text(const json_t *text) {
    sb_t b = SB_INIT;
    const json_t *span;
    if (json_is_str(text)) sb_append(&b, text->u.str.s);
    json_arr_foreach(text, i, span) if (json_get_str(span, "t")) sb_append(&b, json_get_str(span, "t"));
    return sb_detach(&b);
}

json_t *tc_preview_lines(int n) {
    json_t *p = json_obj();
    json_set_int(p, "lines", n);
    return p;
}

/* ---------- the node (toolNodeProps) ---------- */

static bool interrupt_skipped(const tc_call_t *c) {
    return c->has_result && !c->partial && str_eq(json_get_str(c->details, "source"), "interrupt_skipped");
}

static const char *status_of(const tc_call_t *c) {
    if (c->has_result && !c->partial) return interrupt_skipped(c) ? "cancelled" : c->is_error ? "error" : "done";
    if (c->sealed) return "cancelled";
    return c->exec_started ? "running" : "pending";
}

/* callIntent: the brief label of the call's `i` */
static char *call_intent(const json_t *args) {
    const char *i = json_get_str(args, "i");
    if (!i) return NULL;
    char *label = tool_intent_label(i), *plain = pt_sanitize(label), *t = str_trim(plain);
    free(plain);
    free(label);
    if (*t) return t;
    free(t);
    return NULL;
}

/* moves the props `keys` of `from` over, when present */
static void take(json_t *props, json_t *from, const char *const *keys, size_t n) {
    for (size_t i = 0; i < n; i++) {
        json_t *val = json_take(from, keys[i]);
        if (val) json_set(props, keys[i], val);
    }
}

static json_t *title_of(tc_view_t *v, const tc_call_t *c) {
    json_t *t = json_take(v->head, "title");
    if (!t && v->label) t = v->label, v->label = NULL;
    return t ? t : json_str_own(pt_sanitize(c->label ? c->label : c->name ? c->name : ""));
}

static json_t *term_of(tc_view_t *v, const tc_call_t *c) {
    json_t *term = v->term ? v->term : json_obj();
    v->term = NULL;
    json_set_bool(term, "expanded", c->expanded);
    if (c->is_error) json_set_bool(term, "error", true);
    if (c->spinner >= 0) json_set_bool(term, "spinning", true);
    if (c->elapsed_ms >= 0) json_set_int(term, "startedAt", c->started_at);
    if (c->concise) {
        json_set_str(term, "compact", "concise");
        json_set_int(term, "at", c->called_at);
    }
    return term;
}

static json_t *tool_props(tc_view_t *v, const tc_call_t *c, const tc_presenter_t *p) {
    static const char *const FACTS[] = {"target", "targetKind", "lang", "command", "href", "meta", "badges", "note", "exit"};
    json_t *props = json_obj();
    const char *status = status_of(c), *name = c->name ? c->name : "";
    bool live = str_eq(status, "pending") || str_eq(status, "running");
    bool frameless = v->inline_ >= 0 ? v->inline_ : p->inline_;
    bool has_body = v->body.n > 0;
    json_set_str(props, "name", name);
    json_set(props, "title", title_of(v, c));
    json_set_str(props, "status", status);
    json_set_str(props, "frame", c->concise || frameless ? "inline" : "card");
    json_set_bool(props, "collapsible", has_body || c->concise);
    if (c->id) json_set_str(props, "key", c->id);
    json_set(props, "role", json_str_own(xasprintf("omp.tool.%s", name)));
    if (c->concise) {
        json_set_str(props, "target", c->concise);
        json_set_str(props, "targetKind", "text");
        take(props, v->head, FACTS + 7, 2); /* the command, links and facts stay in the card */
    } else {
        take(props, v->head, FACTS, ARRAY_LEN(FACTS));
    }
    if (c->sealed && (!c->has_result || c->partial)) json_set_str(props, "note", "cancelled");
    if (str_eq(status, "running")) json_set_int(props, "age", MAX(0, c->elapsed_ms));
    if (!live && c->has_took) json_set_int(props, "took", c->took_ms);
    if (c->called_at) json_set_int(props, "at", c->called_at);
    if (has_body || c->concise) {
        bool folded = c->fold ? c->fold > 0 : v->folded || !(c->expanded || (live && p->streams_body && !c->concise));
        json_set_bool(props, "collapsed", v->open && !c->concise ? false : folded);
        json_t *preview = v->preview;
        v->preview = NULL;
        if (c->concise || !preview) {
            json_free(preview);
            preview = c->concise || frameless ? json_str("none") : tc_preview_lines(DEFAULT_PREVIEW_LINES);
        }
        json_set(props, "preview", preview);
    }
    if (interrupt_skipped(c)) json_set_str(props, "tone", "info");
    else if (v->tone) json_set_str(props, "tone", v->tone);
    if (v->expired) json_set_bool(props, "expired", true);
    if (v->tools) json_set(props, "tools", v->tools), v->tools = NULL;
    char *intent = call_intent(c->args);
    json_t *derived = json_take(v->head, "intent"); /* what the tool says a call without one is about */
    if (intent) json_set(props, "intent", json_str_own(intent)), json_free(derived);
    else if (derived) json_set(props, "intent", derived);
    if (v->access) json_set(props, "access", v->access), v->access = NULL;
    json_set(props, "term", term_of(v, c));
    return props;
}

/* ---------- result pictures (imageNodes) ---------- */

void (*tc_image_rows_fn)(const json_t *image, const char *key, int width, strvec_t *out);

typedef struct {
    const json_t *image; /* the result's block: the card is described again before it goes */
    char *key;
} picture_t;

static void picture_paint(tui_node_t *n, int width, strvec_t *out, void *ud) {
    const picture_t *p = ud;
    tc_image_rows_fn(p->image, p->key, width, out);
}

static void picture_free(void *ud) {
    picture_t *p = ud;
    free(p->key);
    free(p);
}

/* A Tern terminal gets the image as a blob; the picture of a cell terminal is drawn by termcaps.c. */
static tui_node_t *picture_node(const tc_call_t *c, const json_t *image, size_t k) {
    const char *data = json_get_str(image, "data"), *mime = json_get_str(image, "mimeType");
    tui_node_t *n;
    if (tui_image_protocol() == TUI_IMG_NATIVE) {
        size_t len = 0;
        uint8_t *bytes = base64_decode(data, strlen(data), &len);
        if (!bytes) return NULL;
        char id[65];
        img_meta_t m;
        tsp_blob_register(bytes, len, mime, id);
        n = tui_node_new("image");
        tui_node_set_str(n, "blob", id);
        tui_node_set_str(n, "alt", mime);
        if (img_sniff(bytes, len, &m) && m.w > 0 && m.h > 0) {
            tui_node_set_int(n, "w", m.w);
            tui_node_set_int(n, "h", m.h);
        }
        free(bytes);
    } else {
        picture_t *p = xcalloc(1, sizeof *p);
        p->image = image;
        p->key = xasprintf("te%s:%zu", c->id ? c->id : "", k);
        n = tui_node_canvas(&(tui_canvas_t){.paint = picture_paint, .free_ud = picture_free, .ud = p});
    }
    char key[24];
    snprintf(key, sizeof key, "img%zu", k);
    tui_node_set_key(n, key);
    json_t *term = json_obj();
    json_set_str(term, "role", TC_PICTURE_ROLE);
    tui_node_set(n, "term", term);
    return n;
}

static bool draws_images(const tc_view_t *v) {
    for (size_t i = 0; i < v->body.n; i++)
        if (!strcmp(tui_node_kind(v->body.v[i]), "image")) return true;
    return false;
}

static void add_pictures(const tc_call_t *c, tc_view_t *v) {
    if (!c->show_images || !tc_image_rows_fn || draws_images(v)) return;
    const json_t *blk;
    size_t k = 0;
    json_arr_foreach(c->content, i, blk) if (str_eq(json_get_str(blk, "type"), "image") && json_get_str(blk, "data") &&
                                             json_get_str(blk, "mimeType")) tc_view_add(v, picture_node(c, blk, k++));
}

static void view_clear(tc_view_t *v) {
    for (size_t i = 0; i < v->body.n; i++) tui_node_unref(v->body.v[i]);
    vec_free(&v->body);
    json_free(v->head);
    json_free(v->label);
    json_free(v->preview);
    json_free(v->tools);
    json_free(v->access);
    json_free(v->term);
}

/* ---------- untrusted text ---------- */

/* a control character other than a tab or line break anywhere in the strings of `v` */
static bool has_control(const json_t *v) {
    const json_t *x;
    const char *k;
    json_t *m;
    if (json_is_str(v))
        for (const unsigned char *p = (const unsigned char *)v->u.str.s; *p; p++)
            if ((*p < 0x20 && *p != '\n' && *p != '\t') || *p == 0x7f) return true;
    json_arr_foreach(v, i, x) if (has_control(x)) return true;
    json_obj_foreach(v, i, k, m) if (has_control(m)) return true;
    return false;
}

static json_t *without_control(const json_t *v) {
    const json_t *x;
    const char *k;
    json_t *m;
    if (json_is_str(v)) return json_str_own(pt_sanitize(v->u.str.s));
    if (json_is_arr(v)) {
        json_t *a = json_arr();
        json_arr_foreach(v, i, x) json_push(a, without_control(x));
        return a;
    }
    if (!json_is_obj(v)) return json_clone(v);
    json_t *o = json_obj();
    json_obj_foreach(v, i, k, m) json_set(o, k, without_control(m));
    return o;
}

/* Models and tools write what a card shows: no prop but the text of an `ansi` reaches a Tern terminal with an escape sequence,
 * whatever a presenter passed on. `term` never leaves omc. */
static void make_plain(tui_node_t *n) {
    const json_t *props = tui_node_props(n);
    bool ansi = !strcmp(tui_node_kind(n), "ansi");
    for (size_t i = 0; json_is_obj(props) && i < props->u.obj.n; i++) {
        const char *k = props->u.obj.keys[i];
        if (!strcmp(k, "term") || (ansi && !strcmp(k, "text")) || !has_control(props->u.obj.vals[i])) continue;
        json_t *clean = without_control(props->u.obj.vals[i]);
        char *key = xstrdup(k);
        tui_node_set(n, key, clean);
        free(key);
        props = tui_node_props(n);
    }
    for (size_t i = 0; i < tui_node_count(n); i++) make_plain(tui_node_at(n, i));
}

tui_node_t *tc_describe(const tc_call_t *c) {
    const tc_presenter_t *p = tc_presenter_of(c);
    tc_view_t v = {.inline_ = -1};
    bool shown = p->present(c, &v);
    if (c->concise) { /* unfolding it describes the full card */
        for (size_t i = 0; i < v.body.n; i++) tui_node_unref(v.body.v[i]);
        v.body.n = 0;
    } else {
        add_pictures(c, &v);
    }
    tui_node_t *n = tui_node_new("tool");
    json_t *props = tool_props(&v, c, p);
    if (!shown && !c->concise) json_set_bool(props, "hidden", true);
    tui_node_set_props(n, props);
    for (size_t i = 0; i < v.body.n; i++) tui_node_add(n, v.body.v[i]);
    v.body.n = 0;
    view_clear(&v);
    make_plain(n);
    return n;
}

/* nestedHead: one line of the command's label or head facts */
static json_t *command_head(const json_t *props, int exit_code) {
    json_t *spans = json_arr();
    const json_t *title = json_get(props, "title"), *part;
    if (json_is_arr(title)) {
        json_arr_foreach(title, i, part) json_push(spans, json_clone(part));
    } else {
        json_push(spans, tc_span(json_is_str(title) ? title->u.str.s : "", "toolTitle strong"));
    }
    strvec_t details = {0};
    char *target = tc_plain_text(json_get(props, "target"));
    if (*target) strvec_push(&details, target);
    free(target);
    json_arr_foreach(json_get_arr(props, "meta"), i, part) strvec_push_own(&details, tc_plain_text(part));
    for (size_t i = 0; i < details.n; i++) {
        if (!*details.v[i]) continue;
        json_push(spans, tc_span(" ", NULL));
        json_push(spans, tc_span(details.v[i], "muted"));
    }
    strvec_free(&details);
    int64_t exit = json_get_int(props, "exit", exit_code);
    if (exit) {
        char *t = xasprintf("exit %lld", (long long)exit);
        json_push(spans, tc_span(" ", NULL));
        json_push(spans, tc_span(t, "error"));
        free(t);
    }
    char *note = tc_plain_text(json_get(props, "note"));
    if (*note) {
        json_push(spans, tc_span(" ", NULL));
        json_push(spans, tc_span(note, "muted"));
    }
    free(note);
    return spans;
}

tui_node_t *tc_command_node(const tc_call_t *c, const tc_presenter_t *p) {
    tc_view_t v = {.inline_ = -1};
    bool shown = p->present(c, &v);
    tui_node_t *col = tui_node_new("col");
    json_t *props = tool_props(&v, c, p), *term = json_obj();
    tui_node_t *head = tc_spans_node(command_head(props, c->exit_code), "none");
    tui_node_set_key(head, "head");
    tui_node_set_str(head, "role", TC_COMMAND_ROLE ".head");
    tui_node_set_str(head, "truncate", "end");
    json_set(term, "tool", props);
    tui_node_set_str(col, "role", TC_COMMAND_ROLE);
    tui_node_set_str(col, "gap", "sm");
    tui_node_set(col, "term", term);
    if (!shown) tui_node_set_bool(col, "hidden", true);
    tui_node_add(col, head);
    for (size_t i = 0; i < v.body.n; i++) tui_node_add(col, v.body.v[i]);
    v.body.n = 0;
    view_clear(&v);
    make_plain(col);
    return col;
}

/* ---------- for looks ---------- */

bool tc_look_nested(const tui_node_t *tool) { return strcmp(tui_node_kind(tool), "tool") != 0; }

const json_t *tc_look_prop(const tui_node_t *tool, const char *prop) {
    return tc_look_nested(tool) ? json_get(pt_term(tool, "tool"), prop) : pt_prop(tool, prop);
}

const char *tc_look_str(const tui_node_t *tool, const char *prop) { return json_sv(tc_look_prop(tool, prop)); }
const json_t *tc_look_term(const tui_node_t *tool, const char *fact) { return json_get(tc_look_prop(tool, "term"), fact); }

static size_t head_rows(const tui_node_t *tool) { return tc_look_nested(tool) ? 1 : 0; }
size_t tc_look_count(const tui_node_t *tool) { return tui_node_count(tool) - MIN(tui_node_count(tool), head_rows(tool)); }
tui_node_t *tc_look_at(const tui_node_t *tool, size_t i) { return tui_node_at(tool, i + head_rows(tool)); }

const char *tc_look_text(const tui_node_t *n) {
    const char *source = json_sv(pt_term(n, "source")), *text = source ? source : pt_str(n, "text");
    return text ? text : "";
}

tui_node_t *tc_look_find(const tui_node_t *n, const char *key) {
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (str_eq(tui_node_key(c), key)) return c;
    }
    return NULL;
}

static bool term_flag(const tui_node_t *tool, const char *fact) {
    const json_t *v = tc_look_term(tool, fact);
    return json_is_bool(v) && v->u.b;
}

bool tc_look_expanded(const tui_node_t *tool) { return term_flag(tool, "expanded"); }

bool tc_look_failed(const tui_node_t *tool) { return term_flag(tool, "error"); }

bool tc_look_active(const tui_node_t *tool) {
    const char *s = tc_look_str(tool, "status");
    return str_eq(s, "pending") || str_eq(s, "running");
}

int tc_look_spinner(const tui_node_t *tool, tui_paint_t *cx) {
    if (!term_flag(tool, "spinning") || tui_paint_still(cx)) return -1;
    int interval = tui_paint_spinner_interval(cx);
    return interval <= 0 ? 0 : (int)(tui_paint_now(cx, false) / interval % 720720); /* tui_spinner_tick() */
}

int64_t tc_look_elapsed(const tui_node_t *tool, tui_paint_t *cx) {
    const json_t *took = tc_look_prop(tool, "took"), *start = tc_look_term(tool, "startedAt");
    if (!tc_look_active(tool)) return json_is_num(took) ? took->u.num.i : -1;
    if (!json_is_num(start)) return -1;
    /* a static spinner keeps the clocks still, too: the card shows the time of its last change */
    if (!tui_spinner_animated()) return json_get_int(tui_node_props(tool), "age", 0);
    return MAX(0, tui_paint_now(cx, false) - start->u.num.i);
}

int (*tc_term_rows_fn)(void);
static int g_term_rows; /* tc_render()'s call says */

int tc_look_window(void) { return tc_preview_window_rows(g_term_rows > 0 || !tc_term_rows_fn ? g_term_rows : tc_term_rows_fn()); }

tc_status_t tc_look_status(const tui_node_t *tool) {
    return tc_look_active(tool) ? TC_ST_PENDING : tc_look_failed(tool) ? TC_ST_ERROR : TC_ST_SUCCESS;
}

/* ---------- the tool block (block.ts) ---------- */

/* paintConcise, recentActivityRow: `21:59:20 <status> bash Checking repo states  12s` */
static void paint_concise(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *status = pt_str(n, "status"), *tail = "";
    if (str_eq(status, "running")) {
        int64_t ms = tc_look_elapsed(n, cx);
        if (ms >= 0) tail = pt_fmt(cx, " %llds", (long long)(ms / 1000));
    } else if (json_is_num(pt_prop(n, "took"))) {
        char *d = fmt_duration(json_get_int(tui_node_props(n), "took", 0));
        tail = pt_fmt(cx, " %s", d);
        free(d);
    }
    int room = MAX(1, width - tui_visible_width(tail));
    time_t at = (time_t)(json_get_int(pt_prop(n, "term"), "at", 0) / 1000);
    struct tm tm;
    localtime_r(&at, &tm);
    const char *glyph = tc_look_active(n)            ? pt_fg(cx, TUI_TC_ACCENT, tui_sym("status.running"))
                        : tc_look_failed(n)          ? pt_fg(cx, TUI_TC_ERROR, tui_sym("status.error"))
                        : str_eq(status, "cancelled") ? pt_fg(cx, TUI_TC_WARNING, tui_sym("status.aborted"))
                                                      : pt_fg(cx, TUI_TC_SUCCESS, tui_sym("status.success"));
    const char *prefix = pt_fmt(cx, "%s %s %s ", pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec)),
                                glyph, pt_fg(cx, TUI_TC_MUTED, pt_cut(cx, pt_str(n, "name"), room, NULL)));
    const char *own = json_sv(pt_term(n, "summary")); /* a read's head names its file */
    const char *summary = pt_cut(cx, own ? own : pt_str(n, "target"), MAX(1, room - tui_visible_width(prefix)), NULL);
    pt_row(out, pt_cut(cx, pt_fmt(cx, "%s%s%s", prefix, summary, *tail ? pt_fg(cx, TUI_TC_DIM, tail) : ""), width, NULL));
}

/* the look's rows in its box or with the inset of prose */
static void paint_look(const tc_look_t *look, tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), pad = look->boxed ? 2 : look->inset ? tui_padding_x(1) : 0;
    bool still = !look->clocked && !look->animated;
    if (pad == 0) {
        tui_paint_with(cx, look->paint, n, width, still, out);
        return;
    }
    tui_block_t inner = {.cursor_row = -1};
    tui_paint_with(cx, look->paint, n, MAX(1, width - pad), still, &inner);
    if (look->boxed) {
        tc_tinted_box(&inner.rows, width,
                      tc_look_active(n)       ? TUI_TC_TOOL_PENDING_BG
                      : tc_look_failed(n)     ? TUI_TC_TOOL_ERROR_BG
                                              : TUI_TC_TOOL_SUCCESS_BG,
                      &out->rows);
    } else {
        for (size_t i = 0; i < inner.rows.n; i++)
            strvec_push_own(&out->rows, *inner.rows.v[i] ? xasprintf("%*s%s", pad, "", inner.rows.v[i]) : xstrdup(""));
    }
    out->heading = inner.heading + (look->boxed && inner.heading ? 1 : 0);
    tui_block_hits(out, &inner, look->boxed ? 1 : 0, look->boxed ? 1 : pad);
    strvec_free(&inner.rows);
    for (size_t i = 0; i < inner.hits.n; i++) {
        free(inner.hits.v[i].item);
        free(inner.hits.v[i].act);
    }
    vec_free(&inner.hits);
}

/* The transcript lays out the blank rows around a card (chat.c), so `margin` adds none here. Under the look, the result's
 * pictures, each after a blank row. */
static void paint_tool_block(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    if (pt_term(n, "compact")) {
        paint_concise(n, cx, out);
        return;
    }
    paint_look(tc_look_for(n), n, cx, out);
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (!str_eq(tui_node_role(c), TC_PICTURE_ROLE)) continue;
        pt_row(out, "");
        tui_block_append(out, tui_paint_child(cx, c, tui_paint_width(cx), -1), 0);
    }
}

/* a tool command inside a shell run: its tool's look, still, at the frame's inner width (toolCommandRows) */
static void paint_command(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) { paint_look(tc_look_for(n), n, cx, out); }

/* ---------- a call as rows, without the transcript ---------- */

void tc_node_rows(tui_node_t *n, int64_t now, int term_rows, int width, strvec_t *out) {
    static tui_paint_env_t *env;
    if (!env) env = tui_paint_env_new();
    tui_paint_env_set_now(env, now);
    g_term_rows = term_rows;
    const tui_block_t *b = tui_paint_node(env, n, MAX(1, width), -1);
    g_term_rows = 0;
    for (size_t i = 0; i < b->rows.n; i++) strvec_push(out, b->rows.v[i]);
    tui_node_unref(n);
}

void tc_render(const tc_call_t *c, int width, strvec_t *out) {
    tc_call_t own = *c;
    int64_t now = c->spinner > 0 ? (int64_t)c->spinner * TUI_DEFAULT_SPINNER_INTERVAL_MS : 0;
    own.started_at = now - MAX(0, c->elapsed_ms);
    tui_node_t *n = c->nested ? tc_command_node(&own, tc_presenter_of(&own)) : tc_describe(&own);
    tc_node_rows(n, now, c->term_rows, width, out);
}

void tc_tools_init(void) {
    tc_default_init();
    tc_toolcmd_init();
    tc_shell_init();
    tc_eval_init();
    tc_read_init();
    tc_write_init();
    tc_edit_init();
    tc_search_init();
    tc_find_init();
    tc_ast_init();
    tc_agent_tools_init();
}
