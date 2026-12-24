/* icons.h - icon glyphs in native frames (port of omp packages/tui/src/native/icons.ts).
 *
 * Components bake Nerd Font glyphs (Private Use Area) into text with a padding space. The terminal draws icons and spaces
 * them itself, so every run of them becomes a span of its own carrying the `icon` token next to the original ones, and
 * the one space that padded it from its neighbour goes. */
#ifndef OMC_TUI_NATIVE_ICONS_H
#define OMC_TUI_NATIVE_ICONS_H

#include "core/core.h"
#include "core/json.h"

bool tsp_has_icon(const char *s, size_t n);
/* a text (a string or an array of spans) with its icons split off, owned; NULL when it holds none */
json_t *tsp_icon_text(const json_t *text);
/* The value prop `name` of a `kind` node goes out with, owned; NULL when it goes out as it is. (A `text` or `shimmer`
 * node's plain `text` with an icon goes out as `spans` instead: the reconciler sees to that.) */
json_t *tsp_icon_prop(const char *kind, const char *name, const json_t *val);

#endif
