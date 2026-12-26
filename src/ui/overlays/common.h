/* common.h - what the native sheets, pickers and panels share (port of omp coding-agent/src/ui/overlays/panels/common.tsx,
 * overlays/sheet.tsx, overlays/pickers/select-sheet.tsx and forms/field.tsx).
 *
 * A screen keeps its component: state, keys and, in any other terminal, its rows (`render`). For a Tern terminal its `describe`
 * returns omp's nodes, built with these. Clicks and edits arrive at the on_event given to ov_handle(); raw keys go to the
 * component's handle_key as always. */
#ifndef OMC_UI_OVERLAYS_COMMON_H
#define OMC_UI_OVERLAYS_COMMON_H

#include "tui/native/backend.h"
#include "ui/dock/dock.h"
#include "ui/messages/messages.h"
#include "ui/overlays.h"

/* A described screen's root: `on_event` gets what its nodes do (ud: `c`), `c` every key and paste before any widget does. */
void ov_handle(tui_node_t *root, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud));
/* the same, but a key `c` returns false for goes on to the widget of the focused node, which sends the events Tern would */
void ov_handle_first(tui_node_t *root, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud));

/* sheetView: an `overlay`, centred, medium and modal until the caller sets otherwise. `role` may be NULL. */
tui_node_t *ov_sheet(const char *role, const char *title);

/* ---------- buttons ---------- */

typedef struct {
    const char *key;      /* NULL: the action's name */
    const char *title;    /* NULL: the label */
    const char *tone, *icon, *href, *mark;
    const char *keycap;   /* a key's name (`escape`) */
    const char *disabled; /* why it cannot run now */
    bool busy;
} ov_button_t;
/* ActionButton (`omp.btn`); `b` may be NULL */
tui_node_t *ov_button(tui_node_t *parent, const char *act, const char *label, const ov_button_t *b);
/* EscCloseButton: sends `act` (NULL: "close") */
tui_node_t *ov_esc_close(tui_node_t *parent, const char *key, const char *act);
/* IconButton (`omp.app.ibtn`, `.set` while `on`); aria NULL: the title */
tui_node_t *ov_icon_button(tui_node_t *parent, const char *key, const char *name, const char *act, const char *title, const char *aria,
                           bool on);
/* QuietButton (`omp.app.qbtn`) */
tui_node_t *ov_quiet_button(tui_node_t *parent, const char *act, const char *label, const char *title, const char *icon);
const char *ov_segmented(void); /* segmentedVariant(): of a `tabs` control, NULL: unset */

/* the row of buttons at the foot of a sheet, on its right */
tui_node_t *ov_actions(tui_node_t *parent);
void ov_close_button(tui_node_t *actions); /* Close, on tui.select.cancel */

/* ---------- reading ---------- */

/* Styled text as spans without escapes, colors by the theme's names (styledSpans); an array, empty for no text. */
json_t *ov_styled_spans(const char *styled);
/* Arrow, page, Home and End keys as the next request to scroll a node (tui_node_set_scroll()); false: another key */
bool ov_scroll_key(tui_scroll_req_t *r, const tui_key_t *k);

/* ---------- hints ---------- */

tui_node_t *ov_hints(tui_node_t *parent, const char *key);                        /* the strip `omp.overlay.hints` */
tui_node_t *ov_hint(tui_node_t *hints, const char *key_name, const char *label);  /* `kbd` and its muted label */

/* ---------- pickers ---------- */

/* pickerAction: {id, label, keys}; `key_name` a key's name, NULL: none. Set `primary`, `end`, `tone`... on the result. */
json_t *ov_action(const char *id, const char *label, const char *key_name);
json_t *ov_close_action(const char *label); /* the last of every bar, on tui.select.cancel; NULL: "Close" */
/* the action bar of a sheet that picks one item: `label` (NULL: "Select") on tui.select.confirm, and Close */
json_t *ov_pick_actions(const char *label);
/* What a sheet's `picker` sent, for lists whose events all mean the same: */
typedef enum { OV_NONE, OV_SELECT, OV_PICK, OV_CLOSE, OV_ACT } ov_pick_t;
/* SELECT and PICK: `ev->item`; ACT: another action, `ev->act` */
ov_pick_t ov_picker_event(const tui_event_t *ev);

/* ---------- text fields ---------- */

/* An `input` that shows `in`; its edits come as events. A secret one shows bullets. */
tui_node_t *ov_input(tui_node_t *parent, const char *key, const ui_input_t *in, const char *placeholder, bool secret);
/* `query` and `cursor` of a picker, or `text` and `cursor` of any other field, from `in` */
void ov_input_props(tui_node_t *n, const char *text_prop, const ui_input_t *in);
/* applies an `edit` of the field to `in`; false: another event, or an edit of a text it no longer has */
bool ov_input_event(ui_input_t *in, const tui_event_t *ev, bool secret);

#endif
