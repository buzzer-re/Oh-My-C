/* kinds.h - the built-in kinds: each file registers its painters and widgets, and lends pieces to the others. */
#ifndef OMC_TUI_TERM_KINDS_H
#define OMC_TUI_TERM_KINDS_H

#include "tui/term/painters.h"

void pt_agent_init(void);
void pt_ansi_init(void);
void pt_badge_init(void);
void pt_button_init(void);
void pt_buttons_init(void);
void pt_card_init(void);
void pt_chart_init(void);
void pt_checklist_init(void);
void pt_code_init(void);
void pt_diff_init(void);
void pt_doc_init(void);
void pt_editor_init(void);
void pt_editor_widget_init(void);
void pt_elapsed_init(void);
void pt_icon_init(void);
void pt_image_init(void);
void pt_json_init(void);
void pt_kbd_init(void);
void pt_kv_init(void);
void pt_layout_init(void);
void pt_list_init(void);
void pt_md_init(void);
void pt_menu_init(void);
void pt_meter_init(void);
void pt_overlay_init(void);
void pt_picker_init(void);
void pt_prefs_init(void);
void pt_prefs_widget_init(void);
void pt_progress_init(void);
void pt_rate_init(void);
void pt_section_init(void);
void pt_seg_init(void);
void pt_shimmer_init(void);
void pt_spinner_init(void);
void pt_status_init(void);
void pt_table_init(void);
void pt_tabs_init(void);
void pt_toast_init(void);
void pt_tool_init(void);
void pt_tree_init(void);
void pt_web_init(void);

/* stacks blocks with `gap` blank rows between those that have rows; the stable head runs through the gaps (layout.ts) */
void pt_stack(tui_block_t *out, const tui_block_t *const *blocks, size_t n, int gap);

/* card.ts */
void pt_body_rows(tui_node_t *n, tui_paint_t *cx, int width, strvec_t *out); /* the children's rows, stacked */
/* a collapsed body clamped to its preview (`… N more lines` after), or dropped without one */
void pt_disclosed(tui_paint_t *cx, strvec_t *rows, bool collapsed, const json_t *preview);
const char *pt_marker(tui_paint_t *cx, const tui_node_t *n); /* `▸ `/`▾ ` of a collapsible node */
/* a rounded box around `rows`, `head` in its top edge, the borders in style `border` */
void pt_box_rows(tui_paint_t *cx, tui_block_t *out, const strvec_t *rows, int width, const char *head, const char *border);
const char *pt_border_of(const char *tone, const char *status);

const char *pt_spinner_frame(tui_paint_t *cx, const char *style);                 /* NULL: the theme's status frames */
const char *pt_spinner_still(tui_paint_t *cx);                                    /* the first status frame */
const char *pt_elapsed_text(tui_paint_t *cx, double ms, const char *format);      /* `4.2s`, `1m 5s`; "clock": `1:05` */
void pt_ansi_lines(const char *text, strvec_t *out);                              /* the lines `text` leaves on a terminal */

/* checklist.ts phaseTitleRow: `II. Build  1/3`, dim when folded */
const char *pt_phase_title(tui_paint_t *cx, const json_t *phase, size_t index, bool folded);

/* button.ts */
const char *pt_keycaps(tui_paint_t *cx, const json_t *keys); /* `["ctrl","g"]` -> `^G` */
const char *pt_click_action(const tui_node_t *n);
bool pt_button_inert(const tui_node_t *n);
const char *pt_button_label(tui_paint_t *cx, const tui_node_t *n, bool focused);

/* tabs.ts tabBar */
typedef struct {
    const char *id, *label, *short_label; /* short_label NULL: it never shrinks */
    bool muted;
} pt_tab_t;
typedef struct {
    const char *id;
    int row, start, end;
} pt_zone_t;
typedef VEC(pt_zone_t) pt_zones_t;
void pt_tab_bar(tui_paint_t *cx, const pt_tab_t *tabs, size_t n, int active, int width, const char *hover, strvec_t *rows, pt_zones_t *zones);

/* picker.ts */
/* the visible slice [*start, *end) of `total` rows showing `index`: centred on it, or with the first row drawn last (`from`,
 * -1: none) scrolled just far enough to reach it */
void pt_scroll_window(int total, int index, int visible, int from, int *start, int *end);
/* a key as the theme's keycaps, "" when a theme blanked it; the primary key of a keybinding action */
const char *pt_key_cap(tui_paint_t *cx, const char *key);
const char *pt_action_cap(tui_paint_t *cx, const char *action);

struct pt_field;
void pt_field_free(struct pt_field *f);

#endif
