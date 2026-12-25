/* queue.c - the messages queued while the agent works (port of omp ui/dock/queue.tsx and ui/styles/dock/queue.ts): steering ones
 * and those that wait for the turn to yield. Natively a pill per message, the first with Edit, whose click does what the dequeue
 * key does; in a text terminal numbered rows under a heading per group and the key. */
#include "ui/dock/dock.h"

typedef struct {
    const char *label, *role, *icon;
} group_t;
static const group_t STEERING = {"Steering", "omp.queue.icon.steering", "send"};
static const group_t FOLLOW_UP = {"After yield", "omp.queue.icon.follow-up", "clock"};

/* ---------- the nodes ---------- */

/* lineText with `singleLine`: blanks to one space, a line break as ` ↵ ` (owned) */
static char *one_line(const char *s) {
    char *text = tui_replace_tabs(s);
    sb_t b = SB_INIT;
    for (const char *p = text; *p;) {
        size_t n = strspn(p, " \r\n\f\v");
        if (!n) {
            sb_putc(&b, *p++);
            continue;
        }
        bool broken = false;
        for (size_t i = 0; i < n; i++) {
            if (p[i] != '\r' && p[i] != '\n') continue;
            sb_append(&b, broken ? "\xe2\x86\xb5 " : " \xe2\x86\xb5 ");
            broken = true;
            if (p[i] == '\r' && p[i + 1] == '\n') i++;
        }
        if (!broken) sb_putc(&b, ' ');
        p += n;
    }
    free(text);
    return sb_detach(&b);
}

static void edit_control(tui_node_t *pill) {
    const char *key = dock_key("app.message.dequeue", "alt+up");
    char *title = dock_tooltip("Edit", key);
    tui_node_t *edit = msg_node(pill, "row", "edit", "omp.queue.edit");
    tui_node_set_str(edit, "gap", "xs");
    tui_node_set_str(edit, "align", "center");
    tui_node_set_str(edit, "title", title);
    msg_click(edit, "queue.edit");
    dock_kbd(edit, NULL, key);
    msg_text(edit, NULL, NULL, "Edit");
    free(title);
}

static void pills(tui_node_t *n, const group_t *g, const strvec_t *msgs) {
    for (size_t i = 0; i < msgs->n; i++) {
        char *key = xasprintf("%s/%zu", g->label, i), *line = one_line(msgs->v[i]);
        bool first = tui_node_count(n) == 0;
        tui_node_t *pill = msg_node(n, "row", key, "omp.queue.item");
        tui_node_set_str(pill, "align", "center");
        tui_node_set_str(pill, "gap", "sm");
        tui_node_set_str(pill, "title", g->label);
        msg_icon(pill, "icon", g->role, g->icon);
        dock_line(msg_text(pill, "text", NULL, line), 1, 0);
        if (first) edit_control(pill);
        free(line);
        free(key);
    }
}

static json_t *texts(const strvec_t *v) {
    json_t *a = json_arr();
    for (size_t i = 0; i < v->n; i++) json_push_str(a, v->v[i]);
    return a;
}

static void dequeue(void *ud) { iq_dequeue(ud); }

static bool on_queue(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (!dock_click(ev, "queue.edit")) return false;
    tui_post(((ui_t *)ud)->tui, dequeue, ud);
    return true;
}

static tui_node_t *queue_describe(tui_component_t *c) {
    ui_t *u = c->user;
    dock_looks_init();
    if (!u->q_steer.n && !u->q_follow.n) return tui_describe_nothing();
    tui_node_t *n = msg_node(NULL, "col", NULL, "omp.queue");
    tui_node_set_str(n, "gap", "xs");
    if (tui_native_rendering()) {
        tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_queue, .ud = u});
        pills(n, &STEERING, &u->q_steer);
        pills(n, &FOLLOW_UP, &u->q_follow);
    } else {
        json_t *term = json_obj();
        json_set(term, "steering", texts(&u->q_steer));
        json_set(term, "follow-up", texts(&u->q_follow));
        tui_node_set(n, "term", term);
    }
    return n;
}

static const tui_component_vt QUEUE_VT = {"queued-messages", NULL, NULL, NULL, NULL};

tui_component_t *ui_queue_band_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &QUEUE_VT);
    c->describe = queue_describe;
    c->user = u;
    return c;
}

/* ---------- the look ---------- */

static void line(tui_block_t *out, const char *styled, int width) {
    tui_trunc_text_t *t = tui_trunc_text_new(styled, 1);
    tui_component_render(&t->base, width, &out->rows);
    tui_component_destroy(&t->base);
}

static void paint_group(tui_paint_t *cx, tui_block_t *out, const char *label, const json_t *msgs) {
    int width = tui_paint_width(cx);
    const json_t *m;
    if (!json_len(msgs)) return;
    line(out, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "%s%s%zu", label, tui_sym("sep.dot"), json_len(msgs))), width);
    json_arr_foreach(msgs, i, m) {
        sb_t b = SB_INIT;
        sb_appendf(&b, "  %zu. ", i + 1);
        for (const char *p = pt_tabs(cx, json_sv(m)); *p; p++) {
            if (*p == '\r' && p[1] == '\n') continue;
            if (*p == '\n') sb_append(&b, " \xe2\x86\xb5 ");
            else sb_putc(&b, *p);
        }
        line(out, pt_fg(cx, TUI_TC_DIM, pt_keep(cx, sb_detach(&b))), width);
    }
}

static void paint_queue(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    pt_row(out, "");
    paint_group(cx, out, STEERING.label, pt_term(n, "steering"));
    paint_group(cx, out, FOLLOW_UP.label, pt_term(n, "follow-up"));
    char *key = ui_editor_key("app.message.dequeue");
    line(out, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "  %s %s to edit", tui_sym("tree.hook"), key)), tui_paint_width(cx));
    free(key);
}

void dock_queue_look(void) { tui_painter_define_role("col", "omp.queue", false, paint_queue); }
