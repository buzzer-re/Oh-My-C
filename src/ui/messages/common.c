/* common.c - building blocks of the transcript's messages: nodes with omp's props, images as blobs
 * (ui/transcript/messages/image.tsx), a turn's hold menu (turn-actions.ts), and the rows their looks share
 * (ui/styles/messages/fill.ts). */
#include "ui/messages/messages.h"

#include "img/imgpipe.h"
#include "tui/native/blobs.h"

#include <ctype.h>
#include <time.h>

/* ---------- nodes ---------- */

tui_node_t *msg_node(tui_node_t *parent, const char *kind, const char *key, const char *role) {
    tui_node_t *n = tui_node_new(kind);
    if (key) tui_node_set_key(n, key);
    if (role) tui_node_set_str(n, "role", role);
    if (parent) tui_node_add(parent, n);
    return n;
}

json_t *msg_str(const char *s) {
    if (!s) s = "";
    if (tui_native_rendering())
        for (const unsigned char *p = (const unsigned char *)s; *p; p++)
            if ((*p < 0x20 && *p != '\n' && *p != '\t') || *p == 0x7f || (*p == 0xc2 && p[1] >= 0x80 && p[1] < 0xa0))
                return json_str_own(pt_sanitize(s));
    return json_str(s);
}

json_t *msg_span(json_t *spans, const char *t, const char *style) {
    if (!spans) spans = json_arr();
    json_t *span = json_obj();
    json_set(span, "t", msg_str(t));
    if (style) json_set_str(span, "s", style);
    json_push(spans, span);
    return spans;
}

tui_node_t *msg_text(tui_node_t *parent, const char *key, const char *role, const char *text) {
    tui_node_t *n = msg_node(parent, "text", key, role);
    tui_node_set(n, "text", msg_str(text));
    return n;
}

tui_node_t *msg_spans(tui_node_t *parent, const char *key, const char *role, json_t *spans) {
    tui_node_t *n = msg_node(parent, "text", key, role);
    tui_node_set(n, "spans", spans);
    return n;
}

tui_node_t *msg_icon(tui_node_t *parent, const char *key, const char *role, const char *name) {
    tui_node_t *n = msg_node(parent, "icon", key, role);
    tui_node_set_str(n, "name", name);
    return n;
}

tui_node_t *msg_md(tui_node_t *parent, const char *key, const char *text) {
    tui_node_t *n = msg_node(parent, "md", key, NULL);
    tui_node_set(n, "text", msg_str(text));
    return n;
}

json_t *msg_prop_node(const char *kind, json_t *props) {
    json_t *n = json_obj();
    json_set_str(n, "k", kind);
    json_set(n, "p", props);
    return n;
}

void msg_click(tui_node_t *n, const char *act) {
    json_t *actions = json_obj();
    json_set_str(actions, "click", act);
    tui_node_set(n, "actions", actions);
}

void msg_tool(tui_node_t *parent, const char *key, const char *role, const char *name, const char *act, const char *title, const char *aria) {
    tui_node_t *n = msg_icon(parent, key, role, name);
    tui_node_set_str(n, "title", title);
    tui_node_set_str(n, "aria", aria);
    msg_click(n, act);
}

bool msg_on_fold(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (ev->type != TUI_EV_TOGGLE) return false;
    mv_set_expanded(ud, !ev->on);
    return true;
}

/* ---------- a turn's menu ---------- */

static void hold_entry(json_t *menu, const char *id, const char *label, const char *icon, const char *detail) {
    json_t *e = json_obj();
    json_set_str(e, "id", id);
    json_set_str(e, "label", label);
    json_set_str(e, "icon", icon);
    if (detail) json_set_str(e, "detail", detail);
    json_push(menu, e);
}

void msg_hold_menu(tui_node_t *n, bool prompt, bool copy_only) {
    json_t *menu = json_arr(), *actions = json_obj();
    if (prompt) {
        hold_entry(menu, "copy-message", "Copy message", "copy", NULL);
        if (!copy_only) hold_entry(menu, "edit-turn", "Edit & resend", "edit", "To composer");
    } else {
        hold_entry(menu, "copy-answer", "Copy reply", "copy", NULL);
    }
    if (!copy_only) {
        hold_entry(menu, "retry-turn", "Retry turn", "refresh", NULL);
        hold_entry(menu, "rewind-turn", "Rewind to here\xe2\x80\xa6", "rewind", NULL);
        hold_entry(menu, "fork-turn", "Fork from here", "branch", "New session");
    }
    json_set(actions, "hold", menu);
    tui_node_set(n, "actions", actions);
}

/* ---------- images ---------- */

typedef struct {
    char id[65];
    int w, h;
} blob_ref_t;

bool msg_image_blob(const json_t *image, char id[65], int *w, int *h) {
    static hmap_t known; /* the payload's hash -> what was registered for it: a streaming reply describes its images often */
    const char *data = json_get_str(image, "data"), *mime = json_get_str(image, "mimeType");
    if (!data || !*data) return false;
    char key[40];
    snprintf(key, sizeof key, "%016llx:%zx", (unsigned long long)img_hash(data, strlen(data)), strlen(data));
    blob_ref_t *ref = hmap_get(&known, key);
    if (!ref) {
        size_t n = 0;
        unsigned char *bytes = base64_decode(data, strlen(data), &n);
        if (!bytes) return false;
        img_meta_t m = {0};
        ref = xcalloc(1, sizeof *ref);
        if (img_sniff(bytes, n, &m)) ref->w = m.w, ref->h = m.h;
        tsp_blob_register(bytes, n, mime, ref->id);
        free(bytes);
        hmap_put(&known, key, ref);
    }
    memcpy(id, ref->id, sizeof ref->id);
    *w = ref->w;
    *h = ref->h;
    return true;
}

tui_node_t *msg_image(tui_node_t *parent, const char *key, const json_t *image, const char *alt, const char *title) {
    char id[65];
    int w, h;
    if (!msg_image_blob(image, id, &w, &h)) return NULL;
    tui_node_t *n = msg_node(parent, "image", key, NULL);
    tui_node_set_str(n, "blob", id);
    if (w > 0 && h > 0) {
        tui_node_set_int(n, "w", w);
        tui_node_set_int(n, "h", h);
    }
    if (alt) tui_node_set_str(n, "alt", alt);
    if (title) tui_node_set_str(n, "title", title);
    return n;
}

char *msg_file_url(const char *path) {
    sb_t b = SB_INIT;
    sb_append(&b, *path == '/' ? "file://" : "file:///"); /* a drive letter on Windows */
    for (const unsigned char *s = (const unsigned char *)path; *s; s++) {
#ifdef _WIN32
        if (*s == '\\') {
            sb_putc(&b, '/');
            continue;
        }
#endif
        if (*s <= 0x20 || *s >= 0x7f || strchr("\"#%<>?`{}\\", *s)) sb_appendf(&b, "%%%02X", *s);
        else sb_putc(&b, (char)*s);
    }
    return sb_detach(&b);
}

/* ---------- time ---------- */

char *msg_time(int64_t at_ms, bool full) {
    time_t t = (time_t)(at_ms / 1000);
    struct tm tm;
    if (!localtime_r(&t, &tm)) return xstrdup("");
    bool h12 = tui_native_hour12() != 0;
    int h = h12 ? (tm.tm_hour + 11) % 12 + 1 : tm.tm_hour;
    const char *half = !h12 ? "" : tm.tm_hour < 12 ? " AM" : " PM";
    if (!full) return xasprintf("%02d:%02d%s", h, tm.tm_min, half);
    return xasprintf(h12 ? "%d/%d/%d, %d:%02d:%02d%s" : "%d/%d/%d, %02d:%02d:%02d%s", tm.tm_mon + 1, tm.tm_mday, tm.tm_year + 1900, h,
                     tm.tm_min, tm.tm_sec, half);
}

/* ---------- rows ---------- */

/* formatKeyHint for the few keys the transcript names (non-mac: "Ctrl+O") */
const char *msg_expand_key(void) {
    static char buf[32];
    const char *c = tui_sym("key.ctrl");
    snprintf(buf, sizeof buf, "%s%sO", c && *c ? c : "Ctrl", c && *c && isalpha((unsigned char)c[0]) ? "+" : "");
    return buf;
}

void msg_text_rows(strvec_t *out, const char *styled, int width) {
    int pad = tui_padding_x(1); /* tui.tight drops the column */
    strvec_t w = {0};
    tui_wrap_text_with_ansi(styled, MAX(1, width - 2 * pad), &w);
    for (size_t i = 0; i < w.n; i++) strvec_push_own(out, xasprintf("%*s%s", pad, "", w.v[i]));
    strvec_free(&w);
}

void msg_fg_on_bg(tui_tc_t fgslot, tui_tc_t bgslot, char out[48]) {
    const tui_theme_t *th = TH();
    const char *f = tui_fg_seq(th, fgslot);
    snprintf(out, 48, "%s", f);
    if (strcmp(f, "\x1b[39m") || !strcmp(tui_bg_seq(th, bgslot), "\x1b[49m") || th->rgb[bgslot] < 0) return;
    int64_t c = th->rgb[bgslot];
    double luma = (0.2126 * (double)((c >> 16) & 255) + 0.7152 * (double)((c >> 8) & 255) + 0.0722 * (double)(c & 255)) / 255.0;
    int r = luma > 0.5 ? 0 : 0xe5, g = luma > 0.5 ? 0 : 0xe5, b = luma > 0.5 ? 0 : 0xe7;
    if (th->mode == TUI_COLOR_TRUECOLOR) snprintf(out, 48, "\x1b[38;2;%d;%d;%dm", r, g, b);
    else snprintf(out, 48, "\x1b[38;5;%dm", tui_rgb_to_256(r, g, b));
}

/* ---------- looks ---------- */

/* An `image` a Tern terminal draws that is painted all the same: a transcript inside another component's rows. */
static void paint_blob_image(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *id = pt_str(n, "blob");
    const tsp_blob_t *b = id ? tsp_blob_get(id) : NULL;
    if (!b) {
        const char *alt = pt_str(n, "alt");
        pt_row(out, pt_cut(cx, pt_fg(cx, TUI_TC_MUTED, alt ? alt : "[Image]"), tui_paint_width(cx), NULL));
        return;
    }
    char *b64 = base64_encode(b->data, b->n);
    ui_image_rows(b64, b->mime, id, tui_paint_width(cx), 0, &out->rows);
    free(b64);
}

void msg_looks_init(void) {
    static bool done;
    if (done) return;
    done = true;
    tui_painter_define("image", paint_blob_image);
    msg_user_look();
    msg_skill_look();
    msg_assistant_look();
    msg_marker_look();
    msg_notice_look();
    msg_activity_look();
    msg_summary_look();
    msg_frame_look();
}
