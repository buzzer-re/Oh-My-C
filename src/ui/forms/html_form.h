/* html_form.h - the ask form's state, shared by its cells (ui/formdlg.c) and its nodes in a Tern terminal (ui/forms/html_form.c) */
#ifndef OMC_UI_FORMS_HTML_FORM_H
#define OMC_UI_FORMS_HTML_FORM_H

#include "img/img.h"
#include "text/htmlform.h"
#include "tui/native/backend.h"
#include "ui/overlays.h"
#include "ui/ui.h"

#define PILL_LIMIT 4        /* ask-dialog.tsx: option pills a folded question shows */
#define PILL_LABEL_WIDTH 20 /* widest a pill's label grows, in cells, before it is cut */

enum { STOP_OPTION, STOP_OTHER, STOP_SELECT, STOP_TEXT, STOP_SUBMIT };

typedef struct {
    int kind;
    hf_field_t *field;
    int option;
} stop_t;

enum { MEDIA_LOADING, MEDIA_FAILED, MEDIA_READY };

struct media_job;

typedef struct {
    const hf_block_t *blk;
    int state;
    char *reason;      /* failed */
    char *b64, *mime;  /* ready raster (NULL b64: an SVG drawing, which omc cannot rasterize) */
    char *key;         /* image key (Kitty ids) */
    char *svg;         /* an <img>'s SVG source, which only a Tern terminal draws */
    char blob[65];     /* natively: what its bytes are registered as, "" until then, and the size its header states */
    int w, h;
    img_t pixels;      /* a card's picture for the terminal's deck, CARD_PIXELS on a side at most; `px` NULL: none */
    struct media_job *job;
} media_t;

/* The pictures of the ask that is open (one at a time): an <img> loads in the background and is drawn once it lands. */
typedef struct {
    VEC(media_t) v;
    uint64_t id;
    int version;    /* counts what landed */
    tui_t *tui;     /* NULL in tests: a picture loads at once */
    const char *cwd;
} form_pics_t;

/* blocks [start, end) of one form section */
typedef struct {
    size_t section, start, end;
} part_t;
typedef VEC(part_t) parts_t;

/* a question group: the section parts it shows while open, and the fields in them */
typedef struct {
    parts_t parts;
    VEC(hf_field_t *) fields;
} group_t;

typedef struct fd {
    tui_component_t base;
    ui_form_opts_t o;
    hf_form_t *form;
    VEC(stop_t) stops;
    bool **checked;          /* per field index (choice) */
    ui_input_t *inputs;      /* per field index (single-line text) */
    tui_editor_t **editors;  /* per field index (textarea) */
    ui_input_t *others;      /* per field index (choice with `other`) */
    char **other_seen;       /* per field index: a radio group's Other text as last seen */
    int focus;
    bool sole; /* the keys reach one field only: Enter on it submits (omp 05c0e53513) */
    parts_t intro;           /* context above every question group */
    VEC(group_t) groups;     /* question groups, the one holding focus open */
    int *field_group;        /* per field index: its group */
    int scroll;              /* first column row the body shows */
    /* set while ↑ scrolls up to the open question's cut-off head: the body keeps its offset instead of following
     * focus until another key brings focus back */
    bool peek;
    struct {
        bool valid;
        int focus, offset, rows, head, end;
    } view; /* the last body render: the focus it showed, its offset, height, and the open question's rows [head, end) */
    int frame_row, frame_rows; /* where the last render landed in the frame: the card's rows for wheel hit-testing */
    char *height_key;
    int height_rows;
    hf_field_t *open;        /* dropdown showing its options */
    int highlight;
    int64_t deadline;
    int remaining;           /* -1: no countdown */
    int timer_id;
    form_pics_t pics;
    bool hidden, closed;
    int shown_group;          /* natively: the open question last described (+2, 0: none yet), and how often it changed */
    int64_t reveals;
    char ***notes;            /* per field index (choice): per option, the saved note (NULL: none) */
    int hold;                 /* the run shows `blocked` on this form (ui_signals_hold_blocked); 0: none */
    tui_editor_t *note_ed;    /* the note being edited (NULL: none) */
    hf_field_t *note_field;
    int note_option;
} fd_t;

enum { SUM_ANSWER, SUM_WELL, SUM_PILLS };

typedef struct {
    char *label;
    bool chosen;
} pill_t;

/* FoldSummary: the typed answer, an empty field's placeholder, or the options as pills */
typedef struct {
    int kind;
    char *text; /* answer / well placeholder */
    char *note; /* the first chosen option's note, one line (NULL: none) */
    VEC(pill_t) pills;
} summary_t;

/* ---------- state (formdlg.c) ---------- */

size_t fd_idx(const hf_field_t *f);
bool fd_is_dropdown(const hf_field_t *f);
bool fd_reachable(const hf_field_t *f);
int fd_current(const fd_t *v, const hf_field_t *f); /* its checked option, -1: none */
void fd_choose(fd_t *v, const hf_field_t *f, int option);
void fd_toggle(fd_t *v, const hf_field_t *f, int option);
bool fd_other_chosen(fd_t *v, const hf_field_t *f);
char *fd_text_value(const fd_t *v, const hf_field_t *f); /* owned */
bool fd_answered(fd_t *v, const hf_field_t *f);
char *fd_live_error(fd_t *v, const hf_field_t *f); /* owned, NULL when none */
char *fd_progress(fd_t *v);                        /* `2 of 5 answered`; owned, NULL under two questions */
void fd_fold_summary(fd_t *v, const hf_field_t *f, summary_t *out);
void fd_summary_free(summary_t *s);
bool fd_is_fold_caption(const hf_section_t *sec, size_t at, const hf_field_t *focused);

hf_field_t *fd_field_of_stop(const fd_t *v, int i); /* NULL for Submit */
int fd_group_of_stop(const fd_t *v, int i);         /* groups.n for Submit */
int fd_answer_stop(fd_t *v, const hf_field_t *f);
void fd_set_focus(fd_t *v, int index);

void fd_start_note(fd_t *v, int target); /* -1: on the highlighted option */
void fd_save_note(fd_t *v);
void fd_close_note(fd_t *v);
void fd_reset_countdown(fd_t *v);
void fd_submit(fd_t *v); /* these two end the form: `v` is gone */
void fd_cancel(fd_t *v);

void form_pics_open(form_pics_t *p, tui_t *tui, const char *cwd); /* `cwd` is borrowed */
void form_pics_load(form_pics_t *p, const hf_block_t *blk, bool pixels); /* for the two kinds of picture blocks */
media_t *form_pics_of(form_pics_t *p, const hf_block_t *blk);
void form_pics_close(form_pics_t *p);

/* the one row of a hidden ask: its title, `summary` clipped to fit, and how to bring it back; owned */
char *form_hidden_row(const char *title, const char *summary, int width);

/* the ask at the end of the transcript, over the composer: it has the keys unless there is a draft */
void ask_mount(ui_t *u, tui_component_t *ask);
void ask_unmount(ui_t *u, tui_component_t *ask); /* destroys it */

/* ---------- its nodes (forms/html_form.c) ---------- */

/* The card, for the component it is mounted in: that one gets its keys and is given to its events, which go to the ask
 * waiting then. */
tui_node_t *html_form_describe(fd_t *v, tui_component_t *slot);

/* a content block of a form or a card, its pictures `rows` high at most */
tui_node_t *form_block(form_pics_t *pics, const hf_block_t *b, int rows);
int form_picture_rows(tui_t *tui);

/* shared with the deck: an empty card with its head (`moves`: its parts glide to their new places), the warning that sending the
 * draft skips it (NULL: none), and the start of its action bar, the seconds left (-1: no countdown) and a spacer */
tui_node_t *form_card(const char *progress, bool moves);
void form_skip_notice(tui_node_t *card, tui_node_t *body, const char *notice, bool moves);
void form_countdown(tui_node_t *actions, int remaining);

#endif
