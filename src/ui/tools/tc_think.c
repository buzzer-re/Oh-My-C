/* tc_think.c - think (port of omp ui/tools/think.tsx and ui/styles/tools/think.ts): the model's private reasoning as Markdown
 * in the thinking face; nothing while empty. Only the call shows, the result adds nothing. */
#include "tui/markdown.h"
#include "ui/tools/tc_common.h"

static bool think_present(const tc_call_t *c, tc_view_t *v) {
    const char *t = json_get_str(c->args, "thoughts");
    if (!t || !t[strspn(t, " \t\r\n")]) return true;
    tui_node_t *md = tc_text_node("md", t);
    tui_node_set_str(md, "role", "omp.think");
    tui_node_set_bool(md, "stream", !c->args_complete);
    tui_node_set_str(md, "tone", "muted");
    tc_view_add(v, md);
    return true;
}

static void think_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    if (!tc_look_count(n)) return;
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.padding_x = 1;
    mo.text_slot = TUI_TC_THINKING_TEXT;
    mo.italic = true;
    tui_md_render(pt_str(tc_look_at(n, 0), "text"), tui_paint_width(cx), &mo, &out->rows);
}

void tc_think_init(void) {
    static const tc_presenter_t THINK = {.present = think_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = think_paint, .margin = true};
    tc_presenter_define("think", &THINK);
    tc_look_define("think", &LOOK);
}
