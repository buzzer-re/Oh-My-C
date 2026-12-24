/* code.c - `code`: source text, highlighted by `lang` (else the language of `path`). With `numbers` each row leads with its line
 * number (`start` up, or `nums` per line, a dim `…` row where the numbers jump), a marked line's number in its tone with `*`.
 * `wrap` soft-wraps long lines under the gutter, else they are cut. A `tone` colors unhighlighted text (port of omp
 * packages/tui/src/term/painters/code.ts). */
#include "tui/term/kinds.h"

#include "tui/lang.h"
#include "tui/markdown.h"

static void paint_code(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *raw = pt_str(n, "text"), *lang = pt_str(n, "lang"), *path = pt_str(n, "path"), *tone = pt_str(n, "tone");
    if (width <= 0 || !raw) return;
    /* source text is plain: a file's own escape sequences never reach the terminal */
    char *unix_text = str_replace(raw, "\r\n", "\n");
    for (char *p = unix_text; *p; p++)
        if (*p == '\r') *p = '\n';
    const char *source = pt_tabs(cx, pt_keep(cx, pt_sanitize(unix_text)));
    free(unix_text);
    if (!*source) return;
    if (!lang && path) lang = tui_lang_from_path(path);
    strvec_t lines = str_split(source, "\n"), styled = {0};
    if (lang && tui_highlight_supported(lang)) tui_highlight_code(source, lang, tui_paint_theme(cx), &styled);
    else
        for (size_t i = 0; i < lines.n; i++) strvec_push(&styled, pt_style(cx, tone, lines.v[i]));
    while (styled.n < lines.n) strvec_push(&styled, ""); /* the highlighter drops a trailing empty line */

    const json_t *nums = pt_prop(n, "nums"), *marks = pt_prop(n, "marks"), *mark;
    bool numbers = json_truthy(pt_prop(n, "numbers")), own = json_is_arr(nums) && json_len(nums) == lines.n, wrap = json_truthy(pt_prop(n, "wrap"));
    int64_t start = json_get_int(tui_node_props(n), "start", 1), widest = 0, before = 0;
#define NUMBER(i) (own && json_is_num(json_at(nums, i)) ? json_d2i(json_at(nums, i)->u.num.d) : start + (int64_t)(i))
    for (size_t i = 0; numbers && i < lines.n; i++) widest = MAX(widest, NUMBER(i));
    int digits = numbers ? snprintf(NULL, 0, "%lld", (long long)widest) : 0;
    for (size_t i = 0; i < styled.n && i < lines.n; i++) {
        const char *gutter = "", *rest = "";
        if (numbers) {
            int64_t num = NUMBER(i);
            const char *mark_tone = NULL;
            json_arr_foreach(marks, m, mark) {
                if (json_get_int(mark, "line", -1) != num) continue;
                mark_tone = json_get_str(mark, "tone");
                if (!mark_tone) mark_tone = "accent";
            }
            if (i > 0 && num != before + 1) pt_row(out, pt_style(cx, "dim", pt_fmt(cx, "%*s" PT_ELLIPSIS " ", digits, "")));
            before = num;
            gutter = pt_fmt(cx, "%s ", pt_style(cx, mark_tone ? mark_tone : "dim", pt_fmt(cx, "%s%*lld", mark_tone ? "*" : " ", digits, (long long)num)));
            rest = pt_spaces(cx, digits + 2);
        }
        int room = MAX(1, width - (numbers ? digits + 2 : 0));
        if (wrap) {
            strvec_t parts = {0};
            pt_wrap(styled.v[i], room, &parts);
            for (size_t j = 0; j < parts.n; j++) pt_row(out, pt_fmt(cx, "%s%s", j ? rest : gutter, parts.v[j]));
            strvec_free(&parts);
        } else {
            pt_row(out, pt_fmt(cx, "%s%s", gutter, pt_cut(cx, styled.v[i], room, NULL)));
        }
    }
#undef NUMBER
    strvec_free(&styled);
    strvec_free(&lines);
}

void pt_code_init(void) { tui_painter_define("code", paint_code); }
