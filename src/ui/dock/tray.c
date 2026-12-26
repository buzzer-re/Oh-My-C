/* tray.c - the tray (port of omp ui/dock/tray.tsx), native only: on a Tern terminal that draws one, a card per subagent over the prompt and
 * one that stands for the other finished agents, in place of the HUD pills. Tern owns selection, paging and motion; modes/tray.c owns
 * the words, the order and which card is looked at closer. Every act goes to its feed (tray_act). */
#include "modes/tray.h"
#include "ui/dock/dock.h"

#include "tui/native/backend.h"

static const char *str(const json_t *o, const char *key) { return json_get_str(o, key) ? json_get_str(o, key) : ""; }
static int64_t num(const json_t *o, const char *key) { return json_get_int(o, key, 0); }
static bool yes(const json_t *o, const char *key) { return json_get_bool(o, key, false); }

const char *dock_tray_glyph(const char *status) {
    return !strcmp(status, "failed") ? "\xe2\x96\xb2" : !strcmp(status, "queued") ? "\xe2\x97\x8b" : !strcmp(status, "running") ? "\xe2\x97\x8f"
           : !strcmp(status, "done") ? "\xe2\x9c\x93" : "\xe2\x96\xa0";
}

static const char *tone(const char *status) {
    return !strcmp(status, "failed") ? "error" : !strcmp(status, "running") ? "accent" : !strcmp(status, "done") ? "success" : "muted";
}

static tui_node_t *row(tui_node_t *parent, const char *key, const char *role, const char *gap) {
    tui_node_t *n = msg_node(parent, "row", key, role);
    if (gap) tui_node_set_str(n, "gap", gap);
    tui_node_set_str(n, "align", "center");
    return n;
}

static tui_node_t *no_wrap(tui_node_t *n) {
    tui_node_set_str(n, "wrap", "none");
    return n;
}

static void click_of(tui_node_t *n, const char *act, const char *ref) {
    char *a = xasprintf("%s=%s", act, ref);
    msg_click(n, a);
    free(a);
}

/* the state's glyph: it pulses while the agent works and holds still while it only waits */
static void dot(tui_node_t *head, const char *status, bool waiting) {
    json_t *spans = msg_span(NULL, dock_tray_glyph(status), tone(status));
    if (!strcmp(status, "running") && !waiting) json_set_str(json_at(spans, 0), "fx", "pulse");
    no_wrap(msg_spans(head, "dot", "omp.tray.dot", spans));
}

static void clock_of(tui_node_t *parent, const json_t *face, int64_t at) {
    bool stopped = json_get(face, "duration") != NULL;
    int64_t age = MAX((int64_t)0, stopped ? num(face, "duration") : at - num(face, "start"));
    tui_node_t *n = msg_node(parent, "elapsed", "time", "omp.tray.time");
    tui_node_set_int(n, "age", age);
    if (stopped) tui_node_set_int(n, "stopped", age);
    tui_node_set_str(n, "format", "short");
}

/* ---------- the acts ---------- */

static void menu_act(json_t *menu, const char *act, const char *ref, const char *label, bool danger) {
    json_t *item = json_obj();
    json_set(item, "id", json_str_own(xasprintf("%s=%s", act, ref)));
    json_set_str(item, "label", label);
    json_set_bool(item, "danger", danger);
    json_push(menu, item);
}

static void act_button(tui_node_t *acts, const char *key, const char *text, const char *act, const char *ref, const char *variant) {
    tui_node_t *b = msg_node(acts, "button", key, NULL);
    tui_node_set_str(b, "text", text);
    tui_node_set_str(b, "size", "sm");
    tui_node_set_str(b, "variant", variant);
    click_of(b, act, ref);
}

static tui_node_t *card(tui_node_t *tray, const json_t *f) {
    const char *status = str(f, "status"), *ref = str(f, "ref");
    char key[16];
    dock_stable_key(str(f, "key"), key);
    bool agent = !strcmp(str(f, "item"), "agent"), live = tray_active(status);
    tui_node_t *n = msg_node(tray, "col", key, "omp.tray.card");
    tui_node_set_str(n, "item", str(f, "item"));
    tui_node_set_str(n, "ref", ref);
    tui_node_set_str(n, "status", status);
    tui_node_set_str(n, "tone", tone(status));
    if (agent) tui_node_set_int(n, "acted", num(f, "acted"));
    else tui_node_set_int(n, "count", num(f, "count"));
    if (yes(f, "waiting")) tui_node_set_bool(n, "waiting", true);
    if (yes(f, "switchModel")) tui_node_set_bool(n, "switchModel", true);
    if (!yes(f, "look")) tui_node_set_bool(n, "look", false);
    json_t *menu = json_arr();
    if (yes(f, "switchModel")) menu_act(menu, "tray.model", ref, "Switch model", false);
    if (agent && live) {
        menu_act(menu, "agent.steer", ref, "Steer", false);
        menu_act(menu, "tray.stop", ref, "Stop turn", false);
        menu_act(menu, "tray.kill", ref, "Kill", true);
    }
    if (json_len(menu)) {
        json_t *actions = json_obj();
        json_set(actions, "menu", menu);
        tui_node_set(n, "actions", actions);
    } else json_free(menu);
    tui_node_set_str(n, "aria", str(f, "aria"));
    return n;
}

/* ---------- the cards ---------- */

/* the call and what it acts on, or plain words; at the right what it changed */
static void doing_row(tui_node_t *parent, const json_t *f) {
    const char *tool = str(f, "tool"), *text = str(f, "text");
    tui_node_t *n = row(parent, "doing", "omp.tray.doing", "sm");
    if (!strcmp(str(f, "status"), "failed")) tui_node_set_str(n, "tone", "error");
    json_t *call = *tool ? msg_span(NULL, tool, "strong") : NULL;
    if (*text || !*tool) {
        char *t = xasprintf("%s%s", *tool ? " " : "", text);
        call = msg_span(call, t, NULL);
        free(t);
    }
    dock_line(msg_spans(n, "call", "omp.tray.call", call), 1, 1);
    json_t *outcome = NULL;
    char t[32];
    if (yes(f, "callFailed")) outcome = msg_span(NULL, "failed", "error");
    else {
        if (num(f, "added")) {
            snprintf(t, sizeof t, "+%lld", (long long)num(f, "added"));
            outcome = msg_span(NULL, t, "success mono");
        }
        if (num(f, "removed")) {
            if (outcome) outcome = msg_span(outcome, " ", NULL);
            snprintf(t, sizeof t, "\xe2\x88\x92%lld", (long long)num(f, "removed"));
            outcome = msg_span(outcome, t, "error mono");
        }
    }
    if (outcome) tui_node_set_int(no_wrap(msg_spans(n, "outcome", "omp.tray.outcome", outcome)), "shrink", 0);
}

static void agent_card(tui_node_t *tray, const json_t *f, int64_t at) {
    const char *status = str(f, "status"), *ref = str(f, "ref");
    tui_node_t *n = card(tray, f), *head = row(n, "head", "omp.tray.head", "xs");
    char t[32];
    dot(head, status, yes(f, "waiting"));
    dock_line(msg_text(head, "name", "omp.tray.name", str(f, "name")), 1, 0);
    if (num(f, "unread")) {
        tui_node_t *badge = msg_node(head, "badge", "unread", "omp.tray.unread");
        snprintf(t, sizeof t, "%lld", (long long)num(f, "unread"));
        tui_node_set_str(badge, "text", t);
        tui_node_set_str(badge, "tone", "warning");
    }
    clock_of(head, f, at);
    if (json_get(f, "tools")) {
        tui_node_t *tools = row(head, "tools", "omp.tray.tools", NULL);
        snprintf(t, sizeof t, "%lld", (long long)num(f, "tools"));
        no_wrap(msg_spans(tools, "count", NULL, msg_span(msg_span(NULL, "/", "dim"), t, NULL)));
        tui_node_set_str(msg_icon(tools, "icon", NULL, "gear"), "tone", "muted");
    }
    doing_row(n, f);
    tui_node_t *meta = row(n, "meta", "omp.tray.meta", "sm");
    if (*str(f, "model")) dock_line(msg_text(meta, "model", "omp.tray.model", str(f, "model")), 1, 1);
    if (*str(f, "stats")) no_wrap(msg_text(meta, "stats", "omp.tray.stats", str(f, "stats")));
    bool failed = !strcmp(status, "failed");
    if (failed && *str(f, "why")) {
        tui_node_t *why = msg_text(n, "why", "omp.tray.why", str(f, "why"));
        dock_line(why, 0, 0);
        tui_node_set_str(why, "tone", "error");
    }
    if (!failed && strcmp(status, "done") != 0) return;
    tui_node_t *acts = row(n, "acts", "omp.tray.acts", "xs");
    if (failed) act_button(acts, "retry", "Retry", "tray.retry", ref, "primary");
    act_button(acts, "thread", failed ? "Log" : "Result", "tray.thread", ref, "default");
}

static void done_card(tui_node_t *tray, const json_t *f) {
    tui_node_t *n = card(tray, f), *head = row(n, "head", "omp.tray.head", "xs");
    dot(head, "done", false);
    dock_line(msg_text(head, "name", "omp.tray.name", str(f, "name")), 1, 0);
    dock_line(msg_spans(n, "doing", "omp.tray.doing", msg_span(NULL, str(f, "names"), NULL)), 0, 0);
}

/* ---------- the closer look ---------- */

static void done_entry(tui_node_t *list, const json_t *e) {
    char key[16];
    const char *parts[] = {str(e, "name"), str(e, "status"), str(e, "meta"), str(e, "line")};
    sb_t aria = SB_INIT;
    for (size_t i = 0; i < ARRAY_LEN(parts); i++)
        if (*parts[i]) sb_appendf(&aria, "%s%s", aria.len ? ", " : "", parts[i]);
    dock_stable_key(str(e, "id"), key);
    tui_node_t *n = row(list, key, "omp.tray.done.item", "xs");
    tui_node_set_str(n, "ref", str(e, "id"));
    tui_node_set_str(n, "status", str(e, "status"));
    tui_node_set(n, "aria", json_str_own(sb_detach(&aria)));
    if (yes(e, "openable")) click_of(n, "tray.open", str(e, "id"));
    dot(n, str(e, "status"), false);
    dock_line(msg_text(n, "name", "omp.tray.name", str(e, "name")), 0, 1);
    if (*str(e, "meta")) no_wrap(msg_spans(n, "meta", "omp.tray.meta", msg_span(NULL, str(e, "meta"), "dim")));
    if (*str(e, "line")) dock_line(msg_text(n, "line", "omp.tray.line", str(e, "line")), 1, 1);
}

static tui_node_t *peek_button(tui_node_t *head, const char *key, const char *text, const char *act, const char *ref) {
    tui_node_t *b = msg_node(head, "button", key, NULL);
    tui_node_set_str(b, "text", text);
    tui_node_set_str(b, "size", "sm");
    click_of(b, act, ref);
    return b;
}

static void peek(tui_node_t *tray, const tray_card_t *c, const tray_model_t *m) {
    const json_t *f = c->face, *e;
    const char *ref = str(f, "ref"), *status = str(f, "status");
    bool agent = !strcmp(str(f, "item"), "agent");
    tui_node_t *n = msg_node(tray, "col", "peek", "omp.tray.peek"), *head = row(n, "head", "omp.tray.peek.head", "xs");
    tui_node_set_str(n, "ref", ref);
    dot(head, status, false);
    dock_line(msg_text(head, "name", "omp.tray.name", str(f, "name")), 0, 1);
    if (agent) {
        char tools[32] = "";
        if (json_get(f, "tools")) snprintf(tools, sizeof tools, "%lld tool%s", (long long)num(f, "tools"), num(f, "tools") == 1 ? "" : "s");
        const char *parts[] = {str(f, "type"), str(f, "model"), tools, str(f, "stats")};
        sb_t meta = SB_INIT;
        for (size_t i = 0; i < ARRAY_LEN(parts); i++)
            if (*parts[i]) sb_appendf(&meta, "%s%s", meta.len ? " \xc2\xb7 " : "", parts[i]);
        if (meta.len) dock_line(msg_text(head, "meta", "omp.tray.peek.meta", meta.s), 1, 1);
        sb_free(&meta);
        clock_of(head, f, c->at);
        if (yes(f, "openable")) {
            json_t *keys = json_arr();
            json_push_str(keys, "enter");
            tui_node_set(peek_button(head, "open", "Open", "tray.open", ref), "keys", keys);
        }
        if (tray_active(status)) tui_node_set_str(peek_button(head, "stop", "Stop turn", "tray.stop", ref), "tone", "error");
        else peek_button(head, "dismiss", "Dismiss", "tray.dismiss", ref);
    }
    tui_node_t *close = peek_button(head, "close", "", "tray.peek", "");
    tui_node_set_str(close, "icon", "x");
    tui_node_set_str(close, "aria", "Close");
    tui_node_set_str(close, "title", "Close");
    if (!agent) {
        tui_node_t *list = msg_node(n, "col", "done", "omp.tray.done");
        const json_t *entries = json_get_arr(f, "entries");
        json_arr_foreach(entries, i, e) done_entry(list, e);
        int64_t earlier = num(f, "count") - (int64_t)json_len(entries);
        if (earlier <= 0) return;
        char *t = xasprintf("+%lld earlier", (long long)earlier);
        no_wrap(msg_text(list, "more", "omp.tray.done.more", t));
        free(t);
        return;
    }
    if (*str(m->detail, "task")) dock_line(msg_text(n, "task", "omp.tray.peek.task", str(m->detail, "task")), 0, 0);
    const json_t *tail = json_get_arr(m->detail, "tail");
    if (!json_len(tail)) return;
    tui_node_t *list = msg_node(n, "col", "tail", "omp.tray.tail");
    json_arr_foreach(tail, i, e) {
        char key[24];
        snprintf(key, sizeof key, "%zu", i);
        tui_node_t *ev = row(list, key, "omp.tray.ev", "xs");
        tui_node_set_str(ev, "state", str(e, "state"));
        no_wrap(msg_text(ev, "tool", "omp.tray.ev.tool", str(e, "tool")));
        dock_line(msg_text(ev, "text", "omp.tray.ev.text", str(e, "text")), 1, 0);
        if (!json_get(e, "age")) continue;
        tui_node_t *time = msg_node(ev, "elapsed", "time", "omp.tray.time");
        tui_node_set_int(time, "age", num(e, "age"));
        tui_node_set_str(time, "format", "short");
    }
}

/* ---------- the slot ---------- */

typedef struct {
    ui_t *u;
    char *act, *ref;
} act_t;

/* after the event, since an act may take down the node it came from */
static void run_act(void *ud) {
    act_t *a = ud;
    tray_act(a->u, a->act, a->ref);
    free(a->act), free(a->ref);
    free(a);
}

bool dock_tray_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    static const char *const FAMILY[] = {"tray.", "fleet.", "agent.steer", "agent.fold", "agents.open", "jobs.open"};
    (void)n;
    if (ev->type != TUI_EV_ACTION || !ev->act) return false;
    const char *ref;
    char *name = tui_event_act(ev, &ref);
    bool ours = false;
    for (size_t i = 0; i < ARRAY_LEN(FAMILY); i++) ours |= str_starts(name, FAMILY[i]);
    if (ours) {
        act_t *a = xmalloc(sizeof *a);
        *a = (act_t){ud, xstrdup(name), xstrdup(ref)};
        tui_post(a->u->tui, run_act, a);
    }
    free(name);
    return ours;
}

static tui_node_t *tray_describe(tui_component_t *c) {
    ui_t *u = c->user;
    if (!tui_native_rendering()) return tui_describe_nothing();
    const tray_model_t *m = tray_model(u);
    const tray_card_t *peeked = NULL;
    tui_node_t *n = msg_node(NULL, "col", NULL, "omp.tray");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = dock_tray_event, .ud = u});
    tui_node_set_bool(n, "hub", true);
    if (m->cards.n) {
        tui_node_set_bool(n, "batch", true);
        if (m->quiet) tui_node_set_bool(n, "quiet", true);
        if (m->main) tui_node_set_str(n, "main", m->main);
    } else tui_node_set_bool(n, "hidden", true);
    if (m->focus) tui_node_set_int(n, "focus", m->focus);
    for (size_t i = 0; i < m->cards.n; i++) {
        const tray_card_t *k = &m->cards.v[i];
        if (!strcmp(str(k->face, "item"), "agent")) agent_card(n, k->face, k->at);
        else done_card(n, k->face);
        if (str_eq(m->peek, json_get_str(k->face, "ref"))) peeked = k;
    }
    if (peeked) {
        tui_node_set_str(n, "peek", m->peek);
        peek(n, peeked, m);
    }
    return n;
}

/* the cards are described again only when the feed built others; it follows the terminal's `tray` feature from here */
static uint64_t tray_version(tui_component_t *c, int width) {
    (void)width;
    ui_t *u = c->user;
    tray_host_changed(u);
    return tray_model(u)->rev * 2 + tui_native_rendering();
}

static const tui_component_vt TRAY_VT = {"tray", NULL, NULL, NULL, NULL};

tui_component_t *dock_tray_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &TRAY_VT);
    c->describe = tray_describe;
    c->version = tray_version;
    c->user = u;
    return c;
}
