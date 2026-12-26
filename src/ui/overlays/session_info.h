/* session_info.h - `/session` info as a sheet of a Tern terminal (session_info.c) */
#ifndef OMC_UI_OVERLAYS_SESSION_INFO_H
#define OMC_UI_OVERLAYS_SESSION_INFO_H

#include "ui/overlays/common.h"

/* `report`: the styled report a text terminal shows (`Key: value` lines with a dim key, bold section heads); `window` 0: the context
 * window is not known. The owned sheet, without handlers. */
tui_node_t *session_info_sheet(const char *report, int64_t tokens, int64_t window, tui_scroll_req_t scroll);

#endif
