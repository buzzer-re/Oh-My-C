/* copysel.h - the state of the copy picker (/copy), shared by its keys and cells (copysel.c) and the picker in a Tern terminal
 * (overlays/copy_selector.c), and what a turn has to copy; omp ui/overlays/pickers/copy-selector.tsx. */
#ifndef OMC_UI_COPYSEL_H
#define OMC_UI_COPYSEL_H

#include "ui/overlays.h"
#include "ui/ui.h"

/* ---------- what a turn holds: `ents` are indices of its entries, a message and the tool results folded into it ---------- */

typedef struct {
    char *label, *content, *lang, *href;
    const char *kind; /* "code" | "quote" | "command" | NULL */
} copy_block_t;
typedef VEC(copy_block_t) copy_blocks_t;

/* collectBlocks: markdown code, quotes and links, commands and tool output, appended to `out` */
void copy_blocks(const json_t *entries, const size_t *ents, size_t n, copy_blocks_t *out);
void copy_blocks_free(copy_blocks_t *b);
/* targetCopy: the clipboard text of the whole turn and what it is, its blocks when it has no prose (owned) */
void copy_turn(const json_t *entries, const size_t *ents, size_t n, const copy_blocks_t *blocks, char **content, char **label);
/* turnSearchText: everything the turn says, lowercase: its text, commands and tool output (owned) */
char *copy_search_text(const json_t *entries, const size_t *ents, size_t n);
/* transcriptEntryMessage: a `custom_message` entry reads as a custom message */
const char *copy_entry_role(const json_t *entry);
const json_t *copy_entry_message(const json_t *entry);
char *copy_prose(const json_t *msg); /* an assistant message's text, trimmed (owned) */

/* ---------- the picker ---------- */

typedef struct {
    bool open; /* the ↗ open control */
    size_t block;
    int start, end;
} copy_region_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    ui_copy_cb_t cb;
    json_t *entries;  /* the whole branch */
    json_t *replayed; /* the replayed entries (the tail, or the whole branch) */
    bool truncated;
    tui_container_t *main; /* the replayed blocks; NULL: not made, a Tern terminal needs none */
    ui_tx_targets_t targets;
    size_t selected;
    bool *visible;
    bool expanded;
    copy_blocks_t *cache; /* per target */
    bool *collected;
    char **texts; /* per target: what the filter searches; NULL: not made */
    bool filtering;
    ui_input_t filter;
    char *typed_from; /* the turn outlined when typing began, until a step or click moves on; each edit rests from it */
    bool descended;
    size_t block_sel;
    VEC(copy_region_t) regions;
    VEC(int) region_lines; /* composed line index of each region */
    ui_tx_view_t view;
    int body_top, body_rows, body_total;
    bool done;
    json_t *items; /* the turns as they were sent; NULL: to be made again */
} copysel_t;

copy_blocks_t *copysel_blocks(copysel_t *c, size_t turn);
/* whether each turn shows and holds the filter's words; the count, `out` per target (owned) */
size_t copysel_shown(copysel_t *c, bool **out);
bool copysel_on_turn(copysel_t *c);       /* a turn is outlined: not while the filter matches nothing */
void copysel_load_all(copysel_t *c);      /* the turns before the replayed tail, too */
void copysel_select(copysel_t *c, size_t turn);
void copysel_filter_open(copysel_t *c);
void copysel_filter_changed(copysel_t *c); /* the outline rests where typing began, or on the newest match above it */
void copysel_descend(copysel_t *c);
void copysel_ascend(copysel_t *c);
void copysel_pick(copysel_t *c);                     /* what is selected; the picker closes */
void copysel_pick_part(copysel_t *c, ssize_t block); /* of the selected turn; -1: all of it */
void copysel_open_link(copysel_t *c);
void copysel_escape(copysel_t *c);

/* ---------- overlays/copy_selector.c ---------- */

tui_node_t *copysel_describe(tui_component_t *c);
/* turnPreview: `content` of the turn that `entry` opens, as Markdown or as a plain block */
tui_node_t *copy_turn_preview(tui_node_t *parent, const json_t *entry, const char *content);

#endif
