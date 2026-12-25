/* skill.c - a user-invoked skill (port of ui/transcript/messages/skill-message.tsx and ui/styles/messages/skill.ts): a card
 * in the user's tone headed by the skill's chip and its prompt's size, the user's draft under it and the loaded prompt
 * behind a disclosure. A text terminal draws a callout with a skill-colored rail when `/skill:<name>` led the draft, else
 * the draft as a user bubble with the chip inline (the callout then only holds the expanded prompt). */
#include "ui/messages/messages.h"

#include "coding/commands.h"

#include <ctype.h>

/* the rendered prompt's text blocks joined by newlines (promptText) */
static char *prompt_text(const json_t *msg) {
    const json_t *c = json_get(msg, "content"), *part;
    if (json_is_str(c)) return xstrdup(json_sv(c));
    sb_t b = SB_INIT;
    bool first = true;
    json_arr_foreach(c, i, part) {
        if (!str_eq(json_get_str(part, "type"), "text")) continue;
        if (!first) sb_putc(&b, '\n');
        sb_append(&b, json_get_str(part, "text") ? json_get_str(part, "text") : "");
        first = false;
    }
    return sb_detach(&b);
}

/* the draft with the invoked skill's own token as its chip */
static char *show_draft(const char *prompt, const char *name, const char *label) {
    if (!skill_tokens_allowed(prompt)) return xstrdup(prompt);
    sb_t b = SB_INIT;
    size_t pos = 0, s, e;
    char *nm;
    while (skill_token_next(prompt, pos, &s, &e, &nm)) {
        sb_appendn(&b, prompt + pos, s - pos);
        if (!strcmp(nm, name)) sb_append(&b, label);
        else sb_appendn(&b, prompt + s, e - s);
        free(nm);
        pos = e;
    }
    sb_append(&b, prompt + pos);
    return sb_detach(&b);
}

tui_node_t *msg_skill(msgview_t *v) {
    const json_t *det = json_get(v->msg, "details");
    const char *given = json_get_str(det, "name"), *args = json_get_str(det, "args"), *said = json_get_str(det, "prompt");
    char *name = str_trim(given ? given : "");
    if (!*name) free(name), name = xstrdup("unknown");
    char *prompt = said ? xstrdup(said) : args ? xasprintf("/skill:%s %s", name, args) : xasprintf("/skill:%s", name);
    char *label = xasprintf("%s %s", tui_sym("icon.extensionSkill"), name), *shown = show_draft(prompt, name, label);
    size_t len = strlen(label);
    bool leading = str_starts(shown, label) && (!shown[len] || isspace((unsigned char)shown[len])), expanded = mv_expanded(v);
    char *draft = leading ? str_trim(shown + len) : xstrdup(shown), *lines = NULL;
    if (json_get(det, "lineCount")) {
        int64_t lc = json_get_int(det, "lineCount", 0);
        lines = xasprintf("%lld %s", (long long)lc, lc == 1 ? "line" : "lines");
    }

    tui_node_t *card = msg_node(NULL, "card", NULL, "omp.skill");
    tui_node_set_str(card, "tone", "user");
    json_t *head = msg_span(NULL, label, "customMessageLabel strong"), *term = json_obj();
    if (json_get_str(det, "path")) json_set(json_at(head, 0), "href", json_str_own(msg_file_url(json_get_str(det, "path"))));
    if (lines) {
        char *size = xasprintf("  %s", lines);
        msg_span(head, size, "muted");
        free(size);
        json_set_str(term, "lines", lines);
    }
    tui_node_set(card, "head", head);
    json_set_str(term, "label", label);
    json_set_bool(term, "leading", leading);
    json_set_bool(term, "expanded", expanded);
    if (*draft) {
        tui_node_t *md = msg_prompt(card, draft, false, NULL);
        /* the callout spells mentions and image markers out, unlike omp's */
        if (leading && pt_term(md, "markers")) json_set_str(term, "draft", draft);
        const char *at = leading ? NULL : strstr(pt_str(md, "text"), label), *path = json_get_str(det, "path");
        if (at && tui_native_rendering()) { /* the chip mid-prompt */
            const char *text = pt_str(md, "text");
            json_t *marks = json_clone(pt_prop(md, "marks")), *m = json_obj();
            if (!marks) marks = json_arr();
            int64_t from = pt_utf16_at(text, (size_t)(at - text));
            json_set_str(m, "t", label);
            json_set_str(m, "s", "customMessageLabel strong");
            json_set_int(m, "from", from);
            json_set_int(m, "to", from + pt_utf16_at(label, len));
            if (path) json_set(m, "href", json_str_own(msg_file_url(path)));
            size_t i = 0;
            while (i < json_len(marks) && json_get_int(json_at(marks, i), "from", 0) < from) i++;
            json_arr_insert(marks, i, m);
            tui_node_set(md, "marks", marks);
        }
    }
    tui_node_set(card, "term", term);
    tui_node_t *section = msg_node(card, "section", "prompt", "omp.skill.prompt");
    tui_node_set(section, "head", msg_span(NULL, "prompt", "muted"));
    tui_node_set_bool(section, "collapsible", true);
    tui_node_set_bool(section, "collapsed", !expanded);
    tui_node_set_handlers(section, &(tui_handlers_t){.on_event = msg_on_fold, .ud = v});
    if (expanded) {
        char *text = prompt_text(v->msg);
        if (*text) msg_md(section, NULL, text);
        free(text);
    }
    free(lines), free(draft), free(shown), free(label), free(prompt), free(name);
    return card;
}

/* ---------- the look ---------- */

/* theme.bgFill: `bg` re-armed after resets, padded to `width` */
static char *bg_fill(const char *line, int width, const char *bg) {
    sb_t b = SB_INIT;
    sb_append(&b, bg);
    for (const char *p = line; *p;) {
        if (!strncmp(p, "\x1b[0m", 4) || !strncmp(p, "\x1b[49m", 5)) {
            size_t l = p[2] == '0' ? 4 : 5;
            sb_appendn(&b, p, l);
            sb_append(&b, bg);
            p += l;
            continue;
        }
        sb_putc(&b, *p++);
    }
    tui_sb_spaces(&b, width - tui_visible_width(line));
    sb_append(&b, "\x1b[49m");
    return sb_detach(&b);
}

/* rows inside a Box(1, 1) on userMessageBg with the skill-colored rail on the left */
static void callout(const strvec_t *rows, int width, strvec_t *o) {
    const char *bg = tui_bg_seq(TH(), TUI_TC_USER_MESSAGE_BG);
    char *glyph = fg(TUI_TC_CUSTOM_MESSAGE_LABEL, tui_sym("skill.rail")), *rail = xasprintf("%s%s\x1b[49m", bg, glyph);
    for (size_t i = 0; i < rows->n + 2; i++) {
        char *row = i == 0 || i > rows->n ? xstrdup("") : xasprintf(" %s", rows->v[i - 1]), *fill = bg_fill(row, MAX(1, width - 1), bg);
        strvec_push_own(o, xasprintf("%s%s", rail, fill));
        free(fill);
        free(row);
    }
    free(rail);
    free(glyph);
}

static void markdown(const char *text, int width, const char *sgr, strvec_t *out) {
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.text_sgr = sgr;
    mo.bg_slot = TUI_TC_USER_MESSAGE_BG;
    tui_md_render(text, width, &mo, out);
}

static void paint_skill(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *label = json_sv(pt_term(n, "label")), *lines = json_sv(pt_term(n, "lines"));
    bool leading = json_truthy(pt_term(n, "leading")), expanded = json_truthy(pt_term(n, "expanded"));
    const tui_node_t *draft = NULL, *prompt = NULL;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (!strcmp(tui_node_kind(c), "md")) draft = c;
        else if (tui_node_count(c)) prompt = tui_node_at(c, 0);
    }
    int width = tui_paint_width(cx), cw = MAX(1, width - 3); /* rail and box padding */
    char sgr[48];
    msg_fg_on_bg(TUI_TC_USER_MESSAGE_TEXT, TUI_TC_USER_MESSAGE_BG, sgr);
    /* skillChipStyle: bold customMessageLabel over customMessageBg, then the bubble's colors again */
    char *chip = xasprintf("%s%s\x1b[1m%s\x1b[22m%s%s", tui_bg_seq(TH(), TUI_TC_CUSTOM_MESSAGE_BG),
                           tui_fg_seq(TH(), TUI_TC_CUSTOM_MESSAGE_LABEL), label, sgr, tui_bg_seq(TH(), TUI_TC_USER_MESSAGE_BG));
    const char *header = lines ? pt_fmt(cx, "%s  %s", chip, pt_fg(cx, TUI_TC_MUTED, lines)) : chip;
    strvec_t rows = {0};
    if (!leading) {
        if (draft) msg_bubble_rows(draft, width, &out->rows);
        for (size_t i = 0; i < out->rows.n; i++) {
            if (!strstr(out->rows.v[i], label)) continue;
            char *r = str_replace(out->rows.v[i], label, chip);
            free(out->rows.v[i]);
            out->rows.v[i] = r;
        }
        if (expanded) tui_wrap_text_with_ansi(header, cw, &rows);
    } else {
        tui_wrap_text_with_ansi(header, cw, &rows);
        if (draft) {
            strvec_push(&rows, "");
            size_t from = rows.n;
            markdown(pt_term(n, "draft") ? json_sv(pt_term(n, "draft")) : pt_str(draft, "text"), cw, sgr, &rows);
            /* magic keywords glow in the draft, as in a sent bubble (omp 46c53993c0) */
            for (size_t i = from; i < rows.n; i++) {
                char *g = ui_keywords_paint(rows.v[i], sgr, 0, sgr);
                if (!g) continue;
                free(rows.v[i]);
                rows.v[i] = g;
            }
        }
    }
    if (prompt) {
        strvec_push(&rows, "");
        strvec_push(&rows, pt_fg(cx, TUI_TC_MUTED, "prompt"));
        strvec_push(&rows, "");
        markdown(pt_str(prompt, "text"), cw, sgr, &rows);
    }
    if (rows.n) callout(&rows, width, &out->rows);
    strvec_free(&rows);
    free(chip);
}

void msg_skill_look(void) { tui_painter_define_role("card", "omp.skill", false, paint_skill); }
