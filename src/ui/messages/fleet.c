/* fleet.c - rows of the fleet in the transcript (port of omp ui/fleet/thread.tsx and of #receipt in modes/fleet-threads.ts): the receipt
 * a finished background agent or job leaves, and a draft sent to an addressed agent. Their buttons send the tray's acts. */
#include "ui/messages/messages.h"

#include "coding/agents.h"
#include "config/usage.h"
#include "tools/jobs.h"
#include "ui/cardtext.h"
#include "ui/dock/dock.h"

#define LINE_MAX_CHARS 240 /* RECEIPT_LINE_MAX */

char *msg_receipt_line(const char *text) {
    char *line = card_flat(text, INT32_MAX);
    if (utf8_strlen(line) <= LINE_MAX_CHARS) return line;
    size_t at = 0, n = strlen(line);
    for (int i = 0; i < LINE_MAX_CHARS - 1; i++) {
        uint32_t cp;
        at += (size_t)utf8_decode(line + at, n - at, &cp);
    }
    line[at] = 0;
    char *cut = xasprintf("%s" PT_ELLIPSIS, line);
    free(line);
    return cut;
}

static const char *verb(const char *status) { return str_eq(status, "failed") ? "failed" : str_eq(status, "stopped") ? "stopped" : "finished"; }

/* `+184 −41 · 12m · exit 1 · $0.58`; owned */
static char *receipt_meta(const json_t *d) {
    strvec_t parts = {0};
    int64_t added = json_get_int(d, "added", 0), removed = json_get_int(d, "removed", 0), code = json_get_int(d, "exitCode", 0);
    double took = json_get_num(d, "durationMs", 0), cost = json_get_num(d, "cost", 0);
    if (added || removed) strvec_push_own(&parts, xasprintf("+%lld \xe2\x88\x92%lld", (long long)added, (long long)removed));
    if (took > 0) strvec_push_own(&parts, fmt_duration(took));
    if (code) strvec_push_own(&parts, xasprintf("exit %lld", (long long)code));
    if (cost > 0) strvec_push_own(&parts, usage_fmt_cost(cost));
    char *meta = strvec_join(&parts, " \xc2\xb7 ");
    strvec_free(&parts);
    return meta;
}

/* receiptText: what a copy reads; `sep` between the head and the line */
static char *receipt_text(const json_t *d, const char *sep) {
    const char *status = json_get_str(d, "status"), *line = json_get_str(d, "summary") ? json_get_str(d, "summary") : "";
    char *meta = receipt_meta(d);
    char *t = xasprintf("%s %s %s%s%s%s%s", dock_tray_glyph(status), json_get_str(d, "name"), verb(status), *meta ? " \xc2\xb7 " : "", meta, *line ? sep : "", line);
    free(meta);
    return t;
}

static void button(tui_node_t *acts, const char *key, const char *text, const char *act, const char *ref, const char *variant) {
    tui_node_t *b = msg_node(acts, "button", key, NULL);
    char *click = xasprintf("%s=%s", act, ref);
    tui_node_set_str(b, "text", text);
    tui_node_set_str(b, "size", "sm");
    if (variant) tui_node_set_str(b, "variant", variant);
    msg_click(b, click);
    free(click);
}

void msg_fleet_receipt(tui_node_t *parent, const json_t *d) {
    const char *name = json_get_str(d, "name"), *status = json_get_str(d, "status"), *ref = json_get_str(d, "ref"), *line = json_get_str(d, "summary");
    bool job = str_eq(json_get_str(d, "kind"), "job");
    char *meta = receipt_meta(d), *aria = receipt_text(d, ", ");
    tui_node_t *col = msg_node(parent, "col", NULL, "omp.fleet.receipt");
    tui_node_set_str(col, "ref", ref);
    tui_node_set_str(col, "status", status);
    tui_node_set_str(col, "gap", "xs");
    tui_node_set(col, "aria", msg_str(aria));
    tui_node_set_handlers(col, &(tui_handlers_t){.on_event = dock_tray_event, .ud = g_ui});
    tui_node_t *head = msg_node(col, "row", "head", "omp.fleet.receipt.head");
    tui_node_set_str(head, "gap", "xs");
    tui_node_set_str(head, "align", "baseline");
    tui_node_set_str(msg_text(head, "glyph", "omp.fleet.receipt.glyph", dock_tray_glyph(status)), "wrap", "none");
    tui_node_set_str(msg_text(head, "name", "omp.fleet.receipt.name", name), "wrap", "none");
    tui_node_set_str(msg_text(head, "verb", "omp.fleet.receipt.verb", verb(status)), "wrap", "none");
    if (*meta) tui_node_set_str(msg_spans(head, "meta", "omp.fleet.receipt.meta", msg_span(NULL, meta, "dim")), "wrap", "none");
    if (line && *line) tui_node_set_str(msg_text(col, "line", "omp.fleet.receipt.line", line), "wrap", "none");
    tui_node_t *acts = msg_node(col, "row", "omp.fleet.receipt.acts", "omp.fleet.receipt.acts");
    tui_node_set_str(acts, "gap", "xs");
    tui_node_set_str(acts, "align", "center");
    button(acts, "show", "Show", job ? "tray.thread" : "tray.open", ref, NULL);
    if (str_eq(status, "failed")) button(acts, "retry", job ? "Re-run" : "Retry", "tray.retry", ref, "primary");
    free(aria);
    free(meta);
}

/* a recorded fleet row, NULL when `v` is another message */
tui_node_t *msg_fleet_row(msgview_t *v) {
    const char *type = json_get_str(v->msg, "customType"), *ref = json_get_str(json_get_obj(v->msg, "details"), "ref");
    const json_t *d = json_get_obj(v->msg, "details");
    bool receipt = str_eq(type, "fleet-receipt"), sent = str_eq(type, "fleet-sent");
    if (!ref || (!receipt && !sent) || (receipt && !str_eq(json_get_str(d, "kind"), "agent"))) return NULL;
    if (receipt) {
        tui_node_t *box = msg_node(NULL, "col", NULL, NULL);
        msg_fleet_receipt(box, d);
        tui_node_t *n = tui_node_ref(tui_node_at(box, 0));
        tui_node_remove(box, n);
        tui_node_unref(box);
        return n;
    }
    char *to = xasprintf("You \xe2\x86\x92 %s:", ref);
    tui_node_t *row = msg_node(NULL, "row", NULL, "omp.fleet.sent");
    tui_node_set_str(row, "ref", ref);
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "baseline");
    tui_node_set_str(msg_spans(row, "to", "omp.fleet.sent.to", msg_span(NULL, to, "dim")), "wrap", "none");
    tui_node_t *text = msg_text(row, "text", NULL, json_get_str(d, "text"));
    tui_node_set_str(text, "wrap", "word");
    tui_node_set_int(text, "grow", 1);
    tui_node_set_int(text, "shrink", 1);
    free(to);
    return row;
}

/* ---------- recording ---------- */

/* #recordFleetRow: drawn at the end of the main transcript while it is shown, and kept in the session: display only, never in context */
static void record(ui_t *u, const char *type, char *content, json_t *details) {
    json_t *e = json_obj();
    json_set_str(e, "type", "custom_message");
    json_set_str(e, "customType", type);
    json_set(e, "content", json_str_own(content));
    json_set_bool(e, "display", true);
    json_set(e, "details", details);
    json_set_str(e, "attribution", "agent");
    json_set_bool(e, "excludeFromContext", true);
    if (!u->view) {
        msgview_t *v = mv_new(MV_CUSTOM);
        v->msg = json_clone(e);
        json_set_str(v->msg, "role", "custom");
        add_view(u, v);
    }
    if (u->app->session) session_append_entry(u->app->session, e);
    else json_free(e);
}

/* what is inside the first of `tags` that holds text in a task result's envelope (task-summary.md); owned, NULL: nothing */
static char *envelope(const char *text, const char *const *tags, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char open[24], close[24];
        snprintf(open, sizeof open, "<%s", tags[i]);
        snprintf(close, sizeof close, "</%s>", tags[i]);
        const char *a = strstr(text, open), *from = a ? strchr(a, '>') : NULL, *to = from ? strstr(from, close) : NULL;
        if (!to) continue;
        char *body = xstrndup(from + 1, (size_t)(to - from - 1)), *t = str_trim(body);
        bool any = *t != 0;
        free(t);
        if (any) return body;
        free(body);
    }
    return NULL;
}

static char *report(const char *text) { return text ? card_report_line(text) : xstrdup(""); }

/* the first of the candidates that says something; takes them */
static char *first_of(char **lines, size_t n) {
    char *found = NULL;
    for (size_t i = 0; i < n; i++) {
        if (!found && lines[i] && *lines[i]) found = lines[i];
        else free(lines[i]);
    }
    return found ? found : xstrdup("");
}

void ui_fleet_receipt(ui_t *u, const json_t *a) {
    static const char *const REPORT[] = {"output", "preview"}, *const ERROR_TAG[] = {"error"};
    const char *id = json_get_str(a, "id"), *run = json_get_str(a, "run"), *job = json_get_str(a, "job");
    const char *status = str_eq(run, "failed") || (str_eq(job, "failed") && !str_eq(run, "aborted")) ? "failed"
                         : str_eq(run, "aborted") || str_eq(job, "cancelled") ? "stopped" : "done";
    json_t *full = jobs_get(u->app->env->jobs, json_get_str(a, "jobId")), *d = json_obj();
    bool cancelled = str_eq(job, "cancelled"); /* it delivers nothing, and may not have unwound yet */
    const char *text = !cancelled && json_get_str(full, "result") ? json_get_str(full, "result") : "";
    char *said = envelope(text, REPORT, 2), *line;
    if (!strcmp(status, "failed")) {
        char *why = envelope(text, ERROR_TAG, 1), *lines[] = {report(why), report(said), report(text)};
        line = first_of(lines, ARRAY_LEN(lines));
        free(why);
    } else {
        char *lines[] = {report(said), card_plain_lines(json_get_arr(a, "said")), report(text)};
        line = first_of(lines, ARRAY_LEN(lines));
    }
    json_set_str(d, "ref", id);
    json_set_str(d, "kind", "agent");
    json_set_str(d, "name", id);
    json_set_str(d, "status", status);
    if (json_get(a, "added") || json_get(a, "removed")) {
        json_set_int(d, "added", json_get_int(a, "added", 0));
        json_set_int(d, "removed", json_get_int(a, "removed", 0));
    }
    if (!cancelled && json_get(full, "durationMs")) json_set_int(d, "durationMs", json_get_int(full, "durationMs", 0));
    if (json_get_num(a, "cost", 0) > 0) json_set_num(d, "cost", json_get_num(a, "cost", 0));
    json_set(d, "summary", json_str_own(msg_receipt_line(line)));
    record(u, "fleet-receipt", receipt_text(d, "\n"), d);
    free(line);
    free(said);
    json_free(full);
}

void ui_fleet_sent(ui_t *u, const char *id, const char *text) {
    json_t *d = json_obj();
    json_set_str(d, "ref", id);
    json_set_str(d, "text", text);
    record(u, "fleet-sent", xasprintf("You \xe2\x86\x92 %s: %s", id, text), d);
}
