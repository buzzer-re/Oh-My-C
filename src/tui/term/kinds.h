/* kinds.h - the built-in kinds: each file registers its painters and widgets, and lends pieces to the others. */
#ifndef OMC_TUI_TERM_KINDS_H
#define OMC_TUI_TERM_KINDS_H

#include "tui/term/painters.h"

void pt_layout_init(void);

/* stacks blocks with `gap` blank rows between those that have rows; the stable head runs through the gaps (layout.ts) */
void pt_stack(tui_block_t *out, const tui_block_t *const *blocks, size_t n, int gap);

#endif
