/* rows.c - see rows.h */
#include "tui/native/rows.h"

#include "tui/ansi.h"
#include "tui/termcaps.h"

static bool is_marker(const char *s) { return strncmp(s, TUI_CURSOR_MARKER, sizeof TUI_CURSOR_MARKER - 1) == 0; }

/* bytes of the character at `s` with the combining marks after it */
static size_t cluster_len(const char *s, size_t n) {
    uint32_t cp;
    size_t i = (size_t)utf8_decode(s, n, &cp);
    while (i < n && (unsigned char)s[i] >= 0x80) {
        size_t k = (size_t)utf8_decode(s + i, n - i, &cp);
        if (tui_cp_width(cp) != 0) break;
        i += k;
    }
    return i;
}

/* the row without its markers; the cell after one is drawn in reverse unless the component did that itself */
static char *draw_caret(const char *s) {
    sb_t b = SB_INIT;
    size_t n = strlen(s);
    bool pending = false;
    for (size_t i = 0; i < n;) {
        if (s[i] == '\x1b') {
            if (is_marker(s + i)) {
                i += sizeof TUI_CURSOR_MARKER - 1;
                pending = strncmp(s + i, "\x1b[7m", 4) != 0;
                continue;
            }
            size_t k = tui_esc_len(s + i, n - i);
            if (!k) k = n - i;
            sb_appendn(&b, s + i, k);
            i += k;
            continue;
        }
        size_t k = pending ? cluster_len(s + i, n - i) : 1;
        if (pending) sb_append(&b, "\x1b[7m");
        sb_appendn(&b, s + i, k);
        if (pending) sb_append(&b, "\x1b[27m");
        pending = false;
        i += k;
    }
    if (pending) sb_append(&b, "\x1b[7m \x1b[27m");
    return sb_detach(&b);
}

static bool shows(const char *s) {
    size_t n = strlen(s);
    for (size_t i = 0; i < n;) {
        if (s[i] != '\x1b') {
            if (s[i] != ' ' && s[i] != '\t') return true;
            i++;
            continue;
        }
        size_t k = tui_esc_len(s + i, n - i);
        if (!k) return false;
        /* a background or reverse video shows on blanks, too: any style counts, but not a mere reset */
        if (k > 3 && s[i + 1] == '[' && s[i + k - 1] == 'm' && strncmp(s + i, TUI_RESET, k) != 0) return true;
        i += k;
    }
    return false;
}

bool tsp_rows_clean(strvec_t *rows, int width) {
    bool any = false;
    for (size_t i = 0; i < rows->n; i++) {
        char *s = rows->v[i];
        if (tui_is_image_line(s)) {
            any = true;
            continue;
        }
        for (char *p = s; *p; p++)
            if (*p == '\n' || *p == '\r') *p = ' ';
        if (strstr(s, TUI_CURSOR_MARKER)) {
            char *c = draw_caret(s);
            free(s);
            s = c;
        }
        if (tui_visible_width(s) > width) {
            char *c = tui_truncate_to_width(s, width, "");
            free(s);
            s = c;
        }
        any = any || shows(s);
        /* the rows of a node are fed to one small terminal: what a row leaves open would run on into the next */
        if (strchr(s, '\x1b') && !str_ends(s, TUI_RESET)) {
            char *c = xasprintf("%s" TUI_RESET "%s", s, strstr(s, "\x1b]8;") ? TUI_LINK_CLOSE : "");
            free(s);
            s = c;
        }
        rows->v[i] = s;
    }
    return any;
}

bool tsp_rows_have_images(const strvec_t *rows) {
    for (size_t i = 0; i < rows->n; i++)
        if (tui_is_image_line(rows->v[i])) return true;
    return false;
}

static void paint_part(tui_node_t *n, int width, strvec_t *out, void *ud) {
    const strvec_t *rows = ud;
    for (size_t i = 0; i < rows->n; i++) strvec_push(out, rows->v[i]);
}

static void free_part(void *ud) {
    strvec_free(ud);
    free(ud);
}

static tui_node_t *part(const strvec_t *rows, size_t from, size_t to, int width) {
    strvec_t *own = xcalloc(1, sizeof *own);
    for (size_t i = from; i < to; i++) strvec_push(own, rows->v[i]);
    tui_node_t *n = tui_node_canvas(&(tui_canvas_t){.paint = paint_part, .free_ud = free_part, .ud = own});
    tui_node_set_int(n, "cols", width);
    return n;
}

static bool blank_run(const strvec_t *rows, size_t from, size_t to) {
    for (size_t i = from; i < to; i++)
        if (shows(rows->v[i])) return false;
    return true;
}

void tsp_rows_describe(tui_node_t *col, const strvec_t *rows, int width) {
    tui_node_t *fresh = tui_node_new("col");
    for (size_t i = 0, from = 0; i <= rows->n; i++) {
        bool image = i < rows->n && tui_is_image_line(rows->v[i]);
        if (i < rows->n && !image) continue;
        /* the blank row a component sets an image apart with: Tern spaces the nodes itself */
        if (!blank_run(rows, from, i)) tui_node_add(fresh, part(rows, from, i, width));
        from = i + 1;
        tui_native_image_t im;
        if (!image || !tui_image_native_parse(rows->v[i], &im)) continue;
        tui_node_t *n = tui_node_new("image");
        tui_node_set_str(n, "blob", im.blob);
        tui_node_set_str(n, "alt", im.alt);
        if (im.w > 0 && im.h > 0) {
            tui_node_set_int(n, "w", im.w);
            tui_node_set_int(n, "h", im.h);
        }
        free(im.alt);
        tui_node_add(fresh, n);
    }
    /* the caller's own marks on the node are no part of the rows */
    if (tui_node_hidden(col)) tui_node_set_bool(fresh, "hidden", true);
    tui_node_patch(col, fresh);
}
