/* wtcell.h - Windows Terminal's displayed text-cell shape, read from its settings file (port of omp pi-tui
 * driver/caps/windows-terminal.ts).
 *
 * WT answers `CSI 16 t` / `CSI 14 t` with SIXEL's fixed virtual 10x20 cell and its renderer stretches every 10x20
 * SIXEL cell into the font's real cell. When a profile reshapes the cell (`font.cellWidth` / `font.cellHeight`) images
 * laid out in 10x20 cells display squashed, and no VT query reports the font cell: the settings file is the only
 * source. The ratio is an estimate (WT rounds the cell to device pixels at a DPI we cannot know). */
#ifndef OMC_TUI_WTCELL_H
#define OMC_TUI_WTCELL_H

#include "core/core.h"
#include "core/json.h"

/* cellAspectFromSettings: the displayed width/height of a text cell for `profile_id` (NULL: the default profile), or
 * 0 when the profile does not reshape the cell */
double tui_wt_cell_aspect_from_settings(const json_t *settings, const char *profile_id);
/* windowsTerminalCellAspect: the running profile's displayed cell width/height from WT's settings.json (native
 * Windows: %LOCALAPPDATA%; WSL: the Windows account's LocalAppData through the drive mount, found from LOCALAPPDATA,
 * else the interop PATH, else the account named like the Linux user, else the only account with settings), 0 when
 * unknown or not reshaped. Reads files: call it for a detected local Windows Terminal only. */
double tui_wt_cell_aspect(void);

/* filesystem access the lookup uses (tests inject one) */
typedef struct {
    char *(*read)(const char *path, size_t *n);    /* owned text, NULL when unreadable */
    int (*list)(const char *dir, strvec_t *names); /* entry names; -1 when unreadable */
    int64_t (*mtime)(const char *path);
} tui_wt_io_t;
double tui_wt_cell_aspect_io(const tui_wt_io_t *io);

#endif
