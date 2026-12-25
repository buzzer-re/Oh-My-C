/* field.h - the text layout `editor` and `input` share between their painter (editor.c) and their widget (w_editor.c).
 * Offsets are bytes; props and events carry UTF-16 units (pt_byte_at, pt_utf16_at). */
#ifndef OMC_TUI_TERM_FIELD_H
#define OMC_TUI_TERM_FIELD_H

#include "tui/term/kinds.h"

/* one visual row of a wrapped text */
typedef struct {
    size_t start, text_end; /* its displayed text */
    size_t end;             /* where the next row starts: blanks a soft break swallowed lie in [text_end, end) */
    int width;              /* cells of the displayed text */
    bool last;              /* it ends its logical line */
} pt_row_t;
typedef VEC(pt_row_t) pt_rows_t;

typedef struct pt_field {
    /* the last layout: the same text at the same width is laid out once */
    char *text;
    int width; /* the wrap width last painted, INT_MAX: unwrapped; 0: never laid out */
    pt_rows_t rows;
    /* the selection made by raw keys: it belongs to one state of the field, so replacing the draft, moving the caret from
     * outside or entering a modal editor does not revive it, even after undo */
    int64_t anchor; /* byte offset, -1: none */
    uint64_t anchor_of;
    /* the widget's last action (widgets/editor.ts FieldState) */
    enum { FIELD_OTHER, FIELD_KILL, FIELD_YANK, FIELD_VERTICAL } action;
    uint64_t after; /* the field's state after it: another one means something else changed it */
    int column;     /* preferred column of vertical moves */
    size_t yank_from, yank_to, yank_index;
    bool yanked;
    strvec_t ring; /* killed text, newest last */
} pt_field_t;

pt_field_t *pt_field(tui_node_t *n);
const char *pt_field_text(const tui_node_t *n);
size_t pt_field_caret(const tui_node_t *n); /* clamped into the text */
/* names text, caret, mode and anchor prop as they are now */
uint64_t pt_field_state(const tui_node_t *n);
/* the raw-key selection's other end, -1 without one that still holds */
int64_t pt_field_anchor(const tui_node_t *n);

/* the rows of the field's text wrapped to `width`, or to the width last painted (0) */
const pt_rows_t *pt_field_rows(tui_node_t *n, int width);
size_t pt_row_of(const pt_rows_t *rows, size_t offset); /* a soft-break boundary belongs to the next row */
int pt_column_of(const char *text, const pt_row_t *row, size_t offset);
size_t pt_offset_at(const char *text, const pt_rows_t *rows, size_t row, int col); /* nearest to a cell column */
/* the widget's keys, for a program that takes some of them first: caret, selection and editing keys of `n`, turned into the
 * events a Tern terminal would send; false: not one of them */
bool pt_field_key(tui_node_t *n, const tui_key_t *k, int page_rows);
/* the far end of the word before (`left`) or after `offset`; at a logical line's edge just over the newline */
size_t pt_word_boundary(const char *s, size_t len, size_t offset, bool left);
size_t pt_previous_boundary(const char *s, size_t offset); /* where the character before `offset` starts */
int pt_cluster_width(const char *s, size_t n); /* a tab expands to TUI_TAB_WIDTH */
bool pt_blank_at(const char *s, size_t n); /* a whitespace character starts here */

#endif
