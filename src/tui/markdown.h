/*
 * markdown.h - Markdown -> themed ANSI lines, plus a keyword-table syntax highlighter.
 *
 * Supported: ATX headings (# .. ######), paragraphs (source line breaks preserved),
 * **bold** / __bold__, *italic* / _italic_, ~~strike~~, `code`, fenced code blocks
 * (``` / ~~~, unclosed fences render to the end: streaming-safe) with highlighting,
 * ordered/unordered/nested lists, blockquotes (nested), GFM tables (box drawing, column
 * alignment, cell wrapping), [links](url) / <autolinks> / bare URLs (OSC 8), horizontal
 * rules, backslash escapes, inline and block HTML (omp's normalizeHtmlForTerminal: entities,
 * <br>/<p>/<ol>/<ul>/<li>/<code>/<hr>/<blockquote>, comments dropped, other tags verbatim), omp's rich blocks
 * (`:::` directives, `> [!KIND]` alerts, `<details>` folds), file:line and commit chips, `[INFERENCE]` pills and
 * diff fences (docs/tui.md "Rich markdown blocks"). Nesting depth is capped (MD_MAX_DEPTH).
 */
#ifndef OMC_TUI_MARKDOWN_H
#define OMC_TUI_MARKDOWN_H

#include "tui/render.h"

typedef struct {
    const tui_theme_t *theme; /* NULL = current theme */
    bool hyperlinks;          /* wrap links in OSC 8 (default true); " (url)" follows text that differs */
    int code_indent;          /* code block body indent (default 2); 0 = literal rows outside the margins */
    int text_slot;            /* default prose color slot, -1 = terminal default */
    const char *text_sgr;     /* default prose SGR (overrides text_slot), e.g. a contrast fg on a bg */
    bool prose_fg;            /* DefaultTextStyle.proseFg: themed spans (headings, links, colorful roles) drop the color */
    bool italic;              /* default prose italic (thinking blocks) */
    int padding_x;            /* left margin applied by tui_md_render (width is then the full width) */
    int bg_slot;              /* background slot for every line, padded to width; -1 = none (default) */
} tui_md_opts_t;

void tui_md_opts_default(tui_md_opts_t *o);
/* tui.colorfulMarkdown (setMarkdownColorful); on by default */
void tui_md_set_colorful(bool on);
/* tui.showLinkUrl (MarkdownLook.linkUrls, default on): off drops a named link's ` (href)` where OSC 8 links its label */
void tui_md_set_link_urls(bool on);
/* tui.codeFrame (MarkdownLook.codeFrame, default off): code blocks between dashed hairlines, the language on the top one */
void tui_md_set_code_frame(bool on);
bool tui_md_colorful(void);
/* whether OSC 8 links are on by default for this terminal (upstream terminal-capabilities policy) */
bool tui_md_hyperlinks_supported(void);
/* Render markdown for `width` columns (upstream Markdown component: marked-style block tokens with the
 * same per-token spacing, list/table/quote layout and code rows); appends owned lines to out. */
void tui_md_render(const char *text, int width, const tui_md_opts_t *opts, strvec_t *out);
/* copy-targets.ts extractBlocks: fenced code (any nesting under list items; an unclosed fence runs to the end)
 * and blockquotes, in document order, tokenized the way the renderer draws them. Code inside a quote stays part
 * of the quote; indented code is not offered. `text` is owned by the callback; `lang` is borrowed. */
typedef void (*tui_md_block_fn)(void *ud, bool code, const char *lang, char *text);
void tui_md_extract_blocks(const char *text, tui_md_block_fn fn, void *ud);
/* holdPendingBullet: a streaming source ending on a lone `-` line that underlines a paragraph (a setext H2, also as
 * the last child of a list item or quote) is almost always a bullet being typed: drop that line, in place */
void tui_md_hold_pending_bullet(char *text);
/* lexDocument(text).findLast(non-space).type === "paragraph" */
bool tui_md_ends_in_paragraph(const char *text);
/* streamingFence: the text ends inside a top-level fenced code block that names a language and whose opening line has ended.
 * The offset of its last line (it can still grow or turn out to be the closing fence), or -1 */
ssize_t tui_md_open_fence_last_line(const char *text);
/* How many of `rows` (what tui_md_render drew for a growing `text`) no text appended later can change: the blocks before the
 * one being written and the blank row after them, or the finished lines of an open fence (renderMarkdownFrame's stable) */
int tui_md_stable_rows(const char *text, int width, const tui_md_opts_t *opts, const strvec_t *rows);
/* Render inline markdown (no wrapping) into an ANSI string (owned). */
char *tui_md_inline(const char *text, const tui_md_opts_t *opts);

/* Highlight source code (highlight.c); appends one owned line per source line, colored with the theme's
 * syntax* slots the way omp's syntect highlighter maps scopes. Unsupported languages come back verbatim.
 * Language names: c, cpp, js, ts, jsx, tsx, python/py, rust/rs, go, java, kotlin, sh/bash/zsh/shell, json,
 * yaml/yml, toml/ini, sql, ruby/rb, lua, diff, html/xml, css, re / "Regular Expression" ... */
void tui_highlight_code(const char *code, const char *lang, const tui_theme_t *th, strvec_t *out);
/* the same as `{t, s}` spans over all lines, `s` a theme slot's name (omp highlightSpans); tabs become spaces */
json_t *tui_highlight_spans(const char *code, const char *lang);
bool tui_highlight_supported(const char *lang);

/* Component wrapper with padding and a (text, width) render cache. */
typedef struct {
    tui_component_t base;
    char *text;
    int padding_x, padding_y;
    tui_md_opts_t opts;
    char *cache_text;
    int cache_width;
    strvec_t cache;
} tui_markdown_t;

tui_markdown_t *tui_markdown_new(const char *text, int padding_x, int padding_y);
void tui_markdown_set_text(tui_markdown_t *m, const char *text);
void tui_markdown_append(tui_markdown_t *m, const char *delta); /* streaming */

#endif
