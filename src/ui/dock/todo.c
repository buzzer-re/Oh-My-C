/* todo.c - the todo HUD docked above the composer (port of omp ui/dock/todo.tsx, ui/styles/dock/todo.ts and the
 * interactive-mode todo HUD state: #syncTodoHudState, setTodoExpanded, tools/todo.ts getTodoHudVisibility /
 * createTodoHudStateData).
 *
 * Collapsed it shows the active stage (its open tasks, at most five, the last closed one leading, a summary row for the
 * rest) and up to four following stage titles, then `… n more stages`; `/todo expand` shows every stage and task. The
 * window hangs off a spine (`├─` per stage, `│` between) closed by an elbow tail; overall progress paints spine and
 * tail accent in reading order. Under 18 terminal rows the HUD folds into the status row (`TODO 2/5 · ☐ next`). A Tern
 * terminal shows the whole plan as a checklist pill in the status row instead (dock_todo_checklist). A
 * finished plan is dismissed after `tasks.todoClearDelay` seconds; the choice is persisted as a `todo_hud_state`
 * entry bound to the latest todo snapshot. */
#include "ui/dock/dock.h"

#include "coding/agents.h"
#include "config/settings.h"
#include "tools/tools.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <math.h>

#define FOLLOWING_STAGES 4
#define ACTIVE_TASKS 5
#define TODO_COMPACT_ROWS 18
#define TAIL 6

static struct {
    json_t *phases;   /* the plan (owned) */
    bool expanded;    /* /todo expand */
    bool hidden;      /* dismissed */
    int timer;        /* auto-clear timer id */
    unsigned gen;     /* auto-clear generation */
    char *session_id; /* the session owning the phases */
} g_th;

static bool closed_status(const char *st) { return str_eq(st, "completed") || str_eq(st, "abandoned"); }

/* ---------- snapshot identity (tools/todo.ts) ---------- */

/* todoPhasesFingerprint: JSON.stringify of names and (content, status) pairs */
static char *fingerprint(const json_t *phases) {
    json_t *arr = json_arr(), *p, *t;
    json_arr_foreach(phases, i, p) {
        json_t *o = json_obj(), *tasks = json_arr();
        if (json_get(p, "name")) json_set(o, "name", json_clone(json_get(p, "name")));
        json_arr_foreach(json_get_arr(p, "tasks"), k, t) {
            json_t *x = json_obj();
            if (json_get(t, "content")) json_set(x, "content", json_clone(json_get(t, "content")));
            if (json_get(t, "status")) json_set(x, "status", json_clone(json_get(t, "status")));
            json_push(tasks, x);
        }
        json_set(o, "tasks", tasks);
        json_push(arr, o);
    }
    char *s = json_dump_js(arr);
    json_free(arr);
    return s;
}

/* canonicalTodoPhases of one entry (borrowed), blocked tasks read back as pending in the clone */
static json_t *canonical_phases(const json_t *e) {
    const char *type = json_get_str(e, "type");
    const json_t *ph = NULL;
    if (str_eq(type, "custom") && str_eq(json_get_str(e, "customType"), "user_todo_edit")) {
        ph = json_get(json_get(e, "data"), "phases");
    } else if (str_eq(type, "message")) {
        const json_t *m = json_get(e, "message");
        if (!str_eq(json_get_str(m, "role"), "toolResult") || !str_eq(json_get_str(m, "toolName"), "todo") ||
            json_get_bool(m, "isError", false))
            return NULL;
        const json_t *d = json_get(m, "details");
        if (str_eq(json_get_str(d, "op"), "view")) return NULL;
        ph = json_get(d, "phases");
    }
    if (!json_is_arr(ph)) return NULL;
    json_t *c = json_clone(ph), *p, *t;
    json_arr_foreach(c, i, p) json_arr_foreach(json_get_arr(p, "tasks"), k, t) {
        if (!str_eq(json_get_str(t, "status"), "blocked")) continue;
        json_set_str(t, "status", "pending");
        json_del(t, "blocker");
    }
    return c;
}

/* getLatestTodoSnapshotIdentity: the latest canonical entry's id and fingerprint (owned strings) */
static bool snapshot_identity(const json_t *path, char **id, char **fp) {
    for (size_t i = json_len(path); i-- > 0;) {
        const json_t *e = json_at(path, i);
        json_t *ph = canonical_phases(e);
        if (!ph) continue;
        const char *eid = json_get_str(e, "id");
        bool ok = eid != NULL;
        if (ok) {
            *id = xstrdup(eid);
            *fp = fingerprint(ph);
        }
        json_free(ph);
        return ok;
    }
    return false;
}

/* getTodoHudVisibility: "dismissed" / "revealed" when persisted for the current snapshot, else NULL */
static const char *persisted_visibility(const json_t *path, const json_t *phases) {
    char *id = NULL, *fp = NULL;
    const char *out = NULL;
    if (!snapshot_identity(path, &id, &fp)) return NULL;
    char *cur = fingerprint(phases);
    if (str_eq(cur, fp)) {
        for (size_t i = json_len(path); i-- > 0 && !out;) {
            const json_t *e = json_at(path, i);
            if (!str_eq(json_get_str(e, "type"), "custom") || !str_eq(json_get_str(e, "customType"), "todo_hud_state"))
                continue;
            const json_t *d = json_get(e, "data");
            const char *vis = json_get_str(d, "visibility");
            if (str_eq(json_get_str(d, "sourceEntryId"), id) && str_eq(json_get_str(d, "fingerprint"), fp) &&
                (str_eq(vis, "dismissed") || str_eq(vis, "revealed")))
                out = str_eq(vis, "dismissed") ? "dismissed" : "revealed";
        }
    }
    free(cur), free(id), free(fp);
    return out;
}

/* createTodoHudStateData + appendCustomEntry; false when the phases are not the latest durable snapshot */
static bool append_state(app_t *a, const char *visibility) {
    if (!a || !a->session) return false;
    json_t *path = session_current_path(a->session);
    char *id = NULL, *fp = NULL;
    bool ok = false;
    if (snapshot_identity(path, &id, &fp)) {
        char *cur = fingerprint(g_th.phases);
        if (str_eq(cur, fp)) {
            json_t *d = json_obj();
            json_set_str(d, "sourceEntryId", id);
            json_set_str(d, "fingerprint", fp);
            json_set_str(d, "visibility", visibility);
            session_append_custom(a->session, "todo_hud_state", d);
            ok = true;
        }
        free(cur);
    }
    free(id), free(fp);
    json_free(path);
    return ok;
}

/* ---------- state ---------- */

static void cancel_auto_clear(ui_t *u) {
    g_th.gen++;
    if (g_th.timer) tui_remove_timer(u->tui, g_th.timer);
    g_th.timer = 0;
}

typedef struct {
    ui_t *u;
    unsigned gen;
    char *key;
} clear_t;

static void auto_clear_cb(void *ud) {
    clear_t *c = ud;
    ui_t *u = c->u;
    if (c->gen == g_th.gen) {
        g_th.timer = 0;
        char *key = json_dump_js(g_th.phases);
        const app_t *a = u->app;
        bool current = str_eq(key, c->key) && a->session && str_eq(session_id(a->session), g_th.session_id ? g_th.session_id : "");
        free(key);
        if (current && append_state(u->app, "dismissed")) {
            g_th.hidden = true;
            tui_request_render(u->tui);
        }
    }
    free(c->key);
    free(c);
}

/* #syncTodoHudState */
static void sync_state(ui_t *u) {
    cancel_auto_clear(u);
    app_t *a = u->app;
    json_t *path = a->session ? session_current_path(a->session) : json_arr();
    const char *persisted = persisted_visibility(path, g_th.phases);
    json_free(path);
    g_th.hidden = str_eq(persisted, "dismissed");
    if (persisted || !json_len(g_th.phases)) return;
    size_t n = 0;
    json_t *p, *t;
    json_arr_foreach(g_th.phases, i, p) json_arr_foreach(json_get_arr(p, "tasks"), k, t) {
        n++;
        if (!closed_status(json_get_str(t, "status"))) return;
    }
    if (!n) return;
    double delay = settings_num("tasks.todoClearDelay", 60);
    if (!isfinite(delay) || delay < 0) return;
    clear_t *c = xcalloc(1, sizeof *c);
    c->u = u;
    c->gen = g_th.gen;
    c->key = json_dump_js(g_th.phases);
    g_th.timer = tui_add_timer(u->tui, (int)MAX(1, llround(delay * 1000)), false, auto_clear_cb, c);
}

void ui_todo_hud_set(ui_t *u, json_t *phases) {
    json_free(g_th.phases);
    g_th.phases = phases ? phases : json_arr();
    free(g_th.session_id);
    g_th.session_id = u->app->session && session_id(u->app->session) ? xstrdup(session_id(u->app->session)) : NULL;
    sync_state(u);
    tui_request_render(u->tui);
}

void ui_todo_hud_reload(ui_t *u) { ui_todo_hud_set(u, ui_todo_current_phases(u->app)); }

/* reloadTodos after a session switch or a branch move: only when the session or its plan changed (a rebuild after a
 * compaction keeps the HUD and its auto-clear timer) */
void ui_todo_hud_refresh(ui_t *u) {
    json_t *cur = ui_todo_current_phases(u->app);
    const char *sid = u->app->session ? session_id(u->app->session) : NULL;
    char *a = json_dump_js(cur), *b = g_th.phases ? json_dump_js(g_th.phases) : xstrdup("");
    bool same = str_eq(a, b) && ((!sid && !g_th.session_id) || (sid && g_th.session_id && !strcmp(sid, g_th.session_id)));
    free(a), free(b);
    if (same) json_free(cur);
    else ui_todo_hud_set(u, cur);
}

bool ui_todo_hud_expanded(void) { return g_th.expanded; }

/* setTodoExpanded: expanding reveals a dismissed HUD and persists the reveal */
void ui_todo_hud_set_expanded(ui_t *u, bool expanded) {
    g_th.expanded = expanded;
    if (expanded) {
        cancel_auto_clear(u);
        g_th.hidden = false;
        append_state(u->app, "revealed");
    }
    tui_request_render(u->tui);
}

/* ---------- the window (ui/dock/todo.tsx todoWindow) ---------- */

typedef VEC(const json_t *) jlist_t;

typedef struct {
    const json_t *phase;
    size_t index;
    char *name;
    bool active, open;
    size_t closed, total;
    jlist_t items;
    char *summary;
} stage_t;

typedef struct {
    jlist_t phases; /* non-empty phases */
    bool multi;
    VEC(stage_t) stages;
    size_t hidden_stages, closed, total;
    strvec_t descriptions;
} window_t;

static char *norm_match(const char *s) {
    /* normalizeForTodoMatch: lowercased, runs of non letters/digits to one space, trimmed (ASCII classes; other
     * code points count as letters) */
    sb_t b = SB_INIT;
    bool space = false;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        bool word = *p >= 0x80 || isalnum(*p);
        if (word) {
            if (space && b.len) sb_putc(&b, ' ');
            space = false;
            sb_putc(&b, (char)tolower(*p));
        } else {
            space = true;
        }
    }
    return sb_detach(&b);
}

/* todoMatchesAnyDescription (TODO_DESCRIPTION_MIN_OVERLAP 8) */
static bool matched(const window_t *w, const json_t *task) {
    if (!w->descriptions.n || str_eq(json_get_str(task, "status"), "completed")) return false;
    char *target = norm_match(json_get_str(task, "content"));
    bool hit = false;
    for (size_t i = 0; *target && i < w->descriptions.n && !hit; i++) {
        char *c = norm_match(w->descriptions.v[i]);
        if (*c)
            hit = !strcmp(target, c) || (strlen(target) >= 8 && strstr(c, target)) || (strlen(c) >= 8 && strstr(target, c));
        free(c);
    }
    free(target);
    return hit;
}

static bool active_task(const window_t *w, const json_t *t) {
    const char *st = json_get_str(t, "status");
    return str_eq(st, "in_progress") || (str_eq(st, "pending") && matched(w, t));
}

/* selectWithinCap */
static void select_within_cap(const window_t *w, const jlist_t *base, size_t cap, jlist_t *items, char **summary) {
    if (base->n <= cap + 1) {
        for (size_t i = 0; i < base->n; i++) vec_push(items, base->v[i]);
        return;
    }
    jlist_t active = {0};
    for (size_t i = 0; i < base->n; i++)
        if (active_task(w, base->v[i])) vec_push(&active, base->v[i]);
    if (active.n > cap) {
        for (size_t i = 0; i < cap; i++) vec_push(items, active.v[i]);
        size_t h = active.n - cap;
        *summary = xasprintf("\xe2\x80\xa6 %zu more active todo%s", h, h == 1 ? "" : "s");
        vec_free(&active);
        return;
    }
    size_t first = 0;
    if (active.n)
        for (size_t i = 0; i < base->n; i++)
            if (base->v[i] == active.v[0]) {
                first = i;
                break;
            }
    for (size_t i = 0; i < active.n; i++) vec_push(items, active.v[i]);
    size_t fill = 0;
    for (size_t i = first; i < base->n && active.n + fill < cap; i++) {
        if (active_task(w, base->v[i])) continue;
        vec_push(items, base->v[i]);
        fill++;
    }
    size_t hidden = base->n - active.n - fill;
    if (hidden) *summary = tc_more_items((int64_t)hidden, "todo");
    vec_free(&active);
}

/* selectCollapsedTodos: the open tasks within the cap, led by the last closed one */
static void select_collapsed(const window_t *w, const json_t *tasks, size_t cap, jlist_t *items, char **summary) {
    jlist_t open = {0}, all = {0};
    const json_t *last_closed = NULL, *t;
    json_arr_foreach(tasks, i, t) {
        vec_push(&all, t);
        if (closed_status(json_get_str(t, "status"))) last_closed = t;
        else vec_push(&open, t);
    }
    if (!open.n) {
        select_within_cap(w, &all, cap, items, summary);
    } else {
        if (last_closed) vec_push(items, last_closed);
        select_within_cap(w, &open, cap, items, summary);
    }
    vec_free(&open);
    vec_free(&all);
}

static char *roman(int n) {
    static const char *const S[] = {"M", "CM", "D", "CD", "C", "XC", "L", "XL", "X", "IX", "V", "IV", "I"};
    static const int V[] = {1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1};
    sb_t b = SB_INIT;
    for (int i = 0; i < 13; i++)
        while (n >= V[i]) {
            sb_append(&b, S[i]);
            n -= V[i];
        }
    return sb_detach(&b);
}

/* forDisplay: sanitized, tabs expanded */
static char *for_display(const char *s) {
    char *san = tc_sanitize_line(s ? s : "");
    char *r = tc_replace_tabs(san);
    free(san);
    return r;
}

/* #getActiveSubagentDescriptions: running subagents' description (else their progress description or name) */
static void active_descriptions(strvec_t *out) {
    json_t *all = agents_list(), *r;
    json_arr_foreach(all, i, r) {
        if (!str_eq(json_get_str(r, "status"), "running")) continue;
        const char *cand[] = {json_get_str(r, "description"), json_get_str(json_get_obj(r, "progress"), "description"),
                              json_get_str(r, "displayName")};
        for (size_t k = 0; k < 3; k++) {
            char *t = cand[k] ? str_trim(cand[k]) : NULL;
            if (t && *t) {
                strvec_push_own(out, t);
                break;
            }
            free(t);
        }
    }
    json_free(all);
}

static bool build_window(window_t *w) {
    memset(w, 0, sizeof *w);
    if (g_th.hidden) return false;
    const json_t *p;
    json_arr_foreach(g_th.phases, i, p) if (json_len(json_get(p, "tasks"))) vec_push(&w->phases, p);
    if (!w->phases.n) return false;
    active_descriptions(&w->descriptions);
    w->multi = w->phases.n > 1;
    size_t active = w->phases.n - 1;
    for (size_t i = 0; i < w->phases.n; i++) {
        const json_t *t;
        bool open = false;
        json_arr_foreach(json_get_arr(w->phases.v[i], "tasks"), k, t) if (!closed_status(json_get_str(t, "status"))) open = true;
        if (open) {
            active = i;
            break;
        }
    }
    size_t base = g_th.expanded ? 0 : active;
    size_t end = g_th.expanded ? w->phases.n : MIN(w->phases.n, base + 1 + FOLLOWING_STAGES);
    for (size_t i = base; i < end; i++) {
        stage_t s = {0};
        s.phase = w->phases.v[i];
        s.index = i;
        char *nm = for_display(json_get_str(s.phase, "name"));
        if (w->multi) {
            char *r = roman((int)i + 1);
            s.name = xasprintf("%s. %s", r, nm);
            free(r);
            free(nm);
        } else {
            s.name = json_get_str(s.phase, "name") ? xstrdup(json_get_str(s.phase, "name")) : xstrdup("");
            free(nm);
        }
        s.active = i == active;
        s.open = g_th.expanded || s.active;
        const json_t *tasks = json_get_arr(s.phase, "tasks"), *t;
        s.total = json_len(tasks);
        json_arr_foreach(tasks, k, t) if (closed_status(json_get_str(t, "status"))) s.closed++;
        if (s.open) {
            if (g_th.expanded) json_arr_foreach(tasks, k, t) vec_push(&s.items, t);
            else select_collapsed(w, tasks, ACTIVE_TASKS, &s.items, &s.summary);
        }
        vec_push(&w->stages, s);
    }
    w->hidden_stages = w->phases.n - end;
    for (size_t i = 0; i < w->phases.n; i++) {
        const json_t *t;
        json_arr_foreach(json_get_arr(w->phases.v[i], "tasks"), k, t) {
            w->total++;
            if (closed_status(json_get_str(t, "status"))) w->closed++;
        }
    }
    return true;
}

static void free_window(window_t *w) {
    for (size_t i = 0; i < w->stages.n; i++) {
        free(w->stages.v[i].name);
        free(w->stages.v[i].summary);
        vec_free(&w->stages.v[i].items);
    }
    vec_free(&w->stages);
    vec_free(&w->phases);
    strvec_free(&w->descriptions);
}

/* ---------- terminal look (ui/styles/dock/todo.ts) ---------- */

static char *fgs(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

static char *strong_accent(const char *s) {
    char *f = fgs(TUI_TC_ACCENT, s), *b = tui_bold(f);
    free(f);
    return b;
}

/* noteMarker: ` ⁺N` in dim italic */
static char *note_marker(size_t count) {
    if (!count) return xstrdup("");
    static const char *const SUP[] = {"\xe2\x81\xb0", "\xc2\xb9", "\xc2\xb2", "\xc2\xb3", "\xe2\x81\xb4",
                                      "\xe2\x81\xb5", "\xe2\x81\xb6", "\xe2\x81\xb7", "\xe2\x81\xb8", "\xe2\x81\xb9"};
    char digits[24];
    snprintf(digits, sizeof digits, "%zu", count);
    sb_t b = SB_INIT;
    sb_append(&b, " \xe2\x81\xba");
    for (const char *p = digits; *p; p++) sb_append(&b, SUP[*p - '0']);
    char *d = fgs(TUI_TC_DIM, sb_cstr(&b)), *r = tui_italic(d);
    free(d);
    sb_free(&b);
    return r;
}

/* todoLine: box and text in the task's status color, then its note marker */
static char *todo_line(const json_t *t, bool is_matched) {
    const char *st = json_get_str(t, "status");
    const char *unchecked = tui_sym("checkbox.unchecked");
    char *content = tc_replace_tabs(json_get_str(t, "content") ? json_get_str(t, "content") : "");
    char *marker = note_marker(json_len(json_get(t, "notes")));
    char *inner, *col;
    if (str_eq(st, "completed")) {
        inner = xasprintf("%s \x1b[9m%s\x1b[29m", tui_sym("checkbox.checked"), content);
        col = fgs(TUI_TC_SUCCESS, inner);
    } else if (str_eq(st, "abandoned")) {
        inner = xasprintf("%s \x1b[9m%s\x1b[29m", unchecked, content);
        col = fgs(TUI_TC_ERROR, inner);
    } else {
        inner = xasprintf("%s %s", unchecked, content);
        col = fgs(str_eq(st, "in_progress") || is_matched ? TUI_TC_ACCENT : TUI_TC_DIM, inner);
    }
    char *r = xasprintf("%s%s", col, marker);
    free(inner), free(col), free(content), free(marker);
    return r;
}

typedef struct {
    char *lead, *hang, *body;
    int lead_width;
    bool opens;
} crow_t;

static void hud_rows(const window_t *w, int width, strvec_t *out) {
    VEC(crow_t) rows = {0};
    for (size_t i = 0; i < w->stages.n; i++) {
        const stage_t *s = &w->stages.v[i];
        char *pg = xasprintf(" \xc2\xb7 %zu/%zu", s->closed, s->total), *progress = fgs(TUI_TC_DIM, pg);
        char *name = s->active ? strong_accent(s->name) : fgs(TUI_TC_MUTED, s->name);
        vec_push(&rows, ((crow_t){xstrdup(""), xstrdup(""), xasprintf("%s%s", name, progress), 0, true}));
        free(pg), free(progress), free(name);
        if (!s->open) continue;
        strvec_t lines = {0};
        for (size_t k = 0; k < s->items.n; k++) strvec_push_own(&lines, todo_line(s->items.v[k], matched(w, s->items.v[k])));
        if (s->summary) strvec_push_own(&lines, fgs(TUI_TC_MUTED, s->summary));
        for (size_t k = 0; k < lines.n; k++) {
            bool last = k + 1 == lines.n;
            const char *branch = tui_sym(last ? "tree.last" : "tree.branch");
            int bw = tui_visible_width(branch) + 1;
            char *db = fgs(TUI_TC_DIM, branch), *lead = xasprintf("%s ", db);
            char *hang;
            if (last) {
                hang = xasprintf("%*s", bw, "");
            } else {
                char *dv = fgs(TUI_TC_DIM, tui_sym("tree.vertical"));
                hang = xasprintf("%s%*s", dv, bw - 1, "");
                free(dv);
            }
            vec_push(&rows, ((crow_t){lead, hang, xstrdup(lines.v[k]), bw, false}));
            free(db);
        }
        strvec_free(&lines);
    }
    if (w->hidden_stages) {
        char *m = tc_more_items((int64_t)w->hidden_stages, "stage");
        vec_push(&rows, ((crow_t){xstrdup(""), xstrdup(""), fgs(TUI_TC_MUTED, m), 0, true}));
        free(m);
    }
    const char *vertical = tui_sym("tree.vertical");
    int path = (int)rows.n + TAIL;
    int filled = (int)lround((double)w->closed / (double)w->total * path);
    if (w->closed > 0) filled = MAX(filled, 1);
    if (w->closed < w->total) filled = MIN(filled, path - 1);
    int px = tui_padding_x(1);
    int cw = MAX(1, width - 2 * px);
    strvec_push(out, "");
    char *todo = strong_accent("TODO");
    strvec_push_own(out, xasprintf("%*s%s", px, "", todo));
    free(todo);
    for (size_t i = 0; i < rows.n; i++) {
        tui_tc_t color = (int)i < filled ? TUI_TC_ACCENT : TUI_TC_DIM;
        char *sp = rows.v[i].opens ? xasprintf("%s ", tui_sym("tree.branch")) : xasprintf("%s  ", vertical);
        char *spc = fgs(color, sp), *spine = xasprintf(" %s", spc);
        char *vh = xasprintf("%s  ", vertical), *vhc = fgs(color, vh), *spine_hang = xasprintf(" %s", vhc);
        int room = MAX(1, cw - tui_visible_width(spine) - rows.v[i].lead_width);
        strvec_t wl = {0};
        tui_wrap_text_with_ansi(rows.v[i].body, room, &wl);
        for (size_t k = 0; k < wl.n; k++)
            strvec_push_own(out, xasprintf("%*s%s%s%s", px, "", k ? spine_hang : spine, k ? rows.v[i].hang : rows.v[i].lead, wl.v[k]));
        strvec_free(&wl);
        free(sp), free(spc), free(spine), free(vh), free(vhc), free(spine_hang);
        free(rows.v[i].lead), free(rows.v[i].hang), free(rows.v[i].body);
    }
    int tail_filled = MAX(0, MIN(filled - (int)rows.n, TAIL));
    sb_t a = SB_INIT, d = SB_INIT;
    for (int k = 0; k < TAIL; k++) sb_append(k < tail_filled ? &a : &d, k ? tui_sym("tree.horizontal") : tui_sym("tree.hook"));
    char *ac = fgs(TUI_TC_ACCENT, sb_cstr(&a)), *dc = fgs(TUI_TC_DIM, sb_cstr(&d));
    strvec_push_own(out, xasprintf("%*s %s%s", px, "", ac, dc));
    free(ac), free(dc);
    sb_free(&a), sb_free(&d);
    vec_free(&rows);
}

static bool compact_terminal(ui_t *u) {
    tui_term_t *t = u->tui ? tui_term(u->tui) : NULL;
    return t && t->rows > 0 && t->rows < TODO_COMPACT_ROWS;
}

/* todoCompactLine: `TODO 2/5 · ☐ next task` (or `☑ done`); NULL when the HUD is not folded into the status row */
char *ui_todo_compact_line(ui_t *u) {
    if (!compact_terminal(u)) return NULL;
    window_t w;
    if (!build_window(&w)) {
        free_window(&w);
        return NULL;
    }
    char *todo = strong_accent("TODO"), *cnt = xasprintf("%zu/%zu", w.closed, w.total), *dcnt = fgs(TUI_TC_DIM, cnt);
    const json_t *next = NULL, *pending = NULL;
    for (size_t i = 0; i < w.phases.n && !next; i++) {
        const json_t *t;
        json_arr_foreach(json_get_arr(w.phases.v[i], "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            if (str_eq(st, "in_progress")) {
                next = t;
                break;
            }
            if (!pending && str_eq(st, "pending")) pending = t;
        }
    }
    if (!next) next = pending;
    char *task;
    if (next) {
        task = todo_line(next, matched(&w, next));
    } else {
        char *x = xasprintf("%s done", tui_sym("checkbox.checked"));
        task = fgs(TUI_TC_SUCCESS, x);
        free(x);
    }
    char *dot = fgs(TUI_TC_DIM, "\xc2\xb7");
    char *r = xasprintf("%s %s %s %s", todo, dcnt, dot, task);
    free(todo), free(cnt), free(dcnt), free(task), free(dot);
    free_window(&w);
    return r;
}

/* todoChecklistPhases and TodoChecklist */
tui_node_t *dock_todo_checklist(void) {
    window_t w;
    if (!build_window(&w)) {
        free_window(&w);
        return NULL;
    }
    json_t *phases = json_arr();
    for (size_t i = 0; i < w.phases.n; i++) {
        const json_t *tasks = json_get_arr(w.phases.v[i], "tasks"), *t;
        json_t *phase = json_obj(), *items = json_arr();
        char *name = tc_clean_text(json_get_str(w.phases.v[i], "name")), *number = w.multi ? roman((int)i + 1) : NULL;
        size_t closed = 0;
        json_arr_foreach(tasks, k, t) {
            const char *st = json_get_str(t, "status");
            const json_t *notes = json_get_arr(t, "notes"), *note = json_len(notes) ? json_at(notes, json_len(notes) - 1) : NULL;
            json_t *item = json_obj();
            json_set(item, "id", json_str_own(xasprintf("%zu.%zu", i, k)));
            json_set(item, "text", json_str_own(tc_clean_text(json_get_str(t, "content"))));
            json_set_str(item, "status", str_eq(st, "completed") ? "done" : str_eq(st, "abandoned") ? "dropped" : active_task(&w, t) ? "active" : "pending");
            if (json_is_str(note)) json_set(item, "note", json_str_own(tc_clean_text(json_sv(note))));
            json_push(items, item);
            closed += closed_status(st);
        }
        json_set(phase, "id", json_str_own(xasprintf("%zu", i)));
        json_set(phase, "title", json_str_own(number ? xasprintf("%s. %s", number, name) : xstrdup(name)));
        if (closed == json_len(tasks)) json_set_bool(phase, "collapsed", true);
        json_set(phase, "items", items);
        json_push(phases, phase);
        free(number);
        free(name);
    }
    free_window(&w);
    tui_node_t *n = msg_node(NULL, "checklist", "todo", "omp.hud.todo");
    tui_node_set(n, "phases", phases);
    tui_node_set_str(n, "mode", "hud");
    return n;
}

static void hud_render(tui_component_t *c, int width, strvec_t *out) {
    ui_t *u = c->user;
    if (compact_terminal(u)) return;
    window_t w;
    if (build_window(&w)) hud_rows(&w, width, out);
    free_window(&w);
}

static const tui_component_vt TODOHUD_VT = {"todo-hud", hud_render, NULL, NULL, NULL};

tui_component_t *ui_todo_hud_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &TODOHUD_VT);
    c->user = u;
    return c;
}
