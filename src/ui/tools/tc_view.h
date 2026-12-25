/* tc_view.h - a tool call as a `tool` node (port of omp coding-agent/src/ui/tools/contract.ts, ui/transcript/tool-block.tsx
 * and ui/styles/tools/{look,block}.ts).
 *
 * Two halves per tool, as in omp:
 *   - the presenter (omp ui/tools/<tool>.tsx) maps a call to a view: the head's facts and a body of nodes. It draws no rows,
 *     measures nothing and picks no colours. tc_describe() wraps the view in the `tool` node a Tern terminal draws itself.
 *   - the look (omp ui/styles/tools/<tool>.ts) paints that node in any other terminal. It reads the node only: what a look
 *     needs beyond omp's wire props goes into `term`, which never reaches the wire.
 * A tool is converted when both are there; its tc_<tool>() renderer is deleted in the same commit.
 */
#ifndef OMC_UI_TC_VIEW_H
#define OMC_UI_TC_VIEW_H

#include "tui/paint.h"
#include "ui/tools/tc.h"

/* What a presenter fills in; everything is optional and owned by the view. */
typedef struct {
    json_t *head;        /* ToolHead, as wire props: title, target, targetKind, lang, command, href, meta, badges, note, exit */
    json_t *label;       /* header text without a structured head */
    VEC(tui_node_t *) body;
    const char *tone;    /* static; NULL: from the status */
    json_t *preview;     /* {head|tail: n}, "none" or "children" */
    json_t *tools;       /* head actions offered on hover */
    json_t *access;
    json_t *term;        /* facts only the look reads */
    bool expired, open, folded;
    int inline_;         /* -1: the presenter's default, else whether the call is frameless */
} tc_view_t;

/* Fills `v` (zeroed, inline_ -1). False: the call shows nothing in this phase. `c->has_result` tells call from result. */
typedef bool (*tc_present_fn)(const tc_call_t *c, tc_view_t *v);

typedef struct {
    tc_present_fn present;
    bool inline_;      /* frameless by default */
    bool streams_body; /* the body streams while the call is live: the block stays open meanwhile */
} tc_presenter_t;

typedef struct {
    tui_painter_fn paint; /* the `tool` node at the context's width, without the transcript's margins */
    bool margin;          /* framed: a blank row above and below */
    bool animated;        /* spins while the call runs; otherwise painted with motion off */
    bool clocked;         /* draws effects on the clock of its own */
    bool inset;           /* frameless, with the terminal inset of prose */
    bool boxed;           /* wrapped in the tinted custom-tool box */
} tc_look_t;

/* static strings and structs; `default` is what other tools fall back to. `look`: a tool name or a view's `term.look`. */
void tc_presenter_define(const char *tool, const tc_presenter_t *p);
void tc_look_define(const char *look, const tc_look_t *l);
const tc_presenter_t *tc_presenter_for(const char *tool); /* NULL: not converted yet, tc_render() draws it */
const tc_look_t *tc_look_for(const tui_node_t *tool);

/* The call as its `tool` node (toolNodeProps); NULL while the tool has no presenter. Handlers are the caller's. */
tui_node_t *tc_describe(const tc_call_t *c);

/* ---------- for presenters ---------- */

void tc_view_add(tc_view_t *v, tui_node_t *n);
json_t *tc_view_head(tc_view_t *v); /* created on first use */
json_t *tc_view_term(tc_view_t *v);
tui_node_t *tc_text_node(const char *kind, const char *text); /* a text kind with its `text` */

/* ---------- for looks ---------- */

bool tc_look_expanded(const tui_node_t *tool); /* an explicit fold wins over the transcript's expand state */

/* registers every converted tool; called before the first lookup */
void tc_tools_init(void);

#endif
