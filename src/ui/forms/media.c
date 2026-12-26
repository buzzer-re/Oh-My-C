/* media.c - see media.h */
#include "ui/forms/media.h"

#include "tui/color.h"
#include "tui/native/connection.h"
#include "ui/messages/messages.h"

#include <ctype.h>
#include <math.h>

/* ---------- the figure palette (figures/svg.ts figurePalette) ---------- */

#define SERIES 6
#define SERIES_MIN_DISTANCE 0.1 /* in OKLab: under it two colors read as one */
#define DERIVED_HUES 24

static double distance(uint32_t a, uint32_t b) {
    tui_oklch_t x = tui_rgb_to_oklch(a), y = tui_rgb_to_oklch(b);
    double r = M_PI / 180, dl = x.l - y.l, da = x.c * cos(x.h * r) - y.c * cos(y.h * r), db = x.c * sin(x.h * r) - y.c * sin(y.h * r);
    return sqrt(dl * dl + da * da + db * db);
}

static double nearest(const uint32_t *picked, int n, uint32_t color) {
    double best = INFINITY;
    for (int i = 0; i < n; i++) best = MIN(best, distance(picked[i], color));
    return best;
}

/* the color `var(--<name>)` stands for, false: no such token */
static bool token(const char *name, size_t len, uint32_t *rgb) {
    static const struct {
        const char *name;
        tui_tc_t slot;
    } NAMED[] = {{"fg", TUI_TC_TEXT},         {"muted", TUI_TC_MUTED},     {"border", TUI_TC_BORDER_MUTED}, {"accent", TUI_TC_ACCENT},
                 {"success", TUI_TC_SUCCESS}, {"warning", TUI_TC_WARNING}, {"error", TUI_TC_ERROR},         {"surface", TUI_TC_SELECTED_BG}};
    static const tui_tc_t DECLARED[] = {TUI_TC_ACCENT, TUI_TC_BORDER_ACCENT, TUI_TC_SUCCESS, TUI_TC_WARNING, TUI_TC_ERROR, TUI_TC_MD_LINK,
                                        TUI_TC_MD_HEADING, TUI_TC_MD_CODE, TUI_TC_MD_LIST_BULLET, TUI_TC_SYNTAX_KEYWORD, TUI_TC_SYNTAX_FUNCTION,
                                        TUI_TC_SYNTAX_STRING, TUI_TC_SYNTAX_NUMBER, TUI_TC_SYNTAX_TYPE, TUI_TC_CUSTOM_MESSAGE_LABEL};
    const tui_theme_t *th = tui_theme();
    for (size_t i = 0; i < ARRAY_LEN(NAMED); i++)
        if (strlen(NAMED[i].name) == len && !strncmp(NAMED[i].name, name, len)) {
            *rgb = tui_theme_rgb(th, NAMED[i].slot);
            return true;
        }
    if (len != 2 || name[0] != 'c' || name[1] < '1' || name[1] >= '1' + SERIES) return false;
    /* colors that read apart: the theme's in order, then its accent at the hues farthest from those */
    uint32_t picked[SERIES];
    int n = 0;
    for (size_t i = 0; i < ARRAY_LEN(DECLARED) && n < SERIES; i++) {
        uint32_t c = tui_theme_rgb(th, DECLARED[i]);
        if (th->rgb[DECLARED[i]] >= 0 && nearest(picked, n, c) >= SERIES_MIN_DISTANCE) picked[n++] = c;
    }
    double surface = tui_theme_is_light(th) ? tui_relative_luminance(tui_theme_rgb(th, TUI_TC_SELECTED_BG)) : -1;
    while (n < SERIES) {
        uint32_t best = 0;
        double far = -1;
        for (int i = 0; i < DERIVED_HUES; i++) {
            uint32_t c = tui_session_accent_at((double)i / DERIVED_HUES, th, surface);
            double d = nearest(picked, n, c);
            if (d > far) best = c, far = d;
        }
        picked[n++] = best;
    }
    *rgb = picked[name[1] - '1'];
    return true;
}

/* ---------- a picture as a document ---------- */

static size_t blanks(const char *s) { return strspn(s, " \t\r\n"); }

/* the value of attribute `name` of the tag at `tag`, `len` long; NULL without it */
static const char *attribute(const char *tag, size_t len, const char *name) {
    size_t n = strlen(name);
    for (size_t i = 1; i + n < len; i++) {
        if (!isspace((unsigned char)tag[i - 1]) || strncasecmp(tag + i, name, n)) continue;
        size_t at = i + n + blanks(tag + i + n);
        if (at < len && tag[at] == '=') return tag + at + 1 + blanks(tag + at + 1);
    }
    return NULL;
}

/* `var(--name, fallback)` in a tag or a style becomes its color */
static void resolve(sb_t *out, const char *s) {
    while (*s) {
        const char *at = strstr(s, "var("), *name = at ? at + 4 + blanks(at + 4) : NULL, *end = name ? strchr(name, ')') : NULL;
        if (!end) break;
        if (strncmp(name, "--", 2)) {
            sb_appendn(out, s, (size_t)(name - s));
            s = name;
            continue;
        }
        name += 2;
        size_t len = 0;
        while (isalnum((unsigned char)name[len]) || name[len] == '-' || name[len] == '_') len++;
        const char *rest = name + len + blanks(name + len);
        if (!len || (*rest != ',' && *rest != ')')) {
            sb_appendn(out, s, (size_t)(name - s));
            s = name;
            continue;
        }
        sb_appendn(out, s, (size_t)(at - s));
        uint32_t rgb;
        char *fallback = *rest == ',' ? xstrndup(rest + 1, (size_t)(end - rest - 1)) : xstrdup(""), *own = str_trim(fallback);
        if (token(name, len, &rgb)) sb_appendf(out, "#%06x", rgb);
        else if (*own) sb_append(out, own);
        else if (token("fg", 2, &rgb)) sb_appendf(out, "#%06x", rgb);
        free(own), free(fallback);
        s = end + 1;
    }
    sb_append(out, s);
}

char *form_standalone_svg(const char *markup) {
    const char *root = markup;
    while (*root && (strncasecmp(root, "<svg", 4) || isalnum((unsigned char)root[4]))) root++;
    const char *close = *root ? strchr(root, '>') : NULL;
    if (!close) return xstrdup(markup);
    size_t len = (size_t)(close - root);
    sb_t b = SB_INIT;
    sb_appendn(&b, markup, (size_t)(root - markup) + 4);
    const char *box = attribute(root, len, "width") || attribute(root, len, "height") ? NULL : attribute(root, len, "viewBox");
    double v[4];
    if (box && sscanf(box + 1, "%lf%*[ ,\t\n]%lf%*[ ,\t\n]%lf%*[ ,\t\n]%lf", &v[0], &v[1], &v[2], &v[3]) == 4)
        sb_appendf(&b, " width=\"%g\" height=\"%g\"", v[2], v[3]);
    uint32_t fg;
    if (!attribute(root, len, "color") && token("fg", 2, &fg)) sb_appendf(&b, " color=\"#%06x\"", fg);
    if (!attribute(root, len, "font-family")) sb_append(&b, " font-family=\"sans-serif\"");
    if (!attribute(root, len, "xmlns")) sb_append(&b, " xmlns=\"http://www.w3.org/2000/svg\"");
    if (strstr(markup, "xlink:") && !attribute(root, len, "xmlns:xlink")) sb_append(&b, " xmlns:xlink=\"http://www.w3.org/1999/xlink\"");
    resolve(&b, root + 4);
    return sb_detach(&b);
}

bool form_media_blob(media_t *m) {
    if (*m->blob) return true;
    if (m->b64) {
        json_t *image = json_obj();
        json_set_str(image, "data", m->b64);
        json_set_str(image, "mimeType", m->mime);
        bool ok = msg_image_blob(image, m->blob, &m->w, &m->h);
        json_free(image);
        return ok;
    }
    char *svg = m->svg ? xstrdup(m->svg) : m->blk->kind == HF_B_SVG && m->blk->markup ? form_standalone_svg(m->blk->markup) : NULL;
    if (!svg) return false;
    tsp_blob_register(svg, strlen(svg), "image/svg+xml", m->blob);
    free(svg);
    return true;
}
