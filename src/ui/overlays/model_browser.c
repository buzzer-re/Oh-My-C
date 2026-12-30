/* model_browser.c - see model_browser.h */
#include "ui/overlays/model_browser.h"

#include "config/compaction_point.h"
#include "config/model_resolver.h"
#include "tui/mention.h"
#include "ui/modelrank.h"

#include <ctype.h>
#include <math.h>

void model_rows_drop_items(model_rows_t *r) {
    json_free(r->items);
    r->items = NULL;
}

static void drop_order(model_rows_t *r) {
    json_free(r->order);
    json_free(r->hits);
    r->order = r->hits = NULL;
}

void model_rows_free(model_rows_t *r) {
    model_rows_drop_items(r);
    drop_order(r);
    free(r->heads);
    r->heads = NULL;
}

/* ---------- a row ---------- */

static char *lowered(double n) { /* tokenCount */
    char *s = fmt_number(n, -1), *l = str_lower(s);
    free(s);
    return l;
}

/* the model comes with a plan: what its rate card says is the list price, struck through */
static bool plan_includes(const ai_model_t *m) { return str_eq(json_get_str(m->raw, "pricingStatus"), "included"); }

/* joinText: neighbouring runs of one style are one span */
static json_t *run(json_t *spans, const char *text, const char *style) {
    json_t *last = json_at(spans, json_len(spans) - 1);
    if (!json_len(spans) || !str_eq(json_get_str(last, "s"), style)) return msg_span(spans, text, style);
    json_set(last, "t", json_str_own(xasprintf("%s%s", json_get_str(last, "t"), text)));
    return spans;
}

/* listPrice: struck through while the plan includes the model (appended to `spans`; `strike` joins `style`, may be NULL) */
static json_t *list_price(json_t *spans, const ai_model_t *m, const char *text, const char *style) {
    char *struck = style ? xasprintf("%s strike", style) : xstrdup("strike");
    spans = run(spans, text, plan_includes(m) && text[0] == '$' ? struck : style);
    free(struck);
    return spans;
}

/* #displayName: rows of the switcher, and of a provider whose ids say little, show the model's name */
static const char *display_name(const ui_model_browser_t *b, const ui_model_item_t *it) {
    if (it->label) return NULL;
    return b->picker_names || json_get_bool(catalog_provider_info(it->model->provider), "useModelNamesInPicker", false) ? it->model->name : NULL;
}

static char *row_label(const ui_model_browser_t *b, const ui_model_item_t *it) { /* pickerLabel */
    const char *name = display_name(b, it);
    if (it->label || name) return xstrdup(it->label ? it->label : name);
    return xasprintf("%s/%s", catalog_provider_display_name(it->model->provider), it->model->id);
}

/* a limit the catalog states (a null one is unknown, whatever stands in for it) */
static int64_t limit(const ai_model_t *m, const char *field, int64_t value) {
    const json_t *v = json_get(m->raw, field);
    return v && v->type == JSON_NULL ? 0 : value;
}

static bool intelligence(const ai_model_t *m, char out[24]) {
    const json_t *v = json_get(m->raw, "int");
    if (!json_is_num(v) || !isfinite(v->u.num.d)) return false;
    snprintf(out, 24, "%.0f", floor(v->u.num.d + 0.5));
    return true;
}

static void badge(json_t *badges, const char *text, const char *tone, const char *title) {
    if (json_len(badges) == 3) return;
    json_t *o = json_obj();
    json_set_str(o, "text", text);
    json_set_str(o, "tone", tone);
    if (title) json_set_str(o, "title", title);
    json_push(badges, o);
}

static json_t *row_badges(const ui_model_browser_t *b, const ui_model_item_t *it) {
    json_t *badges = json_arr();
    const ai_model_t *m = it->model;
    if (ui_model_browser_over_context(b, it)) {
        char *window = lowered((double)m->context_window), *used = lowered((double)b->ctx_tokens);
        char *text = xasprintf("ctx>%s", window), *title = xasprintf("Context %s exceeds this model's limit; picking it compacts first", used);
        badge(badges, text, "warning", title);
        free(window), free(used), free(text), free(title);
    }
    if (json_get_bool(m->raw, "isNew", false)) badge(badges, "new", "accent", NULL);
    if (json_get_bool(m->raw, "isBeta", false)) badge(badges, "beta", "warning", NULL);
    if (ui_model_is_free(m)) badge(badges, "free", "success", NULL);
    return badges;
}

/* the visible roles the model holds */
static json_t *row_chips(const ui_model_browser_t *b, const ai_model_t *m) {
    json_t *chips = json_arr();
    for (size_t i = 0; i < b->nroles; i++) {
        const ui_role_assign_t *a = &b->roles[i];
        if (a->model != m || a->hidden) continue;
        json_t *chip = json_obj();
        char *dot = mention_thinking_dot(a->level);
        json_set_str(chip, "text", a->label);
        json_set_bool(chip, "on", !a->auto_selected);
        if (a->auto_selected) json_set_bool(chip, "auto", true);
        if (dot) json_set_str(chip, "dot", dot);
        json_push(chips, chip);
        free(dot);
    }
    return chips;
}

static void set_unless_empty(json_t *o, const char *key, json_t *list) {
    if (json_len(list)) json_set(o, key, list);
    else json_free(list);
}

static void row(json_t *items, const ui_model_browser_t *b, const ui_model_item_t *it) { /* #pickerItem */
    const ai_model_t *m = it->model;
    char *label = row_label(b, it), *detail = it->label ? xasprintf("%s/%s", m->provider, m->id) : NULL, score[24];
    json_t *o = sheet_item(items, it->selector, label, detail), *facts = json_obj();
    json_set(o, "mark", sheet_provider_mark(m->provider));
    json_set_bool(o, "mono", true);
    bool scored = intelligence(m, score);
    if (scored) json_set_str(facts, "int", score);
    char *speed = model_perf_cell(m, false), *unit = strstr(speed, "t/s"); /* `118t/s priority` -> `118 priority` */
    if (unit) memmove(unit, unit + 3, strlen(unit + 3) + 1);
    if (*speed) json_set_str(facts, "speed", speed);
    int64_t window = limit(m, "contextWindow", m->context_window);
    if (window > 0) json_set_int(facts, "ctx", window);
    char *price = ui_model_price(m, "\xc2\xb7");
    json_set(facts, "price", plan_includes(m) && price[0] == '$' ? list_price(NULL, m, price, NULL) : json_str(price));
    free(price);
    json_set(o, "facts", facts);
    set_unless_empty(o, "badges", row_badges(b, it));
    set_unless_empty(o, "chips", row_chips(b, m));
    bool named = !it->label && strcmp(label, it->selector) != 0;
    if (named || scored)
        json_set(o, "title", json_str_own(xasprintf("%s%s%s%s", named ? it->selector : "", named && scored ? " \xc2\xb7 " : "",
                                                    scored ? "Intelligence " : "", scored ? score : "")));
    free(label), free(detail), free(speed);
}

void model_rows_items(model_rows_t *r, const ui_model_browser_t *b, const ui_model_item_t *items, size_t n) {
    if (r->items) return;
    r->items = json_arr();
    for (size_t i = 0; i < n; i++) row(r->items, b, &items[i]);
}

json_t *model_columns(void) {
    json_t *cols = json_arr();
    sheet_column(cols, "int", "Int", "num", 4);
    sheet_column(cols, "speed", "t/s", "num", 3);
    sheet_column(cols, "ctx", "Ctx", "num", 1);
    sheet_column(cols, "price", "$/M", "price", 2);
    return cols;
}

/* ---------- order and hits ---------- */

static void head(json_t *order, const char *group, const char *label, size_t count) {
    json_t *g = json_obj();
    json_set_str(g, "group", group);
    json_set_str(g, "label", label);
    json_set_int(g, "count", (int64_t)count);
    json_push(order, g);
}

/* pickerOrder: the Recent block, then the rest by provider or under one head */
static json_t *order_of(const ui_model_browser_t *b, model_grouping_t by) {
    json_t *order = json_arr();
    size_t n = b->visible.n, split = 0;
    while (split < n && b->visible.v[split] != UI_MB_SEPARATOR) split++;
    size_t recent = split < n ? split : 0, rest = split < n ? split + 1 : 0;
    if (by.rest && recent) head(order, "recent", "Recent", recent);
    if (by.rest && !by.providers && recent && rest < n) {
        for (size_t i = 0; i < recent; i++) json_push_str(order, b->items.v[b->visible.v[i]].selector);
        head(order, "rest", by.rest, n - rest);
        recent = 0;
    }
    for (size_t i = 0; i < recent; i++) json_push_str(order, b->items.v[b->visible.v[i]].selector);
    for (size_t i = rest; i < n; i++) {
        const ui_model_item_t *it = &b->items.v[b->visible.v[i]];
        const char *before = i > rest ? b->items.v[b->visible.v[i - 1]].model->provider : NULL;
        if (by.rest && by.providers && !str_eq(before, it->model->provider)) {
            size_t end = i + 1;
            while (end < n && !strcmp(b->items.v[b->visible.v[end]].model->provider, it->model->provider)) end++;
            char *group = xasprintf("provider:%s:%zu", it->model->provider, i - rest);
            head(order, group, catalog_provider_display_name(it->model->provider), end - i);
            free(group);
        }
        json_push_str(order, it->selector);
    }
    return order;
}

/* #scopedHits: a `provider/model` query marks its parts where the label shows them */
static json_t *scoped_hits(const ui_model_browser_t *b, const ui_model_item_t *it, const char *provider, const char *model) {
    const char *name = display_name(b, it), *shown = catalog_provider_display_name(it->model->provider);
    if (name) return sheet_fuzzy_hits(name, model);
    json_t *hits = sheet_fuzzy_hits(shown, provider), *of_id = sheet_fuzzy_hits(it->model->id, model), *range;
    int64_t offset = pt_utf16_at(shown, strlen(shown)) + 1;
    json_arr_foreach(of_id, i, range) {
        json_t *moved = json_arr();
        json_push(moved, json_int(json_at(range, 0)->u.num.i + offset));
        json_push(moved, json_int(json_at(range, 1)->u.num.i + offset));
        if (!hits) hits = json_arr();
        json_push(hits, moved);
    }
    json_free(of_id);
    return hits;
}

static json_t *hits_of(const ui_model_browser_t *b) {
    char *query = str_trim(b->query ? b->query : ""), *key = NULL, *typed = NULL;
    const char *model = NULL;
    json_t *out = NULL;
    if (*query) {
        out = json_obj();
        key = ui_model_scoped_query(query, &model);
        if (key) typed = xstrndup(query, strcspn(query, "/"));
        for (size_t i = 0; i < b->visible.n; i++) {
            if (b->visible.v[i] == UI_MB_SEPARATOR) continue;
            const ui_model_item_t *it = &b->items.v[b->visible.v[i]];
            char *provider = key && !it->label ? ui_model_compact(it->model->provider) : NULL, *label = NULL;
            json_t *ranges = provider && str_starts(provider, key) ? scoped_hits(b, it, typed, model) : sheet_fuzzy_hits(label = row_label(b, it), query);
            if (ranges) json_set(out, it->selector, ranges);
            free(provider), free(label);
        }
    }
    free(query), free(key), free(typed);
    return out;
}

void model_rows_describe(tui_node_t *picker, model_rows_t *r, const ui_model_browser_t *b, model_grouping_t by, const char *current) {
    char *heads = xasprintf("%d%s", by.providers, by.rest ? by.rest : "\n");
    if (r->rev != b->rev || !r->order || !str_eq(heads, r->heads)) {
        drop_order(r);
        r->order = order_of(b, by);
        r->hits = hits_of(b);
        r->rev = b->rev;
        free(r->heads);
        r->heads = heads;
    } else free(heads);
    const ui_model_item_t *sel = ui_model_browser_selected(b);
    const char *query = b->query ? b->query : "";
    tui_node_set_str(picker, "query", query);
    tui_node_set_int(picker, "cursor", pt_utf16_at(query, b->caret));
    tui_node_set(picker, "columns", model_columns());
    tui_node_set(picker, "items", json_ref(r->items));
    tui_node_set(picker, "order", json_ref(r->order));
    if (r->hits) tui_node_set(picker, "hits", json_ref(r->hits));
    if (sel) tui_node_set_str(picker, "selected", sel->selector);
    if (current) {
        json_t *list = json_arr();
        json_push_str(list, current);
        tui_node_set(picker, "current", list);
    }
    tui_node_set_int(picker, "total", (int64_t)b->items.n);
}

/* ---------- the standalone browser ---------- */

static void model_item(tui_node_t *list, const ui_model_browser_t *b, const ui_model_item_t *it) {
    const ai_model_t *m = it->model;
    tui_node_t *n = msg_node(list, "item", it->selector, NULL);
    char *provider = b->show_provider ? xasprintf("%s/", catalog_provider_display_name(m->provider)) : NULL, *metrics = ui_model_metrics(m);
    json_t *label = provider ? msg_span(NULL, provider, "dim") : NULL;
    tui_node_set(n, "label", msg_span(label, m->id, NULL));
    tui_node_set(n, "value", msg_span(NULL, metrics, "dim"));
    free(provider), free(metrics);
}

static void model_detail(tui_node_t *parent, const ai_model_t *m) {
    static const struct {
        const char *flag, *text, *tone;
    } BADGES[] = {{"isNew", "new", "accent"}, {"isBeta", "beta", "warning"}, {"isRecommended", "recommended", "success"}};
    tui_node_t *head = msg_node(parent, "row", NULL, NULL);
    tui_node_set_str(head, "gap", "sm");
    tui_node_set_str(head, "align", "center");
    tui_node_set_bool(head, "wrap", true);
    msg_spans(head, NULL, NULL, msg_span(NULL, m->name, "strong"));
    for (size_t i = 0; i < ARRAY_LEN(BADGES); i++)
        if (json_get_bool(m->raw, BADGES[i].flag, false)) {
            tui_node_t *n = msg_node(head, "badge", NULL, NULL);
            tui_node_set_str(n, "text", BADGES[i].text);
            tui_node_set_str(n, "tone", BADGES[i].tone);
        }
    char *facts = ui_model_facts(m), *about = dock_status_text(json_get_str(m->raw, "description"));
    tui_node_set_str(msg_spans(parent, NULL, NULL, msg_span(NULL, facts, "muted")), "wrap", "word");
    if (*about) {
        tui_node_t *n = msg_spans(parent, NULL, NULL, msg_span(NULL, about, "dim"));
        tui_node_set_str(n, "wrap", "word");
        tui_node_set_int(n, "lines", 2);
    }
    free(facts), free(about);
}

void model_browser_tree(tui_node_t *parent, const ui_model_browser_t *b) {
    const char *query = b->query ? b->query : "";
    const ui_model_item_t *sel = ui_model_browser_selected(b);
    char *filter = str_trim(query);
    tui_node_t *col = msg_node(parent, "col", NULL, NULL), *row = msg_node(col, "row", NULL, NULL);
    tui_node_set_str(col, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    msg_spans(row, NULL, NULL, msg_span(NULL, tui_sym_in("unicode", "icon.search"), "accent"));
    tui_node_t *input = msg_node(row, "input", NULL, NULL);
    tui_node_set_int(input, "cursor", pt_utf16_at(query, b->caret));
    tui_node_set_str(input, "prompt", "> ");
    tui_node_set_bool(input, "sendable", false);
    tui_node_set_str(input, "text", query);

    tui_node_t *list = msg_node(col, "list", "list", "omp.model-browser.list");
    if (sel) tui_node_set_str(list, "selected", sel->selector);
    if (*filter) tui_node_set(list, "filter", msg_str(filter));
    tui_node_set_bool(list, "virtual", true);
    tui_node_set_int(list, "grow", 1);
    if (!b->visible.n) {
        char *note = str_trim(b->empty_text ? b->empty_text : "");
        const char *text = *note ? note : *filter ? "No matching models" : "No models available in this scope";
        tui_node_set(list, "empty", msg_span(NULL, text, "muted"));
        free(note);
    }
    for (size_t i = 0; i < b->visible.n; i++) {
        if (b->visible.v[i] == UI_MB_SEPARATOR) msg_node(list, "rule", "separator", NULL);
        else model_item(list, b, &b->items.v[b->visible.v[i]]);
    }
    tui_node_t *detail = msg_node(col, "col", "detail", "omp.model-browser.detail");
    tui_node_set_str(detail, "gap", "none");
    if (sel) model_detail(detail, sel->model);
    free(filter);
}

bool model_browser_event(ui_model_browser_t *b, const tui_event_t *ev, bool *picked) {
    *picked = false;
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) { /* a list highlights on the way: both pick */
        *picked = ev->item && ui_model_browser_select(b, ev->item);
        return true;
    }
    ui_input_t field = {0};
    ui_input_set(&field, b->query ? b->query : "");
    bool edited = ov_input_event(&field, ev, false);
    if (edited) ui_model_browser_edit_query(b, ui_input_value(&field), field.cur);
    ui_input_free(&field);
    return edited;
}

/* ---------- the preview ---------- */

static void fact(json_t *facts, const char *name, json_t *value) {
    json_t *f = json_obj();
    json_set(f, "k", msg_span(NULL, name, "muted"));
    json_set(f, "v", value);
    json_push(facts, f);
}

static void mono_fact(json_t *facts, const char *name, char *value) { /* takes `value` */
    if (value && *value) fact(facts, name, msg_span(NULL, value, "mono"));
    free(value);
}

static void add_badge(tui_node_t **row, tui_node_t *parent, const char *text, const char *tone) {
    if (!*row) {
        *row = msg_node(parent, "row", NULL, NULL);
        tui_node_set_str(*row, "gap", "xs");
        tui_node_set_bool(*row, "wrap", true);
    }
    tui_node_t *n = msg_node(*row, "badge", NULL, NULL);
    tui_node_set_str(n, "text", text);
    tui_node_set_str(n, "tone", tone);
}

/* previewPrice: `$3 in · $15 out · $0.3 cache per M`, or the pricing state in words */
static json_t *preview_price(const ai_model_t *m) {
    char *pair = ui_model_price(m, "/"), *slash = pair[0] == '$' ? strchr(pair, '/') : NULL;
    json_t *spans;
    if (slash) {
        char *in = xstrndup(pair, (size_t)(slash - pair)), *out = xasprintf("$%s", slash + 1), *leg = NULL;
        spans = list_price(run(list_price(NULL, m, in, "mono"), " in \xc2\xb7 ", "mono"), m, out, "mono");
        if (m->cost_cache_read > 0) {
            char *n = ui_model_cost_leg(m->cost_cache_read);
            leg = xasprintf("$%s", n);
            free(n);
            spans = list_price(run(spans, " out \xc2\xb7 ", "mono"), m, leg, "mono");
        }
        char *unit = xasprintf("%s per M%s", leg ? " cache" : " out", plan_includes(m) ? " (included)" : "");
        spans = run(spans, unit, "mono");
        free(in), free(out), free(leg), free(unit);
    } else {
        spans = msg_span(NULL, !strcmp(pair, "varies") ? "price varies" : !strcmp(pair, "unknown") ? "pricing unknown" : pair, "mono");
    }
    free(pair);
    return spans;
}

/* measured output speed, first token and samples, else the catalog's speed */
static char *preview_speed(const ai_model_t *m) {
    char *key = xasprintf("%s/%s", m->provider, m->id), *cell = model_perf_cell(m, false), *unit = strstr(cell, "t/s"), *r;
    double tps, ttft = -1, samples = 0;
    bool measured = model_perf_get(key, &tps, &ttft, &samples);
    free(key);
    if (!unit) return cell;
    sb_t b = SB_INIT;
    sb_appendf(&b, "%.*s %s", (int)(unit - cell), cell, unit);
    if (measured && ttft >= 0) sb_appendf(&b, ttft >= 10000 ? " \xc2\xb7 %.0f s TTFT" : " \xc2\xb7 %.1f s TTFT", ttft / 1000);
    if (measured && samples > 0) sb_appendf(&b, " \xc2\xb7 %.0f %s", samples, samples == 1 ? "sample" : "samples");
    if (cell[0] == '~') sb_append(&b, " (catalog)");
    r = sb_detach(&b);
    free(cell);
    return r;
}

static void compaction_fact(json_t *facts, const ai_model_t *m) {
    char *basis, *source;
    int64_t tokens = cp_describe(m, &basis, &source);
    char *at = tokens > 0 ? msg_grouped(tokens) : xstrdup("off");
    char *value = basis ? xasprintf("%s \xc2\xb7 %s", at, basis) : xstrdup(at), *by = xasprintf(" \xc2\xb7 %s", source);
    fact(facts, "Compacts at", msg_span(msg_span(NULL, value, "mono"), by, "dim"));
    free(basis), free(source), free(at), free(value), free(by);
}

/* every role the model can fill, on where it holds one */
static void role_badges(tui_node_t *parent, const ui_model_browser_t *b, const ai_model_t *m) {
    strvec_t known = mr_known_roles();
    tui_node_t *badges = NULL;
    for (size_t i = 0; i < known.n; i++) {
        const char *role = known.v[i];
        bool hidden;
        char *tag = ui_model_role_tag(role, &hidden);
        const ui_role_assign_t *a = NULL;
        for (size_t k = 0; k < b->nroles && !a; k++)
            if (!strcmp(b->roles[k].role, role) && b->roles[k].model == m) a = &b->roles[k];
        if (!hidden && mr_role_accepts(role, m)) {
            char *text = str_lower(tag), *name = ui_model_role_name(role), *title;
            const char *level = a && a->level && strcmp(a->level, "inherit") ? ui_thinking_label(a->level) : NULL;
            if (!a) title = xasprintf("%s: not assigned", name);
            else title = xasprintf("%s%s%s%s", name, a->auto_selected ? " (auto-selected)" : "", level ? " \xc2\xb7 thinking " : "", level ? level : "");
            if (!badges) {
                tui_node_t *section = msg_node(parent, "section", NULL, NULL);
                tui_node_set_str(section, "head", "Roles");
                badges = msg_node(section, "row", NULL, NULL);
                tui_node_set_str(badges, "gap", "xs");
                tui_node_set_bool(badges, "wrap", true);
            }
            tui_node_t *n = msg_node(badges, "badge", NULL, NULL);
            tui_node_set(n, "text", msg_str(text));
            if (a) tui_node_set_str(n, "tone", a->auto_selected ? "muted" : "accent");
            tui_node_set(n, "title", msg_str(title));
            free(text), free(name), free(title);
        }
        free(tag);
    }
    strvec_free(&known);
}

void model_preview(tui_node_t *parent, const ui_model_browser_t *b, const ui_model_item_t *it, const char *current) {
    const ai_model_t *m = it->model;
    msg_text(parent, NULL, "omp.picker.title", m->name);
    tui_node_t *id = msg_spans(parent, NULL, NULL, msg_span(NULL, it->selector, "mono")), *badges = NULL;
    msg_click(id, "copy"); /* Tern's own */
    tui_node_set_str(id, "title", "Copy model id");
    tui_node_set_str(id, "truncate", "middle");
    if (str_eq(it->selector, current)) add_badge(&badges, parent, "current", "success");
    if (json_get_bool(m->raw, "isNew", false)) add_badge(&badges, parent, "new", "accent");
    if (json_get_bool(m->raw, "isBeta", false)) add_badge(&badges, parent, "beta", "warning");
    if (json_get_bool(m->raw, "isRecommended", false)) add_badge(&badges, parent, "recommended", "success");
    if (m->reasoning) add_badge(&badges, parent, "reasoning", NULL);
    if (m->input_image) add_badge(&badges, parent, "vision", NULL);

    json_t *facts = json_arr();
    char score[24];
    int64_t context = limit(m, "contextWindow", m->context_window), output = limit(m, "maxTokens", m->max_tokens);
    mono_fact(facts, "Context", context > 0 ? msg_grouped(context) : NULL);
    compaction_fact(facts, m);
    mono_fact(facts, "Max output", output > 0 ? msg_grouped(output) : NULL);
    fact(facts, "Price", preview_price(m));
    mono_fact(facts, "Speed", preview_speed(m));
    mono_fact(facts, "Intelligence", intelligence(m, score) ? xstrdup(score) : NULL);
    mono_fact(facts, "Input", xstrdup(m->input_image ? "text \xc2\xb7 image" : "text"));
    mono_fact(facts, "Reasoning", xstrdup(m->reasoning ? "yes" : "no"));
    tui_node_set(msg_node(parent, "kv", NULL, NULL), "items", facts);

    if (ui_model_browser_over_context(b, it)) {
        char *used = lowered((double)b->ctx_tokens), *window = lowered((double)m->context_window);
        char *text = xasprintf("Context %s exceeds the %s limit \xc2\xb7 compacts with the current model, then switches", used, window);
        tui_node_set_str(msg_spans(parent, NULL, NULL, msg_span(NULL, text, "warning")), "wrap", "word");
        free(used), free(window), free(text);
    }
    role_badges(parent, b, m);
    char *about = str_trim(json_get_str(m->raw, "description") ? json_get_str(m->raw, "description") : "");
    if (*about) msg_md(parent, NULL, about);
    free(about);
}
