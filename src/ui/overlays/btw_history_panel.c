/* btw_history_panel.c - the `/btw` history as a sheet of a Tern terminal (port of omp coding-agent/src/ui/overlays/panels/
 * btw-history-panel.tsx): the side questions, newest first, beside the selected one's thread, the follow-up's field under it, and a
 * footer with what the answer allows. With one question the reader stands alone. State, keys and the terminal's page are in ui/btw.c. */
#include "ui/overlays/btw.h"

#include <time.h>

static const char *const MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/* TIME_FORMAT, DATE_FORMAT and the days of listStamp */
enum { AT_TIME = 1, AT_DAY = 2, AT_YEAR = 4 };
static void stamp(int64_t ms, int parts, char *buf, size_t n) {
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    size_t at = 0;
    if (parts & AT_DAY) at += (size_t)snprintf(buf, n, "%s %d", MONTHS[tm.tm_mon % 12], tm.tm_mday);
    if (parts & AT_YEAR) at += (size_t)snprintf(buf + at, n - at, ", %d", tm.tm_year + 1900);
    if (parts & AT_TIME) snprintf(buf + at, n - at, "%s%02d:%02d", at ? ", " : "", tm.tm_hour, tm.tm_min);
}

/* the smallest unit two times share: AT_DAY the same day, AT_YEAR the same year, 0 neither */
static int same(int64_t a, int64_t b) {
    time_t x = (time_t)(a / 1000), y = (time_t)(b / 1000);
    struct tm p, q;
    localtime_r(&x, &p);
    localtime_r(&y, &q);
    return p.tm_year != q.tm_year ? 0 : p.tm_yday == q.tm_yday ? AT_DAY : AT_YEAR;
}

/* btwStatusSpans: a status worth naming; `spans` as it was for an answered question */
static json_t *status_spans(json_t *spans, const char *status) {
    if (str_eq(status, "running")) {
        spans = msg_span(spans, "\xe2\x97\x8f", "accent");
        json_set_str(json_at(spans, json_len(spans) - 1), "fx", "pulse");
        return msg_span(spans, " Answering", "accent");
    }
    if (str_eq(status, "cancelled")) return msg_span(spans, "Cancelled", "warning");
    if (str_eq(status, "error")) return msg_span(spans, "Failed", "error");
    return str_eq(status, "interrupted") ? msg_span(spans, "Interrupted", "warning") : spans;
}

static void history_list(tui_node_t *body, const btw_history_view_t *v) {
    tui_node_t *col = msg_node(body, "col", "history", "omp.btw.history"), *list = msg_node(col, "list", "records", v->list_focus ? "omp.btw.list" : "omp.btw.list.idle");
    const json_t *rec;
    tui_node_set_int(col, "shrink", 0);
    tui_node_set_str(list, "selected", json_get_str(v->topic.record, "id"));
    json_arr_foreach(v->records, i, rec) {
        int64_t at = json_get_int(rec, "createdAt", 0);
        int near = same(at, v->now);
        size_t more = btw_turn_count(rec) - 1;
        char when[48], *question = json_get_str(rec, "title") ? xstrdup(json_get_str(rec, "title")) : btw_question_text(rec), *line = dock_status_text(question);
        stamp(at, near == AT_DAY ? AT_TIME : near ? AT_DAY : AT_DAY | AT_YEAR, when, sizeof when);
        json_t *detail = msg_span(NULL, when, "mono");
        if (more) {
            char *t = xasprintf(" \xc2\xb7 %zu follow-up%s", more, more == 1 ? "" : "s");
            detail = msg_span(detail, t, NULL);
            free(t);
        }
        tui_node_t *item = msg_node(list, "item", json_get_str(rec, "id"), NULL);
        tui_node_set(item, "label", btw_topic_spans(line, NULL));
        tui_node_set(item, "detail", detail);
        tui_node_set(item, "value", status_spans(NULL, btw_latest_status(rec)));
        free(question), free(line);
    }
}

static void turn_col(tui_node_t *thread, const btw_history_view_t *v, const json_t *turn, size_t i, bool latest) {
    const json_t *rec = v->topic.record;
    const char *title = i ? NULL : json_get_str(rec, "title"), *status = json_get_str(turn, "status"), *answer = json_get_str(turn, "answer"), *error = json_get_str(turn, "error");
    bool running = str_eq(status, "running"), blank = !answer || !answer[strspn(answer, " \t\r\n")];
    char key[32], when[48], *question = title ? xstrdup(title) : btw_question_text(turn), *clean = btw_sanitize_display(question);
    snprintf(key, sizeof key, "turn-%zu", i);
    tui_node_t *t = msg_node(thread, "col", key, "omp.btw.turn"), *n;
    tui_node_set_str(msg_md(t, NULL, clean), "role", i ? "omp.btw.followup" : "omp.btw.question");
    free(question), free(clean);
    btw_images(t, turn);
    /* a follow-up asked on the topic's day needs only its time */
    int64_t at = json_get_int(turn, "createdAt", 0);
    stamp(at, i && same(at, json_get_int(rec, "createdAt", 0)) == AT_DAY ? AT_TIME : AT_TIME | AT_DAY | AT_YEAR, when, sizeof when);
    json_t *meta = msg_span(i ? msg_span(NULL, "Follow-up \xc2\xb7 ", NULL) : NULL, when, NULL);
    if (!str_eq(status, "complete")) meta = status_spans(msg_span(meta, "  \xc2\xb7  ", NULL), status);
    n = msg_spans(t, NULL, "omp.btw.meta", meta);
    tui_node_set_str(n, "truncate", "end");
    tui_node_set_int(n, "lines", 1);
    if (!blank || !error) { /* a failed turn with no text says only why it failed */
        bool send = latest && v->topic.can_inject;
        n = msg_node(t, "col", "answer", "omp.btw.answer");
        if (blank) msg_spans(n, NULL, "omp.btw.pending", msg_span(NULL, running ? "Thinking\xe2\x80\xa6" : "No answer text.", "dim"));
        else btw_answer(n, NULL, turn, v->topic.inject_state(v->topic.ud, rec, i), send ? "inject" : NULL, v->topic.inject_key);
    }
    if (error) {
        char *why = btw_error_line(error);
        tui_node_set_str(msg_spans(t, NULL, "omp.btw.error", msg_span(NULL, why, "error")), "wrap", "word");
        free(why);
    }
    if (str_eq(status, "interrupted")) msg_spans(t, NULL, "omp.btw.note", msg_span(NULL, "Not resumed in this view.", "muted"));
}

static void button(tui_node_t *actions, const char *act, const char *label, const char *key, bool accent) {
    char *title = key ? dock_tooltip(label, key) : NULL;
    ov_button(actions, act, label, &(ov_button_t){.title = title, .keycap = key, .tone = accent ? "accent" : NULL});
    free(title);
}

static void footer(tui_node_t *root, const btw_history_view_t *v) {
    tui_node_t *row = msg_node(root, "row", "actions", "omp.actions");
    const char *cancel = dock_key("tui.select.cancel", "escape");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    if (v->draft) {
        tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
        button(row, "discard", "Cancel", cancel, false);
        button(row, "send", v->pending ? "Sending\xe2\x80\xa6" : "Send", dock_key("tui.input.submit", "enter"), true);
        return;
    }
    if (v->running) button(row, "stop", "Stop answer", "x", false);
    if (v->topic.can_inject) button(row, "inject", "Send as steer", dock_key("app.btw.inject", NULL), false);
    if (v->can_branch) button(row, "branch", "Branch to chat", "b", false);
    if (v->can_copy) button(row, "copy-answer", v->copied ? "Copy again" : "Copy answer", "c", false);
    if (v->can_copy && v->copied) msg_spans(row, NULL, "omp.btw.copied", msg_span(NULL, "\xe2\x9c\x93 Copied", "success"));
    tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
    button(row, "close", "Close", cancel, false);
    if (v->can_follow_up) button(row, "follow-up", "Follow up", "f", true);
}

tui_node_t *btw_history_sheet(const btw_history_view_t *v) {
    const json_t *rec = v->topic.record, *turns[512];
    tui_node_t *sheet = ov_sheet("omp.overlay.btwHistory", NULL), *root = msg_node(sheet, "col", NULL, NULL), *n;
    tui_node_set_str(sheet, "head", "BTW history");
    tui_node_set_str(sheet, "size", rec ? "lg" : "md");
    tui_node_set_str(root, "gap", "none");
    if (rec) {
        tui_node_t *body = msg_node(root, "row", "body", "omp.btw.body");
        if (json_len(v->records) > 1) history_list(body, v);
        tui_node_t *reader = msg_node(body, "col", "details", "omp.btw.reader"), *thread = msg_node(reader, "col", "thread", "omp.btw.thread");
        json_t *min = json_obj();
        json_set_int(min, "w", 0);
        tui_node_set_int(reader, "grow", 1);
        tui_node_set_int(reader, "basis", 0);
        tui_node_set(reader, "min", min);
        tui_node_set_scroll(reader, v->scroll);
        size_t count = btw_turns(rec, turns, ARRAY_LEN(turns));
        for (size_t i = 0; i < count; i++) turn_col(thread, v, turns[i], i, i + 1 == count);
        if (v->draft) {
            tui_node_t *composer = msg_node(thread, "col", "composer", "omp.btw.composer");
            tui_node_set_str(composer, "gap", "sm");
            n = ov_input(composer, NULL, v->draft, "Ask about this answer\xe2\x80\xa6", false);
            tui_node_set_str(n, "prompt", "Follow up: ");
            tui_node_set_bool(n, "sendable", false);
            if (v->notice) tui_node_set_str(msg_spans(composer, NULL, "omp.btw.notice", msg_span(NULL, v->notice, v->pending ? "dim" : "warning")), "wrap", "word");
        }
    } else {
        tui_node_t *empty = msg_node(root, "col", "empty", "omp.btw.empty");
        tui_node_set_str(empty, "align", "center");
        tui_node_set_str(empty, "gap", "sm");
        msg_text(empty, NULL, "omp.btw.empty.title", "No side questions yet");
        n = msg_spans(empty, NULL, "omp.btw.empty.hint",
                      msg_span(msg_span(msg_span(NULL, "Ask one with ", NULL), "/btw <question>", "code"), ". The answer stays out of the main conversation.", NULL));
        tui_node_set_str(n, "wrap", "word");
    }
    footer(root, v);
    return sheet;
}
