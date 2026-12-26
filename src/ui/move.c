/* move.c - the `/move` overlay (port of omp packages/tui/src/overlays/move-overlay.ts with the filesystem source of
 * coding-agent/src/modes/move-directory-source.ts): a `Path: ` input over a live list of matching directories.
 * Tab fills the input with the highlighted directory, Enter confirms the highlighted one (else the typed path),
 * Esc cancels. In a Tern terminal it is omp's card (panels/move-overlay.tsx) in a sheet at the foot of the pane. */
#include "ui/overlays/common.h"
#include "ui/ui.h"

#include "core/fs.h"

#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

#define MOVE_MAX_RESULTS 15
#define MOVE_NATIVE_RESULTS 8

typedef struct {
    tui_component_t base;
    ui_input_t in;
    char *cwd;
    strvec_t values, labels;
    int sel;
    bool finished;
    void (*done)(void *ud, const char *dir);
    void *ud;
} move_ov_t;

/* resolveMovePath: ~, absolute, or relative to cwd */
static char *resolve_move_path(const char *input, const char *cwd) {
    char *t = str_trim(input);
    char *r;
    if (!strcmp(t, "~")) r = xstrdup(home_dir());
    else if (str_starts(t, "~/")) r = path_join(home_dir(), t + 2);
    else if (path_is_absolute(t)) r = path_normalize(t);
    else r = path_abs(t, cwd);
    free(t);
    return r;
}

/* Dirent.isDirectory, falling back to stat for symlinks and unknown entry types */
static bool entry_is_dir(const char *dir, const struct dirent *e) {
    if (e->d_type == DT_DIR) return true;
    if (e->d_type != DT_LNK && e->d_type != DT_UNKNOWN) return false;
    char *p = path_join(dir, e->d_name);
    bool d = fs_is_dir(p);
    free(p);
    return d;
}

/* String.prototype.localeCompare (ICU root collation, approximated): punctuation < digits < letters, case folded
 * first, lowercase before uppercase on ties */
static int coll_class(unsigned char c) { return isdigit(c) ? 1 : isalpha(c) ? 2 : c >= 0x80 ? 3 : 0; }
static int locale_cmp(const char *a, const char *b) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (; *x && *y; x++, y++) {
        int cx = coll_class(*x), cy = coll_class(*y);
        if (cx != cy) return cx - cy;
        int lx = tolower(*x), ly = tolower(*y);
        if (lx != ly) return lx - ly;
    }
    if (*x || *y) return *x ? 1 : -1;
    for (x = (const unsigned char *)a, y = (const unsigned char *)b; *x && *y; x++, y++)
        if (*x != *y) return islower(*x) ? -1 : 1;
    return 0;
}

static void push_sorted(move_ov_t *m, const char *value, const char *label, bool sort) {
    size_t at = m->labels.n;
    if (sort)
        while (at > 0 && locale_cmp(m->labels.v[at - 1], label) > 0) at--;
    strvec_push(&m->values, value);
    strvec_push(&m->labels, label);
    for (size_t i = m->labels.n - 1; i > at; i--) {
        char *t = m->values.v[i];
        m->values.v[i] = m->values.v[i - 1];
        m->values.v[i - 1] = t;
        t = m->labels.v[i];
        m->labels.v[i] = m->labels.v[i - 1];
        m->labels.v[i - 1] = t;
    }
}

/* listChildDirectories: the first `max` visible child directories (readdir order), sorted by label */
static void list_children(move_ov_t *m, const char *dir, size_t max, const char *query, bool hidden, bool sort) {
    DIR *d = opendir(dir);
    if (!d) return;
    char *lower = query ? str_lower(query) : NULL;
    struct dirent *e;
    while ((e = readdir(d)) && m->values.n < max) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!hidden && e->d_name[0] == '.') continue;
        if (lower && *lower) {
            char *ln = str_lower(e->d_name);
            bool hit = strstr(ln, lower) != NULL;
            free(ln);
            if (!hit) continue;
        }
        if (!entry_is_dir(dir, e)) continue;
        char *v = path_join(dir, e->d_name), *l = xasprintf("%s/", e->d_name);
        push_sorted(m, v, l, sort);
        free(v);
        free(l);
    }
    free(lower);
    closedir(d);
}

/* searchDirectories */
static void update_results(move_ov_t *m) {
    strvec_free(&m->values);
    strvec_free(&m->labels);
    memset(&m->values, 0, sizeof m->values);
    memset(&m->labels, 0, sizeof m->labels);
    const char *prefix = ui_input_value(&m->in);
    size_t max = tui_native_rendering() ? MOVE_NATIVE_RESULTS : MOVE_MAX_RESULTS + 5;
    if (!*prefix) list_children(m, m->cwd, max, NULL, false, true);
    else {
        const char *slash = strrchr(prefix, '/');
        char *base_dir, *query;
        if (!slash) {
            base_dir = xstrdup(m->cwd);
            query = xstrdup(prefix);
        } else {
            char *base = xstrndup(prefix, (size_t)(slash - prefix) + 1);
            base_dir = resolve_move_path(base, m->cwd);
            free(base);
            query = xstrdup(slash + 1);
        }
        bool hidden = query[0] == '.';
        char *resolved = hidden ? NULL : resolve_move_path(prefix, m->cwd);
        if (resolved && fs_is_dir(resolved)) list_children(m, resolved, max, NULL, false, true);
        else list_children(m, base_dir, max, query, hidden, false);
        free(resolved);
        free(base_dir);
        free(query);
    }
    if (m->sel >= (int)m->values.n) m->sel = MAX(0, (int)m->values.n - 1);
}

static void move_render(tui_component_t *c, int width, strvec_t *out) {
    move_ov_t *m = (move_ov_t *)c;
    int inner = MAX(1, width - 4);
    char *prompt = tui_fgs(NULL, TUI_TC_DIM, "Path: ");
    char *field = ui_input_render(&m->in, prompt, inner, c->focused);
    strvec_push_own(out, ui_box_top(width, "Move to directory"));
    strvec_push_own(out, ui_box_row(field, width));
    strvec_push_own(out, ui_box_row("", width));
    if (!m->values.n && *ui_input_value(&m->in)) {
        char *d = tui_fgs(NULL, TUI_TC_DIM, "No matching directories");
        strvec_push_own(out, ui_box_row(d, width));
        free(d);
    } else {
        for (size_t i = 0; i < m->values.n && i < MOVE_MAX_RESULTS; i++) {
            bool selected = (int)i == m->sel;
            char *marker = selected ? tui_fgs(NULL, TUI_TC_ACCENT, "\xe2\x96\xb6 ") : xstrdup("  ");
            char *label = tui_fgs(NULL, selected ? TUI_TC_ACCENT : TUI_TC_TEXT, m->labels.v[i]);
            char *row = xasprintf("%s%s", marker, label);
            strvec_push_own(out, ui_box_row(row, width));
            free(marker);
            free(label);
            free(row);
        }
    }
    strvec_push_own(out, ui_box_row("", width));
    char *up = ui_editor_key("tui.select.up"), *down = ui_editor_key("tui.select.down");
    char *tab = tui_key_hint("tab"), *enter = tui_key_hint("enter"), *esc = ui_editor_key("tui.select.cancel");
    char *hint = xasprintf("Type to filter \xc2\xb7 %s/%s navigate \xc2\xb7 %s accept \xc2\xb7 %s confirm \xc2\xb7 %s cancel", up, down, tab,
                           enter, esc);
    char *dh = tui_fgs(NULL, TUI_TC_DIM, hint);
    strvec_push_own(out, ui_box_row(dh, width));
    strvec_push_own(out, ui_box_bottom(width));
    free(dh), free(hint), free(up), free(down), free(tab), free(enter), free(esc), free(field), free(prompt);
}

static void move_finish(move_ov_t *m, const char *dir) {
    if (m->finished) return;
    m->finished = true;
    m->done(m->ud, dir);
}

static void move_confirm(move_ov_t *m) {
    if (m->values.n) {
        move_finish(m, m->values.v[m->sel]);
        return;
    }
    char *t = str_trim(ui_input_value(&m->in));
    move_finish(m, *t ? t : NULL);
    free(t);
}

/* the highlighted directory into the field */
static void move_accept(move_ov_t *m) {
    if (!m->values.n) return;
    char *v = xstrdup(m->values.v[m->sel]);
    ui_input_set(&m->in, v);
    free(v);
    m->sel = 0;
    update_results(m);
}

static bool move_key(tui_component_t *c, const tui_key_t *k) {
    move_ov_t *m = (move_ov_t *)c;
    if (m->finished) return true;
    if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "escape") || tui_key_matches(k, "ctrl+c")) {
        move_finish(m, NULL);
        return true;
    }
    if (tui_key_matches(k, "enter") || tui_key_matches(k, "return")) { /* #confirm */
        move_confirm(m);
        return true;
    }
    if (tui_kb(k, "tui.select.up") || tui_key_matches(k, "up")) {
        if (m->values.n && m->sel > 0) m->sel--;
    } else if (tui_kb(k, "tui.select.down") || tui_key_matches(k, "down")) {
        if (m->values.n && m->sel + 1 < (int)m->values.n) m->sel++;
    } else if (tui_key_matches(k, "tab")) { /* #accept */
        move_accept(m);
    } else {
        char *before = xstrdup(ui_input_value(&m->in));
        ui_input_key(&m->in, k);
        if (strcmp(before, ui_input_value(&m->in)) != 0) {
            m->sel = 0;
            update_results(m);
        }
        free(before);
    }
    tui_component_request_render(c);
    return true;
}

/* ---------- the sheet in a Tern terminal ---------- */

static bool move_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    move_ov_t *m = ud;
    (void)n;
    if (m->finished) return true;
    if (ev->type == TUI_EV_EDIT) {
        char *before = xstrdup(ui_input_value(&m->in));
        if (ov_input_event(&m->in, ev, false) && strcmp(before, ui_input_value(&m->in))) {
            m->sel = 0;
            update_results(m);
        }
        free(before);
    } else if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        size_t at = 0;
        while (at < m->values.n && !str_eq(m->values.v[at], ev->item)) at++;
        if (at == m->values.n) return true;
        m->sel = (int)at;
        if (ev->type == TUI_EV_ACTIVATE) {
            move_confirm(m); /* m is gone */
            return true;
        }
    } else if (dock_click(ev, "accept")) move_accept(m);
    else {
        bool confirm = dock_click(ev, "confirm");
        if (!confirm && !dock_click(ev, "cancel")) return false;
        if (confirm) move_confirm(m);
        else move_finish(m, NULL);
        return true;
    }
    tui_component_request_render(&m->base);
    return true;
}

static void move_button(tui_node_t *row, const char *act, const char *label, const char *tone, const char *key) {
    char *title = dock_tooltip(label, key);
    ov_button(row, act, label, &(ov_button_t){.title = title, .tone = tone, .keycap = key});
    free(title);
}

static tui_node_t *move_describe(tui_component_t *c) {
    move_ov_t *m = (move_ov_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *sheet = ov_sheet(NULL, NULL), *card = msg_node(sheet, "card", NULL, "omp.dialog.move");
    tui_node_set_str(sheet, "anchor", "bottom");
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set_str(card, "head", "Move to directory");
    ov_handle(card, c, move_event);

    tui_node_t *field = msg_node(card, "col", NULL, "omp.form.field"), *input = ov_input(field, NULL, &m->in, NULL, false);
    tui_node_set_str(field, "gap", "sm");
    tui_node_set_str(input, "prompt", "Path: ");
    tui_node_set_bool(input, "sendable", false);
    tui_node_set_bool(msg_text(field, NULL, NULL, ""), "hidden", true);

    tui_node_t *list = msg_node(card, "list", "results", NULL);
    for (size_t i = 0; i < m->values.n; i++) {
        tui_node_t *item = msg_node(list, "item", m->values.v[i], NULL);
        tui_node_set(item, "label", msg_str(m->labels.v[i]));
        tui_node_set(item, "detail", msg_span(NULL, m->values.v[i], "path"));
    }
    if (m->values.n) tui_node_set_str(list, "selected", m->values.v[m->sel]);
    if (*ui_input_value(&m->in)) tui_node_set(list, "empty", msg_span(NULL, "No matching directories", "dim"));

    tui_node_t *foot = msg_node(card, "row", NULL, NULL);
    tui_node_set_str(foot, "align", "center");
    tui_node_set_str(foot, "gap", "md");
    tui_node_set_bool(foot, "wrap", true);
    msg_spans(foot, NULL, NULL, msg_span(NULL, "Type to filter", "dim"));
    tui_node_t *hint = msg_node(ov_hints(foot, NULL), "row", NULL, NULL);
    tui_node_set_str(hint, "align", "center");
    tui_node_set_str(hint, "gap", "xs");
    dock_kbd(hint, NULL, dock_key("tui.select.up", "up"));
    dock_kbd(hint, NULL, dock_key("tui.select.down", "down"));
    msg_spans(hint, NULL, NULL, msg_span(NULL, "navigate", "muted"));

    tui_node_t *actions = msg_node(card, "row", "actions", "omp.actions");
    tui_node_set_str(actions, "align", "center");
    tui_node_set_str(actions, "gap", "sm");
    move_button(actions, "accept", "Accept", NULL, "tab");
    tui_node_set_int(msg_node(actions, "spacer", NULL, NULL), "grow", 1);
    move_button(actions, "cancel", "Cancel", NULL, dock_key("tui.select.cancel", "escape"));
    move_button(actions, "confirm", "Confirm", "accent", dock_key("tui.select.confirm", "enter"));
    return sheet;
}

static tui_node_t *move_focus(tui_component_t *c) { return tui_node_at(c->node, 0); }

static void move_destroy(tui_component_t *c) {
    move_ov_t *m = (move_ov_t *)c;
    ui_input_free(&m->in);
    strvec_free(&m->values);
    strvec_free(&m->labels);
    free(m->cwd);
    free(m);
}

static const tui_component_vt MOVE_VT = {"move-overlay", move_render, move_key, NULL, move_destroy};

tui_component_t *ui_move_overlay_new(const char *cwd, void (*done)(void *ud, const char *dir), void *ud) {
    move_ov_t *m = xcalloc(1, sizeof *m);
    tui_component_init(&m->base, &MOVE_VT);
    m->base.describe = move_describe;
    m->base.focus_node = move_focus;
    m->cwd = xstrdup(cwd);
    m->done = done;
    m->ud = ud;
    update_results(m);
    return &m->base;
}
