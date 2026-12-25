/* notices.c - transcript notices (port of ui/transcript/messages/notices.tsx, spans.ts, modes/view-model/chrome/
 * status-notice.ts and ui/styles/messages/notice.ts).
 *
 * - Warnings and errors: a toned row with its icon; `Warning: …` / `Error: …` in a text terminal.
 * - Statuses: always a dim line in a text terminal. In Tern a readable row, a toast for a receipt or a hint, and nothing for
 *   a state it shows elsewhere (ui_status_delivery()).
 * - Boxed notices: a rule a stream rewind injected, open todos; an inverse box in a text terminal.
 * - The request's usage row with its step's caption, the idle recap, a finished command's `✔` line, the update notice. */
#include "ui/messages/messages.h"

#include "coding/stepsummary.h"
#include "tui/term/kinds.h"
#include "ui/usage.h"

#include <ctype.h>

/* ---------- styled text as spans (spans.ts): attributes become span tokens, colors are a terminal look ---------- */

json_t *msg_ansi_spans(const char *styled) {
    static const char *const NAMES[] = {[1] = "strong", [2] = "faint", [3] = "em", [4] = "underline", [7] = "inverse", [9] = "strike"};
    json_t *spans = json_arr();
    unsigned active = 0;
    sb_t text = SB_INIT;
    unsigned drawn = 0;
    for (const char *p = styled;; ) {
        size_t esc = 0;
        if (*p == '\x1b') {
            const char *e = p + 1;
            if (*e == '[') {
                while (*e && !(*e >= 0x40 && *e <= 0x7e && *e != '[')) e++;
                esc = (size_t)(e - p) + (*e ? 1 : 0);
            } else {
                esc = 1; /* what it introduces is dropped with the control characters */
            }
        }
        unsigned next = active;
        if (esc > 2 && p[esc - 1] == 'm') {
            int code = 0, skip = 0, seen = 0;
            for (const char *q = p + 2; q < p + esc; q++) {
                if (isdigit((unsigned char)*q)) {
                    code = code * 10 + (*q - '0');
                    continue;
                }
                seen++;
                if (skip < 0) skip = code == 5 ? 1 : code == 2 ? 3 : 0; /* `38;5;n`, `38;2;r;g;b` */
                else if (skip) skip--;
                else if (code == 38 || code == 48 || code == 58) skip = -1;
                else if (code == 0) next = 0;
                else if (code < 10 && NAMES[code]) next |= 1u << code;
                else if (code == 22) next &= ~(1u << 1 | 1u << 2);
                else if (code >= 23 && code <= 29) next &= ~(1u << (code - 20));
                code = 0;
            }
        }
        if (text.len && (!*p || next != drawn)) {
            sb_t style = SB_INIT;
            for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
                if (drawn & 1u << i) sb_appendf(&style, "%s%s", style.len ? " " : "", NAMES[i]);
            msg_span(spans, sb_cstr(&text), style.len ? sb_cstr(&style) : NULL);
            sb_free(&style);
            sb_clear(&text);
        }
        if (!*p) break;
        active = drawn = next;
        if (esc) p += esc;
        else sb_putc(&text, *p++);
    }
    sb_free(&text);
    return spans;
}

/* ---------- rows ---------- */

tui_node_t *msg_notice(tui_node_t *parent, const char *tone, const char *icon, json_t *message, tui_node_t *const *body, size_t nbody) {
    char *role = xasprintf("omp.notice.%s", tone);
    tui_node_t *row = msg_node(parent, "row", NULL, role);
    free(role);
    tui_node_set_str(row, "tone", tone);
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "start");
    if (!tui_native_rendering()) {
        json_free(message);
        return row;
    }
    tui_node_t *glyph = msg_icon(row, NULL, NULL, icon ? icon : tone);
    if (strcmp(tone, "info") != 0) tui_node_set_str(glyph, "tone", tone);
    if (!strcmp(tone, "warning") || !strcmp(tone, "error")) tui_node_set_str(glyph, "aria", *tone == 'w' ? "Warning" : "Error");
    tui_node_t *col = nbody ? msg_node(row, "col", NULL, NULL) : NULL, *text = msg_node(col ? col : row, "text", NULL, NULL);
    tui_node_set(text, json_is_str(message) ? "text" : "spans", message);
    tui_node_set_str(text, "wrap", "word");
    tui_node_set_int(col ? col : text, "grow", 1);
    tui_node_set_int(col ? col : text, "shrink", 1);
    for (size_t i = 0; i < nbody; i++) tui_node_add(col, body[i]);
    return row;
}

static void line_term(tui_node_t *n, const char *label, const char *text, const char *color) {
    json_t *term = json_obj();
    if (label) json_set_str(term, "label", label);
    json_set_str(term, "text", text);
    if (color) json_set_str(term, "color", color);
    tui_node_set(n, "term", term);
}

/* ---------- advisor notes (advisor-message.tsx) ---------- */

static const struct {
    const char *severity, *tone, *icon, *label, *style;
} RANKS[] = {{"blocker", "error", "octagon-alert", "Blocker", "error strong"},
             {"concern", "warning", "warn", "Concern", "warning strong"},
             {"nit", "neutral", "lightbulb", "Nit", "strong"},
             {NULL, "neutral", "info", "Note", "strong"}};

typedef struct {
    size_t rank;
    char *text;
} advice_t;
typedef VEC(advice_t) advices_t;

/* the `<advisory severity="…">` blocks an advisor delivery is made of */
static void parse_advice(const char *text, advices_t *out) {
    for (const char *p = text; (p = strstr(p, "<advisory"));) {
        const char *head = strchr(p, '\n'), *end = head ? strstr(head, "\n</advisory>") : NULL;
        if (!end) break;
        advice_t a = {ARRAY_LEN(RANKS) - 1, NULL};
        const char *sev = strstr(p, "severity=\"");
        for (size_t i = 0; sev && sev < head && i + 1 < ARRAY_LEN(RANKS); i++)
            if (str_starts(sev + 10, RANKS[i].severity)) a.rank = i;
        char *raw = xstrndup(head + 1, (size_t)(end - head - 1)), *lt = str_replace(raw, "&lt;", "<"), *gt = str_replace(lt, "&gt;", ">");
        a.text = str_replace(gt, "&amp;", "&");
        free(raw), free(lt), free(gt);
        vec_push(out, a);
        p = end;
    }
}

static tui_node_t *advisor_card(const msgview_t *v) {
    advices_t notes = {0};
    parse_advice(v->text, &notes);
    if (!notes.n) return NULL;
    size_t worst = ARRAY_LEN(RANKS) - 1, counts[ARRAY_LEN(RANKS)] = {0};
    for (size_t i = 0; i < notes.n; i++) worst = MIN(worst, notes.v[i].rank), counts[notes.v[i].rank]++;
    json_t *tally = NULL;
    if (notes.n == 1) tally = msg_span(NULL, RANKS[worst].label, RANKS[worst].style);
    for (size_t r = 0; notes.n > 1 && r < ARRAY_LEN(RANKS); r++) {
        if (!counts[r]) continue;
        if (tally) msg_span(tally, " \xc2\xb7 ", "dim");
        char *t = xasprintf("%zu %s%s", counts[r], RANKS[r].severity ? RANKS[r].severity : "note", counts[r] == 1 ? "" : "s");
        tally = msg_span(tally, t, RANKS[r].style);
        free(t);
    }
    tui_node_t *card = msg_node(NULL, "card", NULL, "omp.advisor");
    tui_node_set_str(card, "tone", RANKS[worst].tone);
    bool fold = notes.n > 3;
    tui_node_set_bool(card, "collapsible", fold);
    if (fold) {
        tui_node_set_bool(card, "collapsed", !mv_expanded((msgview_t *)v));
        tui_node_set_str(card, "preview", "auto");
    }
    tui_node_t *head = msg_node(card, "row", "head", "omp.advisor.head");
    tui_node_set_str(head, "gap", "sm");
    tui_node_set_str(head, "align", "center");
    tui_node_set_str(msg_icon(head, NULL, NULL, RANKS[worst].icon), "tone", RANKS[worst].tone);
    tui_node_set_int(msg_spans(head, NULL, NULL, tally), "grow", 1);
    msg_spans(head, NULL, "omp.advisor.source", msg_span(NULL, "Advisor", "dim"));
    for (size_t i = 0; i < notes.n; i++) {
        char key[24];
        snprintf(key, sizeof key, "n%zu", i);
        json_t *spans = msg_span(NULL, notes.v[i].text, NULL);
        if (notes.n == 1) {
            tui_node_t *note = msg_spans(card, key, "omp.advisor.note", spans);
            tui_node_set_str(note, "key", key);
            tui_node_set_str(note, "wrap", "word");
        } else {
            const char *tone = RANKS[notes.v[i].rank].tone;
            tui_node_t *row = msg_node(card, "row", key, "omp.advisor.note");
            tui_node_set_str(row, "gap", "sm");
            tui_node_set_str(row, "align", "start");
            tui_node_set_str(row, "tone", tone);
            tui_node_t *icon = msg_icon(row, NULL, NULL, RANKS[notes.v[i].rank].icon);
            tui_node_set_str(icon, "tone", tone);
            tui_node_set_str(icon, "aria", RANKS[notes.v[i].rank].label);
            tui_node_t *text = msg_spans(row, NULL, NULL, spans);
            tui_node_set_str(text, "wrap", "word");
            tui_node_set_int(text, "grow", 1);
            tui_node_set_int(text, "shrink", 1);
        }
        free(notes.v[i].text);
    }
    vec_free(&notes);
    return card;
}

/* ---------- the notice kinds ---------- */

ui_delivery_t ui_status_delivery(const char *level, const char *text) {
    if (!strcmp(level, "state")) return UI_DELIVER_TERMINAL;
    if (strchr(text, '\n')) return UI_DELIVER_INLINE;
    if (!strcmp(level, "receipt")) return UI_DELIVER_SUCCESS;
    return !strcmp(level, "hint") ? UI_DELIVER_INFO : UI_DELIVER_INLINE;
}

/* sanitizeStatusText: escapes stripped, controls/newlines/tabs -> space, space runs collapsed, trimmed */
static char *one_line(const char *s) {
    char *plain = tui_strip_ansi(s ? s : "");
    sb_t b = SB_INIT;
    bool gap = false;
    for (const unsigned char *c = (const unsigned char *)plain; *c; c++) {
        if (*c == ' ' || *c < 0x20 || *c == 0x7f) {
            gap = b.len > 0;
            continue;
        }
        if (gap) sb_putc(&b, ' ');
        gap = false;
        sb_putc(&b, (char)*c);
    }
    free(plain);
    return sb_detach(&b);
}

/* a request's usage (usage-row.tsx); its caption (`› Ran the tests`) sits above the metrics once it lands */
static tui_node_t *usage_row(const msgview_t *v) {
    char *clean = v->caption ? one_line(v->caption) : NULL, *caption = clean ? tui_truncate_to_width(clean, STEP_CAPTION_MAX_WIDTH, PT_ELLIPSIS) : NULL;
    free(clean);
    tui_node_t *root = msg_node(NULL, "col", NULL, NULL), *step = NULL;
    if (caption && *caption) {
        step = msg_node(root, "col", NULL, "omp.usage.step");
        tui_node_set_str(step, "gap", "none");
        msg_spans(step, NULL, NULL, msg_span(msg_span(NULL, "\xe2\x80\xba ", "accent"), caption, "muted em"));
    }
    free(caption);
    tui_node_t *row = msg_node(step ? step : root, "row", NULL, "omp.usage.turn");
    tui_node_set_str(row, "gap", "none");
    tui_node_set_str(row, "align", "baseline");
    line_term(row, NULL, v->text, NULL);
    if (!tui_native_rendering()) return root;
    const json_t *m = v->msg;
    json_t *shown = ui_usage_native(json_get(m, "usage"), json_get_num(m, "duration", 0), json_get_num(m, "ttft", 0), json_get_num(m, "timestamp", 0),
                                    json_get_num(m, "turn", 0), (unsigned)json_get_int(m, "items", 0));
    if (json_get_str(shown, "stamp")) tui_node_set_str(row, "title", json_get_str(shown, "stamp"));
    msg_spans(row, NULL, NULL, msg_span(NULL, json_get_str(shown, "line"), "dim"));
    json_free(shown);
    return root;
}

tui_node_t *msg_notice_view(msgview_t *v) {
    bool native = tui_native_rendering();
    if (!strcmp(v->level, "usage")) return usage_row(v);
    if (!strcmp(v->level, "jobs")) return msg_job_results(v);
    if (!strcmp(v->level, "reports")) return msg_job_reports(v);
    if (!strcmp(v->level, "recap")) {
        tui_node_t *row = msg_node(NULL, "row", NULL, "omp.recap");
        tui_node_set_str(row, "gap", "sm");
        tui_node_set_str(row, "align", "start");
        tui_node_set_str(row, "title", "Recap while you were away");
        line_term(row, NULL, v->text, NULL);
        if (native) {
            msg_icon(row, "icon", NULL, "history");
            tui_node_set_str(msg_text(row, NULL, NULL, v->text), "wrap", "word");
        }
        return row;
    }
    if (!strcmp(v->level, "done")) { /* successLineView */
        char *line = xasprintf("%s %s", tui_sym("status.success"), v->text);
        tui_node_t *text = msg_spans(NULL, NULL, NULL, msg_span(NULL, line, "accent"));
        json_t *term = json_obj();
        json_set_str(term, "role", "omp.done"); /* its look; omp sends no role */
        tui_node_set(text, "term", term);
        tui_node_set_str(text, "wrap", "word");
        free(line);
        return text;
    }
    if (!strcmp(v->level, "update")) { /* update-notice.tsx */
        char *new = xasprintf(" \xc2\xb7 New version %s is available. Run ", v->text);
        tui_node_t *row = msg_notice(NULL, "info", "download",
                                     msg_span(msg_span(msg_span(NULL, "Update available", "strong"), new, NULL), "omc update", "code"), NULL, 0);
        json_t *term = json_obj();
        json_set_str(term, "version", v->text);
        tui_node_set(row, "term", term);
        free(new);
        return row;
    }
    if (!strcmp(v->level, "styled")) {
        tui_node_t *row = msg_notice(NULL, "info", NULL, msg_ansi_spans(v->text), NULL, 0);
        line_term(row, NULL, v->text, NULL);
        return row;
    }
    bool error = !strcmp(v->level, "error");
    if (error || !strcmp(v->level, "warning")) {
        tui_node_t *row = msg_notice(NULL, v->level, NULL, msg_ansi_spans(v->text), NULL, 0);
        line_term(row, error ? "Error" : "Warning", v->text, v->level);
        return row;
    }
    tui_node_t *n = native && v->delivery == UI_DELIVER_ADVICE ? advisor_card(v) : NULL;
    if (n) {
        tui_node_set_handlers(n, &(tui_handlers_t){.on_event = msg_on_fold, .ud = v});
    } else if (v->delivery == UI_DELIVER_TERMINAL) {
        n = msg_node(NULL, "col", NULL, "omp.toast.status");
        if (native) tui_node_set_bool(n, "hidden", true);
    } else if (v->delivery == UI_DELIVER_SUCCESS || v->delivery == UI_DELIVER_INFO) {
        char *plain = tui_strip_ansi(v->text);
        n = msg_node(NULL, "toast", NULL, "omp.toast.status");
        tui_node_set_str(n, "tone", v->delivery == UI_DELIVER_SUCCESS ? "success" : "info");
        tui_node_set(n, "text", msg_str(plain));
        free(plain);
    } else {
        n = msg_notice(NULL, "info", NULL, msg_ansi_spans(v->text), NULL, 0);
    }
    line_term(n, NULL, v->text, "dim");
    return n;
}

/* ---------- boxed notices ---------- */

static void box_term(tui_node_t *n, const char *header, const strvec_t *body) {
    json_t *term = json_obj(), *texts = json_arr();
    json_set_str(term, "header", header);
    for (size_t i = 0; i < body->n; i++) json_push_str(texts, body->v[i]);
    json_set(term, "body", texts);
    tui_node_set(n, "term", term);
}

/* ruleDescription: the rule's description, else its content, trimmed; NULL when empty (the rule found by name in the
 * session's discovered rules) */
static char *rule_description(const char *name) {
    const app_t *a = g_ui ? g_ui->app : NULL;
    for (size_t i = 0; a && i < a->disc.rules.n; i++) {
        const rule_t *r = &a->disc.rules.v[i];
        if (!r->name || strcmp(r->name, name)) continue;
        const char *d = r->description && *r->description ? r->description : r->content;
        char *t = str_trim(d ? d : "");
        if (*t) return t;
        free(t);
        return NULL;
    }
    return NULL;
}

/* ttsrBox: one rule shows its description (two lines collapsed), several rules list `name: first line…` (four collapsed,
 * then `… +N more`) */
static void rules_box(tui_node_t *n, const strvec_t *rules, bool expanded) {
    char *hint = expanded ? xstrdup("") : xasprintf(" (%s to expand)", msg_expand_key()), *header;
    strvec_t texts = {0};
    if (rules->n <= 1) {
        const char *name = rules->n ? rules->v[0] : "";
        char *b = tui_bold(name), *desc = rule_description(name);
        header = xasprintf("%s Injecting rule: %s  %s", tui_sym("status.warning"), b, tui_sym("icon.rewind"));
        free(b);
        const char *third = desc;
        for (int k = 0; k < 2 && third; k++)
            if ((third = strchr(third, '\n'))) third++;
        if (desc && (expanded || !third)) {
            strvec_push_own(&texts, tui_italic(desc));
        } else if (desc) {
            char *two = xasprintf("%.*s" PT_ELLIPSIS, (int)(third - desc - 1), desc);
            strvec_push_own(&texts, tui_italic(two));
            strvec_push_own(&texts, tui_italic(hint));
            free(two);
        }
        free(desc);
    } else {
        header = xasprintf("%s Injecting %zu rules:  %s", tui_sym("status.warning"), rules->n, tui_sym("icon.rewind"));
        size_t shown = expanded ? rules->n : MIN(rules->n, (size_t)4);
        bool elided = false;
        for (size_t i = 0; i < shown; i++) {
            char *line = tui_bold(rules->v[i]), *desc = rule_description(rules->v[i]);
            if (desc) {
                char *cut = expanded ? NULL : strchr(desc, '\n');
                size_t len = cut ? (size_t)(cut - desc) : strlen(desc);
                while (cut && len && isspace((unsigned char)desc[len - 1])) len--;
                elided |= cut != NULL;
                char *d = xasprintf("%.*s%s", (int)len, desc, cut ? PT_ELLIPSIS : ""), *it = tui_italic(d), *x = xasprintf("%s: %s", line, it);
                free(line), free(it), free(d), free(desc);
                line = x;
            }
            strvec_push_own(&texts, line);
        }
        char *more = rules->n > shown ? xasprintf(PT_ELLIPSIS " +%zu more%s", rules->n - shown, hint) : NULL;
        if (more || elided) strvec_push_own(&texts, tui_italic(more ? more : hint));
        free(more);
    }
    box_term(n, header, &texts);
    strvec_free(&texts);
    free(header);
    free(hint);
}

tui_node_t *msg_rules(msgview_t *v) {
    strvec_t rules = str_split(v->text ? v->text : "", ", ");
    if (rules.n == 1 && !*rules.v[0]) strvec_free(&rules);
    bool expanded = mv_expanded(v);
    tui_node_t *col = msg_node(NULL, "col", NULL, NULL), *section = msg_node(col, "section", NULL, "omp.notice.ttsr");
    tui_node_set_str(section, "tone", "warning");
    if (g_ui && g_ui->tool_activity == TOOL_ACTIVITY_HIDDEN) tui_node_set_bool(section, "hidden", true);
    rules_box(section, &rules, expanded);
    if (!tui_native_rendering()) {
        strvec_free(&rules);
        return col;
    }
    tui_node_t *head = msg_node(section, "row", "head", NULL);
    tui_node_set_str(head, "gap", "sm");
    msg_icon(head, NULL, NULL, "shield-alert");
    char *names = strvec_join(&rules, ", "), *lead = rules.n > 1 ? xasprintf("%zu rules applied: ", rules.n) : xstrdup("Rule applied: ");
    tui_node_set_str(msg_spans(head, NULL, NULL, msg_span(msg_span(NULL, lead, "warning"), names, "mono strong")), "truncate", "end");
    free(lead);
    free(names);
    size_t shown = 0;
    for (size_t i = 0; i < rules.n; i++) {
        char *desc = rule_description(rules.v[i]);
        json_t *spans = NULL;
        if (rules.n > 1) {
            spans = msg_span(NULL, rules.v[i], "strong");
            if (desc) msg_span(spans, ": ", NULL);
        }
        if (desc) spans = msg_span(spans, desc, "em");
        free(desc);
        if (!spans) continue;
        tui_node_t *text = msg_spans(section, rules.v[i], NULL, spans);
        tui_node_set_str(text, "key", rules.v[i]);
        tui_node_set_str(text, "wrap", "word");
        shown++;
    }
    tui_node_set_bool(section, "collapsible", shown > 0);
    if (shown) tui_node_set_bool(section, "collapsed", !expanded);
    tui_node_set_handlers(section, &(tui_handlers_t){.on_event = msg_on_fold, .ud = v});
    strvec_free(&rules);
    return col;
}

/* the agent stopped with open todos */
tui_node_t *msg_todo_reminder(msgview_t *v) {
    const json_t *todos = json_get_arr(v->msg, "todos"), *t;
    size_t n = json_len(todos);
    char *note = xasprintf("reminder %lld/%lld", (long long)json_get_int(v->msg, "attempt", 0), (long long)json_get_int(v->msg, "maxAttempts", 0));
    char *header = xasprintf("%s %zu incomplete %s - %s", tui_sym("status.warning"), n, n == 1 ? "todo" : "todos", note);
    tui_node_t *list = msg_node(NULL, "checklist", NULL, "omp.notice.todo");
    tui_node_set_str(list, "mode", "reminder");
    tui_node_set_str(list, "note", note);
    json_t *items = json_arr(), *phase = json_obj(), *phases = json_arr();
    sb_t lines = SB_INIT;
    json_arr_foreach(todos, i, t) {
        const char *text = json_get_str(t, "content") ? json_get_str(t, "content") : "", *status = json_get_str(t, "status");
        char id[32];
        snprintf(id, sizeof id, "p0.%zu", i);
        json_t *item = json_obj();
        json_set_str(item, "id", id);
        json_set(item, "text", msg_str(text));
        json_set_str(item, "status", str_eq(status, "in_progress") ? "active" : str_eq(status, "completed") ? "done"
                                     : str_eq(status, "abandoned") ? "dropped" : "pending");
        json_push(items, item);
        sb_appendf(&lines, "%s  %s %s", i ? "\n" : "", tui_sym("checkbox.unchecked"), text);
    }
    json_set_str(phase, "id", "p0");
    json_set_str(phase, "title", "");
    json_set_bool(phase, "collapsed", false);
    json_set(phase, "items", items);
    json_push(phases, phase);
    tui_node_set(list, "phases", phases);
    strvec_t rows = str_split_lines(sb_cstr(&lines), lines.len), body = {0};
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(&body, tui_italic(rows.v[i]));
    box_term(list, header, &body);
    strvec_free(&body);
    strvec_free(&rows);
    sb_free(&lines);
    free(header);
    free(note);
    return list;
}

/* ---------- the looks ---------- */

static void paint_line(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *label = json_sv(pt_term(n, "label")), *text = json_sv(pt_term(n, "text")), *color = json_sv(pt_term(n, "color"));
    const char *version = json_sv(pt_term(n, "version"));
    int width = tui_paint_width(cx);
    if (version) { /* between warning rules: the title and the command to run */
        const char *rule = pt_fg(cx, TUI_TC_WARNING, pt_repeat(cx, tui_sym("boxRound.horizontal"), MAX(1, width)));
        char *title = tui_bold(pt_fg(cx, TUI_TC_WARNING, "Update Available"));
        pt_row(out, rule);
        msg_text_rows(&out->rows, pt_fmt(cx, "%s\n%s%s", title, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "New version %s is available. Run: ", version)),
                                         pt_fg(cx, TUI_TC_ACCENT, "omc update")), width);
        pt_row(out, rule);
        free(title);
        return;
    }
    if (!text) return;
    if (label) text = pt_fmt(cx, "%s: %s", label, text);
    if (color) {
        msg_text_rows(&out->rows, pt_fg(cx, (tui_tc_t)tui_theme_slot_from_name(color), text), width);
        return;
    }
    strvec_t rows = str_split(text, "\n"); /* text with colors of its own, row by row */
    for (size_t i = 0; i < rows.n; i++) msg_text_rows(&out->rows, rows.v[i], width);
    strvec_free(&rows);
}

static void paint_recap(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    char *em = tui_italic(pt_fmt(cx, "\xe2\x80\xbb recap: %s", json_sv(pt_term(n, "text"))));
    msg_text_rows(&out->rows, pt_fg(cx, TUI_TC_DIM, em), tui_paint_width(cx));
    free(em);
}

static void paint_done(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    msg_text_rows(&out->rows, pt_fg(cx, TUI_TC_ACCENT, pt_plain(cx, pt_prop(n, "spans"))), tui_paint_width(cx));
}

static void paint_metrics(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    msg_text_rows(&out->rows, pt_fg(cx, TUI_TC_DIM, json_sv(pt_term(n, "text"))), tui_paint_width(cx));
}

/* the caption on one row whatever the pane's width, then the metrics */
static void paint_step(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), pad = tui_padding_x(1);
    const json_t *spans = pt_prop(tui_node_at(n, 0), "spans");
    char *em = tui_italic(json_get_str(json_at(spans, 1), "t"));
    const char *row = pt_fmt(cx, "%s%s", pt_fg(cx, TUI_TC_ACCENT, json_get_str(json_at(spans, 0), "t")), pt_fg(cx, TUI_TC_MUTED, em));
    free(em);
    pt_row(out, pt_fmt(cx, "%*s%s", pad, "", pt_keep(cx, tui_truncate_to_width(row, MAX(1, width - 2 * pad), PT_ELLIPSIS))));
    paint_metrics(tui_node_at(n, 1), cx, out);
}

/* rows of a box in inverse warning, one cell in: resets inside a row keep the box's colors */
static void paint_box(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), inner = MAX(1, width - 2);
    const char *warn = tui_fg_seq(TH(), TUI_TC_WARNING);
    const json_t *texts = pt_term(n, "body"), *t;
    strvec_t rows = {0};
    strvec_push(&rows, "");
    tui_wrap_text_with_ansi(json_sv(pt_term(n, "header")), inner, &rows);
    if (json_len(texts)) strvec_push(&rows, "");
    json_arr_foreach(texts, i, t) tui_wrap_text_with_ansi(json_sv(t), inner, &rows);
    strvec_push(&rows, "");
    for (size_t i = 0; i < rows.n; i++) {
        const char *row = pt_keep(cx, tui_pad_to_width(pt_fmt(cx, " %s", rows.v[i]), width));
        sb_t r = SB_INIT;
        sb_appendf(&r, "\x1b[7m%s", warn);
        for (const char *q = row; *q;) {
            if (!strncmp(q, "\x1b[0m", 4)) {
                sb_appendf(&r, "\x1b[0m\x1b[7m%s", warn);
                q += 4;
            } else {
                sb_putc(&r, *q++);
            }
        }
        sb_append(&r, "\x1b[39m\x1b[27m");
        strvec_push_own(&out->rows, sb_detach(&r));
    }
    strvec_free(&rows);
}

void msg_notice_look(void) {
    tui_painter_define_role("row", "omp.notice", true, paint_line);
    tui_painter_define_role("toast", "omp.toast.status", false, paint_line);
    tui_painter_define_role("col", "omp.toast.status", false, paint_line);
    tui_painter_define_role("row", "omp.recap", false, paint_recap);
    tui_painter_define_role("text", "omp.done", false, paint_done);
    tui_painter_define_role("row", "omp.usage.turn", false, paint_metrics);
    tui_painter_define_role("col", "omp.usage.step", false, paint_step);
    tui_painter_define_role("section", "omp.notice", true, paint_box);
    tui_painter_define_role("checklist", "omp.notice", true, paint_box);
}
