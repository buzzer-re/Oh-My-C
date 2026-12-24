/* index.c - registers every built-in painter and widget (port of omp packages/tui/src/term/painters/index.ts). */
#include "tui/term/kinds.h"

void tui_term_painters(void) {
    pt_agent_init();
    pt_ansi_init();
    pt_badge_init();
    pt_button_init();
    pt_buttons_init();
    pt_card_init();
    pt_chart_init();
    pt_checklist_init();
    pt_code_init();
    pt_diff_init();
    pt_doc_init();
    pt_editor_init();
    pt_editor_widget_init();
    pt_elapsed_init();
    pt_icon_init();
    pt_image_init();
    pt_json_init();
    pt_kbd_init();
    pt_kv_init();
    pt_layout_init();
    pt_list_init();
    pt_md_init();
    pt_menu_init();
    pt_meter_init();
    pt_overlay_init();
    pt_picker_init();
    pt_prefs_init();
    pt_prefs_widget_init();
    pt_progress_init();
    pt_rate_init();
    pt_section_init();
    pt_seg_init();
    pt_shimmer_init();
    pt_spinner_init();
    pt_status_init();
    pt_table_init();
    pt_tabs_init();
    pt_toast_init();
    pt_tool_init();
    pt_tree_init();
    pt_web_init();
}
