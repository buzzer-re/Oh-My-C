/* rewind.c - the Esc-Esc / /branch rewind selector (port of omp overlays/rewind-selector.ts over
 * chat/transcript-outline.ts and chat/transcript-browser.ts, as shipped in omp 18.14.2).
 *
 * A fullscreen page on the alternate screen: the current branch replayed as the transcript renders it,
 * framed by rules with a "↶ Rewind · pick the point to continue from" header and a key-hint footer, and a
 * dotted outline (╭┄╮ ┆ ╰┄╯) around the transcript item the rewind would land on. Tool results fold into
 * the turn that rendered their call; entries that render nothing are never outlined.
 *
 * Up/Down step through items, Left/Right jump between user turns, or - when the outlined turn has sibling
 * branches in the session tree - slide a camera over a strip of half-width columns (current path first,
 * each alternate branch's latest path beside it). `f` filters the current path by words (Esc leaves the
 * filter, keeping the selection), `a` loads turns older than the 600-entry replay window, the expand key
 * toggles tool output, Enter rewinds, Esc cancels. PgUp/PgDn/Home/End/Shift+arrows and the wheel scroll
 * without moving the selection. A Tern terminal shows it as a page of the session's own blocks (overlays/rewind_selector.c). */
#include "ui/rewind.h"

#include "ui/copysel.h"
#include "tui/native/backend.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>

#define RECENT_LIMIT 600
#define STRIP_GAP 2
#define SLIDE_MS 160
#define FAST_SCROLL 5
#define ESCAPE_GESTURE_MS 500

typedef ui_tx_target_t target_t;
typedef ui_tx_targets_t targets_t;
typedef ui_tx_rows_t rows_t;
typedef ui_tx_composed_t composed_t;

typedef rw_column_t column_t;
typedef rw_strip_t strip_t;

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

void ui_tx_rows_free(ui_tx_rows_t *r) {
    for (size_t i = 0; i < r->n; i++) strvec_free(&r->v[i]);
    vec_free(r);
}

void ui_tx_targets_free(ui_tx_targets_t *t) {
    for (size_t i = 0; i < t->n; i++) {
        free(t->v[i].entry_id), free(t->v[i].turn_id);
        vec_free(&t->v[i].ents);
    }
    vec_free(t);
}

#define rows_free ui_tx_rows_free
#define targets_free ui_tx_targets_free

/* ---------- entries ---------- */

bool ui_tx_is_transcript_entry(const json_t *e) {
    const char *t = json_get_str(e, "type");
    return str_eq(t, "message") || str_eq(t, "custom_message");
}

static bool user_initiator(const json_t *m) {
    const char *ct = json_get_str(m, "customType");
    return (str_eq(ct, "skill-prompt") || str_eq(ct, "collab-prompt")) && str_eq(json_get_str(m, "attribution"), "user");
}

bool ui_tx_is_user_request(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) {
        const json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        return str_eq(role, "user") || (str_eq(role, "custom") && user_initiator(m));
    }
    return str_eq(t, "custom_message") && user_initiator(e);
}

static char *text_of(const json_t *content, const char *sep) {
    if (json_is_str(content)) return xstrdup(json_sv(content));
    sb_t b = SB_INIT;
    const json_t *blk;
    bool first = true;
    json_arr_foreach(content, i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "text")) continue;
        if (!first) sb_append(&b, sep);
        sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
        first = false;
    }
    return sb_detach(&b);
}

/* isUserTurnEntry: a user message with prompt text, or a user-initiated custom message */
bool rewind_is_user_turn(const json_t *e) {
    if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(json_get(e, "message"), "role"), "user")) {
        char *t = text_of(json_get(json_get(e, "message"), "content"), "");
        bool any = false;
        for (char *p = t; *p; p++) any |= !isspace((unsigned char)*p);
        free(t);
        return any;
    }
    return ui_tx_is_user_request(e);
}

/* userTurnLabel: the prompt text on one line */
char *rewind_turn_label(const json_t *e) {
    const json_t *m = str_eq(json_get_str(e, "type"), "message") ? json_get(e, "message") : e;
    char *t = text_of(json_get(m, "content"), " ");
    sb_t b = SB_INIT;
    bool space = false;
    for (char *p = t; *p; p++) {
        if (isspace((unsigned char)*p)) space = b.len > 0;
        else {
            if (space) sb_putc(&b, ' ');
            space = false;
            sb_putc(&b, *p);
        }
    }
    free(t);
    return sb_detach(&b);
}

/* appendOutlineEntries: replay `entries` into `c`, returning the selectable targets */
void ui_tx_replay(ui_t *u, tui_container_t *c, const json_t *entries, ui_tx_targets_t *out) {
    size_t n = json_len(entries);
    size_t *ends = xmalloc((n ? n : 1) * sizeof *ends);
    size_t before = c->children.n;
    ui_chat_replay_into(u, c, entries, ends);
    for (size_t i = 0; i < n; i++) {
        const json_t *e = json_at(entries, i);
        size_t after = ends[i];
        target_t *prev = out->n ? &out->v[out->n - 1] : NULL;
        if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(json_get(e, "message"), "role"), "toolResult") &&
            prev) {
            free(prev->entry_id);
            prev->entry_id = xstrdup(json_get_str(e, "id"));
            vec_push(&prev->ents, i);
            if (after > prev->end) prev->end = after;
        } else if (before < after) {
            target_t t = {xstrdup(json_get_str(e, "id")), xstrdup(json_get_str(e, "id")), rewind_is_user_turn(e), before, after, {0}};
            vec_push(&t.ents, i);
            vec_push(out, t);
        }
        before = after;
    }
    free(ends);
}

/* opensTurn: any message but a tool result (which folds into the call before it), or a custom message */
static bool opens_turn(const json_t *e) {
    if (str_eq(json_get_str(e, "type"), "message")) return !str_eq(json_get_str(json_get(e, "message"), "role"), "toolResult");
    const json_t *c = json_get(e, "content");
    return json_is_str(c) || json_is_arr(c);
}

/* recentTranscriptEntries: at most the last 600 entries, from the first that opens a turn; only when the whole window
 * is tool results does it reach back to the call they belong to (omp fcbaeb90e2) */
json_t *ui_tx_recent_entries(const json_t *entries) {
    size_t n = json_len(entries);
    size_t from = 0;
    if (n > RECENT_LIMIT) {
        size_t cut = n - RECENT_LIMIT;
        bool found = false;
        for (size_t i = cut; i < n && !found; i++)
            if (opens_turn(json_at(entries, i))) from = i, found = true;
        for (size_t i = cut; !found && i-- > 1;)
            if (opens_turn(json_at(entries, i))) from = i, found = true;
    }
    json_t *out = json_arr();
    for (size_t i = from; i < n; i++) json_push(out, json_clone(json_at(entries, i)));
    return out;
}

static void texts_free(rewind_t *r) {
    for (size_t i = 0; r->texts && i < r->targets.n; i++) free(r->texts[i]);
    free(r->texts);
}

/* `r->tail` keeps the entries drawn, NULL: all of them */
static void load_main(rewind_t *r, json_t *entries) {
    if (r->main) tui_component_destroy(&r->main->base);
    json_t *old = r->tail;
    r->tail = entries == r->entries ? NULL : json_ref(entries);
    json_free(old);
    texts_free(r);
    targets_free(&r->targets);
    memset(&r->targets, 0, sizeof r->targets);
    r->main = tui_container_new();
    ui_tx_replay(r->u, r->main, entries, &r->targets);
    r->texts = xcalloc(MAX(1, r->targets.n), sizeof *r->texts);
    free(r->visible);
    r->visible = NULL;
}

/* loadFullHistory: replay the whole branch, keeping the outline on the same turn */
static void load_full(rewind_t *r) {
    if (!r->truncated) return;
    char *sel = r->targets.n ? xstrdup(r->targets.v[r->selected].turn_id) : NULL;
    load_main(r, r->entries);
    r->truncated = false;
    r->typing = false; /* the indices shift */
    rows_free(&r->main_rows);
    memset(&r->main_rows, 0, sizeof r->main_rows);
    ssize_t found = -1;
    for (size_t i = 0; sel && i < r->targets.n; i++)
        if (str_eq(r->targets.v[i].turn_id, sel)) found = (ssize_t)i;
    r->selected = found >= 0 ? (size_t)found : r->targets.n ? r->targets.n - 1 : 0;
    free(sel);
}

/* ---------- branch strip ---------- */

static void strip_free(strip_t *s) {
    for (size_t i = 0; i < s->cols.n; i++) {
        column_t *c = s->cols.v[i];
        tui_component_destroy(&c->c->base);
        targets_free(&c->targets);
        free(c->root_id), free(c->label), free(c);
    }
    vec_free(&s->cols);
    free(s->turn_id);
}

/* #siblingBranchPaths: every other child of the turn's parent, each unrolled along its latest children */
static json_t *sibling_paths(rewind_t *r, const char *entry_id, strvec_t *roots) {
    session_t *s = r->u->app->session;
    json_t *paths = json_arr();
    const json_t *entry = s ? session_get(s, entry_id) : NULL;
    if (!entry) return paths;
    const char *parent = json_get_str(entry, "parentId");
    const json_t *e;
    json_arr_foreach(s->entries, i, e) {
        if (str_eq(json_get_str(e, "id"), entry_id) || !str_eq(json_get_str(e, "parentId"), parent)) continue;
        if (!parent && json_get_str(e, "parentId")) continue;
        json_t *path = json_arr();
        const json_t *node = e;
        for (size_t guard = 0; node && guard <= json_len(s->entries); guard++) {
            if (ui_tx_is_transcript_entry(node)) json_push(path, json_clone(node));
            const json_t *last = NULL, *c;
            json_arr_foreach(s->entries, k, c) if (str_eq(json_get_str(c, "parentId"), json_get_str(node, "id"))) last = c;
            node = last;
        }
        if (json_len(path)) {
            json_push(paths, path);
            strvec_push(roots, json_get_str(e, "id"));
        } else json_free(path);
    }
    return paths;
}

/* a fork column's head label, counting the branches that end under its turn when there are several (omp ba90fc9fbe) */
char *rewind_counted(rewind_t *r, const char *label, const char *root_id) {
    session_t *s = r->u->app->session;
    if (!r->leaves_counted && s) {
        hmap_init(&r->leaves_under);
        ct_leaf_counts(s->entries, s->leaf_id, &r->leaves_under);
        r->leaves_counted = true;
    }
    uintptr_t n = r->leaves_counted && root_id ? (uintptr_t)hmap_get(&r->leaves_under, root_id) : 0;
    return n > 1 ? xasprintf("%s%s%zu branches", label, tui_sym("sep.dot"), (size_t)n) : xstrdup(label);
}

static strip_t *strip_columns(rewind_t *r) {
    if (!r->targets.n) return NULL;
    const char *turn = r->targets.v[r->selected].turn_id;
    for (size_t i = 0; i < r->strips.n; i++)
        if (str_eq(r->strips.v[i].turn_id, turn)) return &r->strips.v[i];
    strip_t st = {xstrdup(turn), {0}};
    strvec_t roots = {0};
    json_t *paths = sibling_paths(r, turn, &roots);
    const json_t *p;
    json_arr_foreach(paths, i, p) {
        column_t *c = xcalloc(1, sizeof *c);
        c->root_id = xstrdup(roots.v[i]);
        c->c = tui_container_new();
        ui_tx_replay(r->u, c->c, p, &c->targets);
        const json_t *e;
        json_arr_foreach(p, k, e) if (!c->label && rewind_is_user_turn(e)) {
            char *l = rewind_turn_label(e);
            if (*l) c->label = l;
            else free(l);
        }
        char *l = rewind_counted(r, c->label ? c->label : c->root_id, c->root_id);
        free(c->label);
        c->label = l;
        vec_push(&st.cols, c);
    }
    json_free(paths);
    strvec_free(&roots);
    vec_push(&r->strips, st);
    return &r->strips.v[r->strips.n - 1];
}

static size_t strip_count(rewind_t *r) {
    strip_t *s = strip_columns(r);
    return s ? s->cols.n : 0;
}

static void stop_slide(rewind_t *r) {
    r->sliding = false;
    if (r->timer) tui_remove_timer(r->u->tui, r->timer);
    r->timer = 0;
}

static double slide_position(rewind_t *r, int64_t now) {
    if (!r->sliding) return (double)r->active;
    double t = MIN(1.0, (double)(now - r->slide_start) / SLIDE_MS);
    double eased = 1 - pow(1 - t, 3);
    return r->slide_from + (r->slide_to - r->slide_from) * eased;
}

static void slide_tick(void *ud) {
    rewind_t *r = ud;
    if (!r->sliding || mono_ms() - r->slide_start >= SLIDE_MS) stop_slide(r);
    tui_request_render(r->u->tui);
}

static void slide_to(rewind_t *r, size_t variant) {
    int64_t now = mono_ms();
    double from = slide_position(r, now);
    r->slide_from = from;
    r->slide_to = (double)variant;
    r->slide_start = now;
    r->sliding = true;
    r->active = variant;
    if (!r->timer) r->timer = tui_add_timer(r->u->tui, 16, true, slide_tick, r);
}

/* ---------- rows and outline composition (transcript-outline.ts) ---------- */

/* `!/\S/.test(row)` on the raw row: escape sequences count as content, so a padded bubble row is not blank */
static bool blank_row(const char *s) {
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* rendered rows of each child at `w` columns as the component draws them (prompt zone marks dropped) */
void ui_tx_render_children(ui_t *u, bool expanded, tui_container_t *c, size_t from, size_t to, int w, ui_tx_rows_t *out) {
    bool saved = u->expand_tools;
    u->expand_tools = expanded;
    for (size_t i = from; i < to && i < c->children.n; i++) {
        strvec_t raw = {0}, rows = {0};
        tui_component_render(c->children.v[i], w, &raw);
        size_t a = 0, b = raw.n;
        for (size_t k = a; k < b; k++) {
            sb_t o = SB_INIT;
            for (const char *p = raw.v[k]; *p;) {
                if (!strncmp(p, "\x1b]133;", 6)) {
                    const char *e = p + 6;
                    while (*e && *e != '\x07' && !(e[0] == '\x1b' && e[1] == '\\')) e++;
                    p = *e == '\x07' ? e + 1 : *e ? e + 2 : e;
                    continue;
                }
                sb_putc(&o, *p++);
            }
            strvec_push_own(&rows, sb_detach(&o));
        }
        strvec_free(&raw);
        /* ToolExecutionComponent pads its card with a plain blank row above and below (Box(0, 1)); the live
         * transcript strips those edges, the replica keeps them. Read groups have no padding, and a user
         * `!cmd` / `$ code` run (BashExecutionComponent: border, content, border) none either. */
        tui_component_t *ch = c->children.v[i];
        if (str_eq(ch->vt->name, "message") && rows.n) {
            msgview_t *v = (msgview_t *)ch;
            if ((v->kind == MV_TOOL || v->kind == MV_BASH) && !str_eq(v->tool_name, "read")) {
                size_t lo = 0, hi = rows.n;
                while (lo < hi && !*rows.v[lo]) lo++;
                while (hi > lo && !*rows.v[hi - 1]) hi--;
                bool pad = v->kind == MV_TOOL;
                strvec_t padded = {0};
                if (pad) strvec_push(&padded, "");
                for (size_t k = lo; k < hi; k++) strvec_push(&padded, rows.v[k]);
                if (pad) strvec_push(&padded, "");
                strvec_free(&rows);
                rows = padded;
            }
        }
        vec_push(out, rows);
    }
    u->expand_tools = saved;
}

#define render_children(r, ...) ui_tx_render_children((r)->u, (r)->expanded, __VA_ARGS__)

bool ui_tx_target_visible(const ui_tx_rows_t *rows, size_t base, const ui_tx_target_t *t) {
    for (size_t i = t->start; i < t->end; i++) {
        if (i < base || i - base >= rows->n) continue;
        const strvec_t *cr = &rows->v[i - base];
        for (size_t k = 0; k < cr->n; k++)
            if (!blank_row(cr->v[k])) return true;
    }
    return false;
}

/* outlineRule: dotted rule with rounded corners; a caption sits bold at the right end */
static char *outline_rule(const char *left, const char *right, int inner, tui_tc_t tc, const char *caption) {
    char *label = caption && *caption ? xasprintf(" %s ", caption) : xstrdup("");
    sb_t b = SB_INIT;
    sb_append(&b, left);
    sb_repeat(&b, "\xe2\x94\x84", MAX(0, inner + 2 - tui_visible_width(label))); /* ┄, whatever the preset */
    char *head = S(tc, sb_cstr(&b));
    char *lab = *label ? S(tc, label) : xstrdup(""), *bl = *label ? tui_bold(lab) : xstrdup("");
    char *tail = S(tc, right);
    char *r = xasprintf("%s%s%s", head, bl, tail);
    sb_free(&b);
    free(label), free(head), free(lab), free(bl), free(tail);
    return r;
}

void ui_tx_outline_rows(const strvec_t *rows, size_t from, size_t to, int inner, tui_tc_t tc, const char *caption,
                        strvec_t *out) {
    char *vert = S(tc, "\xe2\x94\x86"); /* ┆ */
    strvec_push_own(out, outline_rule("\xe2\x95\xad", "\xe2\x95\xae", inner, tc, caption));
    for (size_t k = from; k < to && k < rows->n; k++) {
        char *tr = tui_truncate_to_width(rows->v[k], inner, NULL), *pad = tui_pad_to_width(tr, inner);
        strvec_push_own(out, xasprintf("%s %s %s", vert, inner > 0 ? pad : "", vert));
        free(tr), free(pad);
    }
    strvec_push_own(out, outline_rule("\xe2\x95\xb0", "\xe2\x95\xaf", inner, tc, NULL));
    free(vert);
}

/* composeOutlineColumn over rows[from, to) (rows indexed from `base`) */
void ui_tx_compose(const ui_tx_rows_t *rows, size_t base, size_t from, size_t to, const ui_tx_target_t *targets,
                   ssize_t sel, int col_w, const strvec_t *header, tui_tc_t tc, const char *caption,
                   ui_tx_composed_t *out) {
    int inner = MAX(10, col_w - 4);
    memset(out, 0, sizeof *out);
    out->sel_start = out->sel_end = -1;
    if (header)
        for (size_t i = 0; i < header->n; i++) strvec_push(&out->lines, header->v[i]);
    const target_t *t = sel >= 0 ? &targets[sel] : NULL;
    for (size_t idx = from; idx < to; idx++) {
        if (t && idx == t->start && t->end <= to) {
            strvec_t seg = {0};
            for (size_t c = t->start; c < t->end; c++)
                if (c >= base && c - base < rows->n)
                    for (size_t k = 0; k < rows->v[c - base].n; k++) strvec_push(&seg, rows->v[c - base].v[k]);
            size_t head = 0, tail = seg.n;
            while (head < tail && blank_row(seg.v[head])) head++;
            while (tail > head && blank_row(seg.v[tail - 1])) tail--;
            for (size_t k = 0; k < head; k++) strvec_push(&out->lines, "");
            out->sel_start = (int)out->lines.n;
            ui_tx_outline_rows(&seg, head, tail, inner, tc, caption, &out->lines);
            out->sel_end = (int)out->lines.n;
            for (size_t k = tail; k < seg.n; k++) strvec_push(&out->lines, "");
            strvec_free(&seg);
            idx = t->end - 1;
            continue;
        }
        if (idx < base || idx - base >= rows->n) continue;
        const strvec_t *cr = &rows->v[idx - base];
        for (size_t k = 0; k < cr->n; k++)
            strvec_push_own(&out->lines, *cr->v[k] ? xasprintf("  %s", cr->v[k]) : xstrdup(""));
    }
}

#define compose(rows, base, from, to, targets, sel, col_w, header, out) \
    ui_tx_compose(rows, base, from, to, targets, sel, col_w, header, TUI_TC_ACCENT, NULL, out)

/* positionRail: `… ○ ◉ ○ …` centred */
static char *position_rail(size_t count, size_t active, bool more_left, bool more_right, int width) {
    sb_t b = SB_INIT;
    if (more_left) {
        char *d = S(TUI_TC_DIM, "\xe2\x80\xa6 ");
        sb_append(&b, d);
        free(d);
    } else sb_append(&b, "  ");
    for (size_t i = 0; i < count; i++) {
        char *d = i == active ? S(TUI_TC_ACCENT, tui_sym("radio.selected")) : S(TUI_TC_DIM, tui_sym("radio.unselected"));
        if (i) sb_putc(&b, ' ');
        sb_append(&b, d);
        free(d);
    }
    if (more_right) {
        char *d = S(TUI_TC_DIM, " \xe2\x80\xa6");
        sb_append(&b, d);
        free(d);
    }
    int pad = MAX(0, (width - tui_visible_width(sb_cstr(&b))) / 2);
    sb_t o = SB_INIT;
    tui_sb_spaces(&o, pad);
    sb_append(&o, sb_cstr(&b));
    sb_free(&b);
    return sb_detach(&o);
}

static void column_header(rewind_t *r, size_t index, size_t count, const char *label, int col_w, strvec_t *out) {
    char *cap = xasprintf("%s %zu/%zu %s %s", tui_sym("icon.branch"), index + 1, count, tui_sym("sep.dot"), label);
    char *tr = tui_truncate_to_width(cap, MAX(0, col_w - 2), NULL);
    char *c = S(index == r->active ? TUI_TC_ACCENT : TUI_TC_DIM, tr);
    strvec_push_own(out, xasprintf(" %s", c));
    strvec_push(out, "");
    free(cap), free(tr), free(c);
}

/* ---------- filter ---------- */

static bool word_char(unsigned char c) { return isalnum(c) || c == '_' || c >= 0x80; }

/* Latin/digit words as whole words, others as substrings */
static bool word_in(const char *hay, const char *word) {
    bool latin = true;
    for (const unsigned char *p = (const unsigned char *)word; *p; p++)
        if (!(isalnum(*p) || *p == '_')) latin = false;
    size_t wl = strlen(word);
    for (const char *p = strstr(hay, word); p; p = strstr(p + 1, word)) {
        if (!latin) return true;
        bool before = p > hay && word_char((unsigned char)p[-1]);
        bool after = word_char((unsigned char)p[wl]);
        if (!before && !after) return true;
    }
    return false;
}

strvec_t turn_filter_words(const char *query) {
    strvec_t words = {0};
    char *q = str_lower(query);
    for (char *w = strtok(q, " \t\r\n"); w; w = strtok(NULL, " \t\r\n")) strvec_push(&words, w);
    free(q);
    return words;
}

bool turn_filter_match(const char *hay, const strvec_t *words) {
    for (size_t i = 0; i < words->n; i++)
        if (!word_in(hay, words->v[i])) return false;
    return true;
}

size_t turn_filter_rest(const bool *hit, size_t n, size_t from) {
    if (from < n && hit[from]) return from;
    for (size_t i = MIN(from, n); i-- > 0;)
        if (hit[i]) return i;
    for (size_t i = n; i-- > 0;)
        if (hit[i]) return i;
    return from;
}

static bool main_selectable(const rewind_t *r, size_t i) { return !r->visible || r->visible[i]; }

/* whether each target matches the query; the count, `out` per target (owned) */
static size_t filter_matches(rewind_t *r, bool **out) {
    strvec_t words = turn_filter_words(ui_input_value(&r->filter));
    const json_t *entries = r->tail ? r->tail : r->entries;
    bool *hit = xcalloc(MAX(1, r->targets.n), sizeof *hit);
    size_t n = 0;
    for (size_t i = 0; i < r->targets.n; i++) {
        const target_t *t = &r->targets.v[i];
        if (!main_selectable(r, i)) continue;
        if (words.n && !r->texts[i]) r->texts[i] = copy_search_text(entries, t->ents.v, t->ents.n);
        hit[i] = !words.n || turn_filter_match(r->texts[i], &words);
        n += hit[i];
    }
    strvec_free(&words);
    *out = hit;
    return n;
}

/* ---------- movement ---------- */

static void move(rewind_t *r, int delta, bool users_only) {
    for (ssize_t i = (ssize_t)r->selected + delta; i >= 0 && i < (ssize_t)r->targets.n; i += delta) {
        if (main_selectable(r, (size_t)i) && (!users_only || r->targets.v[i].user)) {
            r->selected = (size_t)i;
            r->active = 0;
            r->sib_sel = 0;
            stop_slide(r);
            return;
        }
    }
    if (delta < 0 && r->truncated) {
        load_full(r);
        move(r, delta, users_only);
    }
}

static void move_vertical(rewind_t *r, int delta) {
    if (r->active > 0) {
        strip_t *s = strip_columns(r);
        column_t *c = s && r->active - 1 < s->cols.n ? s->cols.v[r->active - 1] : NULL;
        ssize_t n = c ? (ssize_t)c->targets.n : 0;
        ssize_t i = (ssize_t)r->sib_sel + delta;
        while (i >= 0 && i < n && r->sib_visible && (size_t)i < r->nsib_visible && !r->sib_visible[i]) i += delta;
        if (i >= 0 && i < n) r->sib_sel = (size_t)i;
        else if (delta < 0) {
            r->active = 0;
            r->sib_sel = 0;
            stop_slide(r);
            move(r, -1, false);
        }
        return;
    }
    move(r, delta, false);
}

static void step_filtered(rewind_t *r, int delta, bool users_only) {
    bool *hit;
    filter_matches(r, &hit);
    r->typing = false;
    ssize_t n = (ssize_t)r->targets.n, i = (ssize_t)r->selected + delta;
    while (i >= 0 && i < n && !(hit[i] && (!users_only || r->targets.v[i].user))) i += delta;
    free(hit);
    if (i >= 0 && i < n) r->selected = (size_t)i;
    else if (delta < 0 && r->truncated) { /* an open filter without a query still steps above the tail */
        load_full(r);
        step_filtered(r, delta, users_only);
    }
}

static void filter_changed(rewind_t *r) {
    const char *q = ui_input_value(&r->filter);
    if (q[strspn(q, " \t")]) load_full(r); /* a query searches the whole branch, not just the tail (omp fcbaeb90e2) */
    if (!r->typing) r->typed_from = r->selected;
    r->typing = true;
    bool *hit;
    filter_matches(r, &hit);
    r->selected = turn_filter_rest(hit, r->targets.n, r->typed_from);
    free(hit);
}

/* ---------- frame ---------- */

static char *hint_keys(const char *a, const char *b) {
    char *x = ui_editor_key(a), *y = ui_editor_key(b);
    char *r = xasprintf("%s/%s", x, y);
    free(x), free(y);
    return r;
}

static char *header_line(void) {
    char *b = tui_bold("Rewind"), *d = S(TUI_TC_DIM, "pick the point to continue from");
    char *r = xasprintf("%s %s%s%s", tui_sym("icon.rewind"), b, tui_sym("sep.dot"), d);
    free(b), free(d);
    return r;
}

/* the scroll view's reveal of the outlined range (margin 1, nearest) when its identity or geometry changed */
static void reveal(ui_tx_view_t *v, const char *id, int start, int end, int width, int height, int total) {
    if (!id || start < 0 || end <= start) return;
    if (v->anchor_id && str_eq(v->anchor_id, id) && v->anchor_start == start && v->anchor_end == end && v->anchor_w == width &&
        v->anchor_h == height && v->anchor_total == total)
        return;
    int b = MAX(0, start - 1), y = MIN(total, end + 1);
    int maxoff = MAX(0, total - height);
    v->offset = MAX(0, MIN(v->offset, maxoff));
    if (b < v->offset) v->offset = b;
    else if (y > v->offset + height) v->offset = MAX(b, y - 1) - height + 1;
    v->offset = MAX(0, MIN(v->offset, maxoff));
    free(v->anchor_id);
    v->anchor_id = xstrdup(id);
    v->anchor_start = start, v->anchor_end = end, v->anchor_w = width, v->anchor_h = height, v->anchor_total = total;
}

void ui_tx_view_free(ui_tx_view_t *v) {
    free(v->anchor_id);
    memset(v, 0, sizeof *v);
}

int ui_tx_body_height(int term_rows) { return MAX(3, term_rows - 2 - 3); }

void ui_tx_frame(ui_tx_view_t *v, int width, int term_rows, const char *header, const char *footer, const strvec_t *body,
                 const char *anchor, int sel_start, int sel_end, strvec_t *out) {
    int content_w = MAX(1, width - 1);
    int body_h = ui_tx_body_height(term_rows);
    reveal(v, anchor, sel_start, sel_end, content_w, body_h, (int)body->n);
    sb_t rule = SB_INIT;
    /* transcriptScreen: a literal `─` rule, and the outline's ╭┄╮ ┆ ╰┄╯, in every symbol preset (omp 19.2) */
    sb_repeat(&rule, "\xe2\x94\x80", MAX(1, width));
    char *border = S(TUI_TC_BORDER, sb_cstr(&rule));
    sb_free(&rule);
    char *ht = tui_truncate_to_width(header, MAX(0, width - 1), NULL), *ft = tui_truncate_to_width(footer, MAX(0, width - 1), NULL);
    strvec_push(out, border);
    strvec_push_own(out, xasprintf(" %s", ht));
    strvec_push(out, border);
    ui_scroll_view(body, body_h, &v->offset, width, out);
    strvec_push_own(out, xasprintf(" %s", ft));
    strvec_push(out, border);
    free(border), free(ht), free(ft);
}

bool ui_tx_scroll_key(ui_tx_view_t *v, int term_rows, const tui_key_t *k) {
    int page = MAX(1, MAX(3, term_rows - 5) - 1);
    if (tui_key_matches(k, "shift+up")) v->offset -= FAST_SCROLL;
    else if (tui_key_matches(k, "shift+down")) v->offset += FAST_SCROLL;
    else if (tui_key_matches(k, "pageup")) v->offset -= page;
    else if (tui_key_matches(k, "pagedown")) v->offset += page;
    else if (tui_key_matches(k, "home")) v->offset = 0;
    else if (tui_key_matches(k, "end")) v->offset = INT_MAX / 2;
    else return false;
    v->offset = MAX(0, v->offset);
    return true;
}

bool ui_tx_mouse(ui_tx_view_t *v, const tui_key_t *k, int *row, int *col) {
    const char *t = k->text;
    if (!t || strncmp(t, "\x1b[<", 3)) return false;
    int b = 0, x = 0, y = 0;
    char fin = 0;
    if (sscanf(t + 3, "%d;%d;%d%c", &b, &x, &y, &fin) < 3) return false;
    if ((b & 64) && !(b & 2)) {
        v->offset = MAX(0, v->offset + ((b & 1) ? 3 : -3));
        return false;
    }
    if (fin != 'M' || (b & ~(4 | 8 | 16)) != 0) return false; /* left press only */
    if (row) *row = y - 1;
    if (col) *col = x - 1;
    return true;
}

static int term_rows(rewind_t *r) {
    int rows = r->u->tui ? tui_term(r->u->tui)->rows : 40;
    return rows > 0 ? rows : 40;
}

static bool select_entry(rewind_t *r, const char *id) {
    for (size_t i = r->targets.n; i > 0; i--) {
        const target_t *t = &r->targets.v[i - 1];
        if (!str_eq(t->entry_id, id) && !str_eq(t->turn_id, id)) continue;
        r->selected = i - 1;
        return true;
    }
    return false;
}

/* the turns replayed for a text terminal; a Tern terminal's page has lanes of its own */
static void drawn_as_cells(rewind_t *r) {
    json_t *tail = json_ref(r->tail);
    load_main(r, tail);
    json_free(tail);
    r->selected = r->targets.n ? r->targets.n - 1 : 0;
    if (!r->start_at || select_entry(r, r->start_at) || !r->truncated) return;
    load_full(r);
    if (!select_entry(r, r->start_at)) r->selected = r->targets.n - 1;
}

static void rewind_render(tui_component_t *c, int width, strvec_t *out) {
    rewind_t *r = (rewind_t *)c;
    if (!r->main) drawn_as_cells(r);
    int content_w = MAX(1, width - 1);
    int child_w = MAX(10, content_w - 4);
    rows_free(&r->main_rows);
    memset(&r->main_rows, 0, sizeof r->main_rows);
    render_children(r, r->main, 0, r->main->children.n, child_w, &r->main_rows);
    /* adopt visibility: a selection that shows nothing moves to the nearest item that does */
    free(r->visible);
    r->visible = xcalloc(MAX(1, r->targets.n), sizeof *r->visible);
    for (size_t i = 0; i < r->targets.n; i++) r->visible[i] = ui_tx_target_visible(&r->main_rows, 0, &r->targets.v[i]);
    if (r->targets.n && !r->visible[r->selected]) {
        ssize_t pick = -1;
        for (ssize_t i = (ssize_t)r->selected - 1; i >= 0 && pick < 0; i--)
            if (r->visible[i]) pick = i;
        for (size_t i = r->selected + 1; i < r->targets.n && pick < 0; i++)
            if (r->visible[i]) pick = (ssize_t)i;
        if (pick >= 0) {
            r->selected = (size_t)pick;
            r->active = 0;
            r->sib_sel = 0;
        }
    }
    strvec_t body = {0};
    char *anchor = NULL;
    int sel_start = -1, sel_end = -1;
    char *footer;
    char *updown = hint_keys("tui.select.up", "tui.select.down");
    char *lr = xasprintf("%s/%s", tui_sym("key.left"), tui_sym("key.right"));
    {
        char *kl = tui_key_hint("left"), *kr = tui_key_hint("right");
        free(lr);
        lr = xasprintf("%s/%s", kl, kr);
        free(kl), free(kr);
    }
    char *kenter = tui_key_hint("enter"), *cancel = ui_editor_key("tui.select.cancel");
    if (r->filtering) {
        bool *hit;
        size_t matched = filter_matches(r, &hit);
        targets_t ft = {0};
        rows_t frows = {0};
        ssize_t fsel = -1;
        for (size_t i = 0; i < r->targets.n; i++) {
            if (!hit[i]) continue;
            const target_t *t = &r->targets.v[i];
            size_t start = frows.n;
            for (size_t k = t->start; k < t->end && k < r->main_rows.n; k++) {
                strvec_t copy = {0};
                for (size_t x = 0; x < r->main_rows.v[k].n; x++) strvec_push(&copy, r->main_rows.v[k].v[x]);
                vec_push(&frows, copy);
            }
            target_t nt = {NULL, NULL, t->user, start, frows.n, {0}};
            if (i == r->selected) fsel = (ssize_t)ft.n;
            vec_push(&ft, nt);
        }
        free(hit);
        composed_t comp;
        compose(&frows, 0, 0, frows.n, ft.v, fsel, content_w, NULL, &comp);
        const char *q = ui_input_value(&r->filter);
        if (matched) {
            body = comp.lines;
            memset(&comp.lines, 0, sizeof comp.lines);
        } else {
            char *typed = str_trim(q), *t = xasprintf("  No items match \"%s\"", typed);
            strvec_push_own(&body, S(TUI_TC_MUTED, t));
            free(t), free(typed);
        }
        strvec_free(&comp.lines);
        sel_start = comp.sel_start, sel_end = comp.sel_end;
        if (sel_start >= 0) anchor = xasprintf("rewind:filter:%s:%s", q, r->targets.n ? r->targets.v[r->selected].turn_id : "");
        char *count;
        if (!matched) count = S(TUI_TC_ERROR, "no matches");
        else {
            char *t = fsel >= 0 ? xasprintf("%zd/%zu", fsel + 1, matched) : xasprintf("-/%zu", matched);
            count = S(TUI_TC_DIM, t);
            free(t);
        }
        char *keys = xasprintf("%s step  %s user turns  %s rewind  %s show all", updown, lr, kenter, cancel);
        char *dk = S(TUI_TC_DIM, keys);
        char *prompt = S(TUI_TC_ACCENT, "filter:"), *pr = xasprintf("%s ", prompt);
        char *plain = xasprintf("filter: %s", q);
        char *in = ui_input_render(&r->filter, pr, tui_visible_width(plain) + 1, r->base.focused);
        footer = xasprintf("%s  %s  %s", in, count, dk);
        free(count), free(keys), free(dk), free(prompt), free(pr), free(plain), free(in);
        for (size_t i = 0; i < ft.n; i++) free(ft.v[i].entry_id), free(ft.v[i].turn_id);
        vec_free(&ft);
        rows_free(&frows);
    } else {
        strip_t *st = strip_columns(r);
        size_t ncols = st ? st->cols.n : 0;
        if (ncols && r->targets.n) {
            const target_t *anc = &r->targets.v[r->selected];
            int col_w = MAX(24, (content_w - STRIP_GAP) / 2);
            size_t count = ncols + 1;
            composed_t prefix;
            compose(&r->main_rows, 0, 0, anc->start, NULL, -1, content_w, NULL, &prefix);
            int cw = MAX(10, col_w - 4);
            VEC(composed_t) cols = {0};
            {
                rows_t suffix = {0};
                render_children(r, r->main, anc->start, r->main->children.n, cw, &suffix);
                targets_t sts = {0};
                for (size_t i = r->selected; i < r->targets.n; i++) {
                    target_t t = r->targets.v[i];
                    t.entry_id = t.turn_id = NULL;
                    t.start -= anc->start;
                    t.end -= anc->start;
                    vec_push(&sts, t);
                }
                strvec_t hdr = {0};
                char *cur = rewind_counted(r, "current", r->targets.v[r->selected].turn_id);
                column_header(r, 0, count, cur, col_w, &hdr);
                free(cur);
                composed_t c0;
                compose(&suffix, 0, 0, suffix.n, sts.v, r->active == 0 ? 0 : -1, col_w, &hdr, &c0);
                vec_push(&cols, c0);
                strvec_free(&hdr);
                vec_free(&sts);
                rows_free(&suffix);
            }
            for (size_t i = 0; i < ncols; i++) {
                column_t *col = st->cols.v[i];
                rows_t crow = {0};
                render_children(r, col->c, 0, col->c->children.n, cw, &crow);
                if (r->active == i + 1) {
                    free(r->sib_visible);
                    r->nsib_visible = col->targets.n;
                    r->sib_visible = xcalloc(MAX(1, col->targets.n), sizeof *r->sib_visible);
                    for (size_t k = 0; k < col->targets.n; k++) r->sib_visible[k] = ui_tx_target_visible(&crow, 0, &col->targets.v[k]);
                }
                strvec_t hdr = {0};
                column_header(r, i + 1, count, col->label, col_w, &hdr);
                composed_t cc;
                compose(&crow, 0, 0, crow.n, col->targets.v, r->active == i + 1 ? (ssize_t)r->sib_sel : -1, col_w, &hdr, &cc);
                vec_push(&cols, cc);
                strvec_free(&hdr);
                rows_free(&crow);
            }
            int stride = col_w + STRIP_GAP;
            int total_w = (int)count * col_w + (int)(count - 1) * STRIP_GAP;
            double pos = slide_position(r, mono_ms());
#define CAMERA_AT(p) MAX(0.0, MIN((p) * stride - (content_w - col_w) / 2.0, (double)MAX(0, total_w - content_w)))
            int camera = (int)floor(CAMERA_AT(pos));
            body = prefix.lines;
            if (count > 2) {
                double settled = CAMERA_AT((double)r->active);
                strvec_push_own(&body, position_rail(count, r->active, settled > 0.5, settled + content_w < total_w - 0.5, content_w));
                strvec_push(&body, "");
            }
#undef CAMERA_AT
            composed_t *act = &cols.v[r->active < cols.n ? r->active : 0];
            sel_start = act->sel_start >= 0 ? (int)body.n + act->sel_start : -1;
            sel_end = act->sel_end >= 0 ? (int)body.n + act->sel_end : -1;
            size_t height = 0;
            for (size_t i = 0; i < cols.n; i++) height = MAX(height, cols.v[i].lines.n);
            for (size_t row = 0; row < height; row++) {
                sb_t line = SB_INIT;
                int filled = 0;
                for (size_t i = 0; i < count; i++) {
                    int x0 = (int)i * stride - camera, x1 = x0 + col_w;
                    int v0 = MAX(0, x0), v1 = MIN(content_w, x1);
                    if (v1 <= v0) continue;
                    const char *src = row < cols.v[i].lines.n ? cols.v[i].lines.v[row] : "";
                    char *padded = tui_pad_to_width(src, col_w);
                    char *slice = tui_slice_cols(padded, v0 - x0, v1 - v0);
                    char *sp = tui_pad_to_width(slice, v1 - v0);
                    tui_sb_spaces(&line, MAX(0, v0 - filled));
                    sb_append(&line, sp);
                    filled = v1;
                    free(padded), free(slice), free(sp);
                }
                strvec_push_own(&body, sb_detach(&line));
            }
            for (size_t i = 0; i < cols.n; i++) strvec_free(&cols.v[i].lines);
            vec_free(&cols);
            const target_t *outlined = r->active > 0 && r->active - 1 < ncols && r->sib_sel < st->cols.v[r->active - 1]->targets.n
                                           ? &st->cols.v[r->active - 1]->targets.v[r->sib_sel]
                                           : NULL;
            if (sel_start >= 0) {
                if (r->active > 0)
                    anchor = xasprintf("rewind:sibling:%s:%s", st->cols.v[r->active - 1]->root_id,
                                       outlined ? outlined->entry_id : "");
                else anchor = xasprintf("rewind:main:%s", anc->turn_id);
            }
        } else {
            composed_t comp;
            compose(&r->main_rows, 0, 0, r->main_rows.n, r->targets.v, r->targets.n ? (ssize_t)r->selected : -1, content_w, NULL, &comp);
            body = comp.lines;
            sel_start = comp.sel_start, sel_end = comp.sel_end;
            if (sel_start >= 0) anchor = xasprintf("rewind:main:%s", r->targets.v[r->selected].turn_id);
        }
        char *pos = r->targets.n ? xasprintf("%zu/%zu  ", r->selected + 1, r->targets.n) : xstrdup("");
        char *lateral = xasprintf("%s %s", lr, ncols ? "branches" : "user turns");
        char *kf = tui_key_hint("f"), *ka = tui_key_hint("a"), *kx = ui_editor_key("app.tools.expand");
        if (!*kx) free(kx), kx = tui_key_hint("ctrl+o");
        char *earlier = r->truncated ? xasprintf("%s earlier turns  ", ka) : xstrdup("");
        char *keys = xasprintf("%s%s step  %s  %s filter  %s rewind  %s%s expand  %s cancel", pos, updown, lateral, kf, kenter,
                               earlier, kx, cancel);
        footer = S(TUI_TC_DIM, keys);
        free(pos), free(lateral), free(kf), free(ka), free(kx), free(earlier), free(keys);
    }
    free(updown), free(lr), free(kenter), free(cancel);

    /* TranscriptBrowser frame: rule, header, rule, body viewport, footer, rule */
    char *hdr = header_line();
    ui_tx_frame(&r->view, width, term_rows(r), hdr, footer, &body, anchor, sel_start, sel_end, out);
    free(anchor), free(hdr), free(footer);
    strvec_free(&body);
}

/* ---------- input ---------- */

void rewind_finish(rewind_t *r, const char *entry_id, int part) {
    if (r->done || !entry_id) return;
    r->done = true;
    if (r->cb.on_select) r->cb.on_select(r->cb.ud, entry_id, part);
}

void rewind_turn(rewind_t *r, const char *act, const char *entry_id) {
    if (r->done) return;
    r->done = true;
    if (r->cb.on_turn) r->cb.on_turn(r->cb.ud, act, entry_id);
}

void rewind_cancel(rewind_t *r) {
    if (r->done) return;
    r->done = true;
    if (r->cb.on_cancel) r->cb.on_cancel(r->cb.ud);
}

static bool scroll_key(rewind_t *r, const tui_key_t *k) { return ui_tx_scroll_key(&r->view, term_rows(r), k); }

static void mouse(rewind_t *r, const tui_key_t *k) { ui_tx_mouse(&r->view, k, NULL, NULL); }

static void filter_key(rewind_t *r, const tui_key_t *k) {
    if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "escape")) r->filtering = false;
    else if (tui_key_matches(k, "enter") || tui_key_matches(k, "ctrl+j")) {
        bool *hit;
        filter_matches(r, &hit);
        bool has = r->selected < r->targets.n && hit[r->selected];
        free(hit);
        if (has) rewind_finish(r, r->targets.v[r->selected].entry_id, -1);
    } else if (tui_kb(k, "app.tools.expand")) r->expanded = !r->expanded;
    else if (tui_kb(k, "tui.select.up")) step_filtered(r, -1, false);
    else if (tui_key_matches(k, "left")) step_filtered(r, -1, true);
    else if (tui_kb(k, "tui.select.down")) step_filtered(r, 1, false);
    else if (tui_key_matches(k, "right")) step_filtered(r, 1, true);
    else if (tui_key_matches(k, "backspace") && !*ui_input_value(&r->filter)) r->filtering = false;
    else {
        char *before = xstrdup(ui_input_value(&r->filter));
        if (ui_input_key(&r->filter, k)) {
            if (strcmp(before, ui_input_value(&r->filter))) filter_changed(r);
        } else scroll_key(r, k);
        free(before);
    }
}

static bool rewind_key(tui_component_t *c, const tui_key_t *k) {
    rewind_t *r = (rewind_t *)c;
    if (r->done) return true;
    if (tui_native_rendering()) return rewind_page_key(r, k);
    if (k->kind == TUI_KEY_MOUSE) mouse(r, k);
    else if (r->filtering) filter_key(r, k);
    else if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "escape")) {
        rewind_cancel(r);
        return true;
    } else if (str_eq(tui_key_text(k), "f")) {
        ui_input_set(&r->filter, "");
        r->filtering = true;
        r->typing = false;
        r->active = 0;
        r->sib_sel = 0;
        stop_slide(r);
    } else if (tui_kb(k, "app.tools.expand")) r->expanded = !r->expanded;
    else if (tui_kb(k, "tui.select.up")) move_vertical(r, -1);
    else if (tui_kb(k, "tui.select.down")) move_vertical(r, 1);
    else if (tui_key_matches(k, "left")) {
        if (r->active > 0) slide_to(r, r->active - 1);
        else move(r, -1, true);
    } else if (tui_key_matches(k, "right")) {
        size_t n = strip_count(r);
        if (r->active < n) {
            r->sib_sel = 0;
            slide_to(r, r->active + 1);
        } else if (r->active == 0) move(r, 1, true);
    } else if (str_eq(tui_key_text(k), "a") || str_eq(tui_key_text(k), "A")) load_full(r);
    else if (tui_key_matches(k, "enter") || tui_key_matches(k, "ctrl+j")) {
        strip_t *s = r->active > 0 ? strip_columns(r) : NULL;
        const target_t *t = NULL;
        if (r->active > 0) {
            column_t *col = s && r->active - 1 < s->cols.n ? s->cols.v[r->active - 1] : NULL;
            t = col && r->sib_sel < col->targets.n ? &col->targets.v[r->sib_sel] : NULL;
        } else if (r->targets.n) t = &r->targets.v[r->selected];
        if (t) rewind_finish(r, t->entry_id, -1);
        return true;
    } else scroll_key(r, k);
    tui_component_request_render(c);
    return true;
}

static void rewind_destroy(tui_component_t *c) {
    rewind_t *r = (rewind_t *)c;
    stop_slide(r);
    if (r->main) tui_component_destroy(&r->main->base);
    texts_free(r);
    targets_free(&r->targets);
    for (size_t i = 0; i < r->strips.n; i++) strip_free(&r->strips.v[i]);
    vec_free(&r->strips);
    rows_free(&r->main_rows);
    free(r->visible);
    free(r->sib_visible);
    ui_tx_view_free(&r->view);
    ui_input_free(&r->filter);
    if (r->leaves_counted) hmap_free(&r->leaves_under, NULL);
    json_free(r->entries);
    json_free(r->tail);
    free(r->start_at);
    rewind_page_free(r);
    free(r);
}

static const tui_component_vt REWIND_VT = {"rewind-selector", rewind_render, rewind_key, NULL, rewind_destroy};

json_t *ui_tx_branch_entries(ui_t *u) {
    session_t *s = u->app->session;
    if (!s || !s->leaf_id) return NULL;
    json_t *path = session_current_path(s);
    json_t *entries = json_arr();
    const json_t *e;
    json_arr_foreach(path, i, e) if (ui_tx_is_transcript_entry(e)) json_push(entries, json_clone(e));
    json_free(path);
    if (!json_len(entries)) {
        json_free(entries);
        return NULL;
    }
    return entries;
}

tui_component_t *ui_rewind_selector_new(ui_t *u, const ui_rewind_cb_t *cb) {
    json_t *entries = ui_tx_branch_entries(u);
    if (!entries) return NULL;
    rewind_t *r = xcalloc(1, sizeof *r);
    tui_component_init(&r->base, &REWIND_VT);
    r->base.wants_mouse = true;
    r->u = u;
    if (cb) r->cb = *cb;
    r->entries = entries;
    /* termTail: the recent tail, reaching back to the newest prompt or reply when it holds none (omp 43c8cc6b6e) */
    json_t *tail = ui_tx_recent_entries(entries);
    bool point = false;
    const json_t *te;
    json_arr_foreach(tail, i, te) {
        const char *role = json_get_str(json_get(te, "message"), "role");
        point = point || (str_eq(json_get_str(te, "type"), "message") && (str_eq(role, "user") || str_eq(role, "assistant")));
    }
    for (size_t i = json_len(entries); !point && i > 0; i--) {
        const json_t *x = json_at(entries, i - 1);
        const char *role = json_get_str(json_get(x, "message"), "role");
        if (!str_eq(json_get_str(x, "type"), "message") || !(str_eq(role, "user") || str_eq(role, "assistant"))) continue;
        point = true;
        if (tui_native_rendering()) break; /* the page shows what is there: blocks of commands are turns, too */
        json_free(tail);
        tail = json_arr();
        for (size_t k = i - 1; k < json_len(entries); k++) json_push(tail, json_clone(json_at(entries, k)));
    }
    r->truncated = json_len(tail) < json_len(entries);
    r->tail = tail;
    r->base.describe = rewind_describe;
    r->base.version = rewind_version;
    r->base.focus_node = rewind_focus;
    if (tui_native_rendering()) {
        if (point) return &r->base;
    } else {
        drawn_as_cells(r);
        if (r->targets.n) return &r->base;
    }
    rewind_destroy(&r->base);
    return NULL;
}

void ui_rewind_start_at(tui_component_t *c, const char *entry_id) {
    rewind_t *r = (rewind_t *)c;
    free(r->start_at);
    r->start_at = xstrdup(entry_id);
    if (!r->main || select_entry(r, entry_id) || !r->truncated) return;
    load_full(r);
    if (!select_entry(r, entry_id)) r->selected = r->targets.n - 1;
}

void ui_rewind_from_escape(tui_component_t *c) { ((rewind_t *)c)->escape_until = mono_ms() + ESCAPE_GESTURE_MS; }
