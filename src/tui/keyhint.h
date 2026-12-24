/* keyhint.h - key names as the UI shows them: keycap glyphs in the unicode preset, icons in nerd, words in ascii; macOS reads
 * its modifiers as symbols, other platforms as words (port of omp packages/tui/src/theme/keys.ts). */
#ifndef OMC_TUI_KEYHINT_H
#define OMC_TUI_KEYHINT_H

#include "core/core.h"

/* a chord ("shift+tab") in the active symbol preset; "" when a theme blanked its key. Owned. */
char *tui_key_hint(const char *key);
/* the same in another preset (NULL: the active one), with or without macOS modifiers */
char *tui_key_hint_in(const char *key, const char *preset, bool mac);

#endif
