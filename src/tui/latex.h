/* latex.h - LaTeX math as terminal text (port of omp's pi-tui text/latex.ts, latex/parse.ts, latex/inline.ts,
 * latex-block.ts and pi-utils math-delimiters.ts). */
#ifndef OMC_TUI_LATEX_H
#define OMC_TUI_LATEX_H

#include "core/core.h"

/* latexToUnicode: math (no delimiters) as one styled line: unicode symbols and scripts, `a/b` fractions, text
 * styles and colors as SGR (owned) */
char *tui_latex_to_unicode(const char *latex);
/* latexToBlock: display math as rows padded to one width (stacked fractions, radicals, limits, matrices, aligned
 * rows); none for blank input */
void tui_latex_to_block(const char *latex, strvec_t *out);
/* renderMathInText: `text` with its math ($…$, $$…$$, \(…\), \[…\], bare math environments, color commands)
 * converted in place (owned) */
char *tui_latex_render_in_text(const char *text);

/* math-delimiters.ts: the span opened at s[at] (`$`, `$$`, `\(`, `\[`) that closes by `lim`; the body's offsets and
 * the offset past the closer, false when the run is not math (escape scans stop at `from`) */
bool tui_math_span_at(const char *s, size_t n, size_t at, size_t from, size_t lim, size_t *body, size_t *body_len,
                      size_t *end);
/* mathCloserEnd: one past the closer that the opener at s[at] meets, whether or not the pair is math; false while none
 * has arrived */
bool tui_math_closer_end(const char *s, size_t n, size_t at, size_t *end);
/* mathBlockAt over a source of lines: an own-line `$$` / `\[` display block opening at line `i`; its closing line */
bool tui_math_block_at(const char *const *lines, size_t i, size_t to, size_t *close);
/* omp-math-env: a bare math environment (`\begin{env}` … `\end{env}`, no blank line inside, optionally after one
 * `lhs =` line) starting at line `i`; the line after it */
bool tui_math_env_at(const char *const *lines, size_t i, size_t to, size_t *next);

#endif
