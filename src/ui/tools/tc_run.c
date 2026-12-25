/* tc_run.c - see tc_run.h */
#include "ui/tools/tc_run.h"

#include "tools/outsink.h"
#include "ui/tools/tc_view.h"

#define INPUT_PREVIEW_LINES 6 /* drawn lines of an input before its "N more lines" button */

static const struct {
    const char *word, *tone;
} STATES[] = {
    [TC_RUN_RUNNING] = {"Running", "pending"},     [TC_RUN_BACKGROUND] = {"In background", "pending"},
    [TC_RUN_DONE] = {"Done", "success"},           [TC_RUN_FAILED] = {"Failed", "error"},
    [TC_RUN_CANCELLED] = {"Cancelled", "muted"},   [TC_RUN_TIMED_OUT] = {"Timed out", "warning"},
};

tui_node_t *tc_run_box(const char *key, tc_run_state_t state) {
    tui_node_t *n = tui_node_new("col");
    tui_node_set_key(n, key);
    tui_node_set_str(n, "role", "omp.run");
    tui_node_set_str(n, "gap", "none");
    if (state == TC_RUN_FAILED || state == TC_RUN_TIMED_OUT) tui_node_set_str(n, "tone", STATES[state].tone);
    return n;
}

tui_node_t *tc_run_input(const char *source, const char *role, const char *lang, bool wrap) {
    char *text = tc_trim_end(source);
    tui_node_t *n = tc_text_node("code", text);
    tc_text_source(n, source);
    free(text);
    tui_node_set_key(n, "input");
    tui_node_set_str(n, "role", role);
    tui_node_set_str(n, "lang", lang);
    tui_node_set_bool(n, "wrap", wrap);
    tui_node_set(n, "preview", tc_preview_lines(INPUT_PREVIEW_LINES));
    return n;
}

tui_node_t *tc_run_output(const char *output, const char *role, int preview, const char *key) {
    tui_node_t *n = tc_text_node("ansi", output);
    tui_node_set_key(n, key);
    tui_node_set_str(n, "role", role);
    tui_node_set_bool(n, "follow", true);
    tui_node_set(n, "preview", tc_preview_lines(preview));
    return n;
}

static void add_keyed(tui_node_t *row, tui_node_t *n, const char *key, const char *role) {
    tui_node_set_key(n, key);
    tui_node_set_str(n, "role", role);
    tui_node_add(row, n);
}

static void add_notice(json_t *spans, char *notice) {
    if (notice) {
        if (json_len(spans)) json_push(spans, tc_span(" \xc2\xb7 ", "muted"));
        json_push(spans, tc_span(notice, "warning"));
    }
    free(notice);
}

/* outputNotices: the truncation and the artifact error, each a span of its own */
static void add_notices(json_t *spans, const json_t *meta) {
    static const char *const FACTS[] = {"truncation", "artifactError"};
    for (size_t i = 0; i < ARRAY_LEN(FACTS); i++) {
        const json_t *fact = json_get(meta, FACTS[i]), *source = json_get(meta, "source");
        if (!fact) continue;
        json_t *one = json_obj();
        json_set(one, FACTS[i], json_clone(fact));
        if (source) json_set(one, "source", json_clone(source));
        add_notice(spans, out_format_warning(one));
        json_free(one);
    }
}

tui_node_t *tc_run_foot(tc_run_foot_t *f) {
    tui_node_t *row = tui_node_new("row");
    tui_node_set_key(row, "foot");
    tui_node_set_str(row, "role", "omp.run.foot");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    json_t *word = json_arr();
    if (f->state == TC_RUN_FAILED && f->exit_code) {
        char *t = xasprintf("exit %lld", (long long)f->exit_code);
        json_push(word, tc_span(t, NULL));
        free(t);
    } else {
        json_push(word, tc_span(STATES[f->state].word, NULL));
    }
    tui_node_t *state = tc_spans_node(word, NULL);
    tui_node_set_str(state, "tone", STATES[f->state].tone);
    add_keyed(row, state, "state", "omp.run.state");
    if (f->elapsed_ms >= 0) {
        tui_node_t *time = tui_node_new("elapsed");
        tui_node_set_int(time, "age", f->elapsed_ms);
        if (f->state != TC_RUN_RUNNING && f->state != TC_RUN_BACKGROUND) tui_node_set_int(time, "stopped", f->elapsed_ms);
        tui_node_set_str(time, "format", "short");
        add_keyed(row, time, "time", "omp.run.time");
    }
    json_t *spans = json_arr();
    if (f->facts.n) {
        char *facts = strvec_join(&f->facts, " \xc2\xb7 ");
        json_push(spans, tc_span(facts, "muted"));
        free(facts);
    }
    strvec_free(&f->facts);
    add_notices(spans, f->meta);
    if (json_len(spans)) add_keyed(row, tc_spans_node(spans, "word"), "facts", "omp.run.facts");
    else json_free(spans);
    return row;
}
