/* html_form.c - the ask form as nodes for a Tern terminal (port of omp coding-agent/src/ui/forms/html-form/html-form.tsx, the
 * folds of ui/overlays/panels/ask-dialog.tsx, and the pointer half of html-form/model.ts).
 *
 * The form is a card at the end of the transcript: the question that has the highlight is open, the others are folded to their
 * answers. State and keys are formdlg.c's, which also draws it in any other terminal; clicks and what Tern edits in a field
 * arrive here. */
#include "ui/forms/html_form.h"
#include "ui/forms/media.h"
#include "ui/overlays/common.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <math.h>

#define MAX_PICTURE_ROWS 14
#define FIELD_ROWS 4 /* of a text box before it scrolls */
#define OTHER_PROMPT "Other: "
#define BULLET "\xe2\x80\xa2"
#define CHECK "\xe2\x9c\x93"
#define PEN "\xe2\x9c\x8e"

/* where the highlight is: the open field (NULL: the Submit row) and its row */
static hf_field_t *open_field(const fd_t *v) { return fd_field_of_stop(v, v->focus); }
static bool on_other(const fd_t *v) { return v->stops.v[v->focus].kind == STOP_OTHER; }

static void motion(tui_node_t *n, const char *key) {
    tui_node_set_key(n, key);
    tui_node_set_str(n, "motionKey", key);
}

/* flattenLine: whitespace runs as one space, trimmed; owned */
static char *flat(const char *s) {
    char *clean = tc_form_sanitize(s), *one = hf_one_line(clean);
    free(clean);
    return one;
}

static char *mask(const char *s) {
    sb_t b = SB_INIT;
    for (; *s; s++)
        if ((*s & 0xc0) != 0x80) sb_append(&b, BULLET);
    return sb_detach(&b);
}

/* ---------- content ---------- */

/* pictureRowLimit: fewer when the card (70% of the terminal) is short */
int form_picture_rows(tui_t *tui) {
    int rows = tui ? tui_term(tui)->rows : 40;
    return MAX(1, MIN(MAX_PICTURE_ROWS, (int)floor(rows * 0.7) - 4));
}

static tui_node_t *picture(form_pics_t *pics, const hf_block_t *b, int rows) {
    media_t *m = form_pics_of(pics, b);
    const char *alt = b->alt ? b->alt : "";
    if (m && m->state == MEDIA_READY && form_media_blob(m)) {
        tui_node_t *n = msg_node(NULL, "image", NULL, NULL);
        json_t *max = json_obj();
        json_set(max, "h", json_str_own(xasprintf("%dlines", rows)));
        tui_node_set(n, "alt", msg_str(alt));
        tui_node_set_str(n, "blob", m->blob);
        if (m->w > 0 && m->h > 0) {
            tui_node_set_int(n, "w", m->w);
            tui_node_set_int(n, "h", m->h);
        }
        tui_node_set(n, "max", max);
        return n;
    }
    char *label = m && m->state == MEDIA_FAILED ? xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 couldn't load: %s", alt, m->reason)
                                                : xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 loading\xe2\x80\xa6", alt);
    tui_node_t *n = msg_spans(NULL, NULL, "omp.ask.text", msg_span(NULL, label, "muted"));
    tui_node_set_str(n, "truncate", "end");
    free(label);
    return n;
}

tui_node_t *form_block(form_pics_t *pics, const hf_block_t *b, int rows) {
    return b->kind == HF_B_IMAGE || b->kind == HF_B_SVG ? picture(pics, b, rows) : tc_form_block(b);
}

/* ---------- the open field ---------- */

/* a text box: `text` with the caret at byte `cur` */
static tui_node_t *text_box(tui_node_t *parent, const char *kind, const char *key, const char *text, size_t cur) {
    tui_node_t *n = msg_node(parent, kind, key, NULL);
    tui_node_set_bool(n, "sendable", false);
    tui_node_set_str(n, "text", text);
    tui_node_set_int(n, "cursor", pt_utf16_at(text, cur));
    if (!strcmp(kind, "editor")) tui_node_set_int(n, "maxLines", FIELD_ROWS);
    return n;
}

static tui_node_t *editor_box(tui_node_t *parent, tui_editor_t *ed) {
    char *text = tui_editor_get_text(ed);
    tui_node_t *n = text_box(parent, "editor", "input", text, tui_editor_caret(ed));
    free(text);
    return n;
}

static void note_box(fd_t *v, tui_node_t *list, size_t i) {
    char key[32], *option = hf_spans_text(&v->note_field->opts.v[i].label), *label = flat(option), *title = xasprintf("Note for %s", label);
    snprintf(key, sizeof key, "note%zu", i);
    tui_node_t *n = editor_box(msg_node(list, "col", key, "omp.field"), v->note_ed);
    json_t *actions = json_obj();
    json_set_str(actions, "outside", "save-note");
    tui_node_set_str(n, "role", "omp.ask.note.editor");
    tui_node_set(n, "title", msg_str(title));
    tui_node_set(n, "actions", actions);
    free(option), free(label), free(title);
}

static void choice_controls(fd_t *v, tui_node_t *parent, const hf_field_t *f) {
    size_t fi = fd_idx(f);
    bool other = fd_other_chosen(v, f); /* before the checks are read: typing it drops a radio group's pick */
    const bool *checked = v->checked[fi];
    const char *role = f->multi ? "omp.ask.check" : "omp.ask.option";
    const stop_t *stop = &v->stops.v[v->focus];
    int at = fd_is_dropdown(f) ? fd_current(v, f) : stop->kind == STOP_OPTION ? stop->option : -1;
    char key[32];
    snprintf(key, sizeof key, "f%zu", fi);
    tui_node_t *list = msg_node(parent, "list", key, "omp.ask.options");
    snprintf(key, sizeof key, "o%d", at);
    if (stop->kind == STOP_OTHER) tui_node_set_str(list, "selected", "other");
    else if (at >= 0) tui_node_set_str(list, "selected", key);
    for (size_t i = 0; i < f->opts.n; i++) {
        const hf_option_t *o = &f->opts.v[i];
        bool editing = v->note_ed && v->note_field == f && v->note_option == (int)i;
        snprintf(key, sizeof key, "o%zu", i);
        tui_node_t *item = msg_node(list, "item", key, role);
        tui_node_set(item, "label", tc_form_spans(&o->label));
        if (o->disabled) tui_node_set_bool(item, "disabled", true);
        else if (!editing) {
            json_t *actions = json_obj(), *menu = json_arr();
            json_push_str(menu, "note");
            json_set(actions, "menu", menu);
            tui_node_set(item, "actions", actions);
        }
        if (checked[i]) {
            if (f->multi) tui_node_set_str(item, "icon", "check");
            tui_node_set_str(item, "tone", "accent");
        }
        if (editing) note_box(v, list, i);
        else if (v->notes[fi] && v->notes[fi][i]) tui_node_set(item, "detail", msg_span(NULL, v->notes[fi][i], "em"));
    }
    if (!f->other || fd_is_dropdown(f)) return;
    const ui_input_t *in = &v->others[fi];
    char *typed = flat(ui_input_value(in));
    tui_node_t *item = msg_node(list, "item", "other", role);
    tui_node_set(item, "label", *typed ? msg_span(msg_span(NULL, OTHER_PROMPT, "muted"), typed, NULL) : msg_span(NULL, "Other\xe2\x80\xa6", NULL));
    if (other) {
        if (f->multi) tui_node_set_str(item, "icon", "check");
        tui_node_set_str(item, "tone", "accent");
    }
    if (stop->kind == STOP_OTHER) { /* highlighted, the row is the answer's text box, which Tern draws in the label's place */
        tui_node_t *n = text_box(item, "editor", "input", ui_input_value(in), in->cur);
        tui_node_set(n, "prompt", msg_span(NULL, OTHER_PROMPT, "muted"));
        tui_node_set_str(n, "placeholder", "type your own");
    }
    free(typed);
}

static void error_line(tui_node_t *parent, const char *error) {
    if (error) msg_spans(parent, NULL, "omp.ask.error", msg_span(NULL, error, "error"));
}

static tui_node_t *field_node(fd_t *v, const hf_field_t *f) {
    char key[24], *error = fd_live_error(v, f);
    snprintf(key, sizeof key, "q%zu", fd_idx(f));
    tui_node_t *col = msg_node(NULL, "col", key, "omp.ask.field");
    motion(col, key);
    tui_node_set_str(col, "gap", "xs");
    if (f->label.n) {
        json_t *label = tc_form_spans(&f->label);
        if (f->required) msg_span(label, " *", "error");
        tui_node_set_str(msg_spans(col, NULL, "omp.ask.label", label), "wrap", "word");
    }
    const char *hint = f->placeholder && *f->placeholder ? f->placeholder : NULL;
    if (f->kind == HF_CHOICE) choice_controls(v, col, f);
    else if (f->multiline) {
        tui_node_t *n = editor_box(msg_node(col, "col", NULL, "omp.field"), v->editors[fd_idx(f)]);
        if (hint && tui_editor_is_empty(v->editors[fd_idx(f)])) tui_node_set(n, "placeholder", msg_str(hint));
    } else {
        const ui_input_t *in = &v->inputs[fd_idx(f)];
        bool secret = str_eq(f->type, "password");
        char *shown = secret ? mask(ui_input_value(in)) : xstrdup(ui_input_value(in));
        tui_node_t *n = text_box(col, "input", NULL, shown, secret ? 0 : in->cur);
        if (hint) tui_node_set(n, "placeholder", msg_str(hint));
        free(shown);
    }
    error_line(col, error);
    free(error);
    return col;
}

/* ---------- folded fields ---------- */

/* one line of text that ends in an ellipsis */
static tui_node_t *line_of(tui_node_t *parent, const char *role, json_t *spans) {
    tui_node_t *n = msg_spans(parent, NULL, role, spans);
    tui_node_set_int(n, "lines", 1);
    tui_node_set_str(n, "truncate", "end");
    return n;
}

static void pill(tui_node_t *row, size_t at, const char *label, bool chosen, const char *act) {
    char key[24], *cut = tc_form_trunc(label, PILL_LABEL_WIDTH, "\xe2\x80\xa6");
    size_t n = strlen(cut);
    if (n > 3 && !strcmp(cut + n - 3, "\xe2\x80\xa6")) { /* a cut after a word keeps no space before its ellipsis */
        size_t e = n - 3;
        while (e && isspace((unsigned char)cut[e - 1])) e--;
        memmove(cut + e, cut + n - 3, 4);
    }
    snprintf(key, sizeof key, "p%zu", at);
    tui_node_t *b = msg_node(row, "button", key, "omp.ask.pill");
    tui_node_set(b, "text", msg_str(cut));
    tui_node_set_str(b, "size", "sm");
    msg_click(b, act);
    if (chosen) {
        tui_node_set_bool(b, "on", true);
        tui_node_set_str(b, "icon", "check");
    }
    if (strcmp(cut, label)) tui_node_set(b, "title", msg_str(label));
    free(cut);
}

static void fold_summary(fd_t *v, tui_node_t *col, const hf_field_t *f, const char *key) {
    summary_t s;
    char act[48], more[32];
    fd_fold_summary(v, f, &s);
    snprintf(more, sizeof more, "open:%zu", fd_idx(f));
    if (s.kind != SUM_PILLS) {
        tui_node_t *n = line_of(col, s.kind == SUM_WELL ? "omp.ask.fold.well" : "omp.ask.fold.answer",
                                msg_span(NULL, s.text, s.kind == SUM_WELL ? "dim" : "muted"));
        motion(n, key);
        fd_summary_free(&s);
        return;
    }
    tui_node_t *row = msg_node(col, "row", key, "omp.ask.pills");
    motion(row, key);
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "center");
    tui_node_set_bool(row, "wrap", true);
    /* foldPills: options in order, the chosen ones always among them */
    size_t chosen = 0, shown = 0, nth = 0;
    for (size_t i = 0; i < s.pills.n; i++) chosen += s.pills.v[i].chosen;
    size_t room = chosen >= PILL_LIMIT ? 0 : PILL_LIMIT - chosen;
    bool noted = false;
    for (size_t i = 0; i < s.pills.n; i++) {
        const pill_t *p = &s.pills.v[i];
        while (nth < f->opts.n && f->opts.v[nth].disabled && !v->checked[fd_idx(f)][nth]) nth++; /* it has no pill */
        if (nth < f->opts.n) snprintf(act, sizeof act, "pick:%zu:%zu", fd_idx(f), nth);
        else snprintf(act, sizeof act, "%s", more); /* the Other answer */
        nth++;
        if (shown == PILL_LIMIT || (!p->chosen && !room)) continue;
        if (!p->chosen) room--;
        else noted = true;
        pill(row, shown++, p->label, p->chosen, act);
    }
    if (s.pills.n > shown) {
        char *text = xasprintf("+%zu", s.pills.n - shown);
        tui_node_t *b = msg_node(row, "button", "more", "omp.ask.pill.more");
        tui_node_set_str(b, "text", text);
        tui_node_set_str(b, "size", "sm");
        tui_node_set_str(b, "title", "Show every option");
        msg_click(b, more);
        free(text);
    }
    if (noted && s.note) line_of(row, "omp.ask.fold.note", msg_span(msg_span(NULL, PEN " ", "dim"), s.note, "em"));
    fd_summary_free(&s);
}

static tui_node_t *fold_node(fd_t *v, const hf_field_t *f, const char *key) {
    char act[32], summary[48], *error = fd_live_error(v, f);
    snprintf(act, sizeof act, "open:%zu", fd_idx(f));
    snprintf(summary, sizeof summary, "%s.summary", key);
    tui_node_t *col = msg_node(NULL, "col", key, "omp.ask.fold"), *head;
    motion(col, key);
    tui_node_set_str(col, "gap", "xs");
    msg_click(col, act);
    tui_node_set_str(col, "title", "Answer this question");
    head = msg_node(col, "row", NULL, "omp.ask.fold.head");
    tui_node_set_str(head, "align", "baseline");
    tui_node_set_str(head, "gap", "sm");
    msg_spans(head, NULL, "omp.ask.fold.mark",
              error ? msg_span(NULL, "!", "error") : fd_answered(v, f) ? msg_span(NULL, CHECK, "success") : msg_span(NULL, "\xe2\x97\x8b", "muted"));
    tui_node_set_str(msg_spans(head, NULL, "omp.ask.fold.question", msg_span(NULL, f->question && *f->question ? f->question : f->name, NULL)),
                     "wrap", "word");
    fold_summary(v, col, f, summary);
    error_line(col, error);
    free(error);
    return col;
}

/* ---------- the card ---------- */

/* section parts: a fieldset's legend, its context, and its fields, the open one whole and the others folded */
static void add_parts(fd_t *v, tui_node_t *parent, const parts_t *parts) {
    const hf_field_t *open = open_field(v);
    char key[48];
    for (size_t i = 0; i < parts->n; i++) {
        const part_t *p = &parts->v[i];
        const hf_section_t *sec = &v->form->sections.v[p->section];
        if (p->start == 0 && sec->title.n) {
            snprintf(key, sizeof key, "l%zu", p->section);
            tui_node_t *legend = msg_spans(parent, key, "omp.ask.legend", tc_form_spans(&sec->title));
            motion(legend, key);
            tui_node_set_str(legend, "wrap", "word");
        }
        for (size_t at = p->start; at < p->end; at++) {
            const hf_block_t *b = &sec->blocks.v[at];
            if (b->kind == HF_B_FIELD) {
                snprintf(key, sizeof key, "q%zu", fd_idx(b->field));
                tui_node_add(parent, b->field == open ? field_node(v, b->field) : fold_node(v, b->field, key));
            } else if (!fd_is_fold_caption(sec, at, open)) {
                snprintf(key, sizeof key, "c%zu.%zu", p->section, at);
                tui_node_t *n = form_block(&v->pics, b, form_picture_rows(v->o.tui));
                motion(n, key);
                tui_node_add(parent, n);
            }
        }
    }
}

static void add_group(fd_t *v, tui_node_t *body, size_t g, bool open) {
    const group_t *group = &v->groups.v[g];
    char key[24];
    snprintf(key, sizeof key, "g%zu", g);
    if (!open && group->fields.n == 1) {
        tui_node_add(body, fold_node(v, group->fields.v[0], key));
        return;
    }
    tui_node_t *col = msg_node(body, "col", key, open ? "omp.ask.open" : "omp.ask.group");
    motion(col, key);
    tui_node_set_str(col, "gap", open ? "sm" : "md");
    if (open) {
        tui_node_set_reveal(col, (tui_reveal_t){TUI_REVEAL_START, v->reveals});
        add_parts(v, col, &group->parts);
        return;
    }
    for (size_t i = 0; i < group->fields.n; i++) {
        snprintf(key, sizeof key, "q%zu", fd_idx(group->fields.v[i]));
        tui_node_add(col, fold_node(v, group->fields.v[i], key));
    }
}

void form_countdown(tui_node_t *actions, int remaining) {
    if (remaining >= 0) {
        char *left = xasprintf("Submits these answers in %ds", remaining);
        tui_node_t *n = msg_spans(actions, NULL, "omp.ask.summary", msg_span(NULL, left, "muted"));
        tui_node_set_str(n, "truncate", "end");
        free(left);
    }
    tui_node_set_int(msg_node(actions, "spacer", NULL, NULL), "grow", 1);
}

static void add_actions(fd_t *v, tui_node_t *card) {
    tui_node_t *row = msg_node(card, "row", "actions", "omp.actions");
    motion(row, "actions");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    form_countdown(row, v->remaining);
    ov_button(row, "cancel", "Cancel", NULL);
    ov_button_t submit = {.tone = "accent"};
    char *tip = NULL;
    if (v->sole || !open_field(v)) { /* Enter sends it from here */
        submit.keycap = dock_key("tui.select.confirm", "enter");
        submit.title = tip = dock_tooltip("Submit", submit.keycap);
    }
    ov_button(row, "submit", "Submit", &submit);
    free(tip);
}

tui_node_t *form_card(const char *progress, bool moves) {
    tui_node_t *card = msg_node(NULL, "col", NULL, "omp.ask.card"), *head;
    tui_node_set_str(card, "gap", "md");
    tui_node_set_reveal(card, (tui_reveal_t){TUI_REVEAL_START, 0});
    head = msg_node(card, "row", "head", "omp.ask.card.head");
    if (moves) {
        tui_node_set_str(card, "transition", "layout");
        motion(head, "head");
    }
    tui_node_set_str(head, "align", "baseline");
    tui_node_set_str(head, "gap", "sm");
    tui_node_set_str(head, "justify", "between");
    msg_spans(head, NULL, "omp.ask.card.tag", msg_span(NULL, "ask", "accent"));
    if (progress) msg_spans(head, NULL, "omp.ask.card.progress", msg_span(NULL, progress, "muted"));
    return card;
}

void form_skip_notice(tui_node_t *card, tui_node_t *body, const char *notice, bool moves) {
    if (!notice) return;
    char *text = xasprintf("%s %s", tui_sym("status.warning"), notice);
    tui_node_t *n = msg_spans(card, "skip", "omp.ask.skip", msg_span(NULL, text, "warning"));
    tui_node_set_str(body, "mark", "drop");
    if (moves) motion(n, "skip");
    tui_node_set_str(n, "wrap", "word");
    free(text);
}

/* ---------- events ---------- */

/* whether `path` (a keypath) has the part `<name><at>` */
static bool in_path(const char *path, const char *name, size_t at) {
    char part[48];
    int n = snprintf(part, sizeof part, "%s%zu", name, at);
    for (const char *p = path ? path : ""; *p;) {
        size_t len = strcspn(p, "/");
        if (len == (size_t)n && !strncmp(p, part, len)) return true;
        p += len + (p[len] == '/');
    }
    return false;
}

static bool numbers(const char *act, const char *name, size_t *a, size_t *b) {
    size_t n = strlen(name);
    if (strncmp(act, name, n) || !isdigit((unsigned char)act[n])) return false;
    char *end;
    *a = strtoul(act + n, &end, 10);
    if (!b) return !*end;
    if (*end != ':' || !isdigit((unsigned char)end[1])) return false;
    *b = strtoul(end + 1, &end, 10);
    return !*end;
}

/* an edit Tern made in the box that is open now; one made in another box since closed is stale */
static void edit(fd_t *v, const tui_event_t *ev) {
    hf_field_t *f = open_field(v);
    if (v->note_ed) {
        if (in_path(ev->key, "f", fd_idx(v->note_field)) && in_path(ev->key, "note", (size_t)v->note_option)) tui_editor_field_event(v->note_ed, ev);
    } else if (f && in_path(ev->key, "q", fd_idx(f))) {
        size_t i = fd_idx(f);
        if (f->kind == HF_TEXT && f->multiline) tui_editor_field_event(v->editors[i], ev);
        else if (f->kind == HF_TEXT) ov_input_event(&v->inputs[i], ev, str_eq(f->type, "password"));
        else if (on_other(v)) {
            ov_input_event(&v->others[i], ev, false);
            fd_other_chosen(v, f); /* typing it drops a radio group's pick */
        }
    }
}

/* a click on a row of field `f`'s list: it moves the highlight there; a checkbox toggles on the first click only */
static void select_row(fd_t *v, hf_field_t *f, const char *item, bool activate) {
    size_t option = 0;
    bool other = str_eq(item, "other");
    if (v->note_ed || f->kind != HF_CHOICE) return;
    if (other ? !f->other : !item || !numbers(item, "o", &option, NULL) || option >= f->opts.n || f->opts.v[option].disabled) return;
    for (size_t i = 0; i < v->stops.n; i++) {
        const stop_t *s = &v->stops.v[i];
        if (s->field == f && (s->kind == STOP_SELECT || (other ? s->kind == STOP_OTHER : s->kind == STOP_OPTION && s->option == (int)option)))
            fd_set_focus(v, (int)i);
    }
    v->open = NULL;
    if (other) {
        if (!f->multi) memset(v->checked[fd_idx(f)], 0, f->opts.n * sizeof(bool));
    } else if (!f->multi || !activate) fd_toggle(v, f, (int)option);
}

static hf_field_t *field_at(const fd_t *v, size_t i) { return i < v->form->fields.n ? v->form->fields.v[i] : NULL; }

static void action(fd_t *v, const tui_event_t *ev) {
    size_t a, b;
    hf_field_t *f;
    if (str_eq(ev->act, "save-note")) { /* a click outside its editor, never the note or focus that the click opened next */
        if (v->note_ed && in_path(ev->key, "f", fd_idx(v->note_field)) && in_path(ev->key, "note", (size_t)v->note_option)) fd_save_note(v);
        return;
    }
    if (v->o.ui) ui_ask_focus(v->o.ui);
    if (str_eq(ev->act, "note")) {
        f = open_field(v);
        for (size_t i = 0; f && f->kind == HF_CHOICE && in_path(ev->key, "f", fd_idx(f)) && i < f->opts.n; i++)
            if (in_path(ev->key, "o", i)) {
                if (v->note_ed) fd_save_note(v);
                for (size_t s = 0; s < v->stops.n; s++)
                    if (v->stops.v[s].kind == STOP_OPTION && v->stops.v[s].field == f && v->stops.v[s].option == (int)i) fd_set_focus(v, (int)s);
                fd_start_note(v, (int)i);
                break;
            }
        return;
    }
    if (v->note_ed) {
        if (str_eq(ev->act, "cancel")) fd_close_note(v);
    } else if (numbers(ev->act, "open:", &a, NULL)) {
        f = field_at(v, a);
        if (f && fd_reachable(f)) fd_set_focus(v, fd_answer_stop(v, f));
    } else if (numbers(ev->act, "pick:", &a, &b)) {
        f = field_at(v, a);
        if (f && f->kind == HF_CHOICE && b < f->opts.n && !f->opts.v[b].disabled) fd_toggle(v, f, (int)b);
    } else if (str_eq(ev->act, "submit")) fd_submit(v);
    else if (str_eq(ev->act, "cancel")) fd_cancel(v);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    tui_component_t *slot = ud, *ask = ui_ask_slot_ask();
    UNUSED(n);
    if (!ui_form_is_dialog(ask)) return true; /* its nodes stand until the next frame */
    fd_t *v = (fd_t *)ask;
    if (v->closed) return true;
    fd_reset_countdown(v);
    switch (ev->type) {
    case TUI_EV_FOCUS:
        if (v->o.ui) ui_ask_focus(v->o.ui);
        break;
    case TUI_EV_EDIT:
    case TUI_EV_UNDO: edit(v, ev); break;
    case TUI_EV_SELECT:
    case TUI_EV_ACTIVATE:
        if (v->o.ui) ui_ask_focus(v->o.ui);
        for (size_t i = 0; i < v->form->fields.n; i++)
            if (in_path(ev->key, "f", i)) select_row(v, v->form->fields.v[i], ev->item, ev->type == TUI_EV_ACTIVATE);
        break;
    case TUI_EV_ACTION: action(v, ev); break; /* `v` may be gone */
    default: return false;
    }
    tui_component_request_render(slot);
    return true;
}

tui_node_t *html_form_describe(fd_t *v, tui_component_t *slot) {
    int group = open_field(v) ? fd_group_of_stop(v, v->focus) : -1;
    if (v->shown_group != group + 2) { /* the host brings the open question into view on each change */
        if (v->shown_group) v->reveals++;
        v->shown_group = group + 2;
    }
    v->hidden = v->peek = v->view.valid = false; /* what only the cells have: the card hides nothing here, and Tern scrolls */
    char *progress = fd_progress(v), *notice = v->o.skip_notice ? v->o.skip_notice(v->o.hook_ud) : NULL;
    tui_node_t *card = form_card(progress, true), *body = msg_node(card, "col", "body", "omp.ask.card.body");
    ov_handle(card, slot, on_event);
    tui_node_set_str(body, "gap", "lg");
    if (v->intro.n) {
        tui_node_t *intro = msg_node(body, "col", "intro", "omp.ask.intro");
        motion(intro, "intro");
        tui_node_set_str(intro, "gap", "md");
        add_parts(v, intro, &v->intro);
    }
    for (size_t g = 0; g < v->groups.n; g++) add_group(v, body, g, (int)g == group);
    form_skip_notice(card, body, notice, true);
    if (!v->note_ed) add_actions(v, card);
    free(progress);
    free(notice);
    return card;
}
