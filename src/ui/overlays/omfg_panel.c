/* omfg_panel.c - see omfg.h */
#include "ui/overlays/omfg.h"

#include "coding/btw.h"

/* sanitizeDisplayText().trim() */
static char *shown(const char *text) {
    char *clean = btw_sanitize_display(text), *t = str_trim(clean);
    free(clean);
    return t;
}

static char *waiting(void) { return xasprintf("%s Waiting for candidate rule\xe2\x80\xa6", tui_sym("status.pending")); }

/* how it ended: the glyph and what it says */
static char *ending(omfg_end_t end) {
    return end == OMFG_FAILED ? xasprintf("%s Error", tui_sym("status.error")) : xasprintf("%s Not saved", tui_sym("status.warning"));
}

tui_node_t *omfg_panel(const omfg_view_t *v) {
    const char *key = dock_key("app.interrupt", "escape"), *tone = v->end == OMFG_FAILED ? "error" : v->end ? "warning" : NULL;
    tui_node_t *root = msg_node(NULL, "col", NULL, "omp.overlay.omfg"), *head = msg_node(root, "row", NULL, "omp.sheet.head"), *n;
    tui_node_set_str(root, "gap", "sm");
    if (tone) tui_node_set_str(root, "tone", tone);
    tui_node_set_str(head, "align", "center");
    tui_node_set_str(head, "gap", "sm");
    if (!v->end) msg_node(head, "spinner", NULL, NULL);
    char *clean = btw_sanitize_display(v->complaint), *complaint = xasprintf(" %s", clean);
    n = msg_spans(head, NULL, NULL, msg_span(msg_span(NULL, "/omfg", "accent"), complaint, NULL));
    tui_node_set_int(n, "lines", 1);
    tui_node_set_str(n, "truncate", "end");
    free(complaint), free(clean);

    char *message = btw_sanitize_display(v->message), *text = shown(v->end == OMFG_FAILED ? v->error : v->candidate);
    tui_node_set_str(msg_spans(root, NULL, NULL, msg_span(NULL, message, "muted")), "wrap", "word");
    if (v->end == OMFG_FAILED) {
        tui_node_set_str(msg_spans(root, NULL, NULL, msg_span(NULL, text, "error")), "wrap", "word");
    } else if (*text) {
        n = msg_md(root, NULL, text);
        tui_node_set_bool(n, "stream", v->drafting && !v->end);
    } else {
        char *w = waiting();
        msg_spans(root, NULL, NULL, msg_span(NULL, w, "dim"));
        free(w);
    }
    free(text), free(message);

    if (!v->end) {
        ov_hint(ov_hints(root, NULL), key, "cancel /omfg");
        return root;
    }
    char *end = ending(v->end);
    n = msg_node(root, "row", NULL, NULL);
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "md");
    tui_node_set_bool(n, "wrap", true);
    msg_spans(n, NULL, NULL, msg_span(NULL, end, tone));
    ov_hint(ov_hints(n, NULL), key, "dismiss");
    free(end);
    return root;
}

/* ---------- the boxed sheet of a text terminal (styles/panels/btw.ts paintSheet) ---------- */

void omfg_rows_free(omfg_rows_t *c) {
    free(c->text);
    strvec_free(&c->rows);
    *c = (omfg_rows_t){0};
}

static void push_colored(strvec_t *out, tui_tc_t color, const char *text, int width) {
    char *s = tui_fgs(NULL, color, text);
    ui_push_text(out, s, width);
    free(s);
}

void omfg_panel_rows(const omfg_view_t *v, omfg_rows_t *cache, int width, strvec_t *out) {
    if (width < 4) return;
    int inner = MAX(1, width - 4);
    strvec_t body = {0};
    char *message = btw_sanitize_display(v->message), *text = shown(v->end == OMFG_FAILED ? v->error : v->candidate);
    strvec_push(&body, "");
    push_colored(&body, TUI_TC_MUTED, message, inner);
    strvec_push(&body, "");
    if (v->end == OMFG_FAILED) {
        push_colored(&body, TUI_TC_ERROR, text, inner);
    } else if (*text) {
        if (!str_eq(cache->text, text) || cache->width != inner) {
            tui_md_opts_t o;
            tui_md_opts_default(&o);
            omfg_rows_free(cache);
            cache->text = xstrdup(text);
            cache->width = inner;
            tui_md_render(text, inner, &o, &cache->rows);
        }
        for (size_t i = 0; i < cache->rows.n; i++) strvec_push(&body, cache->rows.v[i]);
    } else {
        char *w = waiting();
        push_colored(&body, TUI_TC_DIM, w, inner);
        free(w);
    }
    strvec_push(&body, "");
    char *key = tui_key_hint(dock_key("app.interrupt", "escape")), *end = v->end ? ending(v->end) : NULL;
    char *foot = end ? xasprintf("%s \xc2\xb7 %s dismiss", end, key) : xasprintf("%s cancel /omfg", key);
    push_colored(&body, v->end == OMFG_FAILED ? TUI_TC_ERROR : v->end ? TUI_TC_WARNING : TUI_TC_MUTED, foot, inner);
    free(foot), free(end), free(key), free(text), free(message);

    char *complaint = shown(v->complaint), *line = dock_status_text(complaint), *title = xasprintf("/omfg %s", line);
    strvec_push_own(out, ui_box_top(width, title));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    strvec_push_own(out, ui_box_bottom(width));
    free(title), free(line), free(complaint);
    strvec_free(&body);
}
