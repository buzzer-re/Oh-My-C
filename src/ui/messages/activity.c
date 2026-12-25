/* activity.c - background work the session reports into the transcript, hidden with tool activity (port of ui/transcript/
 * messages/async-cards.tsx and ui/fleet/thread.tsx FleetReceipt): a row per finished job, or the output running jobs were
 * asked to report under a head per source. In Tern each job other than a task leaves a receipt (its task card settled the
 * agent); omp's Show and Re-run buttons need its tray, which omc does not have yet. */
#include "ui/messages/messages.h"

#include "ui/tools/tc.h"

#include <ctype.h>

#define REPORT_LINES 10 /* PREVIEW_LIMITS.OUTPUT_EXPANDED */
#define REPORT_WIDTH 110 /* TRUNCATE_LENGTHS.LINE */

/* `term.rows`: colored parts joined by spaces; a body row stands two cells further in */
static json_t *add_row(json_t *rows, bool body) {
    json_t *row = json_obj(), *parts = json_arr();
    json_set(row, "parts", parts);
    if (body) json_set_bool(row, "body", true);
    json_push(rows, row);
    return parts;
}

static tui_node_t *status_block(void) {
    tui_node_t *activity = msg_node(NULL, "col", NULL, "omp.activity"), *block = msg_node(activity, "col", NULL, "omp.status-block");
    tui_node_set_str(activity, "chatPart", "note");
    return block;
}

static tui_node_t *status_done(tui_node_t *block, json_t *rows) {
    json_t *term = json_obj();
    json_set(term, "rows", rows);
    tui_node_set(block, "term", term);
    return tui_node_parent(block);
}

/* ---------- finished jobs ---------- */

/* the receipt's one line: what the job was for in the model's words, else its label */
static char *receipt_line(const json_t *job, const char *name) {
    const char *intent = json_get_str(job, "intent"), *label = json_get_str(job, "label");
    char *text = pt_sanitize(intent ? intent : label ? label : "");
    if (intent)
        for (char *p = strchr(text, ':'); p; p = strchr(p + 1, ':'))
            if (!p[1] || isspace((unsigned char)p[1])) {
                if (p > text) *p = 0;
                break;
            }
    sb_t b = SB_INIT;
    size_t chars = 0;
    bool gap = false;
    for (const char *p = text; *p && chars < 240;) {
        if (isspace((unsigned char)*p)) {
            gap = b.len > 0;
            p++;
            continue;
        }
        size_t k = pt_cluster(p, strlen(p));
        if (gap) sb_putc(&b, ' '), chars++;
        gap = false;
        if (++chars >= 240 && p[k]) sb_append(&b, PT_ELLIPSIS);
        else sb_appendn(&b, p, k);
        p += k;
    }
    free(text);
    if (!strcmp(sb_cstr(&b), name)) sb_clear(&b);
    return sb_detach(&b);
}

static void receipt(tui_node_t *block, const json_t *job) {
    const char *name = json_get_str(job, "jobId") ? json_get_str(job, "jobId") : "unknown", *how = json_get_str(job, "status");
    bool failed = str_eq(how, "failed"), stopped = str_eq(how, "cancelled");
    const char *status = failed ? "failed" : stopped ? "stopped" : "done";
    const char *glyph = failed ? "\xe2\x96\xb2" : stopped ? "\xe2\x96\xa0" : "\xe2\x9c\x93", *verb = failed ? "failed" : stopped ? "stopped" : "finished";
    strvec_t meta = {0};
    double ms = json_get_num(job, "durationMs", 0);
    int64_t exit_code = json_get_int(job, "exitCode", 0);
    if (ms > 0) strvec_push_own(&meta, fmt_duration(ms));
    if (exit_code) strvec_push_own(&meta, xasprintf("exit %lld", (long long)exit_code));
    char *facts = strvec_join(&meta, " \xc2\xb7 "), *line = receipt_line(job, name);
    char *aria = xasprintf("%s %s %s%s%s%s%s", glyph, name, verb, *facts ? " \xc2\xb7 " : "", facts, *line ? ", " : "", line);
    tui_node_t *col = msg_node(block, "col", NULL, "omp.fleet.receipt");
    tui_node_set_str(col, "ref", name);
    tui_node_set_str(col, "status", status);
    tui_node_set_str(col, "gap", "xs");
    tui_node_set(col, "aria", msg_str(aria));
    tui_node_t *head = msg_node(col, "row", "head", "omp.fleet.receipt.head");
    tui_node_set_str(head, "gap", "xs");
    tui_node_set_str(head, "align", "baseline");
    tui_node_set_str(msg_text(head, "glyph", "omp.fleet.receipt.glyph", glyph), "wrap", "none");
    tui_node_set_str(msg_text(head, "name", "omp.fleet.receipt.name", name), "wrap", "none");
    tui_node_set_str(msg_text(head, "verb", "omp.fleet.receipt.verb", verb), "wrap", "none");
    if (*facts) tui_node_set_str(msg_spans(head, "meta", "omp.fleet.receipt.meta", msg_span(NULL, facts, "dim")), "wrap", "none");
    if (*line) tui_node_set_str(msg_text(col, "line", "omp.fleet.receipt.line", line), "wrap", "none");
    free(aria), free(line), free(facts);
    strvec_free(&meta);
}

tui_node_t *msg_job_results(msgview_t *v) {
    const json_t *jobs = json_get_arr(v->msg, "jobs"), *j;
    json_t *rows = json_arr();
    bool any = false;
    json_arr_foreach(jobs, i, j) {
        const char *status = json_get_str(j, "status"), *type = json_get_str(j, "type"), *id = json_get_str(j, "jobId");
        bool failed = str_eq(status, "failed"), cancelled = str_eq(status, "cancelled");
        char *head = xasprintf("%s Background job %s", tui_sym(failed ? "status.error" : cancelled ? "status.warning" : "status.success"),
                               failed ? "failed" : cancelled ? "cancelled" : "completed");
        char *kind = xasprintf("[%s]", type ? type : "job");
        json_t *parts = add_row(rows, false);
        msg_span(parts, head, failed ? "error" : cancelled ? "warning" : "success");
        msg_span(parts, kind, "dim");
        msg_span(parts, id ? id : "unknown", "accent");
        if (json_get(j, "durationMs")) {
            char *took = fmt_duration(json_get_int(j, "durationMs", 0)), *t = xasprintf("(%s)", took);
            msg_span(parts, t, "dim");
            free(t);
            free(took);
        }
        free(kind);
        free(head);
        any |= !str_eq(type, "task");
    }
    tui_node_t *block = status_block();
    bool native = tui_native_rendering();
    json_arr_foreach(jobs, i, j)
        if (native && !str_eq(json_get_str(j, "type"), "task")) receipt(block, j);
    tui_node_t *activity = status_done(block, rows);
    if (native && !any) tui_node_set_bool(activity, "hidden", true);
    return activity;
}

/* ---------- reported output ---------- */

static tui_node_t *mono(const char *text) {
    tui_node_t *n = msg_spans(NULL, NULL, NULL, msg_span(NULL, text, "mono"));
    tui_node_set_str(n, "wrap", "word");
    return n;
}

tui_node_t *msg_job_reports(msgview_t *v) {
    const json_t *r;
    json_t *rows = json_arr();
    tui_node_t *block = status_block();
    bool native = tui_native_rendering();
    json_arr_foreach(json_get_arr(v->msg, "reports"), i, r) {
        const json_t *lines = json_get_arr(r, "lines");
        size_t nl = json_len(lines), total = nl + (size_t)json_get_int(r, "omitted", 0), shown = MIN(nl, (size_t)REPORT_LINES);
        const char *label = str_eq(json_get_str(r, "type"), "service") ? "Supervised process output" : "Background job output";
        const char *id = json_get_str(r, "id") ? json_get_str(r, "id") : "";
        char *head = xasprintf("%s %s", tui_sym("status.info"), label), *count = tc_format_count("line", (int64_t)total), *tally = xasprintf("(%s)", count);
        json_t *parts = add_row(rows, false);
        msg_span(parts, head, "accent");
        msg_span(parts, id, "accent");
        msg_span(parts, tally, "dim");
        tui_node_t *body[REPORT_LINES];
        for (size_t k = 0; k < shown; k++) {
            char *line = tc_replace_tabs(json_sv(json_at(lines, k)) ? json_sv(json_at(lines, k)) : "");
            char *cut = tui_truncate_to_width(line, REPORT_WIDTH, NULL);
            msg_span(add_row(rows, true), cut, "dim");
            if (native) body[k] = mono(line);
            free(cut);
            free(line);
        }
        if (native) {
            json_t *message = msg_span(msg_span(NULL, label, NULL), " \xc2\xb7 ", "dim");
            msg_span(msg_span(msg_span(message, id, "dim"), " \xc2\xb7 ", "dim"), count, "dim");
            msg_notice(block, "info", NULL, message, body, shown);
        }
        if (total > shown) {
            char *more = xasprintf(PT_ELLIPSIS " %zu more", total - shown);
            msg_span(add_row(rows, true), more, "dim");
            if (native) msg_notice(block, "info", NULL, msg_span(NULL, more, "mono"), NULL, 0);
            free(more);
        }
        if (json_get_bool(r, "stopped", false)) {
            static const char *const STOPPED = "Matched too often: notify is off for it";
            msg_span(add_row(rows, true), STOPPED, "warning");
            if (native) msg_notice(block, "warning", NULL, msg_span(NULL, STOPPED, NULL), NULL, 0);
        }
        free(tally), free(count), free(head);
    }
    return status_done(block, rows);
}

/* ---------- the look ---------- */

static void paint_status_block(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *row, *part;
    json_arr_foreach(pt_term(n, "rows"), i, row) {
        const char *line = json_get_bool(row, "body", false) ? "  " : "";
        json_arr_foreach(json_get(row, "parts"), k, part)
            line = pt_fmt(cx, "%s%s%s", line, k ? " " : "",
                          pt_fg(cx, (tui_tc_t)tui_theme_slot_from_name(json_get_str(part, "s")), json_get_str(part, "t")));
        msg_text_rows(&out->rows, line, tui_paint_width(cx));
    }
}

void msg_activity_look(void) { tui_painter_define_role("col", "omp.status-block", false, paint_status_block); }
