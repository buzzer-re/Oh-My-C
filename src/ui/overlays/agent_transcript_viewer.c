/* agent_transcript_viewer.c - the Agent Hub's transcript viewer in a Tern terminal (omp ui/overlays/panels/
 * agent-transcript-viewer.tsx): a page with the agent's state and Close, its transcript in the session's own blocks, what failed to
 * send, the field for a message to it, its progress and the key hints. State and acts are agenthub.c's. */
#include "ui/agenthub.h"

#include "coding/agents.h"
#include "core/compat.h"
#include "ui/overlays/common.h"

#include <sys/stat.h>

#define FIELD_LINES 4

static const char *status_tone(const char *status) {
    return str_eq(status, "running") ? "success" : str_eq(status, "idle") ? "accent" : str_eq(status, "parked") ? "muted" : "error";
}

/* what the page shows of the agent besides its transcript, for comparison (owned) */
static char *meta_of(const char *id) {
    json_t *ref = agents_get(id);
    const json_t *p = json_get_obj(ref, "progress");
    char *context = atv_context_text(p), *time = fmt_duration((double)json_get_int(p, "durationMs", 0));
    char *meta = xasprintf("%s|%s|%d|%s|%s|%lld|%.2f", json_get_str(ref, "status") ? json_get_str(ref, "status") : "",
                           json_get_str(ref, "parentId") ? json_get_str(ref, "parentId") : "", json_get_str(ref, "sessionFile") != NULL,
                           context ? context : "", time, (long long)json_get_int(p, "toolCount", 0), json_get_num(p, "cost", 0));
    free(context), free(time);
    json_free(ref);
    return meta;
}

/* ---------- the transcript ---------- */

/* What omp's viewer replays of an entry (agentTranscriptSource, #append), as the replay reads it; takes `e`. */
static void keep_entry(atv_t *v, json_t *e) {
    const char *type = json_get_str(e, "type"), *custom = json_get_str(e, "customType");
    bool keep = str_eq(type, "compaction") || (str_eq(type, "custom_message") && str_eq(custom, "handoff") && json_get_bool(e, "display", true));
    if (str_eq(type, "model_change") && json_get_str(e, "model")) {
        free(v->model);
        v->model = xstrdup(json_get_str(e, "model"));
        keep = true;
    } else if (str_eq(type, "message")) {
        json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        keep = str_eq(role, "assistant") || str_eq(role, "toolResult") || (str_eq(role, "user") && !json_get_str(m, "customType"));
        if (str_eq(role, "assistant") && !v->model && json_get_str(m, "model")) v->model = xstrdup(json_get_str(m, "model"));
        if (str_eq(role, "user") && !json_is_obj(json_get(m, "parentIrc")) && json_get_bool(m, "synthetic", false)) {
            /* the replay hides the session's own hidden prompts; here they are the dim bubble */
            json_del(m, "synthetic");
            json_set_str(m, "attribution", "agent");
            json_set_bool(e, "dim", true);
        }
    }
    if (keep) json_push(v->entries, e);
    else json_free(e);
}

/* Reads what is new in the agent's file, all of it when the file is another or was written anew. false: nothing new. */
static bool read_file(atv_t *v, const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) {
        bool had = v->file.path != NULL;
        free(v->file.path);
        v->file.path = NULL;
        json_free(v->entries);
        v->entries = json_arr();
        return had;
    }
    bool same = str_eq(v->file.path, path) && v->file.dev == st.st_dev && v->file.ino == st.st_ino;
    if (same && st.st_size == v->file.size && st.st_mtim.tv_sec == v->file.mtime.tv_sec && st.st_mtim.tv_nsec == v->file.mtime.tv_nsec) return false;
    if (!same || st.st_size <= v->file.size) {
        free(v->file.path), free(v->model);
        v->file.path = xstrdup(path);
        v->model = NULL;
        v->file.read = 0;
        json_free(v->entries);
        v->entries = json_arr();
    }
    v->file.dev = st.st_dev, v->file.ino = st.st_ino, v->file.size = st.st_size, v->file.mtime = st.st_mtim;
    FILE *f = fopen(path, "rb");
    if (!f) return !same;
    size_t before = json_len(v->entries), cap = 0;
    bool anew = v->file.read == 0;
    char *line = NULL;
    ssize_t len;
    fseeko(f, v->file.read, SEEK_SET);
    while ((len = getline(&line, &cap, f)) > 0 && line[len - 1] == '\n') {
        v->file.read += len;
        json_t *e = json_parse_str(line);
        if (e) keep_entry(v, e);
    }
    free(line);
    fclose(f);
    return anew || json_len(v->entries) != before;
}

/* the entries as blocks; those that stay keep the folds the user gave them */
static void rebuild(atv_t *v) {
    size_t n = json_len(v->entries), *ends = xcalloc(n + 1, sizeof *ends);
    json_t *first = NULL;
    for (size_t i = 0; i < n && !first; i++) {
        json_t *m = json_get(json_at(v->entries, i), "message");
        if (str_eq(json_get_str(m, "role"), "user")) first = m;
    }
    if (first) json_set_str(first, "attribution", "agent"); /* the assignment: no turn of the user's to time */
    tui_container_t *old = v->body;
    v->body = ui_transcript_new(true);
    ui_chat_replay_file(v->u, v->body, v->entries, ends);
    for (size_t i = 0, at = 0; i < v->body->children.n; i++) {
        msgview_t *b = (msgview_t *)v->body->children.v[i];
        while (at < n && ends[at] <= i) at++;
        if (strcmp(b->base.vt->name, "message") != 0) continue;
        b->copy_only = true;
        b->expand = &v->expanded;
        if (b->kind == MV_USER) b->synthetic = json_get_bool(json_at(v->entries, at), "dim", false);
        const msgview_t *was = i < old->children.n ? (const msgview_t *)old->children.v[i] : NULL;
        if (!was || was->base.vt != b->base.vt || was->kind != b->kind || !str_eq(was->tool_id, b->tool_id)) continue;
        mv_keep_folds(b, was);
    }
    free(ends);
    tui_component_destroy(&old->base);
    if (!v->follow) return;
    v->reveal++; /* the terminal keeps the place the user reads at from here on */
    v->follow = false;
}

void atv_poll(atv_t *v) {
    json_t *ref = agents_get(v->id);
    if (read_file(v, json_get_str(ref, "sessionFile"))) {
        rebuild(v);
        v->rev++;
        tui_component_request_render(&v->base);
    }
    json_free(ref);
    char *meta = meta_of(v->id);
    if (str_eq(meta, v->meta)) {
        free(meta);
        return;
    }
    free(v->meta);
    v->meta = meta;
    v->rev++;
    tui_component_request_render(&v->base);
}

uint64_t atv_version(tui_component_t *c, int width) {
    const atv_t *v = (const atv_t *)c;
    if (!tui_native_rendering()) return 0;
    uint64_t sum = 1 + v->rev * 0x9e3779b97f4a7c15u;
    for (size_t i = 0; i < v->body->children.n; i++) {
        tui_component_t *b = v->body->children.v[i];
        uint64_t at = b->version ? b->version(b, width) : 1;
        if (!at) return 0; /* a block folded, or still changing */
        sum = sum * 31 + at;
    }
    return sum ? sum : 1;
}

/* ---------- events ---------- */

static bool page_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    atv_t *v = ud;
    if (dock_click(ev, "close")) atv_escape(v);
    else if (v->ed && (ev->type == TUI_EV_EDIT || ev->type == TUI_EV_UNDO)) {
        if (!tui_editor_field_event(v->ed, ev)) return false;
        v->rev++;
        tui_component_request_render(&v->base);
    } else return false;
    return true;
}

/* ---------- the page ---------- */

static void add_top(const atv_t *v, tui_node_t *card, const json_t *ref) {
    tui_node_t *top = msg_node(card, "row", "top", NULL);
    tui_node_set_str(top, "gap", "md");
    tui_node_set_str(top, "align", "center");
    if (ref) {
        const char *parent = json_get_str(ref, "parentId"), *status = json_get_str(ref, "status"), *dot = tui_sym("sep.dot");
        json_t *min = json_obj();
        json_set_int(min, "w", 0);
        tui_node_t *meta = msg_node(top, "row", "meta", NULL);
        tui_node_set_str(meta, "gap", "sm");
        tui_node_set_str(meta, "align", "center");
        tui_node_set_int(meta, "grow", 1);
        tui_node_set(meta, "min", min);
        msg_spans(meta, NULL, NULL, msg_span(NULL, v->id, "strong"));
        tui_node_t *badge = msg_node(meta, "badge", NULL, NULL);
        tui_node_set_str(badge, "text", status);
        tui_node_set_str(badge, "tone", status_tone(status));
        char *kind = parent ? xasprintf("sub %s of %s", dot, parent) : xstrdup("sub");
        tui_node_set_str(msg_spans(meta, NULL, NULL, msg_span(NULL, kind, "dim")), "truncate", "end");
        if (v->model) tui_node_set_str(msg_spans(meta, NULL, NULL, msg_span(NULL, v->model, "muted")), "truncate", "end");
        free(kind);
    } else tui_node_set_int(msg_node(top, "spacer", NULL, NULL), "grow", 1);
    ov_esc_close(top, NULL, NULL);
}

static void add_transcript(atv_t *v, tui_node_t *card) {
    tui_node_t *col = msg_node(card, "col", "transcript", NULL), *list = msg_node(col, "col", NULL, "omp.transcript"), *none = tui_describe_nothing();
    tui_node_set_int(col, "grow", 1);
    bool session = v->u->expand_tools; /* the viewer's own Ctrl+O state drives its blocks */
    v->u->expand_tools = v->expanded;
    for (size_t i = 0; i < v->body->children.n; i++) {
        tui_component_t *b = v->body->children.v[i];
        tui_node_t *n = b->describe ? b->describe(b) : NULL;
        if (n && n != none) tui_node_add(list, n);
        else tui_node_unref(n);
    }
    v->u->expand_tools = session;
    tui_node_unref(none);
}

/* context use as a bar, then tools, time and cost */
static void add_stats(tui_node_t *card, const json_t *p) {
    if (!p) return;
    const char *dot = tui_sym("sep.dot");
    int64_t used = json_get_int(p, "contextTokens", 0), window = json_get_int(p, "contextWindow", 0), tools = json_get_int(p, "toolCount", 0), ms = json_get_int(p, "durationMs", 0);
    double cost = json_get_num(p, "cost", 0);
    char *context = atv_context_text(p), *text;
    bool windowed = used > 0 && window > 0;
    json_t *spans = NULL;
    if (tools > 0) {
        char *n = fmt_number((double)tools, -1);
        text = xasprintf("%s %s", n, tui_sym("icon.extensionTool"));
        spans = msg_span(spans, text, "dim");
        free(n), free(text);
    }
    if (context && !windowed) spans = msg_span(spans ? msg_span(spans, dot, "dim") : NULL, context, "dim");
    if (ms > 0) {
        text = fmt_duration((double)ms);
        spans = msg_span(spans ? msg_span(spans, dot, "dim") : NULL, text, "dim");
        free(text);
    }
    if (cost > 0) {
        text = xasprintf("$%.2f", cost);
        spans = msg_span(spans ? msg_span(spans, dot, "dim") : NULL, text, "statusLineCost");
        free(text);
    }
    if (windowed || spans) {
        tui_node_t *row = msg_node(card, "row", "stats", NULL);
        tui_node_set_str(row, "gap", "md");
        tui_node_set_str(row, "align", "center");
        if (windowed) {
            json_t *max = json_obj();
            json_set_str(max, "w", "24ch");
            tui_node_t *bar = msg_node(row, "progress", NULL, NULL);
            tui_node_set(bar, "value", json_num(MIN(1.0, (double)used / (double)window)));
            tui_node_set_str(bar, "label", context);
            tui_node_set(bar, "max", max);
        }
        if (spans) tui_node_set_str(msg_spans(row, NULL, NULL, spans), "truncate", "end");
    }
    free(context);
}

tui_node_t *atv_describe(tui_component_t *c) {
    atv_t *v = (atv_t *)c;
    if (!tui_native_rendering()) return NULL;
    json_t *ref = agents_get(v->id);
    tui_node_t *page = msg_node(NULL, "overlay", NULL, "omp.app.screen"), *card = msg_node(page, "card", NULL, "omp.hub.transcript");
    tui_node_set_str(page, "size", "full");
    tui_node_set(page, "page", json_obj());
    ov_handle(page, c, page_event);
    char *sep = xasprintf(" %s ", tui_sym("sep.dot"));
    tui_node_set(card, "head", msg_span(msg_span(msg_span(NULL, "Agent Hub", "accent"), sep, "dim"), v->id, "accent"));
    free(sep);
    add_top(v, card, ref);
    if (tui_container_count(v->body)) add_transcript(v, card);
    else {
        const char *text = json_get_str(ref, "sessionFile") ? "No messages yet." : "No session file available yet.";
        tui_node_set_str(msg_spans(card, "placeholder", NULL, msg_span(NULL, text, "dim")), "wrap", "word");
    }
    if (v->notice) {
        char *line = aghub_line(v->notice);
        tui_node_t *t = msg_text(card, "notice", NULL, line);
        tui_node_set_str(t, "tone", "error");
        tui_node_set_str(t, "truncate", "end");
        free(line);
    }
    if (v->ed && ref) {
        tui_node_t *field = msg_node(msg_node(card, "col", NULL, "omp.field"), "editor", "input", NULL);
        char *text = tui_editor_get_text(v->ed);
        tui_node_set_str(field, "text", text);
        tui_node_set_int(field, "cursor", pt_utf16_at(text, tui_editor_caret(v->ed)));
        tui_node_set_int(field, "maxLines", FIELD_LINES);
        tui_node_set_bool(field, "sendable", false);
        free(text);
    }
    add_stats(card, json_get_obj(ref, "progress"));
    tui_node_t *hints = ov_hints(card, NULL);
    if (v->ed && ref) ov_hint(hints, dock_key("tui.input.submit", "enter"), "send");
    ov_hint(hints, dock_key("app.tools.expand", "ctrl+o"), "expand");
    tui_node_set_reveal(hints, (tui_reveal_t){.at = TUI_REVEAL_END, .n = v->reveal});
    if (v->scrolled.n) tui_node_set_scroll(card, v->scrolled);
    json_free(ref);
    return page;
}

/* the field has the keys, else the card */
tui_node_t *atv_focus(tui_component_t *c) {
    tui_node_t *card = tui_node_at(c->node, 0);
    for (size_t i = 0; card && i < tui_node_count(card); i++) {
        tui_node_t *n = tui_node_at(card, i);
        if (str_eq(tui_node_role(n), "omp.field")) return tui_node_at(n, 0);
    }
    return card;
}
