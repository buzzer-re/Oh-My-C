/* swipe_deck.c - see swipe_deck.h
 *
 * The top card is swiped right (yes), left (no) or skipped, and the deck moves on to the next card still undecided; up opens a note
 * on it, which goes along with whatever verdict the card gets. Down steps back a card and a pip brings any card on top: a card
 * revisited keeps its verdict and note until changed. Once every card is decided the deck shows its tally and Enter sends it.
 *
 * In a Tern terminal the pointer throws the top card, and one that a key or a button decided flies off as `omp.swipe.gone`. Any
 * other terminal draws the same state in cells (swipe_look.c). */
#include "ui/forms/swipe_deck.h"

#include "tui/motion.h"
#include "ui/forms/swipe_faces.h"
#include "ui/overlays/common.h"
#include "ui/signals.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <limits.h>

#define PEN "\xe2\x9c\x8e"
#define NOTE_ROWS 3
#define PREVIEW_CONTEXT 160 /* cells of a card's text its pip shows */

static const char *const TONE[] = {[DECK_YES] = "success", [DECK_NO] = "error", [DECK_SKIP] = "muted"};

static const tui_component_vt DECK_VT;

int deck_count(const deck_t *d) { return (int)d->form->cards.n; }
static const hf_card_t *card_at(const deck_t *d, int i) { return &d->form->cards.v[i]; }

/* ---------- state ---------- */

/* the first undecided card after `card`, wrapping around; the number of cards when there is none */
static int next_after(const deck_t *d, int card) {
    int n = deck_count(d);
    for (int step = 1; step < n; step++)
        if (!d->verdicts[(card + step) % n]) return (card + step) % n;
    return n;
}

static bool finished(const deck_t *d) {
    for (int i = 0; i < deck_count(d); i++)
        if (!d->verdicts[i]) return false;
    return true;
}

const char *deck_card_label(const deck_t *d, int card, deck_verdict_t v) {
    return v == DECK_YES ? card_at(d, card)->yes : v == DECK_NO ? card_at(d, card)->no : "Skip";
}

char *deck_progress(const deck_t *d) { return xasprintf("%d of %d", MIN(d->current + 1, deck_count(d)), deck_count(d)); }

int deck_tally(const deck_t *d, deck_verdict_t v) {
    int n = 0;
    for (int i = 0; i < deck_count(d); i++) n += d->verdicts[i] == v;
    return n;
}

/* the side label every card shares, else Yes or No */
const char *deck_label(const deck_t *d, deck_verdict_t v) {
    if (v == DECK_SKIP) return "skipped";
    for (int i = 1; i < deck_count(d); i++)
        if (strcmp(deck_card_label(d, i, v), deck_card_label(d, 0, v))) return v == DECK_YES ? "Yes" : "No";
    return deck_card_label(d, 0, v);
}

static void save_note(deck_t *d) {
    if (!d->noting) return;
    char *t = str_trim(ui_input_value(&d->note));
    free(d->notes[d->current]);
    d->notes[d->current] = *t ? xstrdup(ui_input_value(&d->note)) : NULL;
    free(t);
    d->noting = false;
}

static void start_note(deck_t *d) {
    if (d->current >= deck_count(d)) return;
    ui_input_set(&d->note, d->notes[d->current] ? d->notes[d->current] : "");
    d->noting = true;
}

/* `thrown`: the pointer threw the card, which already flew off */
static void decide(deck_t *d, deck_verdict_t v, bool thrown) {
    int card = d->current;
    if (card >= deck_count(d)) return;
    save_note(d);
    d->verdicts[card] = v;
    d->current = next_after(d, card);
    d->leaving = thrown ? -1 : card;
    d->left_with = v;
    d->arriving = -1;
    d->leave = (deck_motion_t){0};
}

static void go(deck_t *d, int card) {
    if (card == d->current || card < 0 || card >= deck_count(d)) return;
    save_note(d);
    d->over = d->current;
    d->current = d->arriving = card;
    d->leaving = -1;
    d->arrive = (deck_motion_t){0};
}

/* hidden inputs and field defaults, then each named card swiped right (true) or left (false) */
static json_t *deck_data(const deck_t *d) {
    json_t *data = hf_default_data(d->form);
    for (int i = 0; i < deck_count(d); i++)
        if (*card_at(d, i)->name && (d->verdicts[i] == DECK_YES || d->verdicts[i] == DECK_NO)) json_set_bool(data, card_at(d, i)->name, d->verdicts[i] == DECK_YES);
    return data;
}

/* each saved note under its card's verdict, without a value for one skipped or undecided; NULL when there are none */
static json_t *deck_notes(const deck_t *d) {
    json_t *notes = NULL;
    for (int i = 0; i < deck_count(d); i++) {
        if (!d->notes[i]) continue;
        deck_verdict_t v = d->verdicts[i] ? d->verdicts[i] : DECK_SKIP;
        json_t *n = json_obj();
        json_set_str(n, "name", card_at(d, i)->name);
        json_set_str(n, "question", d->questions.v[i]);
        json_set_str(n, "option", deck_card_label(d, i, v));
        if (v != DECK_SKIP) json_set_bool(n, "value", v == DECK_YES);
        json_set_str(n, "text", d->notes[i]);
        if (!notes) notes = json_arr();
        json_push(notes, n);
    }
    return notes;
}

bool deck_is_dialog(const tui_component_t *c) { return c && c->vt == &DECK_VT; }

json_t *deck_given(tui_component_t *c) {
    const deck_t *d = (const deck_t *)c;
    json_t *data = json_obj(), *notes = deck_notes(d), *given;
    for (int i = 0; i < deck_count(d); i++)
        if (*card_at(d, i)->name && (d->verdicts[i] == DECK_YES || d->verdicts[i] == DECK_NO)) json_set_bool(data, card_at(d, i)->name, d->verdicts[i] == DECK_YES);
    if (!json_len(data) && !notes) {
        json_free(data);
        return NULL;
    }
    given = json_obj();
    json_set(given, "data", data);
    if (notes) json_set(given, "notes", notes);
    return given;
}

static void stop_countdown(deck_t *d) {
    if (d->timer && d->o.tui) tui_remove_timer(d->o.tui, d->timer);
    d->timer = 0;
    d->remaining = -1;
}

/* `data` NULL: cancelled. The deck is gone afterwards. */
static void finish(deck_t *d, json_t *data, json_t *notes, bool timed_out) {
    if (d->closed) {
        json_free(data), json_free(notes);
        return;
    }
    d->closed = true;
    stop_countdown(d);
    ui_form_done_fn done = d->o.done;
    void *ud = d->o.ud;
    if (d->o.ui) ask_unmount(d->o.ui, &d->base); /* destroys it */
    done(ud, data, notes, timed_out);
}

static void restart_countdown(deck_t *d) {
    if (d->remaining < 0) return;
    d->deadline = mono_ms() + d->o.timeout_ms;
    d->remaining = (int)((d->o.timeout_ms + 999) / 1000);
}

static void on_tick(void *ud) {
    deck_t *d = ud;
    int64_t left = d->deadline - mono_ms();
    if (left <= 0) {
        finish(d, deck_data(d), deck_notes(d), true);
        return;
    }
    d->remaining = (int)((left + 999) / 1000);
    tui_request_render(d->o.tui);
}

/* ---------- keys ---------- */

static bool letter(const tui_key_t *k, const char *any) {
    const char *t = tui_key_text(k);
    return t && t[0] && !t[1] && !(k->mods & ~TUI_MOD_SHIFT) && strchr(any, t[0]);
}

static void note_key(deck_t *d, const tui_key_t *k) {
    if (k->kind == TUI_KEY_PASTE || !tui_kb(k, "tui.input.submit")) {
        if (k->kind != TUI_KEY_PASTE && tui_kb(k, "tui.select.cancel")) d->noting = false; /* the saved one stays */
        else ui_input_key(&d->note, k);
    } else if (!k->repeat) save_note(d);
}

/* A held key decides, notes or steps back once. Keys the deck does not bind go on to the app's shortcuts. */
static bool deck_key(tui_component_t *c, const tui_key_t *k) {
    deck_t *d = (deck_t *)c;
    if (d->closed) return true;
    restart_countdown(d);
    bool taken = true, first = !k->repeat;
    if (tui_kb(k, "app.ask.hide")) {
        if (tui_native_rendering()) return true; /* it sits in the transcript, hiding nothing */
        d->hidden = !d->hidden;
    } else if (!d->hidden && d->noting) note_key(d, k);
    else if (k->kind == TUI_KEY_PASTE) taken = false;
    else if (tui_kb(k, "tui.select.cancel")) d->o.release_keys(d->o.hook_ud);
    else if (d->hidden) {
        taken = tui_kb(k, "tui.select.confirm");
        d->hidden = !taken;
    } else if (tui_key_matches(k, "tab")) d->o.release_keys(d->o.hook_ud);
    else if (tui_kb(k, "tui.select.confirm")) {
        if (finished(d)) {
            finish(d, deck_data(d), deck_notes(d), false);
            return true;
        }
        taken = false;
    } else if (tui_key_matches(k, "right") || letter(k, "ly")) {
        if (first) decide(d, DECK_YES, false);
    } else if (tui_key_matches(k, "left") || letter(k, "hn")) {
        if (first) decide(d, DECK_NO, false);
    } else if (letter(k, "s")) {
        if (first) decide(d, DECK_SKIP, false);
    } else if (tui_kb(k, "tui.select.up") || letter(k, "k")) {
        if (first) start_note(d);
    } else if (tui_kb(k, "tui.select.down") || tui_key_matches(k, "backspace") || letter(k, "ju")) {
        if (first) go(d, d->current - 1);
    } else taken = false;
    if (taken && d->o.tui) tui_request_render(d->o.tui);
    return taken;
}

/* ---------- nodes ---------- */

static json_t *verdict_spans(const deck_t *d, int i) {
    return msg_span(msg_span(NULL, "Answered ", "muted"), deck_card_label(d, i, d->verdicts[i]), TONE[d->verdicts[i]]);
}

static json_t *note_spans(const deck_t *d, int i) {
    char *t = xasprintf(PEN " %s", d->notes[i]);
    json_t *spans = msg_span(NULL, t, "em");
    free(t);
    return spans;
}

static void stamp(tui_node_t *card, const char *key, const char *tone, const char *text) {
    tui_node_set_str(msg_text(card, key, "omp.swipe.stamp", text), "tone", tone);
}

typedef enum { TOP, UNDER, GONE } place_t;

/* A card: its pictures, then its question over the rest of its text, its verdict and note, and a stamp per verdict, which Tern
 * shows while the card is dragged that way or leaves with it. */
static void add_card(deck_t *d, tui_node_t *deck, int i, place_t place) {
    static const char *const ROLE[] = {"omp.swipe.card", "omp.swipe.next", "omp.swipe.gone"};
    const hf_card_t *c = card_at(d, i);
    char name[24], key[48];
    snprintf(name, sizeof name, "%c%d", place == GONE ? 'g' : 'k', i); /* a leaving card is a copy of the one it was */
    tui_node_t *card = msg_node(deck, "col", name, ROLE[place]), *media = NULL, *copy = msg_node(NULL, "col", "copy", "omp.swipe.copy"), *n;
    if (place == GONE) tui_node_set_str(card, "tone", TONE[d->left_with]);
    if (place == TOP) {
        json_t *actions = json_obj(), *swipe = json_obj();
        json_set_str(swipe, "left", "no");
        json_set_str(swipe, "right", "yes");
        json_set_str(swipe, "up", "skip");
        json_set(actions, "swipe", swipe);
        tui_node_set(card, "actions", actions);
    }
    tui_node_set_str(copy, "gap", "xs");
    int title = hf_card_title(c);
    for (size_t at = 0; at < c->blocks.n; at++) {
        const hf_block_t *b = &c->blocks.v[at];
        snprintf(key, sizeof key, "%s.%zu", name, at);
        if ((int)at == title) {
            tui_node_set_str(msg_spans(copy, key, "omp.swipe.title", tc_form_spans(&b->spans)), "wrap", "word");
            continue;
        }
        n = form_block(&d->pics, b, form_picture_rows(d->o.tui));
        tui_node_set_key(n, key);
        tui_node_set_str(n, "motionKey", key);
        if (b->kind == HF_B_IMAGE || b->kind == HF_B_SVG || b->mermaid) {
            if (!media) {
                media = msg_node(card, "col", "media", "omp.swipe.media");
                tui_node_set_str(media, "gap", "sm");
            }
            tui_node_add(media, n);
        } else tui_node_add(copy, n);
    }
    if (place == TOP && d->verdicts[i]) {
        snprintf(key, sizeof key, "%s.verdict", name);
        msg_spans(copy, key, "omp.ask.note", verdict_spans(d, i));
    }
    if (d->notes[i]) {
        snprintf(key, sizeof key, "%s.note", name);
        tui_node_set_str(msg_spans(copy, key, "omp.ask.note", note_spans(d, i)), "wrap", "word");
    }
    tui_node_add(card, copy);
    stamp(card, "yes", "success", c->yes);
    stamp(card, "no", "error", c->no);
    stamp(card, "skip", "muted", "Skip");
}

/* the tally once every card is decided: `7 Keep · 2 Drop · 1 skipped` */
static void add_tally(deck_t *d, tui_node_t *deck) {
    tui_node_t *done = msg_node(deck, "col", "done", "omp.swipe.done"), *keys;
    tui_node_set_str(done, "gap", "sm");
    tui_node_set_str(done, "align", "center");
    msg_text(done, NULL, "omp.swipe.done.title", "That's every card");
    json_t *spans = json_arr();
    for (deck_verdict_t v = DECK_YES; v <= DECK_SKIP; v++) {
        int n = deck_tally(d, v);
        if (!n) continue;
        char *t = xasprintf("%d %s", n, deck_label(d, v));
        if (json_len(spans)) msg_span(spans, " \xc2\xb7 ", "muted");
        msg_span(spans, t, TONE[v]);
        free(t);
    }
    msg_spans(done, NULL, "omp.swipe.done.tally", spans);
    keys = msg_node(done, "col", NULL, "omp.swipe.done.keys");
    tui_node_set_str(keys, "align", "center");
    char *cap = dock_tooltip("", dock_key("tui.select.confirm", "enter")), *send = xasprintf("%s sends your answers", cap + 2);
    msg_spans(keys, NULL, "omp.ask.text", msg_span(NULL, send, "muted"));
    msg_spans(keys, NULL, "omp.ask.text", msg_span(NULL, "\xe2\x86\xba or a dot goes back to a card", "muted"));
    free(cap), free(send);
}

static void preview_line(json_t *children, json_t *spans) {
    json_t *p = json_obj();
    json_set_str(p, "wrap", "word");
    json_set(p, "spans", spans);
    json_push(children, msg_prop_node("text", p));
}

/* what hovering a pip shows: the card's question over the start of its text, its verdict and note */
static json_t *preview(const deck_t *d, int i) {
    json_t *p = json_obj(), *children = json_arr(), *n;
    char *context = hf_card_context(card_at(d, i)), *flat = hf_one_line(context);
    preview_line(children, msg_span(NULL, d->questions.v[i], "strong"));
    if (*flat) {
        char *cut = tc_form_trunc(flat, PREVIEW_CONTEXT, "\xe2\x80\xa6");
        preview_line(children, msg_span(NULL, cut, "muted"));
        free(cut);
    }
    preview_line(children, d->verdicts[i] ? verdict_spans(d, i) : msg_span(NULL, "Not answered yet", "dim"));
    if (d->notes[i]) preview_line(children, note_spans(d, i));
    json_set_str(p, "gap", "xs");
    n = msg_prop_node("col", p);
    json_set(n, "c", children);
    free(context), free(flat);
    return n;
}

static void add_pips(deck_t *d, tui_node_t *body) {
    tui_node_t *pips = msg_node(body, "col", "pips", NULL), *row = msg_node(pips, "row", NULL, NULL);
    tui_node_set_str(pips, "align", "center");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    for (int i = 0; i < deck_count(d); i++) {
        char key[24], act[24], *title = xasprintf("%d. %s", i + 1, d->questions.v[i]);
        snprintf(key, sizeof key, "p%d", i);
        snprintf(act, sizeof act, "go:%d", i);
        tui_node_t *n = msg_spans(row, key, "omp.swipe.pips",
                                  msg_span(NULL, "\xe2\x97\x8f", i == d->current ? "accent" : d->verdicts[i] ? TONE[d->verdicts[i]] : "dim"));
        tui_node_set(n, "title", msg_str(title));
        tui_node_set(n, "hovercard", preview(d, i));
        if (i != d->current) msg_click(n, act);
        free(title);
    }
}

static void round_button(tui_node_t *row, const char *act, const char *label, const char *icon, const char *tone, const char *title, const char *key,
                         const char *disabled) {
    char *tip = dock_tooltip(title, key);
    ov_button(row, act, label, &(ov_button_t){.title = tip, .tone = tone, .icon = icon, .disabled = disabled});
    free(tip);
}

static void add_buttons(deck_t *d, tui_node_t *body) {
    const hf_card_t *top = d->current < deck_count(d) ? card_at(d, d->current) : NULL;
    const char *done = top ? NULL : "Every card is decided";
    tui_node_t *row = msg_node(body, "row", "buttons", "omp.swipe.buttons");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "md");
    round_button(row, "undo", "\xe2\x86\xba", NULL, "warning", "Back", "down", d->current ? NULL : "This is the first card");
    round_button(row, "no", "\xe2\x9c\x95", NULL, "error", top ? top->no : "No", "left", done);
    round_button(row, "note", PEN, NULL, "accent", "Note", "up", done);
    round_button(row, "yes", "\xe2\x99\xa5", NULL, "success", top ? top->yes : "Yes", "right", done);
    round_button(row, "skip", "", "frame-next", "info", "Skip", "s", done);
}

static void add_actions(deck_t *d, tui_node_t *root) {
    tui_node_t *row = msg_node(root, "row", "actions", "omp.actions");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    if (d->noting) {
        const char *keep = dock_key("tui.select.cancel", "escape"), *save = dock_key("tui.input.submit", "enter");
        char *keep_tip = dock_tooltip("Keep", keep), *save_tip = dock_tooltip("Save", save);
        msg_text(row, NULL, "omp.ask.note", "blank removes the note");
        tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
        ov_button(row, "keep-note", "Keep", &(ov_button_t){.title = keep_tip, .keycap = keep});
        ov_button(row, "save-note", "Save", &(ov_button_t){.title = save_tip, .tone = "accent", .keycap = save});
        free(keep_tip), free(save_tip);
        return;
    }
    form_countdown(row, d->remaining);
    ov_button(row, "cancel", "Cancel", NULL);
    const char *send = dock_key("tui.select.confirm", "enter");
    char *tip = dock_tooltip("Submit", send);
    bool all = finished(d);
    ov_button(row, "submit", "Submit",
              &(ov_button_t){.title = all ? tip : "Submit the cards so far", .tone = all ? "accent" : NULL, .keycap = all ? send : NULL});
    free(tip);
}

/* the card a throw came from, by the last part of its keypath; -1: a button */
static int thrown_card(const char *path) {
    const char *leaf = path && strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    if (!leaf || *leaf != 'k' || !leaf[1] || leaf[1 + strspn(leaf + 1, "0123456789")]) return -1;
    return atoi(leaf + 1);
}

static void action(deck_t *d, const tui_event_t *ev) {
    const char *act = ev->act ? ev->act : "";
    deck_verdict_t v = !strcmp(act, "yes") ? DECK_YES : !strcmp(act, "no") ? DECK_NO : !strcmp(act, "skip") ? DECK_SKIP : DECK_UNDECIDED;
    if (v) {
        int thrown = thrown_card(ev->key);
        if (thrown < 0 || thrown == d->current) decide(d, v, thrown >= 0); /* else keys decided it meanwhile */
    } else if (!strcmp(act, "note")) start_note(d);
    else if (!strcmp(act, "save-note")) save_note(d);
    else if (!strcmp(act, "keep-note")) d->noting = false;
    else if (!strcmp(act, "undo")) go(d, d->current - 1);
    else if (!strcmp(act, "submit")) finish(d, deck_data(d), deck_notes(d), false);
    else if (!strcmp(act, "cancel")) finish(d, NULL, NULL, false);
    else if (str_starts(act, "go:") && isdigit((unsigned char)act[3])) go(d, atoi(act + 3));
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    tui_component_t *slot = ud, *ask = ui_ask_slot_ask();
    UNUSED(n);
    if (!deck_is_dialog(ask)) return true; /* its nodes stand until the next frame */
    deck_t *d = (deck_t *)ask;
    if (d->closed) return true;
    restart_countdown(d);
    if (ev->type == TUI_EV_EDIT) {
        if (d->noting) ov_input_event(&d->note, ev, false);
    } else if (ev->type == TUI_EV_FOCUS || ev->type == TUI_EV_ACTION) {
        ui_ask_focus(d->o.ui);
        if (ev->type == TUI_EV_ACTION) action(d, ev); /* `d` may be gone */
    } else return false;
    tui_component_request_render(slot);
    return true;
}

tui_node_t *deck_describe(tui_component_t *c, tui_component_t *slot) {
    deck_t *d = (deck_t *)c;
    d->hidden = false; /* only cells hide it */
    char *progress = deck_progress(d), *notice = d->o.skip_notice(d->o.hook_ud);
    tui_node_t *root = form_card(progress, false), *body = msg_node(root, "col", "body", "omp.ask.card.body"), *intro = NULL, *deck, *n;
    ov_handle(root, slot, on_event);
    tui_node_set_str(body, "gap", "lg");
    for (size_t s = 0; s < d->form->sections.n; s++) {
        const hf_section_t *sec = &d->form->sections.v[s];
        char key[48];
        if (!intro) {
            intro = msg_node(body, "col", "intro", "omp.ask.intro");
            tui_node_set_str(intro, "gap", "md");
        }
        snprintf(key, sizeof key, "l%zu", s);
        if (sec->title.n) tui_node_set_str(msg_spans(intro, key, "omp.ask.legend", tc_form_spans(&sec->title)), "wrap", "word");
        for (size_t b = 0; b < sec->blocks.n; b++) {
            if (sec->blocks.v[b].kind == HF_B_FIELD) continue;
            snprintf(key, sizeof key, "c%zu.%zu", s, b);
            n = form_block(&d->pics, &sec->blocks.v[b], form_picture_rows(d->o.tui));
            tui_node_set_key(n, key);
            tui_node_set_str(n, "motionKey", key);
            tui_node_add(intro, n);
        }
    }
    deck = msg_node(body, "col", "deck", "omp.swipe.deck");
    if (d->current < deck_count(d)) {
        int next = next_after(d, d->current);
        if (next < deck_count(d)) add_card(d, deck, next, UNDER);
        add_card(d, deck, d->current, TOP);
    } else add_tally(d, deck);
    if (d->leaving >= 0) add_card(d, deck, d->leaving, GONE);
    add_pips(d, body);
    add_buttons(d, body);
    if (d->noting) {
        n = msg_node(msg_node(body, "col", "note", "omp.field"), "editor", "input", NULL);
        tui_node_set_bool(n, "sendable", false);
        tui_node_set_int(n, "maxLines", NOTE_ROWS);
        tui_node_set_str(n, "placeholder", "Note on this card");
        ov_input_props(n, "text", &d->note);
    }
    form_skip_notice(root, body, notice, false);
    add_actions(d, root);
    free(progress), free(notice);
    return root;
}

/* ---------- the component ---------- */

static void on_frame(void *ud) {
    deck_t *d = ud;
    d->frame_timer = 0;
    tui_request_render(d->o.tui);
}

/* the frame a motion wants after `ms`, unless one is due sooner */
static void want_frame(deck_t *d, int ms) {
    if (!d->o.tui || (d->frame_timer && ms && d->frame_ms <= ms)) return;
    if (d->frame_timer) tui_remove_timer(d->o.tui, d->frame_timer);
    d->frame_timer = ms ? tui_add_timer(d->o.tui, ms, false, on_frame, d) : 0;
    d->frame_ms = ms;
}

static void deck_render(tui_component_t *c, int width, strvec_t *out) {
    deck_t *d = (deck_t *)c;
    want_frame(d, deck_paint(d, width, now_ms(), !tui_motion_effects_enabled(), out));
}

bool deck_fit(deck_t *d, int rows) {
    bool other = d->room != rows;
    d->room = rows;
    return other;
}

static void deck_invalidate(tui_component_t *c) { deck_faces_free((deck_t *)c); /* their colors are the theme's */ }

static void deck_destroy(tui_component_t *c) {
    deck_t *d = (deck_t *)c;
    stop_countdown(d);
    want_frame(d, 0);
    deck_faces_free(d);
    if (d->hold) ui_signals_release_blocked(d->hold);
    form_pics_close(&d->pics);
    for (int i = 0; i < deck_count(d); i++) free(d->notes[i]);
    free(d->notes), free(d->verdicts);
    strvec_free(&d->questions);
    ui_input_free(&d->note);
    free(d->o.cwd);
    hf_form_free(d->form);
    ui_form_done_fn done = d->closed ? NULL : d->o.done;
    void *ud = d->o.ud;
    free(d);
    if (done) done(ud, NULL, NULL, false); /* torn down from outside: cancelled */
}

static const tui_component_vt DECK_VT = {"swipe-deck", deck_render, deck_key, deck_invalidate, deck_destroy};

tui_component_t *deck_new(hf_form_t *form, const ui_form_opts_t *o) {
    deck_t *d = xcalloc(1, sizeof *d);
    tui_component_init(&d->base, &DECK_VT);
    d->o = *o;
    d->o.cwd = o->cwd ? xstrdup(o->cwd) : NULL;
    d->form = form;
    d->verdicts = xcalloc(form->cards.n, sizeof *d->verdicts);
    d->notes = xcalloc(form->cards.n, sizeof *d->notes);
    d->leaving = d->arriving = d->remaining = -1;
    d->room = INT_MAX;
    form_pics_open(&d->pics, o->tui, d->o.cwd);
    for (size_t s = 0; s < form->sections.n; s++)
        for (size_t b = 0; b < form->sections.v[s].blocks.n; b++) form_pics_load(&d->pics, &form->sections.v[s].blocks.v[b], false);
    for (size_t i = 0; i < form->cards.n; i++) {
        strvec_push_own(&d->questions, hf_card_question(&form->cards.v[i]));
        for (size_t b = 0; b < form->cards.v[i].blocks.n; b++) form_pics_load(&d->pics, &form->cards.v[i].blocks.v[b], true);
    }
    if (o->timeout_ms > 0) {
        d->deadline = mono_ms() + o->timeout_ms;
        d->remaining = (int)((o->timeout_ms + 999) / 1000);
        if (o->tui) d->timer = tui_add_timer(o->tui, 1000, true, on_tick, d);
    }
    d->hold = ui_signals_hold_blocked("question", d->questions.v[0]);
    return &d->base;
}
