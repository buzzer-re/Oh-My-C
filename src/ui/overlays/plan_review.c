/* plan_review.c - the plan review as a sheet of a Tern terminal (port of omp coding-agent/src/ui/overlays/panels/plan-review.tsx and
 * of the parts of plan-review-model.ts that only it uses): the plan as a document that Tern edits and comments, beside its Contents
 * while it has no comments, and a dock with Approve (Refine once the plan has feedback), the approval choices, the model that
 * executes it, Save and Cancel.
 *
 * Offsets on the wire are UTF-16 units of the document, which is the plan without its title line; here they are bytes of the plan.
 * omp 19.8.11 names keys under the sheet (arrows, d, u) that it leaves to the terminal's own regions; here they do what they say. */
#include "ui/overlays/plan_review.h"

#include <ctype.h>

/* ---------- the document ---------- */

/* the title heading's line: its bytes [*start, *start + *len) in the plan; false without a title */
static bool title_line(const ui_plan_review_t *p, size_t *start, size_t *len) {
    *start = *len = 0;
    if (p->title_index < 0) return false;
    for (int i = 0; i < p->title_index; i++) *start += strlen(p->secs.v[i].raw);
    const char *raw = p->secs.v[p->title_index].raw, *nl = strchr(raw, '\n');
    *len = nl ? (size_t)(nl - raw) + 1 : strlen(raw);
    return true;
}

static char *source(const ui_plan_review_t *p) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < p->secs.n; i++) sb_append(&b, p->secs.v[i].raw);
    return sb_detach(&b);
}

static char *document(const ui_plan_review_t *p) {
    char *text = source(p);
    size_t start, len;
    if (title_line(p, &start, &len)) memmove(text + start, text + start + len, strlen(text + start + len) + 1);
    return text;
}

static size_t section_start(const ui_plan_review_t *p, size_t index) {
    size_t at = 0;
    for (size_t i = 0; i < index; i++) at += strlen(p->secs.v[i].raw);
    return at;
}

/* the section that holds byte `at` of the plan */
static size_t section_at(const ui_plan_review_t *p, size_t at) {
    size_t index = 0, start = 0;
    for (size_t i = 1; i < p->secs.n; i++) {
        start += strlen(p->secs.v[i - 1].raw);
        if (start > at) break;
        index = i;
    }
    return index;
}

/* the occurrence of `quote` nearest byte `around`; -1: none */
static int64_t nearest(const char *text, const char *quote, size_t around) {
    int64_t best = -1;
    for (const char *p = text; *quote && (p = strstr(p, quote)); p++) {
        int64_t at = p - text;
        if (best < 0 || llabs(at - (int64_t)around) < llabs(best - (int64_t)around)) best = at;
        if (at > (int64_t)around) break;
    }
    return best;
}

/* ---------- comments ---------- */

char *pr_quote_line(const char *quote) {
    sb_t b = SB_INIT;
    bool gap = false;
    for (; *quote; quote++) {
        if (isspace((unsigned char)*quote)) {
            gap = b.len > 0;
            continue;
        }
        if (gap) sb_putc(&b, ' ');
        gap = false;
        sb_putc(&b, *quote);
    }
    return sb_detach(&b);
}

static void add_quote(ui_plan_review_t *p, size_t at, const char *quote, char *note) {
    size_t owner = section_at(p, at);
    vec_push(&p->secs.v[owner].ann, ((annot_t){.note = note, .quote = xstrdup(quote), .at = at - section_start(p, owner)}));
}

bool pr_restore_quote(ui_plan_review_t *p, size_t section, const char *quote, int64_t at, char *note) {
    char *text = source(p);
    size_t stored = section_start(p, section) + (size_t)MAX((int64_t)0, at);
    int64_t found = stored < strlen(text) && str_starts(text + stored, quote) ? (int64_t)stored : nearest(text, quote, stored);
    free(text);
    if (found >= 0) add_quote(p, (size_t)found, quote, note);
    return found >= 0;
}

/* Where a note on a line or a section sits in the document: at its line when the source has it verbatim, else at the section's
 * heading, or its first line of text under the title or in the preamble. Returns the text there (owned) and its byte in `raw`. */
static char *note_anchor(const sec_t *s, bool title, const annot_t *a, size_t *at) {
    const char *raw = s->raw;
    if (a->line) {
        char *line = xstrdup(a->context);
        size_t n = strlen(line);
        if (a->truncated && n >= 3 && !strcmp(line + n - 3, "\xe2\x80\xa6")) line[n - 3] = 0;
        const char *q = line;
        static const char *const MARKS[] = {"\xe2\x80\xa2", "\xe2\x97\xa6", "\xe2\x96\xaa", "\xe2\x80\xa3", "\xc2\xb7", "*", "+", ">", "-", " ", "\t"};
        for (bool more = true; more;) {
            more = false;
            for (size_t i = 0; i < ARRAY_LEN(MARKS); i++)
                if (str_starts(q, MARKS[i])) q += strlen(MARKS[i]), more = true;
        }
        size_t digits = strspn(q, "0123456789");
        if (digits && (q[digits] == '.' || q[digits] == ')') && isspace((unsigned char)q[digits + 1])) q += digits + 1;
        char *probe = str_trim(q);
        const char *found = *probe ? strstr(raw, probe) : NULL;
        free(line);
        if (found) {
            *at = (size_t)(found - raw);
            return probe;
        }
        free(probe);
    }
    size_t line = strcspn(raw, "\n"), from = strspn(raw, "#"), to = line;
    if (!title && from >= 1 && from <= 6 && (raw[from] == ' ' || raw[from] == '\t')) {
        from += strspn(raw + from, " \t");
        while (to > from && (raw[to - 1] == ' ' || raw[to - 1] == '\t')) to--;
        size_t hashes = to;
        while (hashes > from && raw[hashes - 1] == '#') hashes--;
        while (hashes > from && (raw[hashes - 1] == ' ' || raw[hashes - 1] == '\t')) hashes--;
        if (hashes > from) to = hashes;
        if (to > from) {
            *at = from;
            return xstrndup(raw + from, to - from);
        }
    }
    from = title ? line + (raw[line] == '\n') : 0;
    from += strspn(raw + from, " \t\r\n");
    to = from + strcspn(raw + from, "\n");
    while (to > from && isspace((unsigned char)raw[to - 1])) to--;
    *at = to > from ? from : 0;
    return xstrndup(raw + from, to - from);
}

static json_t *comments(ui_plan_review_t *p, const char *doc) {
    json_t *out = json_arr();
    size_t start = 0, title_at, title_len;
    bool title = title_line(p, &title_at, &title_len);
    for (size_t i = 0; i < p->secs.n; i++) {
        sec_t *s = &p->secs.v[i];
        for (size_t k = 0; k < s->ann.n; k++) {
            annot_t *a = &s->ann.v[k];
            if (!a->id) a->id = ++p->seq;
            size_t at = a->at;
            char *quote = a->quote ? xstrdup(a->quote) : note_anchor(s, (int)i == p->title_index, a, &at);
            at += start;
            if (title && at >= title_at) at = at < title_at + title_len ? title_at : at - title_len;
            json_t *c = json_obj();
            json_set(c, "id", json_str_own(xasprintf("c%d", a->id)));
            json_set_str(c, "quote", quote);
            json_set_int(c, "at", pt_utf16_at(doc, MIN(at, strlen(doc))));
            json_set(c, "note", msg_str(a->note));
            json_push(out, c);
            free(quote);
        }
        start += strlen(s->raw);
    }
    return out;
}

static size_t comment_count(const ui_plan_review_t *p) {
    size_t n = 0;
    for (size_t i = 0; i < p->secs.n; i++) n += p->secs.v[i].ann.n;
    return n;
}

static void comment(ui_plan_review_t *p, const char *quote, int64_t at, const char *text) {
    char *note = str_trim(text ? text : "");
    if (!*note || !*quote || !p->secs.n) {
        free(note);
        return;
    }
    char *doc = document(p);
    size_t from = pt_byte_at(doc, MAX((int64_t)0, at)), title_at, title_len;
    if (title_line(p, &title_at, &title_len) && from >= title_at) from += title_len;
    free(doc);
    pr_push_undo(p);
    add_quote(p, from, quote, note);
    pr_feedback_changed(p);
}

/* sets the note of comment `id`; a blank one deletes it */
static void set_note(ui_plan_review_t *p, const char *id, const char *text) {
    int want = id && *id == 'c' ? atoi(id + 1) : 0;
    for (size_t i = 0; want && i < p->secs.n; i++)
        for (size_t k = 0; k < p->secs.v[i].ann.n; k++) {
            annots_t *v = &p->secs.v[i].ann;
            if (v->v[k].id != want) continue;
            char *note = str_trim(text ? text : "");
            if (!strcmp(note, v->v[k].note)) {
                free(note);
                return;
            }
            pr_push_undo(p);
            if (*note) {
                free(v->v[k].note);
                v->v[k].note = note;
            } else {
                free(note);
                pr_annot_free(&v->v[k]);
                memmove(v->v + k, v->v + k + 1, (v->n - k - 1) * sizeof *v->v);
                v->n--;
            }
            pr_feedback_changed(p);
            return;
        }
}

/* ---------- edits ---------- */

/* a note with where it was: carried over to the new text by its place, its quote, else its heading */
typedef struct {
    annot_t a;
    size_t start; /* its section's */
    int level;
    strvec_t path; /* the headings down to its section */
} carried_t;

static void heading_path(const ui_plan_review_t *p, size_t index, strvec_t *out) {
    int level = 7;
    for (size_t i = index + 1; i-- > 0;) {
        const sec_t *s = &p->secs.v[i];
        if (s->level < 1 || s->level >= level) {
            if (i == index) return; /* the preamble */
            continue;
        }
        level = s->level;
        strvec_push(out, s->title); /* innermost first */
    }
}

static bool same_path(const strvec_t *a, const strvec_t *b) {
    bool same = a->n == b->n;
    for (size_t i = 0; same && i < a->n; i++) same = !strcmp(a->v[i], b->v[i]);
    return same;
}

static size_t moved(size_t at, size_t prefix, size_t edit_end, int64_t delta) {
    return at <= prefix ? at : at >= edit_end ? (size_t)((int64_t)at + delta) : prefix;
}

static void replace_text(ui_plan_review_t *p, const char *next) {
    char *before = source(p);
    VEC(carried_t) notes = {0};
    for (size_t i = 0, start = 0; i < p->secs.n; start += strlen(p->secs.v[i].raw), i++)
        for (size_t k = 0; k < p->secs.v[i].ann.n; k++) {
            carried_t c = {.a = pr_annot_clone(&p->secs.v[i].ann.v[k]), .start = start, .level = p->secs.v[i].level};
            heading_path(p, i, &c.path);
            vec_push(&notes, c);
        }
    size_t old = strlen(before), now = strlen(next), limit = MIN(old, now), prefix = 0, suffix = 0;
    while (prefix < limit && before[prefix] == next[prefix]) prefix++;
    while (suffix < limit - prefix && before[old - 1 - suffix] == next[now - 1 - suffix]) suffix++;
    int64_t delta = (int64_t)now - (int64_t)old;
    size_t edit_end = old - suffix;
    pr_set_sections(p, next);
    for (size_t i = 0; i < notes.n; i++) {
        carried_t *c = &notes.v[i];
        if (!p->secs.n) {
            pr_annot_free(&c->a);
        } else if (c->a.quote) {
            size_t at = c->start + c->a.at, to = moved(at, prefix, edit_end, delta);
            bool untouched = at + strlen(c->a.quote) <= prefix || at >= edit_end;
            int64_t found = untouched ? (int64_t)to : nearest(next, c->a.quote, to);
            to = found >= 0 ? (size_t)found : MIN(to, now);
            size_t owner = section_at(p, to);
            c->a.at = to - section_start(p, owner);
            vec_push(&p->secs.v[owner].ann, c->a);
        } else {
            int64_t want = (int64_t)moved(c->start, prefix, edit_end, delta), best = -1, start = 0;
            size_t owner = section_at(p, (size_t)want);
            for (size_t k = 0; k < p->secs.n; start += (int64_t)strlen(p->secs.v[k].raw), k++) {
                strvec_t path = {0};
                heading_path(p, k, &path);
                if (p->secs.v[k].level == c->level && same_path(&path, &c->path) && (best < 0 || llabs(start - want) < best)) {
                    best = llabs(start - want);
                    owner = k;
                }
                strvec_free(&path);
            }
            if (c->a.line && !pr_find_line(p, owner, &c->a)) c->a.line = false; /* its line is gone: a note on the section */
            vec_push(&p->secs.v[owner].ann, c->a);
        }
        strvec_free(&c->path);
    }
    vec_free(&notes);
    free(before);
}

/* the document was edited: its title line is put back */
static void doc_change(ui_plan_review_t *p, const char *text, size_t len) {
    char *doc = xstrndup(text ? text : "", text ? len : 0), *old = source(p), *next;
    size_t start, title;
    if (title_line(p, &start, &title)) {
        size_t at = !strncmp(doc, old, start) ? start : 0;
        bool open = doc[at] && old[start + title - 1] != '\n';
        next = xasprintf("%.*s%.*s%s%s", (int)at, doc, (int)title, old + start, open ? "\n" : "", doc + at);
    } else {
        next = xstrdup(doc);
    }
    if (strcmp(next, old)) {
        replace_text(p, next);
        pr_clear_undo(p);
        pr_plan_edited(p);
        pr_feedback_changed(p);
    }
    free(next), free(old), free(doc);
}

/* ---------- the Contents ---------- */

static bool contents_shown(const ui_plan_review_t *p) { return p->toc.n >= 2 && !comment_count(p); }

/* Which section the plan is scrolled to follows from the rows it takes in cells, as in omp: they are laid out once per text. */
static void measure(ui_plan_review_t *p) {
    if (p->measured || !p->tui) return;
    strvec_t rows = {0};
    bool pending = p->pending_scroll_to_toc;
    p->base.vt->render(&p->base, MAX(20, tui_term(p->tui)->cols), &rows);
    p->pending_scroll_to_toc = pending;
    strvec_free(&rows);
    p->measured = true;
}

static void jump(ui_plan_review_t *p) {
    if (p->toc_cursor < 0 || p->toc_cursor >= (int)p->toc.n) return;
    p->jump_section = p->toc.v[p->toc_cursor];
    p->jumps++;
    measure(p);
    pr_scrub(p);
}

static void enter_contents(ui_plan_review_t *p) {
    measure(p);
    if (p->focus != F_TOC) pr_set_focus(p, F_TOC);
}

static void move_contents(ui_plan_review_t *p, int delta) {
    int to = MAX(0, MIN((int)p->toc.n - 1, p->toc_cursor + delta));
    if (to == p->toc_cursor) return;
    p->toc_cursor = to;
    jump(p);
}

/* ---------- what is done ---------- */

static void run_main(ui_plan_review_t *p) {
    if (pr_refine_listed(p)) {
        pr_commit(p, p->refine_label);
        return;
    }
    for (size_t i = 0; i < p->options.n; i++)
        if (!p->disabled[i]) {
            pr_commit(p, p->options.v[i]);
            return;
        }
}

static void cancel(ui_plan_review_t *p) {
    p->committed = true;
    if (p->cb.on_cancel) p->cb.on_cancel(p->cb.ud);
}

/* what is given the plan as it stands */
static void with_plan(ui_plan_review_t *p, void (*fn)(void *ud, const char *content)) {
    char *content = pr_join(p);
    if (fn) fn(p->cb.ud, content);
    free(content);
}

static bool typed(const tui_key_t *k, const char *ch) { return k->text && !k->mods && !strcmp(k->text, ch); }

void pr_native_key(ui_plan_review_t *p, const tui_key_t *k) {
    if (tui_kb(k, "tui.select.cancel") || tui_kb(k, "app.interrupt")) cancel(p);
    else if (tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "enter")) run_main(p);
    else if (tui_key_matches(k, "left")) pr_move_slider(p, -1);
    else if (tui_key_matches(k, "right")) pr_move_slider(p, 1);
    else if (typed(k, "u")) pr_undo(p);
    else if (typed(k, "c")) with_plan(p, p->cb.on_copy);
    else if (p->cb.on_external_editor && tui_kb(k, "app.editor.external")) p->cb.on_external_editor(p->cb.ud);
    else if (contents_shown(p)) {
        enter_contents(p);
        if (tui_kb(k, "tui.select.up") || typed(k, "k")) move_contents(p, -1);
        else if (tui_kb(k, "tui.select.down") || typed(k, "j")) move_contents(p, 1);
        else if (typed(k, "d") || tui_key_matches(k, "delete")) pr_delete_section(p);
    }
    tui_component_request_render(&p->base);
}

static void action(ui_plan_review_t *p, const char *leaf, const char *act) {
    if (!act) return;
    if (!strcmp(leaf, "more")) {
        for (size_t i = 0; i < p->options.n; i++)
            if (!strcmp(p->ids.v[i], act) && !p->disabled[i]) {
                pr_commit(p, p->options.v[i]);
                return;
            }
    } else if (!strcmp(leaf, "model")) {
        if (str_starts(act, "tier:") && isdigit((unsigned char)act[5])) pr_move_slider(p, atoi(act + 5) - p->slider_index);
    } else if (!strcmp(act, "approve") || !strcmp(act, "refine")) run_main(p);
    else if (!strcmp(act, "save")) with_plan(p, p->cb.on_save);
    else if (!strcmp(act, "cancel")) cancel(p);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    ui_plan_review_t *p = ud;
    const char *leaf = ev->key && strrchr(ev->key, '/') ? strrchr(ev->key, '/') + 1 : ev->key ? ev->key : "";
    if (p->committed) return true;
    switch (ev->type) {
    case TUI_EV_DOC_CHANGE: doc_change(p, ev->text, ev->text_len); break;
    case TUI_EV_COMMENT: {
        char *quote = xstrndup(ev->text ? ev->text : "", ev->text ? ev->text_len : 0);
        comment(p, quote, ev->from, ev->value);
        free(quote);
        break;
    }
    case TUI_EV_COMMENT_NOTE: set_note(p, ev->item, ev->value); break;
    case TUI_EV_UNCOMMENT: set_note(p, ev->item, ""); break;
    case TUI_EV_ACTION: action(p, leaf, ev->act); break;
    case TUI_EV_SELECT:
    case TUI_EV_ACTIVATE:
        for (size_t i = 0; !strcmp(leaf, "toc") && i < p->toc.n; i++) {
            if (!ev->item || *ev->item != 'h' || atoi(ev->item + 1) != p->toc.v[i]) continue;
            measure(p);
            p->focus = F_TOC;
            p->toc_cursor = (int)i;
            jump(p);
            if (ev->type == TUI_EV_ACTIVATE) p->focus = F_BODY;
            break;
        }
        break;
    default: return true;
    }
    tui_component_request_render(&p->base);
    return true;
}

/* ---------- the sheet ---------- */

static void contents(ui_plan_review_t *p, tui_node_t *split) {
    tui_node_t *side = msg_node(split, "col", "sidebar", NULL), *list = msg_node(side, "list", "toc", "omp.plan.toc");
    json_t *max = json_obj(), *actions = json_obj();
    char key[24];
    json_set_str(max, "w", "32ch");
    tui_node_set(side, "max", max);
    tui_node_set_int(side, "shrink", 0);
    json_set_str(actions, "click", "select");
    json_set_str(actions, "dblclick", "activate");
    tui_node_set(list, "actions", actions);
    if (p->focus != F_TOC) measure(p);
    int at = p->focus == F_TOC ? p->toc_cursor : pr_toc_at_scroll(p);
    for (size_t i = 0; i < p->toc.n; i++) {
        const sec_t *s = &p->secs.v[p->toc.v[i]];
        char role[40];
        snprintf(key, sizeof key, "h%d", p->toc.v[i]);
        snprintf(role, sizeof role, "omp.plan.toc.depth%d", s->level - p->toc_base_level);
        tui_node_set(msg_node(list, "item", key, role), "label", msg_str(*s->title ? s->title : "(untitled)"));
        if ((int)i == at) tui_node_set_str(list, "selected", key);
    }
}

static json_t *menu_item(json_t *items, const char *id, const char *label, const char *detail) {
    json_t *it = json_obj();
    json_set_str(it, "id", id);
    json_set(it, "label", msg_str(label));
    if (detail && *detail) json_set(it, "detail", msg_str(detail));
    json_push(items, it);
    return it;
}

static json_t *one_key(const char *key) {
    json_t *keys = json_arr();
    json_push_str(keys, key);
    return keys;
}

static void dock(ui_plan_review_t *p, tui_node_t *root) {
    tui_node_t *row = msg_node(root, "row", "dock", "omp.plan.dock"), *group = msg_node(row, "buttons", "approve", "omp.plan.approve"), *n;
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(group, "variant", "split");
    bool refine = pr_refine_listed(p);
    n = msg_node(group, "button", "main", NULL);
    tui_node_set_str(n, "text", refine ? "Refine" : "Approve");
    tui_node_set_str(n, "variant", "primary");
    tui_node_set(n, "keys", one_key("enter"));
    msg_click(n, refine ? "refine" : "approve");
    n = msg_node(group, "menu", "more", NULL);
    tui_node_set_str(n, "trigger", "primary");
    tui_node_set_str(n, "icon", "chev");
    tui_node_set_str(n, "title", "Approve options");
    tui_node_set_str(n, "align", "start");
    json_t *items = json_arr();
    for (size_t i = 0; i < p->options.n; i++) {
        json_t *it = menu_item(items, p->ids.v[i], p->options.v[i], *p->choice_details.v[i] ? p->choice_details.v[i] : p->metas.v[i]);
        if (p->disabled[i]) json_set(it, "disabled", p->disabled_why ? json_str(p->disabled_why) : json_bool(true));
    }
    tui_node_set(n, "items", items);
    if (p->has_slider && p->seg_labels.n >= 2) {
        const char *detail = p->seg_details.v[p->slider_index];
        n = msg_node(row, "menu", "model", "omp.plan.model");
        tui_node_set(n, "text", msg_str(*detail ? detail : p->seg_labels.v[p->slider_index]));
        tui_node_set_bool(n, "caret", true);
        tui_node_set_str(n, "title", "Model that executes the plan");
        items = json_arr();
        for (size_t i = 0; i < p->seg_labels.n; i++) {
            char id[32];
            snprintf(id, sizeof id, "tier:%zu", i);
            json_t *it = menu_item(items, id, p->seg_labels.v[i], p->seg_details.v[i]);
            json_set_str(it, "radio", "tier");
            json_set_bool(it, "checked", (int)i == p->slider_index);
        }
        tui_node_set(n, "items", items);
    }
    tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
    if (p->cb.on_save) {
        n = msg_node(row, "button", "save", "omp.btn");
        tui_node_set_str(n, "text", "Save");
        msg_click(n, "save");
    }
    n = msg_node(row, "button", "cancel", "omp.btn");
    tui_node_set_str(n, "text", "Cancel");
    tui_node_t *kbd = dock_kbd(NULL, NULL, dock_key("app.interrupt", "escape"));
    tui_node_set(n, "keys", json_clone(json_get(tui_node_props(kbd), "keys")));
    tui_node_unref(kbd);
    msg_click(n, "cancel");
}

/* keycaps beside their label; none: the label alone */
static void hint(tui_node_t *row, const char *key, const char *other, const char *label) {
    tui_node_t *n = msg_node(row, "row", NULL, NULL);
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "xs");
    if (key) dock_kbd(n, NULL, key);
    if (other) dock_kbd(n, NULL, other);
    msg_spans(n, NULL, NULL, msg_span(NULL, label, "muted"));
}

tui_node_t *pr_describe(tui_component_t *c) {
    ui_plan_review_t *p = (ui_plan_review_t *)c;
    if (!tui_native_rendering()) return NULL;
    p->annotating = p->chooser_open = false; /* notes are the document's comments here */
    if (p->pending_scroll_to_toc) { /* after a delete or an undo: to the section now at the cursor */
        p->pending_scroll_to_toc = false;
        jump(p);
    }
    tui_node_t *sheet = ov_sheet("omp.overlay.planReview", NULL), *root = msg_node(sheet, "col", NULL, NULL), *split, *n;
    char *head = p->title_index >= 0 ? dock_status_text(p->secs.v[p->title_index].title) : NULL;
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set_str(sheet, "head", head && *head ? head : "Plan review");
    free(head);
    tui_node_set_str(root, "gap", "md");
    ov_handle(root, c, on_event);

    split = msg_node(root, "row", "split", NULL);
    tui_node_set_str(split, "gap", "lg");
    tui_node_set_str(split, "align", "start");
    if (contents_shown(p)) contents(p, split);
    n = msg_node(split, "col", "body", "omp.plan.body");
    tui_node_set_int(n, "grow", 1);
    n = msg_node(n, "doc", "doc", "omp.plan.doc");
    char *doc = document(p);
    tui_node_set_str(n, "text", doc);
    tui_node_set_bool(n, "edit", true);
    tui_node_set_bool(n, "comment", true);
    tui_node_set(n, "comments", comments(p, doc));
    free(doc);
    if (p->jumps) {
        int64_t heading = 0;
        for (int i = 0; i < p->jump_section && i < (int)p->secs.n; i++) heading += p->secs.v[i].level >= 1 && i != p->title_index;
        json_t *to = json_obj();
        json_set_int(to, "heading", heading);
        json_set_int(to, "n", p->jumps);
        tui_node_set(n, "jump", to);
    }

    if (p->committed) {
        char *label = p->committed_label ? xasprintf("%s \xe2\x80\x94 submitting\xe2\x80\xa6", p->committed_label) : xstrdup("Submitting\xe2\x80\xa6");
        tui_node_set(msg_node(root, "spinner", "options", NULL), "label", msg_span(NULL, label, "accent strong"));
        free(label);
        tui_node_set_str(msg_spans(root, "footer", NULL,
                                   msg_span(NULL, "Applying your selection \xe2\x80\x94 this can take a moment while context is prepared.", "dim")),
                         "wrap", "word");
        return sheet;
    }
    dock(p, root);
    n = ov_hints(root, "hints");
    if (p->has_slider) hint(n, "left", "right", "model");
    if (contents_shown(p)) {
        hint(n, "up", "down", "section");
        hint(n, "d", NULL, "delete section");
    }
    hint(n, "u", NULL, "undo");
    hint(n, NULL, NULL, "double-click to edit");
    hint(n, NULL, NULL, "select text to comment");
    return sheet;
}

tui_node_t *pr_focus_node(tui_component_t *c) { return tui_node_at(c->node, 0); }
