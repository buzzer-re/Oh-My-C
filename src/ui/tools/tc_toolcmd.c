/* tc_toolcmd.c - mounted tools invoked inside a shell run (`<tool> …`, `<tool> --help`), recorded on its result as dispatches
 * (omp ui/tools/tool-command.tsx, eval-status.ts opIcon and ui/styles/tools/tool-command.ts). */
#include "ui/tools/tc_view.h"

#include "tui/ansi.h"
#include "tui/symbols.h"
#include "tui/term/painters.h"

/* displayLabel: the mounted tool's label, else `server/tool` for an MCP name, else the name */
static char *tool_command_label(const tc_call_t *c, const char *name) {
    const char *l = c->label_of ? c->label_of(name) : NULL;
    char *raw;
    const char *us = !l && !strncmp(name, "mcp__", 5) ? strchr(name + 5, '_') : NULL;
    if (l) raw = xstrdup(l);
    else if (us) raw = xasprintf("%.*s/%s", (int)(us - (name + 5)), name + 5, us + 1);
    else raw = xstrdup(name);
    char *san = tc_sanitize_line(raw);
    free(raw);
    return san;
}

/* opIcon: the theme icon name of an op or a session tool called by name (eval-status.ts OP_ICONS) */
const char *tc_op_icon(const char *op) {
    static const char *const ICONS[][2] = {
        {"read", "icon.file"},        {"write", "tool.write"},      {"writefile", "tool.write"},  {"env", "cmd.gear"},
        {"grep", "icon.search"},      {"glob", "icon.search"},      {"find", "icon.search"},      {"ast_grep", "icon.search"},
        {"run", "tool.bash"},         {"bash", "tool.bash"},        {"todo", "tool.todo"},        {"tool_define", "icon.extensionTool"},
        {"log", "cmd.prompt"},        {"phase", "icon.pin"},        {"output", "icon.output"},    {"pip", "icon.package"},
        {"cd", "icon.folder"},        {"pwd", "icon.folder"},       {"ls", "icon.folder"},        {"time", "icon.time"},
        {"timeit", "icon.time"},      {"reset", "cmd.restart"},     {"workpool", "icon.agents"},  {"mcp_progress", "icon.extensionMcp"},
        {"commit", "icon.git"},       {"dsm", "cmd.stethoscope"},   {"browser", "cmd.globe"},     {"computer", "cmd.computer"},
        {"archive", "cmd.history"},   {"ratchet", "cmd.shield"},    {"edit", "tool.edit"},        {"apply_patch", "tool.edit"},
        {"ast_edit", "tool.edit"},    {"ask", "tool.ask"},          {"task", "tool.task"},        {"web_search", "tool.webSearch"},
        {"lsp", "tool.lsp"},          {"debug", "tool.debug"},      {"github", "tool.gh"},        {"gitlab", "tool.gl"},
        {"wait", "tool.job"},         {"goal", "tool.goal"},        {"resolve", "tool.resolve"},  {"recall", "tool.memory"},
        {"reflect", "tool.memory"},   {"retain", "tool.memory"},    {"eval", "tool.eval"}};
    for (size_t i = 0; i < ARRAY_LEN(ICONS); i++)
        if (str_eq(op, ICONS[i][0])) return ICONS[i][1];
    /* "mcp", which ThemeSymbols.icon resolves through commandIcons to icon.extensionMcp */
    return !strncmp(op, "mcp__", 5) ? "icon.extensionMcp" : "icon.extensionTool";
}

/* toolIcon: the preset's glyph of icon `name` (ThemeSymbols.icon: the key, `icon.<name>`, `cmd.<name>`), the extension
 * tool icon when it has none */
const char *tc_tool_icon(const char *name) {
    char k1[64], k2[64];
    snprintf(k1, sizeof k1, "icon.%s", name);
    snprintf(k2, sizeof k2, "cmd.%s", name);
    const char *g = tui_sym_known(name) ? tc_sym(name) : tui_sym_known(k1) ? tc_sym(k1) : tui_sym_known(k2) ? tc_sym(k2) : "";
    return *g ? g : tc_sym("icon.extensionTool");
}

/* ---------- `--help` ---------- */

static bool help_present(const tc_call_t *c, tc_view_t *v) {
    tc_head_str(v, "target", "--help");
    json_set_str(tc_view_head(v), "targetKind", "text");
    json_set_str(tc_view_term(v), "look", "tool-help");
    json_set_str(tc_view_term(v), "icon", tc_op_icon(c->name));
    if (c->is_error) v->tone = "error";
    return true;
}

static void paint_help(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    char *glyph = tc_look_failed(n) ? tc_status_icon(TC_ST_ERROR, -1)
                                    : tc_fg(TUI_TC_MUTED, tc_tool_icon(json_sv(tc_look_term(n, "icon"))));
    tc_status_line_t sl = {.icon_override = glyph, .spinner = -1, .title = pt_plain(cx, tc_look_prop(n, "title")), .title_slot = -1,
                           .description = pt_fg(cx, TUI_TC_DIM, "--help")};
    char *line = tc_status_line(&sl);
    strvec_push_own(&out->rows, tui_truncate_to_width(line, tui_paint_width(cx), PT_ELLIPSIS));
    free(line);
    free(glyph);
}

/* ---------- commands of tools without a presenter yet ---------- */

typedef struct {
    tc_call_t c;
    char *name, *label, *cwd;
    json_t *args, *content, *details;
} rows_t;

static void rows_paint(tui_node_t *n, int width, strvec_t *out, void *ud) {
    const tc_call_t *c = &((rows_t *)ud)->c;
    if (!tc_propose_nested(c, width, out)) tc_render_unconverted(c, width, out);
}

static void rows_free(void *ud) {
    rows_t *r = ud;
    free(r->name);
    free(r->label);
    free(r->cwd);
    json_free(r->args);
    json_free(r->content);
    json_free(r->details);
    free(r);
}

static tui_node_t *rows_node(const tc_call_t *c) {
    rows_t *r = xcalloc(1, sizeof *r);
    r->c = *c;
    r->c.name = r->name = xstrdup(c->name);
    r->c.label = r->label = xstrdup(c->label);
    r->c.cwd = r->cwd = c->cwd ? xstrdup(c->cwd) : NULL;
    r->c.args = r->args = json_clone(c->args);
    r->c.content = r->content = json_clone(c->content);
    r->c.details = r->details = c->details ? json_clone(c->details) : NULL;
    tui_node_t *n = tui_node_canvas(&(tui_canvas_t){.paint = rows_paint, .free_ud = rows_free, .ud = r});
    json_t *term = json_obj();
    json_set_str(term, "role", TC_COMMAND_ROLE);
    tui_node_set(n, "term", term);
    return n;
}

/* ---------- one invocation ---------- */

tui_node_t *tc_dispatch_node(const tc_call_t *run, const json_t *dispatch, const char *output, bool running, size_t index) {
    static const tc_presenter_t HELP = {.present = help_present};
    const char *tool = json_get_str(dispatch, "tool");
    if (!tool) return NULL;
    bool help = str_eq(json_get_str(dispatch, "mode"), "help");
    const json_t *args = json_get_obj(dispatch, "args");
    char *label = tool_command_label(run, tool);
    json_t *none = args ? NULL : json_obj(), *content = json_arr();
    if (output && *output) {
        json_t *b = json_obj();
        json_set_str(b, "type", "text");
        json_set_str(b, "text", output);
        json_push(content, b);
    }
    int exit_code = (int)json_get_int(dispatch, "exitCode", 0);
    tc_call_t c = {.name = tool, .label = label, .args = args ? args : none, .content = content,
                   .details = json_get(dispatch, "inner"), .has_result = true, .partial = running, .is_error = exit_code != 0,
                   .expanded = run->expanded, .spinner = -1, .elapsed_ms = -1, .exec_started = true, .cwd = run->cwd,
                   .term_rows = run->term_rows, .now_ms = run->now_ms, .label_of = run->label_of, .args_complete = true,
                   .nested = true, .exit_code = exit_code,
                   /* an unmounted MCP name has no presenter: the generic card draws it */
                   .unregistered = !args || (!strncmp(tool, "mcp__", 5) && !(run->label_of && run->label_of(tool)))};
    tui_node_t *n = help ? tc_command_node(&c, &HELP) : tc_command_node(&c, tc_presenter_of(&c));
    if (!n) n = rows_node(&c);
    char key[32];
    snprintf(key, sizeof key, "tool-command-%zu", index);
    tui_node_set_key(n, key);
    json_free(content);
    json_free(none);
    free(label);
    return n;
}

void tc_toolcmd_init(void) {
    static const tc_look_t LOOK = {.paint = paint_help};
    tc_look_define("tool-help", &LOOK);
}
