/* template.h - omp's prompt template engine (pi-utils template.ts + prompt.ts, omp v19.4.0): a strict subset of
 * Jinja2 with renderer-owned layout.
 *
 * `{{ expr }}` outputs a value, `{% … %}` is a statement (`if`/`elif`/`else`, `for … [if …] [sep …]`, `set`, `filter`,
 * `block`, `slot`, `raw`) and `{# … #}` a comment. Scope is lexical; there are no helpers, partials or escaping.
 * Strict values: outputting or iterating undefined/null is an error unless `lenient`. Layout: a line that holds a tag
 * and renders blank disappears, blank lines collapse to one, and interpolated values are opaque. Rendering never runs
 * the prompt format pass (prompt_format) except through the `format` filter. */
#ifndef OMC_TEMPLATE_H
#define OMC_TEMPLATE_H

#include "core/core.h"
#include "core/json.h"

/* substituteText sink: `value` pieces bypass template layout like an interpolated value, the others are text */
typedef void (*tpl_emit_fn)(void *sink, const char *s, size_t n, bool value);

typedef struct {
    bool lenient;     /* render undefined/null as nothing instead of failing (user-authored templates) */
    const char *name; /* source name printed in template diagnostics ("name: message") */
    /* RenderOptions.substituteText: called for each template text literal containing '$'; it must emit the whole
     * literal through `emit` as a sequence of text and value pieces */
    void (*subst)(void *ud, const char *literal, tpl_emit_fn emit, void *sink);
    void *subst_ud;
} tpl_opts_t;

/* Render `tpl` with `ctx` as the root scope (NULL = {}). Returns owned text, or NULL with *err (owned, may be NULL)
 * set to the TemplateError message ("... (line L:C: excerpt)"). */
char *tpl_render_opts(const char *tpl, const json_t *ctx, const tpl_opts_t *o, char **err);
/* Bundled-prompt render (strict). An error is logged (and aborts under OMC_TEMPLATE_STRICT=1, which the test suite
 * sets) and the template is rendered leniently instead; "" when even that fails. Never NULL. */
char *tpl_render(const char *tpl, const json_t *ctx);
/* Syntax check only: true when `tpl` compiles; otherwise *err (owned) holds the message. */
bool tpl_check(const char *tpl, char **err);
/* prompt.parameters: root names a template references (loop and set variables excluded), deduplicated, in first-use
 * order, appended to `out`. False (and *err) on a syntax error. */
bool tpl_parameters(const char *tpl, strvec_t *out, char **err);
/* Template.parameters with its flag: `required` gets the names output or iterated without a guard (an `if` test,
 * `default`/`wrap`/`length`, `??`/`or`, `is defined`); either list may be NULL */
bool tpl_parameters_ex(const char *tpl, strvec_t *out, strvec_t *required, char **err);

/* prompt.blocks: the anchor names (`{% block %}` and `{% slot %}`) a template declares, deduplicated, in source order,
 * appended to `out`. False (and *err) on a syntax error. */
bool tpl_blocks(const char *tpl, strvec_t *out, char **err);

/* PromptDocument: a template with named anchors ({% block name %}default{% endblock %} or {% slot name %}) and a
 * separate set of contributions per render. Text parts are placed verbatim as blocks; fragment parts are templates
 * rendered with their own context whose headings are re-levelled under the anchor (level 0 = relative). */
typedef enum { TPL_APPEND, TPL_PREPEND, TPL_REPLACE } tpl_where_t;
typedef struct tpl_doc tpl_doc_t;
tpl_doc_t *tpl_doc_new(const char *tpl, const json_t *ctx, const tpl_opts_t *o); /* copies tpl, clones ctx */
void tpl_doc_add(tpl_doc_t *d, const char *block, tpl_where_t where, const char *text, int level);
void tpl_doc_add_fragment(tpl_doc_t *d, const char *block, tpl_where_t where, const char *ftpl, const json_t *fctx,
                          int level);
/* Owned text, or NULL with *err ("Unknown prompt block: x", template errors, anchor placement errors). */
char *tpl_doc_render(tpl_doc_t *d, char **err);
void tpl_doc_free(tpl_doc_t *d);

/* prompt.ts format(): trailing whitespace, blank-line runs, table padding and, on request, ASCII symbols and RFC 2119
 * markers. Code fences pass through untouched. pre_render: the authoring-time pass (template lines untouched,
 * lead-ins to lists / fenced examples compacted). */
typedef struct {
    bool pre_render;
    bool ascii_symbols;
    bool rfc2119;
} prompt_format_opts_t;
char *prompt_format_ex(const char *text, const prompt_format_opts_t *o);
char *prompt_format(const char *text); /* post-render phase, no replacements */

/* closeCodeFence: append the closing fence an unclosed ```/~~~ block needs. Owned. */
char *prompt_close_code_fence(const char *text);

/* Load an embedded prompt by relative path under prompts/ (e.g. "coding-agent/prompts/tools/read.md").
 * Users can override by placing a file at ~/.omc/agent/prompts/<same path>. Returns owned text or NULL. */
char *prompt_load(const char *rel);
/* load + render (an override that fails to render falls back to the embedded prompt) */
char *prompt_render(const char *rel, const json_t *ctx);
/* prompt_render over a document: `place` adds contributions to the document of each template tried (`tpl` is its
 * source: the user's override, then the bundled prompt when the override fails) */
typedef void (*tpl_place_fn)(void *ud, tpl_doc_t *d, const char *tpl);
char *prompt_render_doc(const char *rel, const json_t *ctx, tpl_place_fn place, void *ud);
/* load + render (empty ctx); fallback text when the prompt is missing */
char *prompt_load_or(const char *rel, const char *fallback);
/* prompt.doc() over a bundled prompt (named `rel` in diagnostics); prompt_doc_render reports an error like
 * tpl_render does (log, OMC_TEMPLATE_STRICT) and returns "" for it. Never NULL. */
tpl_doc_t *prompt_doc(const char *rel, const json_t *ctx);
char *prompt_doc_render(tpl_doc_t *d);

#endif
