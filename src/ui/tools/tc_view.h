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
    json_t *head;        /* ToolHead, as wire props: title, target, targetKind, lang, command, href, meta, badges, note, exit;
                          * and `intent`, for a call whose arguments give none */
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
    bool animated;        /* spins while the call does (tc_call_t.spinner); otherwise painted with motion off */
    bool clocked;         /* draws effects on the clock of its own */
    bool inset;           /* frameless, with the terminal inset of prose */
    bool boxed;           /* wrapped in the tinted custom-tool box */
} tc_look_t;

/* static strings and structs; `default` is what other tools fall back to. `look`: a tool name or a view's `term.look`. */
void tc_presenter_define(const char *tool, const tc_presenter_t *p);
void tc_look_define(const char *look, const tc_look_t *l);
const tc_presenter_t *tc_presenter_for(const char *tool); /* NULL: none of its own; `mcp__` stands for every MCP tool */
const tc_look_t *tc_look_for(const tui_node_t *tool);

/* The call as its `tool` node (toolNodeProps); NULL while the tool has no presenter. Handlers are the caller's. A call that
 * shows nothing now is a hidden node. */
tui_node_t *tc_describe(const tc_call_t *c);
/* A tool command inside a shell run (omp ToolCommandNode): a head line over the body, drawn by the tool's own look. `c` is
 * `nested`; NULL without a presenter. */
#define TC_COMMAND_ROLE "omp.tool.bash.command-tool"
tui_node_t *tc_command_node(const tc_call_t *c, const tc_presenter_t *p);
/* the node of one of `run`'s recorded dispatches; `output`: what it printed, when it stands for the run's whole output */
tui_node_t *tc_dispatch_node(const tc_call_t *run, const json_t *dispatch, const char *output, bool running, size_t index);
/* a run the user typed (tc_bang_t) */
tui_node_t *tc_describe_bang(const tc_bang_t *b);
/* A run of consecutive reads as one block (ReadGroupBlock). Calls with a `concise` summary are activity rows of their own,
 * keyed `c<id>`, the others one group keyed `full`. */
tui_node_t *tc_describe_reads(const tc_call_t *calls, size_t n);
json_t *tc_read_peek(const json_t *content, const json_t *details); /* the picture a read returned, as a hover card; NULL: none */
/* the node's rows outside a TUI, at the paint clock `now` in a terminal of `term_rows` (0: unknown); consumes `n` */
void tc_node_rows(tui_node_t *n, int64_t now, int term_rows, int width, strvec_t *out);
/* what tc_describe() takes for a call: an unknown tool's is the generic card's; NULL: not converted yet */
const tc_presenter_t *tc_presenter_of(const tc_call_t *c);

/* ---------- for presenters ---------- */

void tc_view_add(tc_view_t *v, tui_node_t *n);
json_t *tc_view_head(tc_view_t *v); /* created on first use */
json_t *tc_view_term(tc_view_t *v);
/* A text kind with its `text`: valid and, unless `ansi`, plain. What had to go stays for the look (tc_look_text). */
tui_node_t *tc_text_node(const char *kind, const char *text);
void tc_text_source(tui_node_t *n, const char *source); /* the look's text, when it is another than the wire's */
void tc_head_str(tc_view_t *v, const char *prop, const char *s); /* a head fact, as one plain line; NULL: none */
void tc_head_meta(tc_view_t *v, const char *s);                  /* one more of `meta` */
json_t *tc_span(const char *t, const char *style);               /* `{t, s}`, plain; style NULL: none */
tui_node_t *tc_spans_node(json_t *spans, const char *wrap);      /* a `text` of spans */
json_t *tc_preview_lines(int n);                                 /* `{lines: n}` */
char *tc_plain_text(const json_t *text);                         /* a TspText without its styles (owned) */
char *tc_args_summary(const json_t *args, size_t max);           /* argsSummaryChars, for a head's target (owned) */
/* what the generic card shows, for a presenter that cannot make sense of its arguments */
bool tc_default_present(const tc_call_t *c, tc_view_t *v);

/* ---------- for looks ---------- */

/* A look paints a `tool` node, or the `col` of a tool command inside a shell run (tc_command_node), whose tool facts are in
 * `term.tool`: read both through these. The body leaves out what the node adds around it (a command's head line). */
const json_t *tc_look_prop(const tui_node_t *tool, const char *prop);
const char *tc_look_str(const tui_node_t *tool, const char *prop); /* NULL unless a string */
const json_t *tc_look_term(const tui_node_t *tool, const char *fact);
size_t tc_look_count(const tui_node_t *tool);
tui_node_t *tc_look_at(const tui_node_t *tool, size_t i);
tui_node_t *tc_look_find(const tui_node_t *n, const char *key); /* a child by its node key; NULL: none */
const char *tc_look_text(const tui_node_t *n);                  /* a text kind's text as the tool gave it */
bool tc_look_nested(const tui_node_t *tool);
bool tc_look_expanded(const tui_node_t *tool); /* an explicit fold wins over the transcript's expand state */
bool tc_look_active(const tui_node_t *tool);   /* pending or running */
bool tc_look_failed(const tui_node_t *tool);   /* its last result, partial or not, reported an error */
/* the spinner's frame for tc_status_icon() and tc_spinner_frame(); -1: the call does not spin */
int tc_look_spinner(const tui_node_t *tool, tui_paint_t *cx);
/* ms the call has been running at the paint clock, or ran; -1: unknown */
int64_t tc_look_elapsed(const tui_node_t *tool, tui_paint_t *cx);
/* rows a collapsed preview may take in the terminal's viewport */
int tc_look_window(void);
/* the still head glyph: success, error, info for a skipped call; pending while it works */
tc_status_t tc_look_status(const tui_node_t *tool);

/* a result picture the block draws under the look (`term.role`, omp RESULT_IMAGE_ROLE) */
#define TC_PICTURE_ROLE "omp.tool.image"

/* registers every converted tool; called before the first lookup */
void tc_tools_init(void);
void tc_default_init(void);
void tc_toolcmd_init(void);
void tc_shell_init(void);
void tc_eval_init(void);
void tc_read_init(void);
void tc_write_init(void);
void tc_edit_init(void);
void tc_search_init(void);
void tc_find_init(void);
void tc_ast_init(void);

#endif
