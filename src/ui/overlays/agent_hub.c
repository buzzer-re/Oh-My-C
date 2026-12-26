/* agent_hub.c - the Agent Hub in a Tern terminal (the native half of omp ui/overlays/pickers/agent-hub.tsx): a `picker` with the
 * tabs Agents (the roster by status, flat or by parent, beside the selected agent's facts and recent activity) and Activity (the
 * merged log). State and acts are agenthub.c's. */
#include "ui/agenthub.h"

#include "config/usage.h"
#include "ui/overlays/select_sheet.h"
#include "ui/status/status.h"
#include "ui/tools/tc.h"

#include <math.h>

#define RECENT_ACTIVITY 20 /* rows of the preview */
#define NAMED_CHILDREN 12  /* children the preview names before it counts them */

static const struct {
    const char *id, *label, *icon, *status;
} STATUS[] = {{"all", "All", "list", NULL}, {"running", "Running", "play", "running"}, {"done", "Done", "check", "idle"}, {"parked", "Parked", "pause", "parked"}};
static const struct {
    const char *id, *label, *icon;
} KINDS[] = {{"all", "All", "list"}, {"errors", "Errors", "x-circle"}, {"responses", "Responses", "message"}, {"tools", "Tools", "wrench"}}; /* by aghub_t.filter */

static const char *status_dot(const char *status) {
    return str_eq(status, "running") ? "pending" : str_eq(status, "idle") ? "success" : str_eq(status, "parked") ? "muted" : "error";
}

/* what `make` gives, as a text prop; takes it */
static json_t *text_own(char *s) {
    json_t *t = msg_str(s);
    free(s);
    return t;
}

static void set_own(json_t *o, const char *k, char *s) { json_set(o, k, text_own(s)); }

/* `1m5s` of the duration's text */
static char *elapsed(const aghub_metrics_t *m) { return m->duration > 0 ? fmt_duration((double)m->duration) : NULL; }

static double context_ratio(const aghub_metrics_t *m) {
    double r = (double)m->ctx_tokens / (double)m->ctx_window;
    return r < 0 ? 0 : r > 1 ? 1 : r;
}

static char *context_of(const aghub_metrics_t *m) {
    char *used = fmt_number((double)m->ctx_tokens, -1), *window = fmt_number((double)m->ctx_window, -1), *t = xasprintf("%s / %s", used, window);
    free(used), free(window);
    return t;
}

/* ---------- the roster ---------- */

static const char *spawner(const json_t *ref) {
    const char *p = json_get_str(ref, "parentId");
    return p ? p : "Main";
}

static json_t *agent_item(const aghub_t *h, json_t *items, const json_t *ref) {
    const char *id = json_get_str(ref, "id"), *status = json_get_str(ref, "status"), *task = aghub_task(ref), *level;
    tui_tc_t color;
    char *label = aghub_line(id), *detail = task ? aghub_task_summary(task) : NULL, *model = aghub_model(ref, &level, &color);
    json_t *it = sheet_item(items, id, label, detail);
    json_set_bool(it, "mono", true);
    json_set_str(it, "dot", status_dot(status));
    if (model) {
        json_t *chips = json_arr(), *chip = json_obj();
        json_set(chip, "text", msg_str(model));
        if (level) json_set_str(chip, "dot", tui_theme_slot_name(color));
        json_push(chips, chip);
        json_set(it, "chips", chips);
    }
    if (h->tree) {
        json_set_int(it, "depth", json_get_int(h->depth, id, 0));
        if (aghub_children(h, id)) json_set_bool(it, "open", true);
    } else if (!str_eq(spawner(ref), "Main")) {
        json_t *badges = json_arr(), *b = json_obj();
        char *parent = aghub_line(spawner(ref));
        set_own(b, "text", xasprintf("\xe2\x86\xb3 %s", parent));
        json_set_str(b, "tone", "muted");
        json_set_str(b, "title", "Spawned by");
        json_push(badges, b);
        json_set(it, "badges", badges);
        free(parent);
    }
    free(label), free(detail), free(model);
    aghub_metrics_t m;
    if (!aghub_metrics(ref, &m)) return it;
    json_t *facts = json_obj();
    char *time = elapsed(&m);
    set_own(facts, "cost", usage_fmt_cost(m.cost));
    if (str_eq(status, "running")) json_set_int(facts, "time", m.duration); /* its age: the terminal counts on */
    else json_set_str(facts, "time", time ? time : "0ms");
    json_set_int(facts, "req", m.requests);
    json_set_int(facts, "tools", m.tools);
    json_set_int(facts, "tok", m.tokens);
    free(time);
    if (m.ctx_tokens && m.ctx_window) {
        char *t = context_of(&m);
        json_set_num(facts, "ctx", context_ratio(&m));
        set_own(it, "title", xasprintf("Context %s", t));
        free(t);
    }
    json_set(it, "facts", facts);
    return it;
}

/* what the listed agents used, all in all */
static char *usage_line(const aghub_t *h) {
    aghub_metrics_t all = {.active = true}, m;
    size_t reported = 0;
    const json_t *r;
    json_arr_foreach(h->rows, i, r) {
        if (!aghub_metrics(r, &m)) continue;
        reported++;
        all.cost += m.cost, all.duration += m.duration, all.requests += m.requests, all.tokens += m.tokens;
    }
    if (!reported) return xstrdup("No usage reported yet");
    const char *dot = tui_sym("sep.dot");
    char *cost = usage_fmt_cost(all.cost), *time = elapsed(&all), *req = fmt_number((double)all.requests, -1), *tok = fmt_number((double)all.tokens, -1);
    char *line = xasprintf("%s%s%s%s%s req%s%s tok", cost, time ? dot : "", time ? time : "", dot, req, dot, tok);
    free(cost), free(time), free(req), free(tok);
    return line;
}

/* ---------- the selected agent ---------- */

static void fact(json_t *items, const char *k, json_t *v) {
    json_t *it = json_obj();
    json_set_str(it, "k", k);
    json_set(it, "v", v);
    json_push(items, it);
}

static json_t *children_line(const aghub_t *h, const char *id, int count) {
    sb_t b = SB_INIT;
    int named = 0;
    const json_t *r;
    json_arr_foreach(h->matched, i, r) {
        if (!str_eq(spawner(r), id) || named == NAMED_CHILDREN) continue;
        char *name = aghub_line(json_get_str(r, "id"));
        sb_appendf(&b, "%s%s", named++ ? ", " : "", name);
        free(name);
    }
    if (count > named) sb_appendf(&b, ", \xe2\x80\xa6 +%d", count - named);
    json_t *spans = msg_span(NULL, sb_cstr(&b), "dim");
    sb_free(&b);
    return spans;
}

static json_t *facts_of(const aghub_t *h, const json_t *ref, const aghub_metrics_t *m) {
    const char *dot = tui_sym("sep.dot"), *id = json_get_str(ref, "id"), *task = aghub_task(ref), *output = json_get_str(ref, "outputPath"), *level;
    json_t *items = json_arr();
    tui_tc_t color;
    char *model = aghub_model(ref, &level, &color), *current = aghub_current(ref);
    if (task) fact(items, "Task", text_own(aghub_task_summary(task)));
    if (model) {
        json_t *spans = msg_span(NULL, model, "mono");
        if (level) spans = msg_span(msg_span(spans, dot, "dim"), level, tui_theme_slot_name(color));
        fact(items, "Model", spans);
    }
    if (current && *current) {
        char *line = aghub_line(current);
        fact(items, "Current", msg_span(NULL, line, NULL));
        free(line);
    }
    fact(items, "Usage", m ? text_own(aghub_metrics_text(m)) : msg_span(NULL, "usage \xe2\x80\x94", "dim"));
    int children = aghub_children(h, id);
    char *parent = aghub_line(spawner(ref)), *count = children ? xasprintf("%s%d %s", dot, children, children == 1 ? "child" : "children") : xstrdup("");
    fact(items, "Lineage", text_own(xasprintf("Spawned by %s%s", parent, count)));
    if (children) fact(items, "Children", children_line(h, id, children));
    char *since = aghub_datetime(json_get_int(ref, "createdAt", now_ms()));
    fact(items, "Registered", msg_span(NULL, since, "dim"));
    fact(items, "Changes", msg_span(NULL, json_get_bool(ref, "readOnly", false) ? "Read-only \xc2\xb7 0 LoC" : "Shared workspace \xc2\xb7 per-agent LoC not attributable", "dim"));
    if (output) {
        char *path = tc_shorten_path(output);
        json_t *spans = msg_span(NULL, path, "path");
        set_own(json_at(spans, 0), "href", xasprintf("file://%s", output));
        fact(items, "Output", spans);
        free(path);
    }
    free(model), free(current), free(parent), free(count), free(since);
    return items;
}

/* `21:59:20 ✓ bash Checking repo states`; a click opens the agent's transcript */
static void recent_row(tui_node_t *section, const aghub_act_t *a) {
    char key[16];
    tui_tc_t color;
    const char *glyph = aghub_act_glyph(a, &color);
    char *clock = aghub_clock(a->ts), *title = aghub_line(aghub_act_title(a)), *sum = aghub_act_summary(a), *line = aghub_line(sum);
    dock_stable_key(a->id, key);
    tui_node_t *row = msg_node(section, "row", key, "omp.hub.activity.row");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "baseline");
    msg_click(row, "transcript");
    tui_node_set_str(row, "title", "Open in transcript");
    msg_spans(row, NULL, NULL, msg_span(NULL, clock, "mono dim"));
    msg_spans(row, NULL, NULL, msg_span(NULL, glyph, tui_theme_slot_name(color)));
    msg_spans(row, NULL, NULL, msg_span(NULL, title, "mono muted"));
    tui_node_t *t = msg_text(row, NULL, NULL, line);
    tui_node_set_str(t, "truncate", "end");
    tui_node_set_int(t, "grow", 1);
    free(clock), free(title), free(sum), free(line);
}

static void preview(aghub_t *h, tui_node_t *n) {
    const json_t *ref = aghub_selected(h);
    if (!ref) return;
    const char *id = json_get_str(ref, "id"), *name = json_get_str(ref, "displayName"), *status = json_get_str(ref, "status");
    aghub_metrics_t m;
    bool measured = aghub_metrics(ref, &m);
    char *title = aghub_line(name && *name ? name : id);
    tui_node_t *row = msg_node(n, "row", "title", "omp.hub.title");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(msg_text(row, NULL, "omp.picker.title", title), "truncate", "end");
    tui_node_t *badge = msg_node(row, "badge", NULL, NULL);
    tui_node_set_str(badge, "text", status);
    tui_node_set_str(badge, "tone", status_dot(status));
    free(title);
    if (h->notice) {
        tui_node_t *t = msg_text(n, "notice", NULL, h->notice);
        tui_node_set_str(t, "tone", "error");
        tui_node_set_str(t, "wrap", "word");
    }
    tui_node_t *kv = msg_node(n, "kv", "facts", "omp.hub.kv");
    tui_node_set(kv, "items", facts_of(h, ref, measured ? &m : NULL));
    tui_node_set_str(kv, "layout", "grid");
    if (measured && m.ctx_tokens && m.ctx_window) {
        double ratio = context_ratio(&m);
        char *t = context_of(&m), *label = xasprintf("%s \xc2\xb7 %ld%%", t, lround(ratio * 100));
        tui_node_t *meter = msg_node(n, "meter", "context", NULL);
        tui_node_set(meter, "value", json_num(ratio));
        tui_node_set_str(meter, "style", "bar");
        tui_node_set_str(meter, "size", "md");
        tui_node_set_str(meter, "label", label);
        tui_node_set_str(meter, "tone", status_ctx_tone(status_ctx_level(ratio * 100, m.ctx_window)));
        free(t), free(label);
    }
    tui_node_t *section = msg_node(n, "section", "recentActivity", "omp.hub.activity");
    tui_node_set_str(section, "head", "Recent activity");
    tui_node_set_scroll(section, h->scrolled);
    size_t total = 0, seen = 0;
    for (size_t i = 0; i < h->acts.n; i++) total += str_eq(h->acts.v[i].agent, id);
    for (size_t i = 0; i < h->acts.n; i++)
        if (str_eq(h->acts.v[i].agent, id) && seen++ + RECENT_ACTIVITY >= total) recent_row(section, &h->acts.v[i]);
    if (!total) msg_spans(section, NULL, NULL, msg_span(NULL, "No response or tool activity yet", "dim"));
}

/* ---------- the log ---------- */

static void activity_item(json_t *items, const aghub_act_t *a) {
    static const char *const ICONS[] = {"message", "wrench", "send", "activity"}; /* by kind */
    char *title = aghub_line(aghub_act_title(a)), *sum = aghub_act_summary(a), *detail = aghub_line(sum), *agent = aghub_line(a->agent);
    json_t *it = sheet_item(items, a->id, title, NULL), *facts = json_obj();
    json_set(it, "detail", msg_str(detail));
    if (a->kind == AK_TOOL) json_set_bool(it, "mono", true);
    json_set_str(it, "icon", ICONS[a->kind]);
    if (a->status == AS_PENDING) json_set_str(it, "dot", "pending");
    if (a->status == AS_ERROR || a->status == AS_ABORTED) json_set_str(it, "tone", a->status == AS_ERROR ? "error" : "warning");
    json_set(facts, "agent", msg_span(NULL, agent, "mono"));
    set_own(facts, "at", aghub_clock(a->ts));
    json_set(it, "facts", facts);
    set_own(it, "title", aghub_datetime(a->ts));
    free(title), free(sum), free(detail), free(agent);
}

static const aghub_act_t *act_at(const aghub_t *h, size_t i) { return i < h->act_view.n ? &h->acts.v[h->act_view.v[i]] : NULL; }

/* ---------- events ---------- */

static void open_log_row(aghub_t *h, const aghub_act_t *a) {
    if (!a) return;
    char *id = xstrdup(a->agent); /* the rows are read again while the viewer is open */
    aghub_open_transcript(h, id);
    free(id);
}

static void activate(aghub_t *h) {
    const json_t *sel = aghub_selected(h);
    if (!sel) return;
    json_t *ref = json_clone(sel);
    aghub_activate(h, ref); /* closes the hub */
    json_free(ref);
}

static void pick(aghub_t *h, const char *item, bool act) {
    if (h->section == AGHUB_ACTIVITY) {
        for (size_t i = 0; i < h->act_view.n; i++) {
            if (!str_eq(act_at(h, i)->id, item)) continue;
            if (act) {
                open_log_row(h, act_at(h, i));
                return;
            }
            h->follow = false;
            h->act_sel = (int)i;
            return;
        }
        return;
    }
    const json_t *r;
    json_arr_foreach(h->rows, i, r) {
        if (!str_eq(json_get_str(r, "id"), item)) continue;
        aghub_select(h, (int)i);
        if (act) activate(h);
        return;
    }
}

static void set_scope(aghub_t *h, const char *value) {
    if (h->section == AGHUB_ACTIVITY) {
        for (size_t i = 0; i < ARRAY_LEN(KINDS); i++)
            if (str_eq(value, KINDS[i].id)) h->filter = (int)i;
        aghub_refresh_activity(h);
        return;
    }
    for (size_t i = 0; i < ARRAY_LEN(STATUS); i++)
        if (str_eq(value, STATUS[i].id)) h->status = STATUS[i].status;
    aghub_refresh(h);
}

static void searched(aghub_t *h) {
    if (h->section == AGHUB_ACTIVITY) aghub_refresh_activity(h);
    else aghub_refresh(h);
}

static bool hub_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    aghub_t *h = ud;
    bool log = h->section == AGHUB_ACTIVITY;
    ui_input_t *in = log ? &h->act_search : &h->agent_filter;
    tui_component_request_render(&h->base);
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        pick(h, ev->item, ev->type == TUI_EV_ACTIVATE);
        return true;
    }
    if (ov_input_event(in, ev, false)) {
        *(log ? &h->act_search_editing : &h->agent_filter_editing) = true;
        searched(h);
        return true;
    }
    if (ev->type != TUI_EV_ACTION || !ev->act) return false;
    const char *a = ev->act;
    if (!strcmp(a, "transcript")) { /* a row of the preview is its agent's */
        const json_t *ref = aghub_selected(h);
        char *id = ref ? xstrdup(json_get_str(ref, "id")) : NULL;
        if (id) aghub_open_transcript(h, id);
        free(id);
    } else if (!strcmp(a, "tab")) {
        if (str_eq(ev->value, "agents") || str_eq(ev->value, "activity")) aghub_show(h, *ev->value == 'a' && ev->value[1] == 'g' ? AGHUB_AGENTS : AGHUB_ACTIVITY);
    } else if (!strcmp(a, "scope")) set_scope(h, ev->value);
    else if (!strcmp(a, "close")) aghub_close(h);
    else if (!strcmp(a, "clear")) {
        ui_input_set(in, "");
        searched(h);
    } else if (!strcmp(a, "filter")) *(log ? &h->act_search_editing : &h->agent_filter_editing) = true;
    else if (!strcmp(a, "open")) {
        if (log) open_log_row(h, act_at(h, (size_t)h->act_sel));
        else activate(h);
    } else if (log && !strcmp(a, "follow")) aghub_toggle_follow(h);
    else if (log && !strcmp(a, "agents")) {
        h->scope = (h->scope + 1) % 3;
        aghub_refresh_activity(h);
    } else if (!log && !strcmp(a, "revive")) aghub_revive(h);
    else if (!log && !strcmp(a, "kill")) aghub_kill(h);
    else if (!log && !strcmp(a, "view")) {
        h->tree = !h->tree;
        aghub_refresh(h);
    } else return false;
    return true;
}

/* ---------- the picker ---------- */

static json_t *scope(json_t *scopes, const char *id, const char *label, const char *icon) {
    json_t *s = json_obj();
    json_set_str(s, "id", id);
    json_set_str(s, "label", label);
    json_set_str(s, "icon", icon);
    json_push(scopes, s);
    return s;
}

static json_t *action(json_t *bar, const char *id, const char *label, const char *key) {
    json_t *a = ov_action(id, label, key);
    json_push(bar, a);
    return a;
}

static json_t *open_action(json_t *bar, bool enabled) {
    json_t *a = action(bar, "open", "Open transcript", dock_key("tui.select.confirm", "enter"));
    json_set_bool(a, "primary", true);
    if (!enabled) json_set_bool(a, "disabled", true);
    return a;
}

/* pickerQuery: none while the field is closed and empty */
static void add_query(tui_node_t *n, const ui_input_t *in, bool editing, const char *placeholder) {
    if (editing || *ui_input_value(in)) ov_input_props(n, "query", in);
    tui_node_set_str(n, "placeholder", placeholder);
}

static void add_activity(aghub_t *h, tui_node_t *n) {
    const aghub_act_t *sel = act_at(h, (size_t)h->act_sel);
    tui_node_set_str(n, "noun", "events");
    tui_node_set_str(n, "layout", "rows");
    tui_node_set_str(n, "preview", "none");
    add_query(n, &h->act_search, h->act_search_editing, "Search activity\xe2\x80\xa6");
    json_t *scopes = json_arr(), *columns = json_arr(), *bar = json_arr();
    for (size_t i = 0; i < ARRAY_LEN(KINDS); i++) json_set_str(scope(scopes, KINDS[i].id, KINDS[i].label, KINDS[i].icon), "group", "Show");
    tui_node_set(n, "scopes", scopes);
    tui_node_set_str(n, "scope", KINDS[h->filter].id);
    sheet_column(columns, "agent", "Agent", "text", 2);
    sheet_column(columns, "at", "Time", "dim", 1);
    tui_node_set(n, "columns", columns);
    if (!h->act_items) {
        h->act_items = json_arr();
        for (size_t i = 0; i < h->act_view.n; i++) activity_item(h->act_items, act_at(h, i));
    }
    tui_node_set(n, "items", json_ref(h->act_items));
    if (sel) tui_node_set_str(n, "selected", sel->id);
    tui_node_set_str(n, "empty", "No agent activity recorded yet");
    open_action(bar, sel);
    json_set_bool(action(bar, "follow", "Follow", "space"), "on", h->follow);
    const json_t *agent = aghub_selected(h);
    char *id = agent ? aghub_line(json_get_str(agent, "id")) : NULL,
         *label = h->scope == 0 ? xstrdup("All agents") : h->scope == 1 ? xstrdup(id ? id : "Selected agent") : xasprintf("%s subtree", id ? id : "Selected");
    action(bar, "agents", label, "s");
    free(id), free(label);
    action(bar, "filter", "Search", "/");
    json_push(bar, ov_close_action(NULL));
    tui_node_set(n, "actions", bar);
}

static void add_agents(aghub_t *h, tui_node_t *n) {
    const json_t *sel = aghub_selected(h);
    const char *status = json_get_str(sel, "status");
    const size_t counts[] = {h->total, h->running, h->idle, h->parked};
    tui_node_set_str(n, "noun", "agents");
    tui_node_set_str(n, "layout", h->tree ? "tree" : "rows");
    tui_node_set_str(n, "preview", "side");
    add_query(n, &h->agent_filter, h->agent_filter_editing, "Filter agents\xe2\x80\xa6");
    json_t *scopes = json_arr(), *columns = json_arr(), *bar = json_arr();
    const char *at = "all";
    for (size_t i = 0; i < ARRAY_LEN(STATUS); i++) {
        json_set_int(scope(scopes, STATUS[i].id, STATUS[i].label, STATUS[i].icon), "count", (int64_t)counts[i]);
        if (str_eq(h->status, STATUS[i].status)) at = STATUS[i].id;
    }
    tui_node_set(n, "scopes", scopes);
    tui_node_set_str(n, "scope", at);
    sheet_column(columns, "cost", "Cost", "price", 6);
    sheet_column(columns, "time", "Time", "elapsed", 5);
    sheet_column(columns, "req", "Req", "num", 2);
    sheet_column(columns, "tools", "Tools", "num", 1);
    sheet_column(columns, "tok", "Tok", "num", 3);
    sheet_column(columns, "ctx", "Ctx", "bar", 4);
    tui_node_set(n, "columns", columns);
    if (!h->items) {
        const json_t *r;
        h->items = json_arr();
        json_arr_foreach(h->rows, i, r) agent_item(h, h->items, r);
    }
    tui_node_set(n, "items", json_ref(h->items));
    if (sel) tui_node_set_str(n, "selected", json_get_str(sel, "id"));
    tui_node_set_int(n, "total", (int64_t)h->total);
    tui_node_set_str(n, "state", "ready");
    tui_node_set_str(n, "empty", "No agents in this session. Finished, parked and killed subagents stay with the session that created them.");
    open_action(bar, sel);
    json_t *revive = action(bar, "revive", "Revive", "r"), *kill = action(bar, "kill", "Kill", "x");
    if (!str_eq(status, "parked") && !str_eq(status, "aborted")) json_set_str(revive, "disabled", "Only parked or killed agents can be revived");
    json_set_bool(kill, "danger", true);
    if (!sel) json_set_bool(kill, "disabled", true);
    json_set_bool(action(bar, "view", "By parent", "t"), "on", h->tree);
    action(bar, "filter", "Filter", "/");
    json_push(bar, ov_close_action(NULL));
    tui_node_set(n, "actions", bar);
    preview(h, n);
}

tui_node_t *aghub_describe(tui_component_t *c) {
    aghub_t *h = (aghub_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *page = msg_node(NULL, "overlay", NULL, "omp.app.screen"), *n = msg_node(page, "picker", NULL, NULL);
    tui_node_set_str(page, "size", "full");
    tui_node_set(page, "page", json_obj());
    ov_handle(page, c, hub_event);
    char *usage = usage_line(h);
    tui_node_set_str(n, "title", "Agents");
    tui_node_set_str(n, "subtitle", usage);
    tui_node_set_str(n, "icon", "users");
    tui_node_set_str(n, "size", "lg");
    tui_node_set_str(n, "focus", "list");
    free(usage);
    json_t *tabs = json_arr();
    sheet_item(tabs, "agents", "Agents", NULL);
    sheet_item(tabs, "activity", "Activity", NULL);
    tui_node_set(n, "tabs", tabs);
    tui_node_set_str(n, "tab", h->section == AGHUB_ACTIVITY ? "activity" : "agents");
    if (h->section == AGHUB_ACTIVITY) add_activity(h, n);
    else add_agents(h, n);
    return page;
}

tui_node_t *aghub_focus(tui_component_t *c) { return tui_node_at(c->node, 0); }
