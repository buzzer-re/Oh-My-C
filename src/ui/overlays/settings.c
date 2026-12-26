/* settings.c - the settings window of a Tern terminal: a `prefs` node, one page per settings tab (port of omp coding-agent/src/ui/
 * overlays/settings/settings.tsx). Values, search and editors are in ui/settings.c, which also draws the page in cells.
 *
 * Tern draws the page and reports what the user did as events. Keys come here first: typing into the search, a draft or a menu's
 * filter, Tab between section headings and the limits editor are the program's; what is left goes to the `prefs` widget
 * (tui/term/w_prefs.c), which sends the events Tern sends. */
#include "ui/overlays/settings.h"

#include "config/settings.h"
#include "ui/status/status.h"

#include <ctype.h>
#include <math.h>

/* SETTINGS_PAGES (settings/pages.ts): the sentence under each page's title */
static const char *const LEADS[][2] = {
    {"appearance", "Theme, composer, status line and how the transcript renders."},
    {"model", "Thinking, sampling, the system prompt, retries and the helper models."},
    {"interaction", "Input, approvals, notifications, speech and what happens at startup."},
    {"context", "What the model sees, and when and how the conversation compacts."},
    {"memory", "What omc remembers across sessions and where it keeps it."},
    {"files", "How files are read, summarized and edited, and the language servers."},
    {"shell", "The bash tool and the eval runtimes."},
    {"tools", "Which tools the model has, their limits and the external integrations."},
    {"tasks", "Modes, subagents, isolation and custom commands."},
    {"providers", "Services, provider protocols, timeouts and privacy."},
};

/* settings whose menus preview the highlighted choice */
static const char *const PREVIEWED[] = {"theme.dark", "theme.light", "statusLine.preset", "statusLine.separator",
                                        "statusLine.contextLine", "snapcompact.shape", "composer.shape"};

/* descriptions that name keys: Tern's are its keycaps, where the dumped text has words; two have none in the dump */
static const struct {
    const char *path, *word, *key;
} KEYED[] = {
    {"tui.screen", "\xe2\x87\xa7", "shift"}, {"tui.mouse", "\xe2\x87\xa7", "shift"}, {"tui.codexResetFireworks", "Esc", "escape"},
    {"tui.vimMode", "Esc", "escape"}, {"doubleEscapeAction", "Esc", "escape"}, {"input.confirmInterrupt", "Esc", "escape"},
    {"composer.recallClearedDrafts", "Ctrl+C", "ctrl+c"}, {"composer.recallClearedDrafts", "Up", "up"},
    {"composer.recallClearedDrafts", "Down", "down"}, {"input.confirmExit", "Ctrl+D", "ctrl+d"}, {"input.confirmClear", "Ctrl+C", "ctrl+c"},
    {"spelling.autocomplete", "Tab", "tab"}, {"spelling.autocomplete", "Right", "right"}, {"composer.predictionAlternatives", "Tab", "tab"},
    {"composer.predictions", "Tab", "tab"}, {"composer.predictions", "Right", "right"}, {"retry.waitForUsageReset", "Esc", "escape"},
};
static const char PREDICTIONS[] =
    "After a completed turn, ask the active model to predict your next message and show it as ghost text in the empty composer; Tab or Right "
    "inserts it without sending. Extra usage: every completed turn sends one more billed request over the whole conversation (counted in /stats)";
static const char WAIT_FOR_RESET[] =
    "Usage-limit waits within retry.maxDelayMs are already allowed. Enable this to also wait past that cap when the provider reports a reset "
    "time, such as a 5-hour or weekly quota window. Waits are abortable (Esc) but also hold subagents, so leave off for unattended runs.";

char *sv_description(const sv_def_t *d) {
    const char *s = d->description;
    if (!tui_native_rendering()) return xstrdup(s ? s : "");
    if (!s || !*s) s = !strcmp(d->path, "composer.predictions") ? PREDICTIONS : !strcmp(d->path, "retry.waitForUsageReset") ? WAIT_FOR_RESET : "";
    char *out = xstrdup(s);
    for (size_t i = 0; i < ARRAY_LEN(KEYED); i++) {
        char *at = strcmp(d->path, KEYED[i].path) ? NULL : strstr(out, KEYED[i].word);
        if (!at) continue;
        char *key = tui_key_hint(KEYED[i].key), *next = xasprintf("%.*s%s%s", (int)(at - out), out, key, at + strlen(KEYED[i].word));
        free(key), free(out);
        out = next;
    }
    return out;
}

/* ---------- what a row shows ---------- */

/* prefsLine: no styles, one line, trimmed; NULL for no text */
static json_t *line(const char *s) {
    json_t *plain = msg_str(s ? s : "");
    sb_t b = SB_INIT;
    for (const char *p = json_sv(plain); *p; p++) {
        if (!isspace((unsigned char)*p)) sb_putc(&b, *p);
        else if (b.len && b.s[b.len - 1] != ' ') sb_putc(&b, ' ');
    }
    if (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
    json_free(plain);
    json_t *out = b.len ? json_str(b.s) : NULL;
    sb_free(&b);
    return out;
}

static char *slug(const char *s) {
    sb_t b = SB_INIT;
    for (; *s; s++) {
        if (isalnum((unsigned char)*s)) sb_putc(&b, (char)tolower((unsigned char)*s));
        else if (b.len && b.s[b.len - 1] != '-') sb_putc(&b, '-');
    }
    if (b.len && b.s[b.len - 1] == '-') b.s[--b.len] = 0;
    return sb_detach(&b);
}

/* numericOption: `default` is stored as -1 */
static bool numeric(const char *value, double *out) {
    char *end;
    *out = !strcmp(value, "default") ? -1 : strtod(value, &end);
    return !strcmp(value, "default") || (*value && !isspace((unsigned char)*value) && !*end && isfinite(*out));
}

/* numberSteps: a number setting whose choices are all numbers */
static bool is_steps(const sv_def_t *d) {
    double n;
    if (!str_eq(d->schema, "number") || strcmp(d->type, "submenu") || d->nopt < 2) return false;
    for (size_t i = 0; i < d->nopt; i++)
        if (!numeric(d->opts[i].value, &n)) return false;
    return true;
}

static json_t *option(const sv_opt_t *o) {
    json_t *x = json_obj();
    json_set_str(x, "value", o->value);
    json_set(x, "label", msg_str(o->label));
    if (o->description) json_set(x, "detail", msg_str(o->description));
    return x;
}

/* a menu's choices; the open one's are narrowed by its filter, best match first */
static json_t *menu_options(sv_view_t *v, const sv_def_t *d, bool *details, bool *mono) {
    json_t *out = json_arr();
    sv_opts_t opts;
    sv_options(v, d, &opts);
    *details = false, *mono = true;
    for (size_t i = 0; i < opts.n; i++) {
        *details = *details || opts.v[i].description;
        *mono = *mono && !strcmp(opts.v[i].value, opts.v[i].label);
    }
    if (v->sub == SUB_SELECT && v->sub_def == d && v->mfilter.in.v.len) {
        for (size_t i = 0; i < v->sel->visible.n; i++) json_push(out, option(&opts.v[v->sel->visible.v[i]]));
    } else {
        for (size_t i = 0; i < opts.n; i++) json_push(out, option(&opts.v[i]));
    }
    sv_options_free(&opts);
    return out;
}

static bool ends_with_any(const char *path) { /* MONO_TEXT_SETTING: paths, ids and commands */
    static const char *const TAILS[] = {"path", "dir", "url", "endpoint", "host", "command", "model", "id"};
    size_t n = strlen(path);
    for (size_t i = 0; i < ARRAY_LEN(TAILS); i++)
        if (n >= strlen(TAILS[i]) && !strcasecmp(path + n - strlen(TAILS[i]), TAILS[i])) return true;
    return false;
}

static json_t *control(sv_view_t *v, const sv_item_t *it) {
    const sv_def_t *d = it->def;
    const json_t *value = sv_value(d);
    json_t *c = json_obj();
    bool details, mono;
    if (!strcmp(d->type, "boolean")) {
        json_set_str(c, "k", "switch");
        json_set_bool(c, "on", json_is_bool(value) && value->u.b);
    } else if (is_steps(d)) {
        json_t *labels = json_obj();
        for (size_t i = 0; i < d->nopt; i++) {
            double n;
            char key[40];
            numeric(d->opts[i].value, &n);
            snprintf(key, sizeof key, "%.15g", n);
            json_set(labels, key, msg_str(d->opts[i].label));
        }
        json_set_str(c, "k", "number");
        json_set_num(c, "value", json_is_num(value) ? value->u.num.d : -1);
        json_set(c, "labels", labels);
    } else if (!strcmp(d->type, "enum") || !strcmp(d->type, "submenu")) {
        json_set_str(c, "k", "choice");
        json_set_str(c, "value", it->value);
        json_set(c, "options", menu_options(v, d, &details, &mono));
        if (!strcmp(d->type, "submenu")) {
            for (size_t i = 0; i < ARRAY_LEN(PREVIEWED); i++) details = details || !strcmp(d->path, PREVIEWED[i]);
            json_set_str(c, "style", details ? "menu" : "auto");
            json_set_bool(c, "mono", mono);
        }
    } else if (!strcmp(d->type, "text")) {
        json_set_str(c, "k", "text");
        json_set_str(c, "value", it->value);
        if (d->secret) json_set_bool(c, "secret", true);
        else if (ends_with_any(d->path)) json_set_bool(c, "mono", true);
    } else if (!strcmp(d->type, "providerLimits")) {
        json_set_str(c, "k", "action");
        json_set_str(c, "label", "Edit\xe2\x80\xa6");
        json_set_str(c, "act", "edit");
    } else {
        json_t *values = json_arr(), *options = json_arr(), *e;
        json_arr_foreach(json_is_arr(value) ? value : NULL, i, e)
            for (size_t k = 0; k < d->nopt; k++)
                if (str_eq(json_sv(e), d->opts[k].value) && sv_choice_offered(d, json_sv(e))) json_push(values, json_clone(e));
        for (size_t k = 0; k < d->nopt; k++)
            if (sv_choice_offered(d, d->opts[k].value)) json_push(options, option(&d->opts[k]));
        json_set_str(c, "k", "multi");
        json_set(c, "values", values);
        json_set(c, "options", options);
        if (d->ordered) json_set_bool(c, "ordered", true);
    }
    return c;
}

/* isChanged: omp compares what is not a list by identity, so a map counts as changed. An open editor's row stays as it was: a menu only
 * previews, and what a multi-select applied counts once it closes. */
static bool changed(const sv_view_t *v, const sv_def_t *d) {
    if (v->sub && v->sub_def == d) return v->was_changed;
    return sv_changed(d);
}

bool sv_changed(const sv_def_t *d) {
    const json_t *v = sv_value(d);
    if (!v || !d->def) return v || d->def;
    return json_is_obj(v) || !json_equal(v, d->def);
}

/* the default as the reset button names it */
static json_t *default_label(sv_view_t *v, const sv_def_t *d) {
    if (d->secret) return NULL;
    if (!strcmp(d->type, "boolean")) return json_str(json_truthy(d->def) ? "On" : "Off");
    char *raw = sv_shown(d, d->def);
    json_t *out = NULL;
    if (!strcmp(d->type, "submenu")) {
        sv_opts_t opts;
        sv_options(v, d, &opts);
        for (size_t i = 0; i < opts.n && !out; i++)
            if (!strcmp(opts.v[i].value, raw)) out = line(opts.v[i].label);
        sv_options_free(&opts);
    }
    if (!out) out = line(raw);
    free(raw);
    return out;
}

static json_t *row(sv_view_t *v, const sv_item_t *it) {
    const sv_def_t *d = it->def;
    char *about = sv_description(d);
    json_t *r = json_obj(), *hint = line(about), *warning = line(d->warning), *fallback;
    free(about);
    json_set_str(r, "id", d->path);
    json_set(r, "label", line(d->label));
    if (hint) json_set(r, "hint", hint);
    if (warning) json_set(r, "warning", warning);
    if (changed(v, d)) {
        json_set_bool(r, "changed", true);
        if ((fallback = default_label(v, d))) json_set(r, "defaultLabel", fallback);
    }
    json_set(r, "control", control(v, it));
    return r;
}

/* ---------- the page ---------- */

static json_t *pages(const sv_view_t *v) {
    json_t *out = json_arr();
    const sv_def_t **defs = xcalloc(sv_ndefs + 1, sizeof *defs);
    for (size_t t = 0; t < sv_ntabs; t++) {
        int count = 0;
        size_t n = sv_tab_defs((int)t, defs);
        for (size_t i = 0; i < n; i++) count += sv_offered(defs[i]) && changed(v, defs[i]);
        json_t *p = json_obj();
        json_set_str(p, "id", sv_tabs[t].id);
        json_set_str(p, "label", sv_tabs[t].label);
        json_set_str(p, "icon", sv_tabs[t].id);
        if (count) json_set_int(p, "changed", count);
        json_push(out, p);
    }
    free(defs);
    return out;
}

/* the list's rows by group; those of a search by page and group */
static json_t *sections(sv_view_t *v) {
    json_t *out = json_arr();
    for (size_t i = 0; i < v->list.items.n; i++) {
        const sv_item_t *it = &v->list.items.v[i];
        if (it->heading) continue;
        const char *group = it->def->group ? it->def->group : "General", *page = sv_tabs[it->def->tab].id;
        char *name = slug(group), *id = v->searching ? xasprintf("%s/%s", page, name) : xstrdup(name);
        json_t *section = NULL, *x;
        json_arr_foreach(out, k, x) if (str_eq(json_get_str(x, "id"), id)) section = x;
        if (!section) {
            section = json_obj();
            json_set_str(section, "id", id);
            json_set_str(section, "title", group);
            if (v->searching) json_set_str(section, "page", page);
            json_set(section, "rows", json_arr());
            json_push(out, section);
        }
        json_push(json_get(section, "rows"), row(v, it));
        free(name), free(id);
    }
    return out;
}

static char *focus(const sv_view_t *v) {
    const sv_item_t *it = sv_selected(&v->list);
    if (!v->list.section_focus) return it ? xstrdup(it->id) : NULL;
    sv_section_t *s = xcalloc(v->list.items.n + 1, sizeof *s);
    size_t n = sv_sections(&v->list, s);
    const char *name = n ? s[sv_active_section(&v->list, s, n)].name : "";
    char *out = *name ? slug(name) : NULL;
    free(s);
    return out;
}

static json_t *editing(const sv_view_t *v) {
    if (v->sub == SUB_NONE || v->sub == SUB_LIMITS) return NULL;
    json_t *e = json_obj();
    json_set_str(e, "row", v->sub_def->path);
    if (v->sub != SUB_TEXT) json_set_str(e, "option", v->option ? v->option : "");
    if (v->sub == SUB_TEXT || (v->sub == SUB_SELECT && v->mfilter.in.v.len)) {
        const ui_input_t *in = v->sub == SUB_TEXT ? &v->input.in : &v->mfilter.in;
        tui_node_t *field = ov_input(NULL, NULL, in, NULL, v->sub == SUB_TEXT && v->input.mask);
        json_set(e, "draft", json_clone(json_get(tui_node_props(field), "text")));
        json_set(e, "cursor", json_clone(json_get(tui_node_props(field), "cursor")));
        tui_node_unref(field);
    }
    return e;
}

/* what the `prefs` widget reads besides the props (never sent) */
static json_t *term(const sv_view_t *v) {
    json_t *t = json_obj(), *order = json_arr();
    const sv_item_t *it = sv_selected(&v->list);
    if (it) json_set_str(t, "selected", it->id);
    if (v->list.section_focus) json_set_bool(t, "sectionFocus", true);
    for (size_t i = 0; v->searching && i < v->list.items.n; i++)
        if (!v->list.items.v[i].heading) json_push_str(order, v->list.items.v[i].id);
    json_set(t, "order", order);
    return t;
}

static bool shows_status(const sv_view_t *v) { return v->tab == 0 && !v->searching; }

static bool window_event(tui_node_t *n, const tui_event_t *ev, void *ud);

static tui_node_t *settings_describe(tui_component_t *c) {
    sv_view_t *v = (sv_view_t *)c;
    if (!tui_native_rendering()) return NULL;
    v->described = v->rev;
    tui_node_t *root = msg_node(NULL, "prefs", NULL, NULL);
    ov_handle_first(root, c, window_event);
    const sv_tab_t *tab = &sv_tabs[v->searching ? v->pre_search_tab : v->tab];
    tui_node_set_str(root, "title", UI_APP_NAME " settings");
    tui_node_set(root, "pages", pages(v));
    tui_node_set_str(root, "page", tab->id);
    for (size_t i = 0; !v->searching && i < ARRAY_LEN(LEADS); i++)
        if (str_eq(tab->id, LEADS[i][0])) tui_node_set_str(root, "lead", LEADS[i][1]);
    if (v->searching) tui_node_set_str(root, "query", sb_cstr(&v->search.in.v));
    tui_node_set(root, "sections", sections(v));
    char *at = focus(v);
    tui_node_set_str(root, "focus", at);
    free(at);
    tui_node_set(root, "editing", editing(v));
    tui_node_set(root, "term", term(v));
    if (v->sub == SUB_LIMITS) limits_editor_describe(v->limits, msg_node(root, "col", NULL, "omp.prefs.editor"));
    if (shows_status(v)) tui_node_add(msg_node(root, "col", "status-preview", "omp.prefs.preview.status"), status_bar_preview(v->u));
    if (v->sub == SUB_NONE) tui_node_set_str(ov_input(root, "search", &v->search.in, "Search settings", false), "role", "omp.prefs.search");
    return root;
}

static void print(const tui_node_t *n, sb_t *out) {
    char *props = json_dump(tui_node_props(n), 0);
    sb_append(out, props);
    free(props);
    for (size_t i = 0; i < tui_node_count(n); i++) print(tui_node_at(n, i), out);
}

/* The page is described again when the window changed, or the status line in its preview: it stands beside a running session. */
static uint64_t settings_version(tui_component_t *c, int width) {
    UNUSED(width);
    sv_view_t *v = (sv_view_t *)c;
    if (!tui_native_rendering()) return 0;
    if (shows_status(v)) {
        tui_node_t *bar = status_bar_preview(v->u);
        sb_t now = SB_INIT;
        print(bar, &now);
        tui_node_unref(bar);
        if (!str_eq(v->preview, sb_cstr(&now))) {
            free(v->preview);
            v->preview = xstrdup(sb_cstr(&now));
            v->rev++;
        }
        sb_free(&now);
    }
    return v->rev;
}

void settings_native(sv_view_t *v) {
    v->base.describe = settings_describe;
    v->base.version = settings_version;
    v->rev = 1;
}

/* ---------- what the user did ---------- */

static void set_option(sv_view_t *v, const char *value) {
    char *own = value ? xstrdup(value) : NULL;
    free(v->option);
    v->option = own;
}

static const sv_item_t *find(const sv_view_t *v, const char *id) {
    for (size_t i = 0; i < v->list.items.n; i++)
        if (!v->list.items.v[i].heading && str_eq(v->list.items.v[i].id, id)) return &v->list.items.v[i];
    return NULL;
}

static void select_row(sv_view_t *v, const char *id) {
    const sv_item_t *it = find(v, id);
    if (!it) return;
    v->list.sel = (size_t)(it - v->list.items.v);
    v->list.section_focus = false;
}

/* Esc on the open editor: a menu undoes its preview, a multi-select keeps what it applied */
static void cancel_editor(sv_view_t *v) {
    if (v->sub == SUB_SELECT) sv_sel_cancel(v->sel, v);
    else if (v->sub) sv_close_editor(v);
    sv_refresh(v);
}

/* what a value change takes effect on, and the rows it moves; `path` is the definition's */
static void applied(sv_view_t *v, const char *path) {
    sv_applied(v, path);
    sv_refresh(v);
}

/* opens a row's editor (a plain enum opens its choices as a menu, a switch has none) */
static void activate(sv_view_t *v, const char *id) {
    const sv_item_t *it = find(v, id);
    if (!it) return;
    select_row(v, id);
    if (!strcmp(it->def->type, "boolean")) return;
    v->was_changed = sv_changed(it->def);
    if (!strcmp(it->def->type, "providerLimits")) {
        v->sub = SUB_LIMITS;
        v->sub_def = it->def;
        v->limits = limits_editor_new(v->u->app);
        return;
    }
    sv_open(v, it);
    set_option(v, v->sub == SUB_MULTI ? (it->def->nopt ? it->def->opts[0].value : "") : it->value);
}

static void apply_cycle(sv_view_t *v, const sv_def_t *d, const char *value) {
    settings_set_global(d->path, strcmp(d->type, "boolean") ? json_str(value) : json_bool(!strcmp(value, "true")));
    applied(v, d->path);
}

/* Enter on a row by a key of the program: a switch or plain enum takes its next value, any other opens */
static void enter(sv_view_t *v) {
    const sv_item_t *it = sv_selected(&v->list);
    if (!it) return;
    const sv_def_t *d = it->def;
    if (!strcmp(d->type, "boolean")) {
        apply_cycle(v, d, strcmp(it->value, "true") ? "true" : "false");
    } else if (!strcmp(d->type, "enum")) {
        size_t n = json_len(d->values), at = 0;
        for (size_t i = 0; i < n; i++)
            if (str_eq(json_sv(json_at(d->values, i)), it->value)) at = i + 1;
        if (n) apply_cycle(v, d, json_sv(json_at(d->values, at % n)));
    } else {
        activate(v, it->id);
    }
}

/* stores the draft and closes, or stays open with one the setting does not take */
static void submit_text(sv_view_t *v) {
    const sv_def_t *d = v->sub_def;
    const char *value = sb_cstr(&v->input.in.v);
    char *err = NULL;
    if (!*value) settings_unset_global(d->path);
    else if (!sv_store(d, value, &err)) {
        free(v->sub_error);
        v->sub_error = err;
        return;
    }
    sv_close_editor(v);
    applied(v, d->path);
}

static bool in_values(const json_t *values, const char *value) {
    json_t *e;
    json_arr_foreach(values, i, e) if (str_eq(json_sv(e), value)) return true;
    return false;
}

/* editedValues: a configured choice the list does not show stays, at its place */
static void apply_multi(sv_view_t *v, const sv_def_t *d, const json_t *values) {
    json_t *next = json_arr(), *e;
    json_arr_foreach(values, i, e)
        for (size_t k = 0; k < d->nopt; k++)
            if (str_eq(json_sv(e), d->opts[k].value) && sv_choice_offered(d, json_sv(e)) && !in_values(next, json_sv(e)))
                json_push(next, json_clone(e));
    json_arr_foreach(sv_value(d), i, e) {
        if (!json_is_str(e) || sv_choice_offered(d, json_sv(e)) || in_values(next, json_sv(e))) continue;
        json_t *with = json_arr(), *x;
        json_arr_foreach(next, k, x) {
            if (k == i) json_push(with, json_clone(e));
            json_push(with, json_clone(x));
        }
        if (json_len(with) == json_len(next)) json_push(with, json_clone(e));
        json_free(next);
        next = with;
    }
    if (v->sub == SUB_MULTI && v->sub_def == d) {
        sv_multi_apply(v, next);
        sv_applied(v, d->path);
    } else {
        settings_set_global(d->path, next);
        applied(v, d->path);
    }
}

/* the menu's option that stands for the number `n` */
static const char *step_value(const sv_def_t *d, double n) {
    double x;
    for (size_t i = 0; i < d->nopt; i++)
        if (numeric(d->opts[i].value, &x) && x == n) return d->opts[i].value;
    return NULL;
}

static void highlight(sv_view_t *v, const char *value) {
    if (v->sub == SUB_SELECT && is_steps(v->sub_def)) {
        const char *step = step_value(v->sub_def, strtod(value, NULL));
        if (step) value = step;
    }
    set_option(v, value);
    if (v->sub == SUB_SELECT && tui_select_list_select_value(v->sel, value)) sv_sel_preview(v->sel, tui_select_list_selected(v->sel), v);
    for (size_t i = 0; v->sub == SUB_MULTI && i < v->sub_def->nopt; i++)
        if (!strcmp(v->sub_def->opts[i].value, value)) v->multi_cursor = i;
}

/* a value change on a row (a click, one of Tern's controls, a key of the widget); null resets to the default */
static void apply_change(sv_view_t *v, const char *id, const json_t *value) {
    const sv_def_t *d = sv_def(id);
    const sv_item_t *it = find(v, id);
    const char *text = json_is_str(value) ? json_sv(value) : NULL;
    if (!d) return;
    if (!value || json_is_null(value)) {
        if (v->sub) cancel_editor(v);
        settings_unset_global(d->path);
        applied(v, d->path);
    } else if (!strcmp(d->type, "boolean")) {
        if (!json_is_bool(value) || !it) return;
        select_row(v, id);
        apply_cycle(v, d, value->u.b ? "true" : "false");
    } else if (!strcmp(d->type, "enum")) {
        if (!text || !it || !in_values(d->values, text)) return;
        char *own = xstrdup(text);
        if (v->sub && v->sub_def == d) cancel_editor(v);
        select_row(v, id);
        apply_cycle(v, d, own);
        free(own);
    } else if (!strcmp(d->type, "submenu")) {
        const char *choice = json_is_num(value) ? step_value(d, value->u.num.d) : text;
        if (!choice || (v->sub && v->sub_def != d)) return;
        char *own = xstrdup(choice);
        if (!v->sub) activate(v, id);
        for (size_t i = 0; v->sub == SUB_SELECT && i < v->sub_nopt; i++) {
            if (strcmp(v->sub_opts[i].value, own)) continue;
            sv_pick(v, own);
            break;
        }
        free(own);
    } else if (!strcmp(d->type, "text")) {
        if (!text || (v->sub && v->sub_def != d)) return;
        char *own = xstrdup(text);
        if (!v->sub) activate(v, id);
        if (v->sub == SUB_TEXT) {
            sv_input_set(&v->input, own);
            submit_text(v);
        }
        free(own);
    } else if (!strcmp(d->type, "multiselect") && json_is_arr(value)) {
        apply_multi(v, d, value);
    }
}

static void show_page(sv_view_t *v, const char *id) {
    if (v->searching) sv_end_search(v, false);
    for (size_t t = 0; t < sv_ntabs; t++)
        if (str_eq(sv_tabs[t].id, id) && (int)t != v->tab) {
            sv_close_editor(v);
            sv_switch_tab(v, (int)t);
            return;
        }
}

static void step_tab(sv_view_t *v, int by) { show_page(v, sv_tabs[((size_t)v->tab + sv_ntabs + (size_t)(by < 0 ? sv_ntabs - 1 : 1)) % sv_ntabs].id); }

/* Tab while searching: the first result of the next page that has any */
static void step_results(sv_view_t *v, int by) {
    size_t firsts[SV_TABS], n = 0, at = 0;
    const sv_item_t *now = sv_selected(&v->list);
    for (size_t i = 0; i < v->list.items.n && n < SV_TABS; i++) {
        const sv_item_t *it = &v->list.items.v[i];
        if (it->heading || (n && v->list.items.v[firsts[n - 1]].def->tab == it->def->tab)) continue;
        if (now && now->def->tab == it->def->tab) at = n;
        firsts[n++] = i;
    }
    if (n) v->list.sel = firsts[(at + n + (size_t)(by < 0 ? n - 1 : 1)) % n];
}

static void set_query(sv_view_t *v) {
    if (v->search.in.v.len) sv_search(v);
    else sv_end_search(v, false);
}

/* ---------- keys ---------- */

static void on_paste(sv_view_t *v, const tui_key_t *k) {
    sb_t text = SB_INIT;
    for (size_t i = 0; k->text && i < k->text_len; i++)
        if (k->text[i] != '\r' && k->text[i] != '\n') sb_putc(&text, k->text[i]);
    tui_key_t one = *k;
    one.text = text.s, one.text_len = text.len;
    if (!text.len) {
    } else if (v->sub == SUB_TEXT) {
        ui_input_key(&v->input.in, &one);
    } else if (v->sub == SUB_LIMITS) {
        limits_editor_key(v->limits, &one);
    } else if (!v->sub && v->searching) {
        ui_input_key(&v->search.in, &one);
        set_query(v);
    } else if (!v->sub) {
        sv_start_search(v, one.text);
    }
    sb_free(&text);
}

static bool limits_result(sv_view_t *v, limits_result_t r) {
    if (r == LIMITS_CLOSE) cancel_editor(v);
    if (r == LIMITS_APPLIED) {
        const char *path = v->sub_def->path;
        sv_close_editor(v);
        applied(v, path);
    }
    return r != LIMITS_IGNORED;
}

/* typed text and line edits filter an open choice menu */
static bool filter_key(sv_view_t *v, const tui_key_t *k) {
    if (is_steps(v->sub_def) || !sv_menu_filter_key(v, k)) return false;
    const tui_select_item_t *it = tui_select_list_selected(v->sel);
    if (it) set_option(v, it->value);
    return true;
}

static bool list_key(const tui_key_t *k) {
    return tui_kb(k, "tui.select.up") || tui_kb(k, "tui.select.down") || tui_kb(k, "tui.select.pageUp") || tui_kb(k, "tui.select.pageDown") ||
           tui_kb(k, "tui.select.confirm");
}

/* onKey; false: the widget's */
static bool window_key(sv_view_t *v, const tui_key_t *k) {
    bool escape = tui_kb(k, "tui.select.cancel"), tab = tui_key_matches(k, "tab"), back = tui_key_matches(k, "shift+tab");
    if (k->kind == TUI_KEY_PASTE) {
        on_paste(v, k);
        return true;
    }
    if (v->sub == SUB_TEXT) {
        if (escape) cancel_editor(v);
        else if (tui_kb(k, "tui.input.submit")) submit_text(v);
        else ui_input_key(&v->input.in, k);
        return true;
    }
    if (v->sub == SUB_LIMITS) return limits_result(v, limits_editor_key(v->limits, k)), true;
    if (v->sub) return v->sub == SUB_SELECT && filter_key(v, k);
    if (v->searching) {
        if (escape) sv_end_search(v, true);
        else if (tab || back) step_results(v, tab ? 1 : -1);
        else if (list_key(k)) return false;
        else if (tui_key_matches(k, "ctrl+j")) enter(v);
        else if (ui_input_key(&v->search.in, k)) set_query(v);
        return true;
    }
    if (tab || back) {
        sv_section_t *s = xcalloc(v->list.items.n + 1, sizeof *s);
        bool several = sv_sections(&v->list, s) >= 2;
        free(s);
        if (several) v->list.section_focus = !v->list.section_focus;
        else step_tab(v, tab ? 1 : -1);
        return true;
    }
    if (v->list.section_focus) {
        if (tui_kb(k, "tui.select.up") || tui_kb(k, "tui.select.pageUp")) sv_jump_section(&v->list, -1);
        else if (tui_kb(k, "tui.select.down") || tui_kb(k, "tui.select.pageDown")) sv_jump_section(&v->list, 1);
        else if (escape || tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "space") || tui_key_matches(k, "ctrl+j"))
            v->list.section_focus = false;
        else return false;
        return true;
    }
    const char *text = tui_key_text(k);
    if (text && *text && !isspace((unsigned char)*text) && !list_key(k)) {
        sv_start_search(v, text);
        return true;
    }
    if (tui_key_matches(k, "ctrl+j")) {
        enter(v);
        return true;
    }
    return false;
}

bool settings_native_key(sv_view_t *v, const tui_key_t *k) {
    if (!window_key(v, k)) { /* the widget reads the page: several keys can arrive at once, before a frame */
        if (v->described != v->rev && v->base.node) tui_node_patch(v->base.node, settings_describe(&v->base));
        return false;
    }
    v->rev++;
    tui_component_request_render(&v->base);
    return true;
}

/* ---------- events ---------- */

static bool window_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    sv_view_t *v = ud;
    bool open = v->sub != SUB_NONE;
    v->rev++;
    tui_component_request_render(&v->base);
    if (v->sub == SUB_LIMITS && limits_result(v, limits_editor_event(v->limits, ev))) return true;
    switch (ev->type) {
    case TUI_EV_FOCUS: /* a click takes the keys back from the composer; the search field's stay the window's */
        tui_set_focus(v->u->tui, &v->base);
        return true;
    case TUI_EV_EDIT: {
        bool searching = v->searching;
        if (open || !ov_input_event(&v->search.in, ev, false)) return true;
        if (searching) {
            set_query(v);
        } else if (v->search.in.v.len) {
            char *text = xstrdup(sb_cstr(&v->search.in.v));
            sv_start_search(v, text);
            free(text);
        }
        return true;
    }
    case TUI_EV_ACTION:
        if (str_eq(ev->act, "page") && ev->value) show_page(v, ev->value);
        else if (str_eq(ev->act, "close") && !ev->value) sv_close(v);
        else if (str_eq(ev->act, "close") && open && !strcmp(v->sub_def->path, ev->value)) cancel_editor(v);
        else if (str_eq(ev->act, "edit") && ev->value && !open) activate(v, ev->value);
        else return false;
        return true;
    case TUI_EV_SELECT: {
        const char *eq = ev->item ? strchr(ev->item, '=') : NULL;
        if (eq) {
            size_t len = (size_t)(eq - ev->item);
            if (open && strlen(v->sub_def->path) == len && !strncmp(v->sub_def->path, ev->item, len)) highlight(v, eq + 1);
            return true;
        }
        if (open) cancel_editor(v);
        select_row(v, ev->item);
        return true;
    }
    case TUI_EV_ACTIVATE:
        if (!open) activate(v, ev->item);
        return true;
    case TUI_EV_CHANGE: apply_change(v, ev->item, ev->json); return true;
    default: return false;
    }
}
