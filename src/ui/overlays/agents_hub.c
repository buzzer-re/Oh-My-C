/* agents_hub.c - the /agents hub in a Tern terminal (port of the native tree of omp ui/overlays/pickers/agents-hub.tsx): a large
 * `picker` whose scopes are the sources, whose columns the settings an agent has of its own, whose `strip` is the open row of
 * chips and whose preview is the agent's prompt. The pattern field, the model browser and the create flow need a body the picker
 * has no place for: then it is a card, the sources beside the body over the keys. State and actions are agentshub.c's. */
#include "ui/agentshub.h"

#include "ui/overlays/model_browser.h"
#include "ui/tools/tc.h"

static const char *const SOURCE_ICON[] = {"folder", "user", "box"};

static json_t *span1(const char *text, const char *style) { return msg_span(NULL, text, style); }
static json_t *or_off(const char *model, const char *style) { return model ? span1(model, style) : span1("off", "dim"); }

static char *agent_id(const hagent_t *a) { return xasprintf("agent:%s:%s", AHUB_SRC_TAG[a->source], a->name); }
static char *row_id(const hub_t *h, int row) { return h->rows.v[row] < 0 ? xstrdup("new") : agent_id(&h->agents.v[h->rows.v[row]]); }

static char *entry_id(const hentry_t *e) {
    if (e->kind == E_SOURCE) return xasprintf("source:%s", AHUB_SRC_TAG[e->source]);
    return xstrdup(e->kind == E_NEW ? "new" : "all");
}

static void counts(const hub_t *h, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    for (size_t i = 0; i < h->agents.n; i++) out[h->agents.v[i].source]++;
}

/* `model → what it comes to` */
static json_t *model_spans(const hub_t *h, const hagent_t *a, const char *session, const char *pattern_style, const char *resolved_style) {
    strvec_t patterns = ahub_model_patterns(h, a);
    char *list = strvec_join(&patterns, ","), *resolved = ahub_resolve(&patterns);
    json_t *v = *list ? span1(list, pattern_style) : span1(session, "dim");
    if (resolved) v = msg_span(msg_span(v, " \xe2\x86\x92 ", "dim"), resolved, resolved_style);
    free(list), free(resolved);
    strvec_free(&patterns);
    return v;
}

static json_t *fact(json_t *facts, json_t *k, json_t *v) {
    json_t *f = json_obj();
    json_set(f, "k", k);
    json_set(f, "v", v);
    json_push(facts, f);
    return f;
}

/* ---------- the picker ---------- */

static json_t *columns(bool source) {
    json_t *cols = json_arr();
    json_set_int(sheet_column(cols, "model", "Model", "text", 4), "min", 8);
    sheet_column(cols, "prewalk", "Prewalk", "text", 2);
    sheet_column(cols, "advisor", "Advisor", "text", 3);
    if (source) sheet_column(cols, "source", "Source", "dim", 1);
    return cols;
}

static json_t *scopes(const hub_t *h, const int of[3]) {
    json_t *out = json_arr(), *all = json_obj();
    json_set_str(all, "id", "all");
    json_set_str(all, "label", "All agents");
    json_set_str(all, "icon", "users");
    json_set_int(all, "count", (int64_t)h->agents.n);
    json_push(out, all);
    for (int s = 0; s < 3; s++) {
        json_t *o = json_obj();
        json_set(o, "id", json_str_own(xasprintf("source:%s", AHUB_SRC_TAG[s])));
        json_set_str(o, "label", AHUB_SRC_LABEL[s]);
        json_set_str(o, "icon", SOURCE_ICON[s]);
        json_set_int(o, "count", of[s]);
        json_set_str(o, "group", "Source");
        if (!of[s]) json_set(o, "disabled", json_str_own(xasprintf("No %s agents", AHUB_SRC_TAG[s])));
        json_push(out, o);
    }
    return out;
}

static void agent_row(json_t *items, const hagent_t *a) {
    char *id = agent_id(a), *detail = dock_status_text(a->description), *prewalk = ahub_effective(a, P_PREWALK), *advisor = ahub_effective(a, P_ADVISOR);
    json_t *o = sheet_item(items, id, a->name, detail), *facts = json_obj();
    json_set_bool(o, "mono", true);
    json_set_str(o, "dot", a->disabled ? "muted" : "success");
    if (a->disabled) json_set_str(o, "disabled", "Disabled \xc2\xb7 space to enable");
    json_set(facts, "model", a->ovr[P_MODEL] ? msg_str(a->ovr[P_MODEL]) : span1("auto", "dim"));
    json_set(facts, "prewalk", prewalk ? msg_str(prewalk) : span1("off", "dim"));
    json_set(facts, "advisor", advisor ? msg_str(advisor) : span1("off", "dim"));
    json_set_str(facts, "source", AHUB_SRC_LABEL[a->source]);
    json_set(o, "facts", facts);
    free(id), free(detail), free(prewalk), free(advisor);
}

static json_t *rows(const hub_t *h) {
    json_t *items = json_arr();
    for (size_t i = 0; i < h->rows.n; i++) {
        if (h->rows.v[i] >= 0) {
            agent_row(items, &h->agents.v[h->rows.v[i]]);
            continue;
        }
        json_t *o = sheet_item(items, "new", "New agent\xe2\x80\xa6", NULL);
        json_set_str(o, "icon", "plus");
        json_set_str(o, "tone", "muted");
    }
    return items;
}

static json_t *strip(const hub_t *h) {
    static const char *const FIXED[] = {[A_PICK] = "pick model\xe2\x80\xa6", [A_PATTERN] = "pattern\xe2\x80\xa6"};
    const hagent_t *a = &h->agents.v[h->strip_agent];
    json_t *o = json_obj(), *items = json_arr();
    json_set(o, "label", json_str_own(h->strip_property < 0 ? xstrdup(a->name) : xasprintf("%s \xc2\xb7 %s", a->name, AHUB_PROP[h->strip_property])));
    for (size_t i = 0; i < h->chips.n; i++) {
        const chip_t *c = &h->chips.v[i];
        json_t *chip = json_obj();
        json_set(chip, "id", json_str_own(xasprintf("%zu", i)));
        if (c->action == A_TOGGLE) json_set_str(chip, "label", a->disabled ? "Enable" : "Disable");
        else if (c->action == A_PROPERTY) {
            char *value = ahub_property_summary(a, c->property), *label = xasprintf("%s: %s", AHUB_PROP[c->property], value);
            json_set(chip, "label", msg_str(label));
            free(value), free(label);
        } else if (c->action != A_SET) json_set_str(chip, "label", FIXED[c->action]);
        else if (c->property == P_MODEL) json_set_str(chip, "label", "clear override");
        else {
            const char *set = a->ovr[c->property];
            json_set_str(chip, "label", c->value ? c->value : "agent default");
            json_set_bool(chip, "on", c->value && set ? !strcasecmp(c->value, set) : !c->value && !set);
        }
        json_push(items, chip);
    }
    json_set(o, "items", items);
    json_set(o, "selected", json_str_own(xasprintf("%zu", h->chip_index)));
    return o;
}

static json_t *act(json_t *bar, const char *id, const char *label, const char *key, const char *disabled) {
    json_t *a = ov_action(id, label, key);
    if (disabled) json_set_str(a, "disabled", disabled);
    json_push(bar, a);
    return a;
}

static json_t *actions(const hub_t *h, const hagent_t *a) {
    json_t *bar = json_arr();
    const char *confirm = dock_key("tui.select.confirm", "enter"), *none = a ? NULL : "Select an agent";
    if (h->strip) {
        bool value = h->strip_property >= 0;
        json_set_bool(act(bar, "apply", value ? "Apply" : "Open", confirm, NULL), "primary", true);
        json_set_bool(act(bar, "back", value ? "Back" : "Cancel", dock_key("tui.select.cancel", "escape"), NULL), "end", true);
        return bar;
    }
    json_set_bool(act(bar, "configure", a ? "Configure" : "Create", confirm, NULL), "primary", true);
    json_t *toggle = act(bar, "toggle", "Toggle", "space", none);
    if (a) json_set_bool(toggle, "on", !a->disabled);
    act(bar, "model", "Model", NULL, none);
    act(bar, "new", "New agent", NULL, NULL);
    act(bar, "reload", "Reload", "ctrl+r", NULL);
    json_push(bar, ov_close_action(NULL));
    return bar;
}

static void preview(tui_node_t *n, const hub_t *h, const hagent_t *a) {
    if (!a) {
        msg_text(n, NULL, "omp.picker.title", "New agent");
        msg_md(n, NULL, "Describe what the agent should do; the architect drafts its name, when to use it and its system prompt.");
        return;
    }
    char *prewalk = ahub_effective(a, P_PREWALK), *advisor = ahub_effective(a, P_ADVISOR), *file = tc_shorten_path(a->file_path);
    msg_text(n, "title", "omp.picker.title", a->name);
    msg_md(n, "description", a->description);
    json_t *facts = json_arr(), *path = span1(file, "path");
    fact(facts, json_str("Model"), model_spans(h, a, "session model", "mono", "mono success"));
    fact(facts, json_str("Prewalk"), or_off(prewalk, "mono"));
    fact(facts, json_str("Advisor"), or_off(advisor, "mono"));
    fact(facts, json_str("Status"), a->disabled ? span1("Disabled", "warning") : span1("Enabled", "success"));
    fact(facts, json_str("Source"), json_str(AHUB_SRC_LABEL[a->source]));
    /* a bundled agent (`embedded:`) is in the binary: nothing to open */
    if (a->file_path[0] == '/') json_set(json_at(path, 0), "href", json_str_own(xasprintf("file://%s", a->file_path)));
    fact(facts, json_str("File"), path);
    tui_node_t *kv = msg_node(n, "kv", "facts", NULL);
    tui_node_set(kv, "items", facts);
    tui_node_set_str(kv, "layout", "grid");
    if (a->prompt[strspn(a->prompt, " \t\r\n")]) {
        tui_node_t *section = msg_node(n, "section", "prompt", "omp.agents.prompt"), *code = msg_node(section, "code", NULL, NULL);
        tui_node_set_str(section, "head", "System prompt");
        tui_node_set(code, "text", msg_str(a->prompt));
        tui_node_set_str(code, "lang", "md");
        tui_node_set_bool(code, "wrap", true);
    }
    free(prewalk), free(advisor), free(file);
}

static tui_node_t *describe_picker(hub_t *h) {
    static const char *const FIXED[][2] = {{"title", "Agents"},  {"icon", "users"},   {"noun", "agents"},
                                           {"size", "lg"},       {"layout", "rows"},  {"preview", "side"},
                                           {"state", "ready"},   {"placeholder", "Search agents\xe2\x80\xa6"}};
    const hagent_t *a = ahub_selected(h);
    const hentry_t *e = &h->entries.v[h->active];
    bool source = e->kind == E_SOURCE;
    int of[3];
    counts(h, of);
    tui_node_t *n = msg_node(NULL, "picker", NULL, NULL);
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    if (h->notice) tui_node_set(n, "subtitle", msg_str(h->notice));
    ov_input_props(n, "query", &h->search);
    tui_node_set(n, "scopes", scopes(h, of));
    tui_node_set(n, "scope", source ? json_str_own(entry_id(e)) : json_str("all"));
    tui_node_set(n, "columns", columns(!source));
    tui_node_set(n, "items", rows(h));
    tui_node_set(n, "selected", json_str_own(row_id(h, h->row_index)));
    tui_node_set_int(n, "total", source ? of[e->source] : (int64_t)h->agents.n);
    if (h->strip) tui_node_set(n, "strip", strip(h));
    tui_node_set(n, "actions", actions(h, a));
    tui_node_set_str(n, "focus", h->strip ? "strip" : h->focus_list ? "list" : "scopes");
    preview(n, h, a);
    return n;
}

/* ---------- the card ---------- */

static void line(tui_node_t *text, const char *prop, const char *value) { tui_node_set_str(text, prop, value); }

static void sidebar(tui_node_t *parent, const hub_t *h) {
    tui_node_t *list = msg_node(parent, "list", "scopes", NULL);
    tui_node_set(list, "selected", json_str_own(entry_id(&h->entries.v[h->active])));
    tui_node_set_int(list, "shrink", 0);
    for (size_t i = 0; i < h->entries.n; i++) {
        const hentry_t *e = &h->entries.v[i];
        if (e->kind == E_SEP) {
            msg_node(list, "rule", i + 2 == h->entries.n ? "sep:actions" : "sep:sources", NULL);
            continue;
        }
        char *id = entry_id(e), *icon = xasprintf("%s ", e->kind == E_NEW ? "+" : tui_sym(e->kind == E_ALL ? "icon.model" : "status.enabled"));
        tui_node_t *item = msg_node(list, "item", id, NULL);
        tui_node_set(item, "label", msg_span(span1(icon, "muted"), e->label, NULL));
        tui_node_set_str(item, "value", e->annotation ? e->annotation : "");
        free(id), free(icon);
    }
}

static json_t *status(const hub_t *h) {
    if (h->assign_agent >= 0) {
        char *what = h->assign_property == P_MODEL ? xstrdup("Picking model override for ") : xasprintf("Picking %s model for ", AHUB_PROP[h->assign_property]);
        json_t *spans = msg_span(span1(what, "accent"), h->agents.v[h->assign_agent].name, "accent strong");
        free(what);
        return spans;
    }
    if (ahub_create_active(h)) return span1("New agent \xe2\x80\x94 describe it and let the architect draft it", "accent");
    if (h->notice) return span1(h->notice, "success");
    const hentry_t *e = &h->entries.v[h->active];
    char *t = xasprintf("%s%s \xc2\xb7 %zu", e->kind == E_SOURCE ? e->label : "All", " agents", h->rows.n - 1);
    json_t *spans = span1(t, "muted");
    free(t);
    return spans;
}

static void agent_item(tui_node_t *list, const hagent_t *a) {
    char *id = agent_id(a), *source = str_lower(AHUB_SRC_LABEL[a->source]);
    char *dot = xasprintf("%s ", tui_sym(a->disabled ? "status.disabled" : "status.enabled"));
    tui_node_t *n = msg_node(list, "item", id, NULL);
    tui_node_set(n, "label", msg_span(span1(dot, a->disabled ? "dim" : "success"), a->name, a->disabled ? "dim" : "strong"));
    tui_node_set(n, "detail", span1(source, "dim"));
    json_t *value = a->ovr[P_MODEL] ? span1(a->ovr[P_MODEL], "warning") : NULL;
    for (int p = P_PREWALK; p <= P_ADVISOR; p++) {
        char *model = ahub_effective(a, p), *t = model ? xasprintf("%s:%s", p == P_PREWALK ? "pre" : "adv", model) : NULL;
        if (t) value = msg_span(value ? msg_span(value, "  ", NULL) : NULL, t, "dim");
        free(model), free(t);
    }
    if (value) tui_node_set(n, "value", value);
    if (a->disabled) tui_node_set_str(n, "tone", "muted");
    free(id), free(source), free(dot);
}

/* the selected agent under the list */
static void detail(tui_node_t *parent, const hub_t *h, const hagent_t *a) {
    tui_node_t *section = msg_node(parent, "section", "detail", NULL);
    if (!a) {
        msg_spans(section, NULL, NULL, span1("Select an agent to inspect", "dim"));
        return;
    }
    char *prewalk = ahub_effective(a, P_PREWALK), *advisor = ahub_effective(a, P_ADVISOR), *file = tc_shorten_path(a->file_path);
    tui_node_set(section, "head", span1(a->name, "accent strong"));
    tui_node_t *about = msg_spans(section, NULL, NULL, span1(a->description, "dim"));
    line(about, "wrap", "word");
    tui_node_set_int(about, "lines", 2);
    json_t *facts = json_arr();
    fact(facts, span1("model", "muted"), model_spans(h, a, "(session model)", NULL, "success"));
    fact(facts, span1("prewalk", "muted"), or_off(prewalk, "success"));
    fact(facts, span1("advisor", "muted"), or_off(advisor, "success"));
    tui_node_t *kv = msg_node(section, "kv", NULL, NULL);
    tui_node_set(kv, "items", facts);
    tui_node_set_str(kv, "layout", "inline");
    line(msg_spans(section, NULL, NULL, span1(file, "path dim")), "truncate", "middle");
    free(prewalk), free(advisor), free(file);
}

static void agents_list(tui_node_t *parent, const hub_t *h) {
    const char *query = ui_input_value(&h->search);
    line(msg_spans(parent, "search", NULL, msg_span(span1("search: ", "muted"), *query ? query : "type to filter", *query ? "accent" : "dim")), "truncate",
         "end");
    tui_node_t *list = msg_node(parent, "list", "agents", NULL);
    tui_node_set(list, "selected", json_str_own(row_id(h, h->row_index)));
    if (*query) tui_node_set(list, "filter", msg_str(query));
    tui_node_set_bool(list, "virtual", true);
    tui_node_set_int(list, "grow", 1);
    if (h->focus_list) tui_node_set_str(list, "tone", "accent");
    tui_node_set_str(list, "aria", "Agents");
    for (size_t i = 0; i < h->rows.n; i++) {
        if (h->rows.v[i] >= 0) agent_item(list, &h->agents.v[h->rows.v[i]]);
        else tui_node_set(msg_node(list, "item", "new", NULL), "label", span1("+ New agent\xe2\x80\xa6", "dim"));
    }
    detail(parent, h, ahub_selected(h));
}

static void review(tui_node_t *parent, const hub_t *h) {
    msg_spans(parent, NULL, NULL, span1("Review generated agent", "accent strong"));
    json_t *facts = json_arr();
    fact(facts, span1("Identifier", "muted"), span1(h->spec_id, "code"));
    fact(facts, span1("Scope", "muted"), span1(AHUB_SRC_TAG[h->create_scope], "accent"));
    tui_node_set(msg_node(parent, "kv", NULL, NULL), "items", facts);
    tui_node_t *when = msg_node(parent, "section", NULL, NULL);
    tui_node_set(when, "head", span1("whenToUse", "muted"));
    tui_node_t *text = msg_text(when, NULL, NULL, h->spec_when);
    line(text, "wrap", "word");
    tui_node_set_int(text, "lines", 6);
    tui_node_t *prompt = msg_node(parent, "card", "prompt", NULL);
    json_t *lines = json_obj();
    json_set_int(lines, "lines", 8);
    tui_node_set(prompt, "head", span1("System prompt", "muted"));
    tui_node_set_bool(prompt, "collapsible", true);
    tui_node_set_bool(prompt, "collapsed", !h->prompt_open);
    tui_node_set(prompt, "preview", lines);
    msg_md(prompt, NULL, h->spec_prompt);
}

static void create(tui_node_t *parent, const hub_t *h) {
    if (h->spec_id) review(parent, h);
    else {
        msg_spans(parent, NULL, NULL, span1("Create new agent", "accent strong"));
        line(msg_spans(parent, NULL, NULL, msg_span(span1("Describe what the agent should do; scope: ", "muted"), AHUB_SRC_TAG[h->create_scope], "accent")),
             "wrap", "word");
        if (h->create_input && !h->generating) {
            tui_node_t *field = msg_node(msg_node(parent, "col", NULL, "omp.field"), "editor", "input", NULL);
            ov_input_props(field, "text", &h->create_text);
            tui_node_set_int(field, "maxLines", MAX(3, MIN(8, MAX(16, tui_term(h->u->tui)->rows) - 12)));
            tui_node_set_bool(field, "sendable", false);
        }
        if (h->generating) {
            tui_node_set_str(msg_node(parent, "spinner", "generating", NULL), "label", "Generating\xe2\x80\xa6");
            if (h->streaming.len) {
                tui_node_t *code = msg_node(parent, "code", "stream", NULL);
                tui_node_set(code, "text", msg_str(h->streaming.s));
                tui_node_set_str(code, "lang", "json");
                tui_node_set_bool(code, "wrap", true);
            }
        }
    }
    if (h->create_error) {
        tui_node_t *error = msg_text(parent, "error", NULL, h->create_error);
        tui_node_set_str(error, "tone", "error");
        line(error, "wrap", "word");
    }
}

static void pattern_field(tui_node_t *parent, const hub_t *h) {
    tui_node_t *row = msg_node(parent, "row", "pattern", NULL);
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    char *label = xasprintf("%s %s pattern:", h->agents.v[h->strip_agent].name, AHUB_PROP[h->strip_property]);
    msg_spans(row, NULL, NULL, span1(label, "accent"));
    free(label);
    tui_node_t *col = msg_node(row, "col", NULL, NULL), *input = ov_input(col, NULL, &h->pattern, NULL, false);
    tui_node_set_int(col, "grow", 1);
    tui_node_set_str(input, "prompt", "> ");
    tui_node_set_bool(input, "sendable", false);
}

/* `keys`: blank-separated, each a chord; NULL: none */
static void hint(tui_node_t *hints, const char *keys, const char *label) {
    tui_node_t *n = msg_node(hints, "row", NULL, NULL);
    tui_node_set_str(n, "gap", "xs");
    tui_node_set_str(n, "align", "center");
    strvec_t list = str_split(keys ? keys : "", " ");
    for (size_t i = 0; i < list.n; i++)
        if (*list.v[i]) dock_kbd(n, NULL, list.v[i]);
    strvec_free(&list);
    msg_spans(n, NULL, NULL, span1(label, "muted"));
}

static void hints(tui_node_t *parent, const hub_t *h) {
    tui_node_t *n = ov_hints(parent, NULL);
    const char *confirm = dock_key("tui.select.confirm", "enter"), *cancel = dock_key("tui.select.cancel", "escape");
    if (h->strip) {
        hint(n, confirm, h->strip_property == P_MODEL ? "a model pattern (role aliases like @smol and :level suffixes work; empty clears)"
                                                      : "\"on\", \"off\", or a model pattern (role aliases like @smol and :level suffixes work; empty clears)");
        hint(n, cancel, "back");
    } else if (h->assign_agent >= 0) {
        char *nav = xasprintf("%s %s", dock_key("tui.select.up", "up"), dock_key("tui.select.down", "down"));
        hint(n, confirm, "pick");
        hint(n, nav, "models");
        hint(n, NULL, "type to search");
        hint(n, cancel, "cancel");
        free(nav);
    } else if (h->spec_id) {
        hint(n, confirm, "save");
        hint(n, "tab", "scope");
        hint(n, "r", "regenerate");
        hint(n, cancel, "cancel");
    } else if (!h->generating) {
        const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.message.followUp");
        char *generate = keys ? strvec_join(keys, " ") : NULL;
        hint(n, generate, "generate");
        hint(n, confirm, "newline");
        hint(n, "tab", "scope");
        hint(n, cancel, "cancel");
        free(generate);
    }
}

static tui_node_t *describe_card(hub_t *h) {
    tui_node_t *card = msg_node(NULL, "card", NULL, "omp.hub.agents"), *split = msg_node(card, "row", "split", NULL);
    tui_node_set_str(card, "head", "Agents");
    tui_node_set_str(split, "gap", "md");
    tui_node_set_str(split, "align", "start");
    tui_node_set_int(split, "grow", 1);
    sidebar(split, h);
    tui_node_t *body = msg_node(split, "col", "body", NULL);
    json_t *min = json_obj();
    json_set_int(min, "w", 0);
    tui_node_set_str(body, "gap", "sm");
    tui_node_set_int(body, "grow", 1);
    tui_node_set_int(body, "basis", 0);
    tui_node_set(body, "min", min);
    line(msg_spans(body, "status", NULL, status(h)), "truncate", "end");
    if (ahub_create_active(h)) create(body, h);
    else if (h->assign_agent >= 0) {
        ui_model_browser_set_max_visible(h->b, MAX(10, MAX(16, tui_term(h->u->tui)->rows) - 4) - 6);
        model_browser_tree(body, h->b);
    } else agents_list(body, h);
    msg_node(card, "rule", "divider", NULL);
    tui_node_t *footer = msg_node(card, "col", "footer", NULL);
    tui_node_set_str(footer, "gap", "xs");
    if (h->strip) pattern_field(footer, h);
    hints(footer, h);
    return card;
}

/* ---------- events ---------- */

/* the picker has no place for the field, the browser and the create flow */
static bool as_card(const hub_t *h) { return ahub_create_active(h) || h->assign_agent >= 0 || h->strip == ST_PATTERN; }

static void pick_row(hub_t *h, const char *item, bool activate) {
    for (size_t i = 0; item && i < h->rows.n; i++) {
        char *id = row_id(h, (int)i);
        bool hit = !strcmp(id, item);
        free(id);
        if (!hit) continue;
        h->focus_list = true;
        h->row_index = (int)i;
        if (activate) ahub_activate_row(h, (int)i);
        return;
    }
}

static void pick_scope(hub_t *h, const char *item) {
    for (size_t i = 0; item && i < h->entries.n; i++) {
        const hentry_t *e = &h->entries.v[i];
        if (e->kind != E_ALL && e->kind != E_SOURCE) continue;
        char *id = entry_id(e);
        bool hit = !strcmp(id, item);
        free(id);
        if (!hit) continue;
        ahub_set_scope(h, i);
        h->focus_list = false;
        return;
    }
}

static void pick_chip(hub_t *h, const char *item) {
    if (!item || !*item || item[strspn(item, "0123456789")] || strlen(item) > 4 || (size_t)atoi(item) >= h->chips.n) return;
    h->chip_index = (size_t)atoi(item);
    ahub_activate_chip(h);
}

static bool card_event(hub_t *h, const tui_event_t *ev) {
    if (h->strip) return ov_input_event(&h->pattern, ev, false);
    if (h->assign_agent >= 0) {
        bool picked, took = model_browser_event(h->b, ev, &picked);
        if (picked) ahub_assign(h);
        return took;
    }
    if (ev->type == TUI_EV_TOGGLE && h->spec_id) {
        h->prompt_open = !ev->on;
        return true;
    }
    return h->create_input && !h->generating && !h->spec_id && ov_input_event(&h->create_text, ev, false);
}

static bool hub_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    hub_t *h = ud;
    const char *a = ev->type == TUI_EV_ACTION && ev->act ? ev->act : "";
    hagent_t *agent = ahub_selected(h);
    tui_request_render(h->u->tui);
    if (as_card(h)) return card_event(h, ev);
    if (!strcmp(a, "close")) ahub_close(h);
    else if (h->strip) {
        if (!strcmp(a, "strip")) pick_chip(h, ev->value);
        else if (!strcmp(a, "apply")) ahub_activate_chip(h);
        else if (!strcmp(a, "back")) ahub_strip_back(h);
        else return false;
    } else if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) pick_row(h, ev->item, ev->type == TUI_EV_ACTIVATE);
    else if (!strcmp(a, "scope")) pick_scope(h, ev->value);
    else if (!strcmp(a, "configure")) ahub_activate_row(h, h->row_index);
    else if (!strcmp(a, "toggle")) {
        if (agent) ahub_toggle(h, agent);
    } else if (!strcmp(a, "model")) {
        if (agent) ahub_open_property(h, h->rows.v[h->row_index], P_MODEL);
    } else if (!strcmp(a, "new")) ahub_begin_create(h);
    else if (!strcmp(a, "reload")) ahub_reload(h);
    else return false;
    return true;
}

tui_node_t *ahub_describe(tui_component_t *c) {
    hub_t *h = (hub_t *)c;
    if (!tui_native_rendering()) return NULL;
    /* fullscreenMenuView: a page for the card; of a picker it leaves the bare sheet (tui/native/screens.c) */
    tui_node_t *page = msg_node(NULL, "overlay", NULL, "omp.app.screen");
    tui_node_set_str(page, "size", "full");
    tui_node_set(page, "page", json_obj());
    tui_node_add(page, as_card(h) ? describe_card(h) : describe_picker(h));
    ov_handle(page, c, hub_event);
    return page;
}
