/* plan_review.h - the plan review's state, shared by its cells (ui/planreview.c) and its sheet in a Tern terminal
 * (ui/overlays/plan_review.c) */
#ifndef OMC_UI_OVERLAYS_PLAN_REVIEW_H
#define OMC_UI_OVERLAYS_PLAN_REVIEW_H

#include "tui/markdown.h"
#include "ui/overlays/common.h"

enum { F_TOC, F_BODY, F_ACTIONS };

typedef struct {
    char *note;
    bool line;      /* target kind: line (else section) */
    int row;
    char *context;
    bool truncated;
    char *quote;    /* a comment made on the document of a Tern terminal: the text it is on, and its byte in the section's source */
    size_t at;
    int id;         /* names it there */
} annot_t;

typedef VEC(annot_t) annots_t;

typedef struct {
    int level;
    char *title;
    char *raw;
    tui_markdown_t *md;
    annots_t ann;
} sec_t;

typedef struct {
    int section, row;
    const char *context; /* borrowed from the layout's context table */
    bool truncated;
} anchor_t;

typedef struct {
    char *text;
    annots_t *ann; /* per section */
    size_t nsec;
    strvec_t deleted;
} undo_t;

typedef struct {
    int section, index;
} annsel_t;

struct ui_plan_review {
    tui_component_t base;
    tui_t *tui;
    VEC(sec_t) secs;
    VEC(int) toc;
    int title_index, toc_base_level;
    VEC(int) sec_offsets;
    VEC(anchor_t) anchors;
    strvec_t ctx_texts; /* owned context strings the anchors point at */
    strvec_t body_lines;
    VEC(undo_t) undo;
    strvec_t deleted;

    strvec_t options; /* the approval choices */
    bool *disabled;
    const char *disabled_why; /* static */
    strvec_t metas;   /* per choice ("" none) */
    char *refine_label;
    bool has_feedback; /* Refine is listed while the plan has feedback */
    char *help_suffix, *editor_label, *prompt_title;
    char *save_notice; /* the last successful local export, above the key hints (omp 3cbd6f93f0) */
    int selected;
    /* slider */
    bool has_slider;
    char *slider_caption;
    strvec_t seg_labels, seg_details;
    int slider_index;

    int focus, toc_cursor;
    bool sidebar_shown, pending_scroll_to_toc;
    double scroll_progress;
    int scroll, height; /* scroll view */
    /* the annotation cursor: rows below the scroll top (0 the top row); a change of the body geometry (view size, row
     * count) puts it back on the top row */
    int in_view;
    int geo_w, geo_rows, geo_n, geo_region;

    bool committed;
    char *committed_label;
    bool annotating;
    tui_editor_t *editor;
    bool target_set, target_line;
    int target_section, target_row;
    char *target_context;
    bool target_truncated;
    bool editing;
    annsel_t editing_sel;
    bool chooser_open;
    VEC(annsel_t) chooser;
    int chooser_sel;
    int annotation_rev;
    /* a Tern terminal's sheet (overlays/plan_review.c) */
    strvec_t ids, choice_details; /* per choice: its id, and what it does ("" none) */
    int seq;                      /* comment ids given so far */
    int jump_section;             /* the heading last jumped to, and how often one was */
    int64_t jumps;
    bool measured;                /* the rows its cells would take are known, for the section the scroll is in */

    ui_plan_review_cb_t cb;
};

/* ---------- state (planreview.c) ---------- */

void pr_annot_free(annot_t *a);
annot_t pr_annot_clone(const annot_t *a);
char *pr_join(const ui_plan_review_t *p); /* the plan as saved or copied, ending in a line break; owned */
void pr_set_sections(ui_plan_review_t *p, const char *plan); /* without their notes */
/* moves the line note `a` to the row of `section` that shows its text; false: none does */
bool pr_find_line(ui_plan_review_t *p, size_t section, annot_t *a);
void pr_feedback_changed(ui_plan_review_t *p);
void pr_plan_edited(ui_plan_review_t *p);
void pr_push_undo(ui_plan_review_t *p);
void pr_clear_undo(ui_plan_review_t *p);
void pr_undo(ui_plan_review_t *p);
void pr_delete_section(ui_plan_review_t *p); /* the one at the Contents cursor, with those under it */
void pr_move_slider(ui_plan_review_t *p, int delta);
int pr_toc_at_scroll(ui_plan_review_t *p);
void pr_scrub(ui_plan_review_t *p); /* scrolls to the section at the Contents cursor */
void pr_set_focus(ui_plan_review_t *p, int focus);
bool pr_refine_listed(const ui_plan_review_t *p);
int pr_coerce(ui_plan_review_t *p, int index);
void pr_commit(ui_plan_review_t *p, const char *label);

/* ---------- the sheet (overlays/plan_review.c) ---------- */

tui_node_t *pr_describe(tui_component_t *c);
tui_node_t *pr_focus_node(tui_component_t *c);
void pr_native_key(ui_plan_review_t *p, const tui_key_t *k);
/* puts `note` (taken over) back on the quote it was on; false: the plan no longer has it */
bool pr_restore_quote(ui_plan_review_t *p, size_t section, const char *quote, int64_t at, char *note);
char *pr_quote_line(const char *quote); /* a quote on one line; owned */

#endif
