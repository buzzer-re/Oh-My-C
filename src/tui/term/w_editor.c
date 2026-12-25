/* w_editor.c - `editor` and `input` input: the text editing a terminal does natively for a field, turned into `edit`/`undo`
 * events (port of omp packages/tui/src/term/widgets/editor.ts and input.ts).
 *
 * A caret move is an edit replacing nothing. Shift with a caret key extends a selection; typing, deleting and pasting replace
 * it. Word and line deletions are kills (consecutive ones merge); yank inserts the newest, yank-pop right after it swaps it for
 * the one before. Enter, Tab and Escape are left to the program. A `readonly` field only moves the caret. */
#include "tui/term/field.h"

#include <ctype.h>
#include <limits.h>

#define KILL_RING_LIMIT 60

/* the field as one event finds it */
typedef struct {
    tui_node_t *node;
    pt_field_t *st;
    const char *text; /* borrowed from the node: gone once an edit was emitted */
    size_t len, cursor;
    bool multiline;
    int page_rows;
} ctx_t;

static ctx_t open_field(tui_node_t *n, int page_rows) {
    ctx_t f = {n, pt_field(n), pt_field_text(n), 0, pt_field_caret(n), strcmp(tui_node_kind(n), "editor") == 0, page_rows};
    f.len = strlen(f.text);
    /* a change by the program since the last action ends kill merging and yank-pop */
    if (f.st->after && f.st->after != pt_field_state(n)) {
        f.st->action = FIELD_OTHER;
        f.st->yanked = false;
    }
    return f;
}

/* ---------- positions ---------- */

size_t pt_previous_boundary(const char *s, size_t offset) {
    /* a cluster is short: look back far enough for the longest emoji sequences */
    size_t from = offset > 64 ? offset - 64 : 0, at = from;
    while (from > 0 && ((unsigned char)s[from] & 0xC0) == 0x80) from++;
    for (size_t i = from; i < offset;) {
        at = i;
        i += pt_cluster(s + i, offset - i);
    }
    return offset ? at : 0;
}

static size_t next_boundary(const char *s, size_t len, size_t offset) {
    return offset >= len ? len : offset + pt_cluster(s + offset, len - offset);
}

static size_t line_start(const char *s, size_t offset) {
    while (offset > 0 && s[offset - 1] != '\n') offset--;
    return offset;
}

static size_t line_end(const char *s, size_t offset) { return offset + strcspn(s + offset, "\n"); }

enum { WORD_BLANK, WORD_DELIMITER, WORD_CJK, WORD_WORD };

static int word_class(const char *s, size_t n) {
    uint32_t cp;
    if (pt_blank_at(s, n)) return WORD_BLANK;
    utf8_decode(s, n, &cp);
    if (cp < 0x80) return isalnum((int)cp) || cp == '_' ? WORD_WORD : WORD_DELIMITER;
    if ((cp >= 0x2E80 && cp <= 0x2FDF) || (cp >= 0x3041 && cp <= 0x30FF) || (cp >= 0x3130 && cp <= 0x318F) || (cp >= 0x31F0 && cp <= 0x31FF) ||
        (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x20000 && cp <= 0x3FFFF))
        return WORD_CJK;
    return tui_cp_word(cp) || tui_cp_unspaced(cp) ? WORD_WORD : WORD_DELIMITER;
}

/* an apostrophe or hyphen joins the words around it */
static bool word_joiner(const char *s, size_t n) {
    uint32_t cp;
    utf8_decode(s, n, &cp);
    return cp == '\'' || cp == '-' || cp == 0x2019 || cp == 0x2010 || cp == 0x2011;
}

size_t pt_word_boundary(const char *s, size_t len, size_t offset, bool left) {
    size_t edge = left ? line_start(s, offset) : line_end(s, offset);
    if (edge == offset) return left ? (offset ? offset - 1 : 0) : MIN(len, offset + 1);
    size_t from = left ? edge : offset, to = left ? offset : edge;
    VEC(size_t) at = {0};
    for (size_t i = from; i < to; i += pt_cluster(s + i, to - i)) vec_push(&at, i);
    int n = (int)at.n, step = left ? -1 : 1, i = left ? n - 1 : 0;
    vec_push(&at, to);
#define CLASS(k) word_class(s + at.v[k], at.v[(k) + 1] - at.v[k])
#define IN(k) ((k) >= 0 && (k) < n)
    while (IN(i) && CLASS(i) == WORD_BLANK) i += step;
    size_t found = edge;
    if (IN(i)) {
        int kind = CLASS(i);
        i += step;
        while (IN(i)) {
            if (CLASS(i) != kind) {
                if (kind != WORD_WORD || !word_joiner(s + at.v[i], at.v[i + 1] - at.v[i]) || !IN(i + step) || CLASS(i + step) != WORD_WORD) break;
                i += step;
            }
            i += step;
        }
        found = left ? at.v[i + 1] : at.v[i];
    }
#undef IN
#undef CLASS
    vec_free(&at);
    return found;
}

/* ---------- edits ---------- */

/* replaces [from, to) with `insert`, the caret behind it at `cursor` (bytes into the text after the edit) */
static void emit_edit(ctx_t *f, size_t from, size_t to, const char *insert, size_t insert_len, int64_t cursor, bool paste) {
    pt_emit(f->node, (tui_event_t){.type = TUI_EV_EDIT, .from = pt_utf16_at(f->text, from), .to = pt_utf16_at(f->text, to), .text = insert,
                                   .text_len = insert_len, .cursor = cursor, .len = pt_utf16_at(f->text, f->len), .paste = paste});
    f->text = NULL; /* the program changed the node */
}

static void set_anchor(ctx_t *f, int64_t anchor) {
    if (f->st->anchor < 0 && anchor < 0) return;
    f->st->anchor = anchor;
    f->st->anchor_of = pt_field_state(f->node);
    tui_node_touch(f->node);
}

static void move_to(ctx_t *f, size_t cursor, int64_t anchor) {
    cursor = MIN(cursor, f->len);
    if (cursor != f->cursor) emit_edit(f, f->cursor, f->cursor, "", 0, pt_utf16_at(f->text, cursor), false);
    set_anchor(f, anchor == (int64_t)cursor ? -1 : anchor);
}

static bool selection(const ctx_t *f, size_t *from, size_t *to) {
    int64_t anchor = pt_field_anchor(f->node);
    if (anchor < 0 || (size_t)anchor == f->cursor) return false;
    *from = MIN((size_t)anchor, f->cursor);
    *to = MAX((size_t)anchor, f->cursor);
    return true;
}

static void replace(ctx_t *f, size_t from, size_t to, const char *insert, size_t insert_len, bool paste) {
    selection(f, &from, &to);
    set_anchor(f, -1);
    if (from == to && insert_len == 0) return;
    emit_edit(f, from, to, insert, insert_len, pt_utf16_at(f->text, from) + pt_utf16_at(insert, insert_len), paste);
}

/* deletes [from, to) into the kill ring, merged into the newest entry after another kill */
static void kill_range(ctx_t *f, size_t from, size_t to, bool append) {
    selection(f, &from, &to);
    if (from >= to) return;
    strvec_t *ring = &f->st->ring;
    char *cut = xstrndup(f->text + from, to - from);
    if (f->st->action == FIELD_KILL && ring->n) {
        char *last = vec_pop(ring);
        strvec_push_own(ring, append ? xasprintf("%s%s", last, cut) : xasprintf("%s%s", cut, last));
        free(last);
        free(cut);
    } else {
        strvec_push_own(ring, cut);
        if (ring->n > KILL_RING_LIMIT) {
            free(ring->v[0]);
            memmove(ring->v, ring->v + 1, --ring->n * sizeof *ring->v);
        }
    }
    set_anchor(f, -1);
    emit_edit(f, from, to, "", 0, pt_utf16_at(f->text, from), false);
}

static void vertical(ctx_t *f, int delta, int64_t anchor, bool page) {
    const pt_rows_t *rows = pt_field_rows(f->node, 0);
    size_t at = pt_row_of(rows, f->cursor);
    int column = f->st->action == FIELD_VERTICAL ? f->st->column : pt_column_of(f->text, &rows->v[at], f->cursor);
    int64_t target = (int64_t)at + delta;
    if (page) {
        int64_t lines = json_get_int(tui_node_props(f->node), "maxLines", 10);
        int64_t step = MAX(1, MIN(MIN(lines, f->page_rows), (int64_t)rows->n) - 1);
        target = MAX(0, MIN((int64_t)rows->n - 1, (int64_t)at + delta * step));
    }
    size_t to = target < 0                     ? line_start(f->text, f->cursor)
                : target >= (int64_t)rows->n ? line_end(f->text, f->cursor)
                                             : pt_offset_at(f->text, rows, (size_t)target, column);
    move_to(f, to, anchor);
    f->st->column = column;
}

/* records what the field holds now, after the program applied the edit, and keeps the caret in the scroll window */
static void settle(ctx_t *f, int action) {
    f->st->action = action;
    if (action != FIELD_YANK) f->st->yanked = false;
    f->st->after = pt_field_state(f->node);
    int limit = (int)json_get_int(tui_node_props(f->node), "maxLines", 0);
    if (limit <= 0) return;
    int row = (int)pt_row_of(pt_field_rows(f->node, 0), pt_field_caret(f->node)), top = pt_state(f->node)->scroll;
    if (row < top) pt_state_set_int(f->node, &pt_state(f->node)->scroll, row);
    else if (row >= top + limit) pt_state_set_int(f->node, &pt_state(f->node)->scroll, row - limit + 1);
}

/* ---------- keys ---------- */

/* the caret motion of `k`; `extend`: Shift was added to it */
static const char *motion_of(const tui_key_t *k, bool *extend) {
    static const char *const MOTIONS[] = {"tui.editor.cursorLeft",      "tui.editor.cursorRight",   "tui.editor.cursorWordLeft",
                                          "tui.editor.cursorWordRight", "tui.editor.cursorLineStart", "tui.editor.cursorLineEnd",
                                          "tui.editor.cursorUp",        "tui.editor.cursorDown",    "tui.editor.pageUp",
                                          "tui.editor.pageDown"};
    tui_key_t bare = *k;
    bare.mods &= ~(unsigned)TUI_MOD_SHIFT;
    *extend = false;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < ARRAY_LEN(MOTIONS); i++)
            if (tui_kb(pass ? &bare : k, MOTIONS[i])) return MOTIONS[i];
        bool typed = k->kind == TUI_KEY_CHAR && !(k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER));
        if (!(k->mods & TUI_MOD_SHIFT) || k->kind == TUI_KEY_ENTER || typed) break;
        *extend = true;
    }
    return NULL;
}

static bool newline_key(const tui_key_t *k) {
    return tui_kb(k, "tui.input.newLine") || tui_key_matches(k, "alt+enter") || tui_key_matches(k, "ctrl+enter");
}

/* the action taken, -1: the key is not the field's */
static int handle_key(ctx_t *f, const tui_key_t *k) {
    bool editable = !pt_flag(f->node, "readonly"), extend;
    if (tui_key_matches(k, "super+a")) {
        /* a modal field owns its selection */
        const char *mode = pt_str(f->node, "mode");
        if (mode && *mode) return -1;
        move_to(f, f->len, 0);
        return FIELD_OTHER;
    }
    const char *motion = motion_of(k, &extend);
    if (motion) {
        const char *m = motion + strlen("tui.editor.");
        int64_t held = pt_field_anchor(f->node), anchor = extend ? (held >= 0 ? held : (int64_t)f->cursor) : -1;
        size_t from, to;
        bool sel = !extend && selection(f, &from, &to), up = !strcmp(m, "cursorUp") || !strcmp(m, "pageUp");
        if (!strcmp(m, "cursorLeft")) move_to(f, sel ? from : pt_previous_boundary(f->text, f->cursor), anchor);
        else if (!strcmp(m, "cursorRight")) move_to(f, sel ? to : next_boundary(f->text, f->len, f->cursor), anchor);
        else if (!strcmp(m, "cursorWordLeft")) move_to(f, pt_word_boundary(f->text, f->len, f->cursor, true), anchor);
        else if (!strcmp(m, "cursorWordRight")) move_to(f, pt_word_boundary(f->text, f->len, f->cursor, false), anchor);
        else if (!strcmp(m, "cursorLineStart")) move_to(f, line_start(f->text, f->cursor), anchor);
        else if (!strcmp(m, "cursorLineEnd")) move_to(f, line_end(f->text, f->cursor), anchor);
        else if (!f->multiline) return -1;
        else {
            vertical(f, up ? -1 : 1, anchor, str_starts(m, "page"));
            return FIELD_VERTICAL;
        }
        return FIELD_OTHER;
    }
    if (!editable) return -1;
    if (newline_key(k)) {
        if (!f->multiline) return -1;
        replace(f, f->cursor, f->cursor, "\n", 1, false);
        return FIELD_OTHER;
    }
    /* Shift+Backspace and Shift+Delete delete as their bare keys do */
    tui_key_t bare = *k;
    if (k->kind == TUI_KEY_BACKSPACE || k->kind == TUI_KEY_DELETE) bare.mods &= ~(unsigned)TUI_MOD_SHIFT;
    k = &bare;
    if (tui_kb(k, "tui.editor.deleteCharBackward")) {
        replace(f, pt_previous_boundary(f->text, f->cursor), f->cursor, "", 0, false);
        return FIELD_OTHER;
    }
    if (tui_kb(k, "tui.editor.deleteCharForward")) {
        replace(f, f->cursor, next_boundary(f->text, f->len, f->cursor), "", 0, false);
        return FIELD_OTHER;
    }
    if (tui_kb(k, "tui.editor.deleteWordBackward")) {
        kill_range(f, pt_word_boundary(f->text, f->len, f->cursor, true), f->cursor, false);
        return FIELD_KILL;
    }
    if (tui_kb(k, "tui.editor.deleteWordForward")) {
        kill_range(f, f->cursor, pt_word_boundary(f->text, f->len, f->cursor, false), true);
        return FIELD_KILL;
    }
    if (tui_kb(k, "tui.editor.deleteToLineStart")) {
        size_t start = line_start(f->text, f->cursor);
        kill_range(f, start == f->cursor && start ? start - 1 : start, f->cursor, false);
        return FIELD_KILL;
    }
    if (tui_kb(k, "tui.editor.deleteToLineEnd")) {
        size_t end = line_end(f->text, f->cursor);
        kill_range(f, f->cursor, end == f->cursor ? MIN(f->len, end + 1) : end, true);
        return FIELD_KILL;
    }
    pt_field_t *st = f->st;
    if (tui_kb(k, "tui.editor.yank")) {
        if (!st->ring.n) return FIELD_OTHER;
        size_t from = f->cursor, to = f->cursor, len = strlen(vec_last(&st->ring));
        selection(f, &from, &to);
        replace(f, f->cursor, f->cursor, vec_last(&st->ring), len, false);
        st->yanked = true;
        st->yank_from = from;
        st->yank_to = from + len;
        st->yank_index = st->ring.n - 1;
        return FIELD_YANK;
    }
    if (tui_kb(k, "tui.editor.yankPop")) {
        if (st->action != FIELD_YANK || !st->yanked || !st->ring.n) return FIELD_OTHER;
        size_t index = (st->yank_index + st->ring.n - 1) % st->ring.n, len = strlen(st->ring.v[index]);
        emit_edit(f, st->yank_from, st->yank_to, st->ring.v[index], len,
                  pt_utf16_at(f->text, st->yank_from) + pt_utf16_at(st->ring.v[index], len), false);
        st->yank_to = st->yank_from + len;
        st->yank_index = index;
        return FIELD_YANK;
    }
    if (tui_kb(k, "tui.editor.undo")) {
        set_anchor(f, -1);
        pt_emit(f->node, (tui_event_t){.type = TUI_EV_UNDO});
        return FIELD_OTHER;
    }
    const char *typed = k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER) ? NULL : tui_key_text(k);
    if (!typed || !*typed) return -1;
    replace(f, f->cursor, f->cursor, typed, strlen(typed), false);
    return FIELD_OTHER;
}

bool pt_field_key(tui_node_t *n, const tui_key_t *k, int page_rows) {
    tui_node_ref(n); /* the program may drop the field while it handles an edit */
    ctx_t f = open_field(n, page_rows);
    int action = handle_key(&f, k);
    if (action >= 0) settle(&f, action);
    tui_node_unref(n);
    return action >= 0;
}

static bool field_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) { return pt_field_key(n, k, page_rows); }

static bool field_paste(tui_node_t *n, const char *text, size_t len, tui_surface_t *s) {
    if (pt_flag(n, "readonly")) return false;
    tui_node_ref(n);
    ctx_t f = open_field(n, 0);
    /* line breaks as \n (spaces on one line), then no control characters: they would reach the terminal as they are */
    sb_t b = SB_INIT;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\r' && i + 1 < len && text[i + 1] == '\n') continue;
        if (text[i]) sb_putc(&b, text[i] == '\r' ? '\n' : text[i]);
    }
    char *clean = pt_sanitize(sb_cstr(&b));
    sb_free(&b);
    if (!f.multiline)
        for (char *p = clean; *p; p++)
            if (*p == '\n') *p = ' ';
    replace(&f, f.cursor, f.cursor, clean, strlen(clean), true);
    free(clean);
    settle(&f, FIELD_OTHER);
    tui_node_unref(n);
    return true;
}

static bool field_mouse(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s) {
    pt_mouse_t m = pt_mouse(k);
    if (m.kind != PT_PRESS || m.button != 0) return false;
    tui_node_ref(n);
    pt_emit(n, (tui_event_t){.type = TUI_EV_FOCUS});
    ctx_t f = open_field(n, 0);
    const pt_rows_t *rows = pt_field_rows(n, 0);
    int at = row + (pt_prop(n, "maxLines") ? pt_state(n)->scroll : 0);
    move_to(&f, pt_offset_at(f.text, rows, (size_t)MAX(0, at), col), -1);
    settle(&f, FIELD_OTHER);
    tui_node_unref(n);
    return true;
}

void pt_editor_widget_init(void) {
    static const tui_widget_t FIELD = {field_key, field_paste, field_mouse};
    tui_widget_define("editor", &FIELD);
    tui_widget_define("input", &FIELD);
}
