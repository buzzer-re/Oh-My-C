/* external_editor.h - an editor that runs beside omc (port of the live part of omp utils/external-editor.ts). The editors that take over
 * the terminal ($VISUAL, $EDITOR) are in modes/interactive.c. */
#ifndef OMC_CODING_EXTERNAL_EDITOR_H
#define OMC_CODING_EXTERNAL_EDITOR_H

#include "core/core.h"

/* getTernEditorCommand: opens a file in a Tern block beside this pane and returns once that closes (`tern open --wait`); owned, NULL
 * outside Tern (`TERN_EXE`) */
char *editor_tern_command(void);

/* editInEditorLive: opens `content` in `cmd` and hands `on_save` the text each time the file is saved and differs from what was handed
 * over last, one trailing newline dropped, then NULL once the editor is closed. `on_save` runs on a thread of its own and owns the text.
 * False when nothing was started (then it is never called). */
typedef void (*editor_save_fn)(void *ud, char *text);
bool editor_open_live(const char *cmd, const char *content, const char *ext, editor_save_fn on_save, void *ud);

#endif
