/* lang.h - file languages for icons and highlighting (omp text/lang.ts, theme/symbols.ts languageKey) */
#ifndef OMC_TUI_LANG_H
#define OMC_TUI_LANG_H

#include "core/core.h"

/* languageFromPath: special basenames first, then the last extension (case-insensitive); NULL when unknown */
const char *tui_lang_from_path(const char *path);
/* the `lang.*` symbol key of a language or file-type name (`ts`, `rust`, `png`), NULL when it has no icon */
const char *tui_lang_icon_key(const char *lang);

#endif
