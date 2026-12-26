/* oauth_selector.c - the provider list of /login, /logout and the setup wizard's sign-in (port of omp
 * ui/overlays/pickers/oauth-selector.tsx): a "Select provider to login" panel, in a Tern terminal a `picker` of cards with each
 * provider's logo and where its credential comes from.
 *
 * Only in a Tern terminal a login group's members (Claude: subscription, API key) stand behind one row that opens their menu;
 * the panel lists every provider. */
#include "ui/overlays/select_sheet.h"

#include "ai/ai.h"
#include "config/auth.h"
#include "config/settings.h"
#include "tui/fuzzy.h"

#include <ctype.h>
#include <math.h>

#define OAUTH_MAX_VISIBLE 10

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

/* a row: a provider, or a login group */
typedef struct {
    char *id;            /* the provider's, or `group:<title>` */
    const json_t *group; /* {title, label}; NULL: a provider */
    VEC(size_t) members; /* indices into the providers */
} entry_t;

struct ui_oauth_sel {
    json_t *providers;    /* borrowed array */
    VEC(size_t) listed;   /* provider indices after filters */
    VEC(entry_t) entries; /* what the open level lists */
    VEC(size_t) vis;      /* indices into entries */
    size_t sel;
    ui_input_t query;
    char *open;           /* the group whose menu is open, NULL: the root */
    char *parent_query;   /* the root's search meanwhile */
    size_t parent_caret;
    int max_visible;
    char *status_message;
    bool logout, native;
};

static const json_t *prov(const ui_oauth_sel_t *s, size_t i) { return json_at(s->providers, i); }
static const char *prov_id(const ui_oauth_sel_t *s, size_t i) { return json_get_str(prov(s, i), "id"); }
static const entry_t *shown(const ui_oauth_sel_t *s, size_t v) { return &s->entries.v[s->vis.v[v]]; }

/* the compact tag of where a credential comes from (owned), NULL without one */
static char *prov_source(const char *id) {
    json_t *list = auth_list(), *e;
    char *src = NULL;
    json_arr_foreach(list, i, e) if (!src && str_eq(json_get_str(e, "provider"), id)) src =
        xstrdup(str_eq(json_get_str(e, "type"), "oauth") ? "login" : "api key");
    json_free(list);
    if (!src && auth_has_credentials(id)) src = xstrdup("env");
    return src;
}

/* the environment variable an `env` credential is read from, NULL: none is named */
static const char *env_var(const char *id) {
    const json_t *var;
    json_arr_foreach(json_get_arr(catalog_provider_info(id), "envVars"), i, var) {
        const char *v = json_is_str(var) ? getenv(json_sv(var)) : NULL;
        if (v && *v) return json_sv(var);
    }
    return NULL;
}

/* nameOf */
static char *prov_name(const ui_oauth_sel_t *s, size_t i) {
    const json_t *p = prov(s, i);
    if (s->native && (s->logout || (json_get(p, "loginGroup") && auth_has_credentials(auth_store_id(json_get_str(p, "id"))))))
        return xstrdup(catalog_provider_display_name(json_get_str(p, "id")));
    return auth_login_name(p);
}

static char *entry_name(const ui_oauth_sel_t *s, const entry_t *e) {
    return e->group ? xstrdup(json_get_str(e->group, "label")) : prov_name(s, e->members.v[0]);
}

/* the member a group row reports: the first with a credential, else the first */
static size_t lead(const ui_oauth_sel_t *s, const entry_t *e) {
    for (size_t i = 0; e->group && i < e->members.n; i++) {
        char *src = prov_source(prov_id(s, e->members.v[i]));
        free(src);
        if (src) return e->members.v[i];
    }
    return e->members.v[0];
}

/* ---------- the rows ---------- */

static void entries_free(ui_oauth_sel_t *s) {
    for (size_t i = 0; i < s->entries.n; i++) {
        free(s->entries.v[i].id);
        vec_free(&s->entries.v[i].members);
    }
    s->entries.n = 0;
}

static entry_t *entry_add(ui_oauth_sel_t *s, char *id, const json_t *group) {
    vec_push(&s->entries, ((entry_t){.id = id, .group = group}));
    return &s->entries.v[s->entries.n - 1];
}

static int64_t group_order(const ui_oauth_sel_t *s, size_t i) { return json_get_int(json_get(prov(s, i), "loginGroup"), "order", 0); }

static void entries_build(ui_oauth_sel_t *s) {
    entries_free(s);
    for (size_t k = 0; k < s->listed.n; k++) {
        size_t i = s->listed.v[k];
        const json_t *group = s->native && !s->logout ? json_get_obj(prov(s, i), "loginGroup") : NULL;
        if (!group) {
            entry_t *e = entry_add(s, xstrdup(prov_id(s, i)), NULL);
            vec_push(&e->members, i);
            continue;
        }
        char *id = xasprintf("group:%s", json_get_str(group, "title"));
        entry_t *e = NULL;
        for (size_t x = 0; x < s->entries.n && !e; x++)
            if (!strcmp(s->entries.v[x].id, id)) e = &s->entries.v[x];
        if (e) free(id);
        else e = entry_add(s, id, group);
        size_t at = e->members.n;
        while (at > 0 && group_order(s, e->members.v[at - 1]) > group_order(s, i)) at--;
        vec_push(&e->members, i);
        memmove(e->members.v + at + 1, e->members.v + at, (e->members.n - 1 - at) * sizeof *e->members.v);
        e->members.v[at] = i;
    }
    for (size_t x = 0; x < s->entries.n; x++) { /* a group down to one member is no menu */
        entry_t *e = &s->entries.v[x];
        if (!e->group || e->members.n > 1) continue;
        free(e->id);
        e->id = xstrdup(prov_id(s, e->members.v[0]));
        e->group = NULL;
    }
    if (!s->open) return;
    entry_t menu = {0};
    for (size_t x = 0; x < s->entries.n; x++)
        if (!strcmp(s->entries.v[x].id, s->open) && s->entries.v[x].group) menu = s->entries.v[x], s->entries.v[x] = (entry_t){0};
    if (!menu.group) { /* it is gone, or no menu any more */
        free(s->open);
        s->open = NULL;
        return;
    }
    entries_free(s);
    for (size_t i = 0; i < menu.members.n; i++) {
        entry_t *e = entry_add(s, xstrdup(prov_id(s, menu.members.v[i])), NULL);
        vec_push(&e->members, menu.members.v[i]);
    }
    free(menu.id);
    vec_free(&menu.members);
}

/* what a row is found by */
static char *search_text(const ui_oauth_sel_t *s, const entry_t *e) {
    sb_t b = SB_INIT;
    if (e->group) sb_append(&b, json_get_str(e->group, "label"));
    for (size_t i = 0; i < e->members.n; i++) {
        const char *id = prov_id(s, e->members.v[i]);
        char *name = prov_name(s, e->members.v[i]), *src = prov_source(id);
        sb_appendf(&b, "%s%s ", b.len ? " " : "", name);
        if (s->native) {
            char *own = auth_login_name(prov(s, e->members.v[i]));
            sb_appendf(&b, "%s ", own);
            free(own);
        }
        sb_append(&b, id);
        if (src) sb_appendf(&b, " logged in authenticated %s", src);
        if (s->native && str_eq(src, "env") && env_var(id)) sb_appendf(&b, " %s", env_var(id));
        free(name), free(src);
    }
    return sb_detach(&b);
}

static void sel_refilter(ui_oauth_sel_t *s) {
    s->vis.n = 0;
    size_t n = s->entries.n;
    char **texts = xcalloc(n ? n : 1, sizeof *texts);
    for (size_t i = 0; i < n; i++) texts[i] = search_text(s, &s->entries.v[i]);
    size_t *idx = xmalloc((n ? n : 1) * sizeof *idx);
    size_t m = tui_fuzzy_rank(ui_input_value(&s->query), (const char *const *)texts, n, idx);
    for (size_t i = 0; i < m; i++) vec_push(&s->vis, idx[i]);
    free(idx);
    for (size_t i = 0; i < n; i++) free(texts[i]);
    free(texts);
    s->sel = 0; /* upstream setQuery(value, false): selection resets */
}

static void clear_status(ui_oauth_sel_t *s) {
    free(s->status_message);
    s->status_message = NULL;
}

/* the open level lists what `query` finds, its best match selected */
static void show_level(ui_oauth_sel_t *s, const char *query, size_t caret) {
    ui_input_set(&s->query, query);
    s->query.cur = MIN(caret, s->query.v.len);
    entries_build(s);
    sel_refilter(s);
    clear_status(s);
}

ui_oauth_sel_t *ui_oauth_sel_new(bool logout) {
    ui_oauth_sel_t *s = xcalloc(1, sizeof *s);
    s->logout = logout;
    s->native = tui_native_rendering();
    s->max_visible = OAUTH_MAX_VISIBLE;
    s->providers = auth_oauth_providers();
    json_t *disabled = settings_get("disabledProviders"), *p;
    json_arr_foreach(s->providers, i, p) {
        const char *id = json_get_str(p, "id");
        bool off = !auth_login_listed(p); /* not a login provider (openai, azure), or paused by its auth rules */
        if (logout) {
            off = off || !auth_has_credentials(id);
        } else {
            json_t *d;
            json_arr_foreach(disabled, k, d) if (str_eq(json_sv(d), id) || str_eq(json_sv(d), json_get_str(p, "storeAs"))) off =
                true;
        }
        if (!off) vec_push(&s->listed, i);
    }
    entries_build(s);
    sel_refilter(s);
    return s;
}

void ui_oauth_sel_free(ui_oauth_sel_t *s) {
    if (!s) return;
    entries_free(s);
    vec_free(&s->entries);
    vec_free(&s->listed);
    vec_free(&s->vis);
    ui_input_free(&s->query);
    free(s->open);
    free(s->parent_query);
    free(s->status_message);
    free(s);
}

void ui_oauth_sel_refresh(ui_oauth_sel_t *s) {
    size_t keep = s->sel;
    sel_refilter(s);
    if (keep < s->vis.n) s->sel = keep;
}

void ui_oauth_sel_set_max_height(ui_oauth_sel_t *s, int lines) {
    int strict = lines - 1 - 2, relaxed = lines - 1 - 1;
    s->max_visible = MIN(OAUTH_MAX_VISIBLE, MAX(1, MAX(strict, MIN(relaxed, 3))));
}

static bool sel_search_enabled(const ui_oauth_sel_t *s) { return (int)s->entries.n > s->max_visible; }

/* ---------- the panel ---------- */

void ui_oauth_sel_render(ui_oauth_sel_t *s, int width, strvec_t *out) {
    int inner = MAX(1, width - 4);
    strvec_t body = {0};
    int total = (int)s->vis.n, maxv = s->max_visible;
    int start = 0;
    if (total > 0 && maxv > 0) start = MAX(0, MIN((int)s->sel - maxv / 2, MAX(0, total - maxv)));
    int end = MIN(total, start + maxv);
    strvec_t rows = {0};
    for (int i = start; i < end; i++) {
        const entry_t *e = shown(s, (size_t)i);
        bool selected = (size_t)i == s->sel;
        sb_t l = SB_INIT;
        char *name = entry_name(s, e);
        if (selected) {
            char *cur = xasprintf("%s ", tui_sym("nav.cursor"));
            tui_fg(&l, NULL, TUI_TC_ACCENT, cur);
            free(cur);
            tui_fg(&l, NULL, TUI_TC_ACCENT, name);
        } else {
            sb_appendf(&l, "  %s", name);
        }
        free(name);
        char *src = prov_source(prov_id(s, lead(s, e)));
        if (src) {
            char *st = xasprintf(" %s logged in", tui_sym("status.enabled"));
            tui_fg(&l, NULL, TUI_TC_SUCCESS, st);
            free(st);
            char *s2 = xasprintf(" (%s)", src);
            tui_fg(&l, NULL, TUI_TC_MUTED, s2);
            free(s2);
            free(src);
        }
        strvec_push_own(&rows, sb_detach(&l));
    }
    int h = (int)rows.n;
    bool bar = h > 0 && total > h;
    int cw = MAX(0, inner - (bar ? 1 : 0));
    int ts = 0, te = h;
    if (bar) {
        int size = MAX(1, MIN((h * h) / total, h));
        int maxoff = MAX(0, total - h);
        ts = maxoff == 0 ? 0 : (int)lround((double)MIN(start, maxoff) / maxoff * (h - size));
        te = ts + size;
    }
    for (int r = 0; r < h; r++) {
        char *tr = tui_truncate_to_width(rows.v[r], cw, NULL);
        if (!bar) {
            strvec_push_own(&body, tr);
            continue;
        }
        sb_t b = SB_INIT;
        sb_append(&b, tr);
        tui_sb_spaces(&b, cw - tui_visible_width(tr));
        free(tr);
        bool thumb = r >= ts && r < te;
        tui_fg(&b, NULL, thumb ? TUI_TC_ACCENT : TUI_TC_MUTED, thumb ? "\xe2\x96\x88" : "\xe2\x94\x82");
        strvec_push_own(&body, sb_detach(&b));
    }
    strvec_free(&rows);
    const char *query = ui_input_value(&s->query);
    if (sel_search_enabled(s) || *query) {
        char *t = str_trim(query);
        char *line;
        if (!*t) {
            line = S(TUI_TC_MUTED, "Type to search");
        } else {
            char *lab = S(TUI_TC_MUTED, "Search: ");
            line = xasprintf("%s%s\x1b[7m \x1b[27m", lab, query);
            free(lab);
        }
        strvec_push_own(&body, tui_truncate_to_width(line, inner, NULL));
        free(line);
        free(t);
    }
    if (total == 0) {
        const char *m = s->listed.n ? "No matching providers"
                        : s->logout ? "No stored provider credentials to log out"
                                    : "No OAuth providers available";
        strvec_push_own(&body, S(TUI_TC_MUTED, m));
    }
    if (s->status_message) {
        strvec_push(&body, "");
        strvec_push_own(&body, S(TUI_TC_WARNING, s->status_message));
    }
    strvec_push_own(out, ui_box_top(width, s->logout ? "Select provider to logout" : "Select provider to login"));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    strvec_push_own(out, ui_box_bottom(width));
    strvec_free(&body);
}

/* ---------- what it does ---------- */

static void open_group(ui_oauth_sel_t *s, const entry_t *e) {
    free(s->parent_query);
    s->parent_query = xstrdup(ui_input_value(&s->query));
    s->parent_caret = s->query.cur;
    s->open = xstrdup(e->id);
    show_level(s, "", 0);
}

static int confirm(ui_oauth_sel_t *s, const char **picked) {
    if (s->sel >= s->vis.n) return UI_SEL_HANDLED;
    const entry_t *e = shown(s, s->sel);
    if (e->group) {
        open_group(s, e);
        return UI_SEL_HANDLED;
    }
    *picked = prov_id(s, e->members.v[0]);
    return UI_SEL_PICK;
}

/* back from a group's menu to the root, its row selected; from there out */
static int leave(ui_oauth_sel_t *s) {
    if (!s->open) return UI_SEL_CANCEL;
    char *id = s->open;
    s->open = NULL;
    show_level(s, s->parent_query ? s->parent_query : "", s->parent_caret);
    for (size_t i = 0; i < s->vis.n; i++)
        if (!strcmp(shown(s, i)->id, id)) s->sel = i;
    free(id);
    return UI_SEL_HANDLED;
}

/* a key the panel's search takes: it has no caret, so it only edits the end */
static bool panel_edit(const tui_key_t *k) {
    const char *txt = tui_key_text(k);
    return (k->kind == TUI_KEY_CHAR && txt && *txt) || tui_kb(k, "tui.editor.deleteCharBackward") ||
           tui_kb(k, "tui.editor.deleteWordBackward") || tui_kb(k, "tui.editor.deleteToLineStart");
}

int ui_oauth_sel_key(ui_oauth_sel_t *s, const tui_key_t *k, const char **picked) {
    *picked = NULL;
    if (tui_kb(k, "tui.select.cancel")) return leave(s);
    long n = (long)s->vis.n;
    bool moved = true;
    if (tui_kb(k, "tui.select.up") && n) s->sel = (size_t)(((long)s->sel - 1 + n) % n);
    else if (tui_kb(k, "tui.select.down") && n) s->sel = (size_t)(((long)s->sel + 1) % n);
    else if (tui_key_matches(k, "pageup") && n) s->sel = (size_t)MAX(0, (long)s->sel - s->max_visible);
    else if (tui_key_matches(k, "pagedown") && n) s->sel = (size_t)MIN(n - 1, (long)s->sel + s->max_visible);
    else moved = false;
    if (moved) {
        clear_status(s);
        return UI_SEL_HANDLED;
    }
    if (tui_key_matches(k, "enter") || tui_key_matches(k, "ctrl+j")) return confirm(s, picked);
    if (!sel_search_enabled(s) || (!s->native && !panel_edit(k))) return UI_SEL_IGNORED;
    char *before = xstrdup(ui_input_value(&s->query));
    bool taken = sheet_search_key(&s->query, k);
    if (taken && strcmp(before, ui_input_value(&s->query))) {
        clear_status(s);
        sel_refilter(s);
    }
    free(before);
    return taken ? UI_SEL_HANDLED : UI_SEL_IGNORED;
}

int ui_oauth_sel_event(ui_oauth_sel_t *s, const tui_event_t *ev, const char **picked) {
    *picked = NULL;
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        size_t at = 0;
        while (at < s->vis.n && !str_eq(shown(s, at)->id, ev->item)) at++;
        if (at == s->vis.n) return UI_SEL_HANDLED;
        if (at != s->sel) clear_status(s);
        s->sel = at;
        return ev->type == TUI_EV_ACTIVATE ? confirm(s, picked) : UI_SEL_HANDLED;
    }
    if (ev->type != TUI_EV_ACTION || !ev->act) return UI_SEL_IGNORED;
    if (!strcmp(ev->act, "confirm")) return confirm(s, picked);
    if (!strcmp(ev->act, "back") || !strcmp(ev->act, "close") || !strcmp(ev->act, "cancel") || !strcmp(ev->act, "skip")) return leave(s);
    if (strcmp(ev->act, "clear") != 0) return UI_SEL_IGNORED;
    ui_input_set(&s->query, "");
    clear_status(s);
    sel_refilter(s);
    return UI_SEL_HANDLED;
}

/* ---------- the sheet ---------- */

static void describe_entry(json_t *items, const ui_oauth_sel_t *s, const entry_t *e) {
    const char *id = prov_id(s, lead(s, e));
    char *name = entry_name(s, e), *src = prov_source(id), *detail;
    const char *var = str_eq(src, "env") ? env_var(id) : NULL;
    if (!src) detail = xstrdup("Not configured");
    else if (!strcmp(src, "login")) detail = xasprintf("Signed in \xc2\xb7 %s", src);
    else detail = xasprintf("API key \xc2\xb7 %s%s%s", src, var ? ": " : "", var ? var : "");
    json_t *it = sheet_item(items, e->id, name, detail);
    json_set(it, "mark", sheet_provider_mark(auth_store_id(prov_id(s, e->members.v[0]))));
    json_set_str(it, "dot", src ? "success" : "muted");
    free(name), free(src), free(detail);
}

static json_t *oauth_actions(const ui_oauth_sel_t *s, const ui_oauth_sheet_t *sheet) {
    bool group = s->sel < s->vis.n && shown(s, s->sel)->group;
    json_t *bar = json_arr(), *a = ov_action("confirm", s->logout ? "Sign out" : group ? "Continue" : "Sign in", "enter");
    json_set_bool(a, "primary", true);
    if (s->logout) json_set_bool(a, "danger", true);
    json_push(bar, a);
    if (s->open || sheet) {
        a = ov_action(s->open ? "back" : "skip", s->open ? "Back" : sheet->leave, dock_key("tui.select.cancel", "escape"));
        json_set_bool(a, "end", true);
    } else a = ov_close_action(NULL);
    json_push(bar, a);
    return bar;
}

tui_node_t *ui_oauth_sel_describe(ui_oauth_sel_t *s, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud)) {
    return ui_oauth_sel_describe_sheet(s, c, on_event, NULL);
}

tui_node_t *ui_oauth_sel_describe_sheet(ui_oauth_sel_t *s, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud),
                                        const ui_oauth_sheet_t *sheet) {
    const char *title = s->open ? s->open + strlen("group:") : sheet ? sheet->title : s->logout ? "Sign out" : "Sign in";
    tui_node_t *n, *col = sheet_select(c, on_event, title, "providers", oauth_actions(s, sheet), &n);
    tui_node_set_str(n, "subtitle", s->open ? "Choose how to connect" : sheet ? sheet->subtitle : s->logout ? "Remove stored credentials" : "Pick a provider");
    if (sheet) {
        tui_node_set_str(n, "role", sheet->role);
        tui_node_set_str(n, "size", "lg");
        if (sheet->status) {
            json_t *strip = json_obj();
            json_set(strip, "label", sheet->status);
            json_set(strip, "items", json_arr());
            tui_node_set(n, "strip", strip);
        }
    }
    tui_node_set_str(n, "icon", "key-round");
    tui_node_set_str(n, "layout", "cards");
    if (sel_search_enabled(s) || s->query.v.len) ov_input_props(n, "query", &s->query);
    tui_node_set_str(n, "placeholder", "Search providers\xe2\x80\xa6");
    json_t *items = json_arr();
    for (size_t i = 0; i < s->entries.n; i++) describe_entry(items, s, &s->entries.v[i]);
    tui_node_set(n, "items", items);
    if (s->query.v.len) {
        json_t *order = json_arr();
        for (size_t i = 0; i < s->vis.n; i++) json_push_str(order, shown(s, i)->id);
        tui_node_set(n, "order", order);
    }
    if (s->sel < s->vis.n) tui_node_set_str(n, "selected", shown(s, s->sel)->id);
    tui_node_set_int(n, "total", (int64_t)s->entries.n);
    tui_node_set_str(n, "empty", s->logout ? "No stored provider credentials to log out" : "No sign-in methods available");
    tui_node_set_str(n, "message", s->status_message);
    return col;
}
