/* summaries.c - where the history was collapsed: a compaction or handoff, a side branch (port of ui/transcript/messages/
 * summaries.tsx and ui/styles/messages/summary.ts). A collapsible section with the summary under its label; a text terminal
 * draws a centered rule with the label and the expand key, and the expanded summary in a filled box. */
#include "ui/messages/messages.h"

/* Number.prototype.toLocaleString (en-US): 1234567 -> 1,234,567 */
char *msg_grouped(int64_t v) {
    char raw[32];
    snprintf(raw, sizeof raw, "%lld", (long long)v);
    size_t len = strlen(raw), lead = raw[0] == '-';
    sb_t b = SB_INIT;
    for (size_t i = 0; i < len; i++) {
        if (i > lead && (len - i) % 3 == 0) sb_putc(&b, ',');
        sb_putc(&b, raw[i]);
    }
    return sb_detach(&b);
}

/* the compaction methods: how omp's divider names them (COMPACTION_LABELS), and omc's in a text terminal */
static const struct {
    const char *method, *done, *term;
} METHODS[] = {{"remote", "Server compacted", "remote-compacted"}, {"snapcompact", "Snapcompacted", "snap-compacted"},
               {"handoff", "Handed off", "handed-off"},            {"soft", "Soft compacted", "soft-compacted"},
               {"spotlight", "Spotlit", "compacted"},              {"shake", "Shaken", "shaken"},
               {"smolscan", "Smolscanned", "compacted"},           {NULL, "Compacted", "compacted"}};

static size_t method_of(const char *m) {
    size_t i = 0;
    while (METHODS[i].method && !str_eq(METHODS[i].method, m)) i++;
    return i;
}

char *msg_compaction_name(const char *method) {
    size_t m = method_of(method);
    char *key = xasprintf("icon.compact.%s", METHODS[m].method ? METHODS[m].method : "generic");
    char *name = *tui_sym(key) ? xasprintf("%s %s", tui_sym(key), METHODS[m].done) : xstrdup(METHODS[m].done);
    free(key);
    return name;
}

/* compactionDetail: the token counts, a warning, then the summary */
static char *compaction_detail(const json_t *msg) {
    int64_t before = json_get_int(msg, "tokensBefore", 0), after = json_get_int(msg, "tokensAfter", -1);
    const char *summary = json_get_str(msg, "summary"), *warning = json_get_str(msg, "warning");
    char *b = msg_grouped(before), *a = msg_grouped(after);
    char *line = before > 0 ? (after >= 0 ? xasprintf("Compacted from %s to %s tokens", b, a) : xasprintf("Compacted from %s tokens", b))
                 : after >= 0 ? xasprintf("Compacted to %s tokens", a) : xstrdup("Compacted context");
    char *wn = warning ? xasprintf("\n\n%s **Warning:** %s", tui_sym("icon.warning"), warning) : xstrdup("");
    char *md = xasprintf("**%s**%s\n\n%s", line, wn, summary ? summary : "");
    free(wn), free(line), free(a), free(b);
    return md;
}

static tui_node_t *divider(msgview_t *v, const char *role, const char *label, bool warning, const char *detail) {
    bool expanded = mv_expanded(v);
    tui_node_t *section = msg_node(NULL, "section", NULL, role);
    tui_node_set_bool(section, "collapsible", true);
    tui_node_set_bool(section, "collapsed", !expanded);
    json_t *term = json_obj();
    json_set_str(term, "label", label);
    if (warning) json_set_bool(term, "warning", true);
    if (expanded) json_set_str(term, "detail", detail);
    tui_node_set(section, "term", term);
    tui_node_set_handlers(section, &(tui_handlers_t){.on_event = msg_on_fold, .ud = v});
    return section;
}

static tui_node_t *compaction(msgview_t *v) {
    const json_t *msg = v->msg;
    size_t m = method_of(json_get_str(msg, "method"));
    int64_t before = json_get_int(msg, "tokensBefore", 0), after = json_get_int(msg, "tokensAfter", -1);
    const char *warning = json_get_str(msg, "warning"), *summary = json_get_str(msg, "summary");
    bool amounts = after >= 0 && before > 0;
    char *b = fmt_number((double)before, -1), *a = fmt_number((double)after, -1), *detail = compaction_detail(msg);
    char *label = amounts ? xasprintf("%s %s%s%s\xe2\x86\x92%s", tui_sym("icon.camera"), METHODS[m].term, tui_sym("sep.dot"), b, a)
                          : xasprintf("%s %s", tui_sym("icon.camera"), METHODS[m].term);
    tui_node_t *section = divider(v, "omp.compaction", label, warning != NULL, detail);
    if (tui_native_rendering()) {
        char *name = msg_compaction_name(json_get_str(msg, "method"));
        json_t *head = msg_span(NULL, name, "muted");
        if (amounts) {
            char *from = xasprintf(" \xc2\xb7 %s", b), *to = xasprintf("%s tokens", a);
            msg_span(msg_span(msg_span(head, from, "muted mono"), " \xe2\x86\x92 ", "dim"), to, "muted mono");
            free(to), free(from);
        }
        if (warning) {
            char *mark = xasprintf(" %s", tui_sym("status.warning"));
            msg_span(head, mark, "warning");
            free(mark);
        }
        tui_node_set(section, "head", head);
        size_t frames = json_len(json_get_arr(msg, "images"));
        char *caption = frames ? xasprintf("Summary \xc2\xb7 %zu snapcompact frame%s attached", frames, frames == 1 ? "" : "s")
                               : xstrdup("Summary of the earlier conversation");
        tui_node_set_str(msg_spans(section, "caption", "omp.compaction.caption", msg_span(NULL, caption, "dim")), "key", "caption");
        if (warning) tui_node_set_key(msg_notice(section, "warning", NULL, msg_str(warning), NULL, 0), "warning");
        tui_node_set_str(msg_md(section, "summary", summary ? summary : ""), "key", "summary");
        free(caption), free(name);
    }
    free(label), free(detail), free(a), free(b);
    return section;
}

tui_node_t *msg_summary(msgview_t *v) {
    if (!str_eq(v->level, "branch")) return compaction(v);
    const char *summary = json_get_str(v->msg, "summary");
    char *label = xasprintf("%s branch", tui_sym("icon.branch")), *detail = xasprintf("**Branch summary**\n\n%s", summary ? summary : "");
    tui_node_t *section = divider(v, "omp.branch", label, false, detail);
    if (tui_native_rendering()) {
        tui_node_set(section, "head", msg_span(NULL, "Branch summarized", "muted"));
        msg_md(section, NULL, detail);
    }
    free(detail);
    free(label);
    return section;
}

/* ---------- the look ---------- */

static void paint_summary(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *label = json_sv(pt_term(n, "label")), *detail = json_sv(pt_term(n, "detail"));
    if (pt_term(n, "warning")) label = pt_fmt(cx, "%s %s", label, pt_fg(cx, TUI_TC_WARNING, tui_sym("icon.warning")));
    const char *hint = pt_fmt(cx, "%s %s", pt_keep(cx, msg_trim(tui_sym("sep.dot"))), msg_expand_key());
    int remaining = width - (tui_visible_width(label) + 1 + tui_visible_width(hint)) - 2, left = remaining / 2;
    pt_row(out, "");
    if (remaining < 4) {
        pt_row(out, pt_fg(cx, TUI_TC_MUTED, label));
    } else {
        const char *rule = tui_sym("tree.horizontal");
        pt_row(out, pt_fmt(cx, "%s %s %s %s", pt_fg(cx, TUI_TC_DIM, pt_repeat(cx, rule, left)), pt_fg(cx, TUI_TC_MUTED, label),
                           pt_fg(cx, TUI_TC_DIM, hint), pt_fg(cx, TUI_TC_DIM, pt_repeat(cx, rule, remaining - left))));
    }
    pt_row(out, "");
    if (!detail) return;
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.text_slot = TUI_TC_CUSTOM_MESSAGE_TEXT;
    mo.bg_slot = TUI_TC_CUSTOM_MESSAGE_BG;
    mo.padding_x = 1;
    const char *blank = pt_bg(cx, TUI_TC_CUSTOM_MESSAGE_BG, pt_spaces(cx, width));
    pt_row(out, blank);
    tui_md_render(detail, width, &mo, &out->rows);
    pt_row(out, blank);
}

void msg_summary_look(void) {
    tui_painter_define_role("section", "omp.compaction", false, paint_summary);
    tui_painter_define_role("section", "omp.branch", false, paint_summary);
}
