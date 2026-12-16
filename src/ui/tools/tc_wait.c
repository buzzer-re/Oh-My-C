/* tc_wait.c - wait card (port of omp tools/wait.ts jobsRenderResult): pending row, compact settled-job log
 * while collapsed, job tree with output previews when expanded, interrupted/empty forms. Live job widgets
 * (job-widget.ts charts), shimmer and agent roster rows are not ported. */
#include "ui/tools/tc.h"
#include "tools/jobtext.h"

#include "tui/ansi.h"

static tc_status_t status_icon(const char *st) {
    return str_eq(st, "completed") ? TC_ST_SUCCESS : str_eq(st, "failed") ? TC_ST_ERROR : str_eq(st, "cancelled") ? TC_ST_ABORTED : TC_ST_RUNNING;
}

static tui_tc_t status_color(const char *st) {
    return str_eq(st, "completed") ? TUI_TC_SUCCESS : str_eq(st, "failed") ? TUI_TC_ERROR : str_eq(st, "cancelled") ? TUI_TC_WARNING
                                                                                                                 : TUI_TC_ACCENT;
}

static int status_order(const char *st) {
    return str_eq(st, "running") ? 0 : str_eq(st, "failed") ? 1 : str_eq(st, "cancelled") ? 2 : 3;
}

static int cmp_job(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    int d = status_order(json_get_str(x, "status")) - status_order(json_get_str(y, "status"));
    if (d) return d;
    double dx = json_get_num(x, "durationMs", 0), dy = json_get_num(y, "durationMs", 0);
    return dx < dy ? 1 : dx > dy ? -1 : 0;
}

static char *one_line(const char *s) {
    char *t = tc_replace_tabs(s ? s : "");
    for (char *p = t; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') *p = ' ';
    char *f = str_trim(t);
    free(t);
    /* collapse runs */
    sb_t b = SB_INIT;
    bool sp = false;
    for (char *p = f; *p; p++) {
        if (*p == ' ') {
            if (!sp) sb_putc(&b, ' ');
            sp = true;
        } else sb_putc(&b, *p), sp = false;
    }
    free(f);
    return sb_detach(&b);
}

static char *first_line_of(const char *s) {
    const char *p = s ? s : "";
    size_t n = strcspn(p, "\r\n");
    char *l = xstrndup(p, n);
    char *t = tc_replace_tabs(l);
    free(l);
    char *r = str_trim(t);
    free(t);
    return r;
}

/* stripTaskResultEnvelope: the <output>/<preview> body of a <task-result> */
static char *strip_envelope(const char *text) {
    if (!str_starts(text, "<task-result")) return xstrdup(text);
    static const char *const TAGS[] = {"output", "preview"};
    for (size_t k = 0; k < 2; k++) {
        char open[16], close[16];
        snprintf(open, sizeof open, "<%s", TAGS[k]);
        snprintf(close, sizeof close, "</%s>", TAGS[k]);
        const char *o = strstr(text, open);
        if (!o) continue;
        const char *gt = strchr(o, '>');
        const char *c = gt ? strstr(gt, close) : NULL;
        if (!c) continue;
        const char *s = gt + 1;
        if (*s == '\n') s++;
        size_t n = (size_t)(c - s);
        if (n && s[n - 1] == '\n') n--;
        char *body = xstrndup(s, n);
        char *t = str_trim(body);
        free(body);
        if (*t) return t;
        free(t);
    }
    return xstrdup(text);
}

static char *job_label(const json_t *j) {
    const char *st = json_get_str(j, "stage");
    if (str_eq(json_get_str(j, "type"), "task") && str_eq(json_get_str(j, "status"), "running") && st) {
        char *t = str_trim(st);
        if (*t) return t;
        free(t);
    }
    return job_display_label(json_get_str(j, "intent"), json_get_str(j, "label"));
}

/* bodyLines: quote-bordered preview of a received message, clipped to the card; expanded (Ctrl+O) the whole message
 * soft-wraps to the card width. A dim counter (or `…` for a clipped row) marks what the collapsed view leaves out */
static void irc_body_lines_n(const char *body, bool expanded, size_t collapsed, int width, strvec_t *out) {
    char *quote = tc_fg(TUI_TC_DIM, tc_sym("md.quoteBorder"));
    char *prefix = xasprintf("  %s ", quote);
    int content_width = MAX(1, width - tui_visible_width(prefix));
    int cap = MIN(100, content_width); /* BODY_LINE_WIDTH, narrowed to the card */
    size_t shown = 0, hidden = 0;
    bool cut = false;
    for (const char *p = body ? body : ""; *p;) {
        size_t n = strcspn(p, "\n");
        char *l = xstrndup(p, n);
        char *t = str_trim(l);
        free(l);
        if (*t) {
            if (expanded || shown < collapsed) {
                char *text = tc_replace_tabs(t);
                if (expanded) {
                    strvec_t rows = {0};
                    tui_wrap_text_with_ansi(text, content_width, &rows);
                    for (size_t k = 0; k < rows.n; k++) {
                        char *fg = tc_fg(TUI_TC_TOOL_OUTPUT, rows.v[k]);
                        strvec_push_own(out, xasprintf("%s%s", prefix, fg));
                        free(fg);
                    }
                    strvec_free(&rows);
                } else {
                    cut |= tui_visible_width(text) > cap;
                    char *c = tui_truncate_to_width(text, cap, NULL);
                    char *fg = tc_fg(TUI_TC_TOOL_OUTPUT, c);
                    strvec_push_own(out, xasprintf("%s%s", prefix, fg));
                    free(fg);
                    free(c);
                }
                free(text);
                shown++;
            } else hidden++;
        }
        free(t);
        p += n;
        if (*p) p++;
    }
    if (hidden || cut) {
        char *hint = expanded ? xstrdup("") : tc_expand_hint();
        char *m = hidden ? xasprintf("\xE2\x80\xA6 +%zu more %s", hidden, hidden == 1 ? "line" : "lines") : xstrdup("\xE2\x80\xA6");
        char *mh = *hint ? xasprintf("%s %s", m, hint) : xstrdup(m);
        char *fg = tc_fg(TUI_TC_DIM, mh);
        strvec_push_own(out, xasprintf("%s%s", prefix, fg));
        free(fg), free(mh), free(m), free(hint);
    }
    free(prefix);
    free(quote);
}

static void irc_body_lines(const char *body, bool expanded, int width, strvec_t *out) {
    irc_body_lines_n(body, expanded, 2, width, out);
}

/* createIrcMessageCard, kind "incoming" (buildParentIrcMessageCard): `IRC ← from` with its age, then up to 3
 * body rows (the whole message expanded). `age` is the formatted age taken when the card was built. */
void tc_irc_incoming_card(const char *from, const char *body, const char *age, bool expanded, int width, strvec_t *out) {
    strvec_t rows = {0};
    char *icon = tc_styled_sym("tool.irc", TUI_TC_ACCENT);
    char *f = str_trim(from ? from : "");
    char *title = xasprintf("IRC %s %s", tc_sym("nav.back"), *f ? f : "?");
    const char *meta[1];
    size_t nm = 0;
    if (age && *age) meta[nm++] = age;
    tc_status_line_t sl = {.icon_override = icon, .spinner = -1, .title = title, .title_slot = -1, .meta = meta, .nmeta = nm};
    strvec_push_own(&rows, tc_status_line(&sl));
    char *bt = str_trim(body ? body : "");
    if (*bt) irc_body_lines_n(body, expanded, 3, width, &rows);
    free(bt);
    for (size_t k = 0; k < rows.n; k++) strvec_push_own(out, tui_truncate_to_width(rows.v[k], width, NULL));
    strvec_free(&rows);
    free(title);
    free(f);
    free(icon);
}

/* waitToolRenderer.renderResult, received messages: one `IRC ← from` row and body per message, oldest first */
static void irc_messages(const json_t *waited, bool expanded, int width, strvec_t *out) {
    const json_t *m;
    json_arr_foreach(waited, i, m) {
        strvec_t rows = {0};
        char *icon = tc_styled_sym("tool.irc", TUI_TC_ACCENT);
        char *from = tc_replace_tabs(json_get_str(m, "from") ? json_get_str(m, "from") : "");
        char *title = xasprintf("IRC %s %s", tc_sym("nav.back"), from);
        int64_t ts = json_get_int(m, "ts", 0), age = (now_ms() - ts + 500) / 1000;
        char *ages = ts ? tc_format_age(age < 1 ? 1 : age) : xstrdup("");
        const char *meta[2];
        size_t nm = 0;
        if (*ages) meta[nm++] = ages;
        if (json_get_str(m, "replyTo")) meta[nm++] = "reply";
        tc_status_line_t sl = {.icon_override = icon, .spinner = -1, .title = title, .title_slot = -1, .meta = meta, .nmeta = nm};
        strvec_push_own(&rows, tc_status_line(&sl));
        irc_body_lines(json_get_str(m, "body"), expanded, width, &rows);
        for (size_t k = 0; k < rows.n; k++) strvec_push_own(out, tui_truncate_to_width(rows.v[k], width, NULL));
        strvec_free(&rows);
        free(ages);
        free(title);
        free(from);
        free(icon);
    }
}

/* notifySourceLabel */
static const char *notify_source_label(const json_t *report) {
    return str_eq(json_get_str(report, "type"), "service") ? "Supervised process output" : "Background job output";
}

/* runRows: a wait run's job output, per job or service a head over its latest lines (all of them expanded) */
static void run_rows(const json_t *run, bool expanded, int width, strvec_t *out) {
    const json_t *r;
    json_arr_foreach(json_get_arr(run, "reports"), i, r) {
        const json_t *lines = json_get_arr(r, "lines");
        size_t nl = json_len(lines), total = nl + (size_t)json_get_int(r, "omitted", 0);
        char *icon = tc_status_icon(TC_ST_INFO, -1);
        char *src = xasprintf("%s %s", notify_source_label(r), json_get_str(r, "id") ? json_get_str(r, "id") : "");
        char *cnt = tc_format_count("line", (int64_t)total), *tally = xasprintf("(%s)", cnt);
        char *a = tc_fg(TUI_TC_ACCENT, src), *d = tc_fg(TUI_TC_DIM, tally);
        char *head = xasprintf("%s %s %s", icon, a, d);
        strvec_push_own(out, tui_truncate_to_width(head, width, NULL));
        size_t from = expanded || nl <= 10 ? 0 : nl - 10; /* PREVIEW_LIMITS.OUTPUT_EXPANDED */
        if (total > nl - from) {
            char *more = tc_format_count("more line", (int64_t)(total - (nl - from)));
            char *m = xasprintf("\xe2\x80\xa6 %s", more), *mm = tc_fg(TUI_TC_DIM, m), *row = xasprintf("   %s", mm);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(mm), free(m), free(more);
        }
        for (size_t k = from; k < nl; k++) {
            char *t = tc_replace_tabs(json_sv(json_at(lines, k)) ? json_sv(json_at(lines, k)) : "");
            char *dt = tc_fg(TUI_TC_DIM, t), *row = xasprintf("   %s", dt);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(dt), free(t);
        }
        if (json_get_bool(r, "stopped", false)) {
            char *w = tc_fg(TUI_TC_WARNING, "Matched too often: notify is off for it"), *row = xasprintf("   %s", w);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(w);
        }
        free(head), free(d), free(a), free(tally), free(cnt), free(src), free(icon);
    }
}

/* the head row `Wait` with its meta and the run's wait count, then the run's output */
static void wait_head(tc_status_t icon, const char *meta, const tc_call_t *c, int width, strvec_t *out) {
    char *waits = NULL;
    const char *m[2];
    size_t nm = 0;
    if (meta) m[nm++] = meta;
    if (json_get_int(c->run, "waits", 1) > 1) {
        char *t = tc_format_count("wait", json_get_int(c->run, "waits", 1));
        waits = tc_fg(TUI_TC_MUTED, t);
        free(t);
        m[nm++] = waits;
    }
    tc_status_line_t sl = {.icon = icon, .spinner = -1, .title = "Wait", .title_slot = -1, .meta = m, .nmeta = nm};
    char *h = tc_status_line(&sl);
    strvec_push_own(out, tui_truncate_to_width(h, width, NULL));
    free(h);
    free(waits);
}

void tc_wait(const tc_call_t *c, int width, strvec_t *out) {
    if (!c->has_result) {
        wait_head(TC_ST_PENDING, NULL, c, width, out);
        run_rows(c->run, c->expanded, width, out);
        return;
    }
    const json_t *d = c->details;
    if (json_get_bool(d, "interrupted", false) && !c->is_error) {
        /* the job output that cut the wait short is the card's own: no "interrupted by message" */
        bool reports = json_len(json_get_arr(c->run, "reports")) > 0;
        wait_head(TC_ST_INFO, reports ? NULL : "interrupted by message", c, width, out);
        if (reports) run_rows(c->run, c->expanded, width, out);
        return;
    }
    if (json_len(json_get_arr(d, "waited"))) {
        irc_messages(json_get_arr(d, "waited"), c->expanded, width, out);
        return;
    }
    const json_t *jobs = json_get_arr(d, "jobs"), *agents = json_get_arr(d, "agents");
    size_t nj = json_len(jobs), na = json_len(agents);
    if (!nj && !na) {
        char *t = tc_text_of(c->content);
        wait_head(TC_ST_WARNING, NULL, c, width, out);
        run_rows(c->run, c->expanded, width, out);
        char *e = tc_empty_message(*t ? t : "No jobs to process");
        strvec_push_own(out, tui_truncate_to_width(e, width, NULL));
        free(e);
        free(t);
        return;
    }
    size_t done = 0, failed = 0, cancelled = 0, running = 0;
    for (size_t i = 0; i < nj; i++) {
        const char *s = json_get_str(json_at(jobs, i), "status");
        if (str_eq(s, "completed")) done++;
        else if (str_eq(s, "failed")) failed++;
        else if (str_eq(s, "cancelled")) cancelled++;
        else running++;
    }
    strvec_t meta = {0};
    char buf[64];
    if (done) snprintf(buf, sizeof buf, "%zu done", done), strvec_push_own(&meta, tc_fg(TUI_TC_SUCCESS, buf));
    if (failed) snprintf(buf, sizeof buf, "%zu failed", failed), strvec_push_own(&meta, tc_fg(TUI_TC_ERROR, buf));
    if (cancelled) snprintf(buf, sizeof buf, "%zu cancelled", cancelled), strvec_push_own(&meta, tc_fg(TUI_TC_WARNING, buf));
    if (na && nj) snprintf(buf, sizeof buf, "%zu agent%s", na, na == 1 ? "" : "s"), strvec_push_own(&meta, tc_fg(TUI_TC_ACCENT, buf));
    if (json_get_int(c->run, "waits", 1) > 1) {
        char *t = tc_format_count("wait", json_get_int(c->run, "waits", 1));
        strvec_push_own(&meta, tc_fg(TUI_TC_MUTED, t));
        free(t);
    }
    const char *noun = nj == 1 ? "job" : "jobs";
    char *desc = !nj ? xasprintf("%zu running agent%s \xe2\x80\x94 no jobs", na, na == 1 ? "" : "s")
                 : running ? (running == nj ? xasprintf("waiting on %zu %s", nj, noun) : xasprintf("waiting on %zu of %zu %s", running, nj, noun))
                           : xasprintf("%zu %s settled", nj, noun);
    tc_status_line_t sl = {.icon = failed ? TC_ST_WARNING : (running || na) ? TC_ST_INFO : TC_ST_SUCCESS, .spinner = -1,
                           .title = desc, .title_slot = -1, .meta = (const char *const *)meta.v, .nmeta = meta.n};
    char *header = tc_status_line(&sl);
    const json_t **sorted = xcalloc(nj + 1, sizeof *sorted);
    for (size_t i = 0; i < nj; i++) sorted[i] = json_at(jobs, i);
    xqsort(sorted, nj, sizeof *sorted, cmp_job);
    strvec_t all = {0};
    const char *dot = tc_sym("sep.dot");
    bool compact = !c->expanded && nj > 0;
    if (compact) {
        size_t nsettled = 0;
        for (size_t i = 0; i < nj; i++)
            if (!str_eq(json_get_str(sorted[i], "status"), "running")) nsettled++;
        if (!nsettled) strvec_push(&all, header);
        char *dic = tc_status_icon(TC_ST_SUCCESS, -1);
        int indent_w = tui_visible_width(dic) + 1;
        free(dic);
        size_t shown = 0;
        for (size_t i = 0; i < nj && shown < 8; i++) {
            const json_t *j = sorted[i];
            const char *st = json_get_str(j, "status");
            if (str_eq(st, "running")) continue;
            shown++;
            char *icon = tc_status_icon(status_icon(st), -1);
            const char *word = str_eq(st, "completed") ? "done" : st;
            sb_t oc = SB_INIT;
            char *w = tc_fg(status_color(st), word);
            sb_appendf(&oc, " %s", w);
            free(w);
            if (json_get(j, "exitCode") && json_get_int(j, "exitCode", 0) != 0) {
                char e[32];
                snprintf(e, sizeof e, "exit %lld", (long long)json_get_int(j, "exitCode", 0));
                char *ec = tc_fg(TUI_TC_ERROR, e);
                sb_appendf(&oc, "%s%s", dot, ec);
                free(ec);
            }
            char *du = tc_format_duration(json_get_int(j, "durationMs", 0));
            char *dd = tc_fg(TUI_TC_DIM, du);
            sb_appendf(&oc, "%s%s", dot, dd);
            char *pre = xasprintf("%s ", icon);
            char *idf = one_line(json_get_str(j, "id"));
            char *id = tui_truncate_to_width(idf, MAX(1, width - tui_visible_width(pre) - tui_visible_width(sb_cstr(&oc))), NULL);
            char *ida = tc_fg(TUI_TC_ACCENT, id);
            sb_t line = SB_INIT;
            sb_appendf(&line, "%s%s%s", pre, ida, sb_cstr(&oc));
            char *lab0 = job_label(j);
            char *lab = first_line_of(lab0);
            int budget = width - tui_visible_width(sb_cstr(&line)) - 2;
            if (*lab && !str_eq(lab, json_get_str(j, "id")) && budget >= 8) {
                char *lt = tui_truncate_to_width(lab, budget, NULL);
                char *lm = tc_fg(TUI_TC_MUTED, lt);
                sb_appendf(&line, "  %s", lm);
                free(lm);
                free(lt);
            }
            strvec_push_own(&all, sb_detach(&line));
            if (str_eq(st, "failed")) {
                const char *et = json_get_str(j, "errorText");
                const char *p = et ? et : "";
                char *reason = NULL;
                while (*p && !reason) {
                    size_t n = strcspn(p, "\r\n");
                    char *l = xstrndup(p, n);
                    char *t = str_trim(l);
                    free(l);
                    if (*t) reason = t;
                    else free(t);
                    p += n;
                    while (*p == '\r' || *p == '\n') p++;
                }
                if (reason) {
                    char *rt = tc_replace_tabs(reason);
                    char *rr = tui_truncate_to_width(rt, MAX(1, width - indent_w), NULL);
                    char *re = tc_fg(TUI_TC_ERROR, rr);
                    strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", re));
                    free(re);
                    free(rr);
                    free(rt);
                    free(reason);
                }
            }
            free(lab);
            free(lab0);
            free(ida);
            free(id);
            free(idf);
            free(pre);
            free(dd);
            free(du);
            sb_free(&oc);
            free(icon);
        }
        if (nsettled > 8) {
            char t[64];
            snprintf(t, sizeof t, "\xe2\x80\xa6 %zu more settled", nsettled - 8);
            char *dm = tc_fg(TUI_TC_DIM, t);
            strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", dm));
            free(dm);
        }
        if (running && nsettled) {
            char t[64];
            snprintf(t, sizeof t, "%zu still running", running);
            char *dm = tc_fg(TUI_TC_DIM, t);
            strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", dm));
            free(dm);
        }
    } else {
        strvec_push(&all, header);
        strvec_t items = {0};
        int row_w = MAX(0, width - 3);
        for (size_t i = 0; i < nj; i++) {
            const json_t *j = sorted[i];
            const char *st = json_get_str(j, "status");
            char *ic = tc_status_icon(status_icon(st), -1);
            sb_t icon = SB_INIT;
            sb_append(&icon, ic);
            free(ic);
            if (json_get(j, "exitCode")) {
                int64_t ex = json_get_int(j, "exitCode", 0);
                char e[32];
                snprintf(e, sizeof e, "exit %lld", (long long)ex);
                char *ec = tc_fg(ex == 0 ? TUI_TC_MUTED : TUI_TC_ERROR, e);
                sb_appendf(&icon, "%s%s", dot, ec);
                free(ec);
            }
            char *tb0 = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), json_get_str(j, "type") ? json_get_str(j, "type") : "job",
                                  tc_sym("format.bracketRight"));
            char *tb = tc_fg(status_color(st), tb0);
            char *du = tc_format_duration(json_get_int(j, "durationMs", 0));
            char *dd = tc_fg(TUI_TC_DIM, du);
            char *suffix = xasprintf("%s%s", dot, dd);
            char *probe = xasprintf("%s %s %s", sb_cstr(&icon), tb, suffix);
            char *idf = one_line(json_get_str(j, "id"));
            char *id = tui_truncate_to_width(idf, MAX(0, row_w - tui_visible_width(probe)), NULL);
            char *lab0 = job_label(j);
            char *lab1 = first_line_of(*lab0 ? lab0 : "(no label)");
            char *lab = tui_truncate_to_width(lab1, 60, NULL);
            char *ho = tc_fg(TUI_TC_TOOL_OUTPUT, id);
            sb_t row = SB_INIT;
            sb_appendf(&row, "%s %s %s", sb_cstr(&icon), tb, ho);
            bool distinct = !str_eq(lab0, json_get_str(j, "id"));
            char *lo = tc_fg(TUI_TC_TOOL_OUTPUT, lab);
            char *probe2 = xasprintf("%s %s%s", sb_cstr(&row), lab, suffix);
            bool inl = distinct && tui_visible_width(probe2) <= row_w;
            if (inl) sb_appendf(&row, " %s", lo);
            sb_append(&row, suffix);
            sb_t item = SB_INIT;
            char *rt = tui_truncate_to_width(sb_cstr(&row), row_w, "");
            sb_append(&item, rt);
            free(rt);
            if (distinct && !inl) sb_appendf(&item, "\n  %s", lo);
            /* output preview: first lines of the result/error */
            const char *src = json_get_str(j, "errorText") && *json_get_str(j, "errorText") ? json_get_str(j, "errorText")
                                                                                              : json_get_str(j, "resultText");
            if (src && *src) {
                char *tr = str_trim(src);
                char *body = strip_envelope(tr);
                strvec_t pl = {0};
                tc_split_lines(body, &pl);
                int cw = MIN(80, MAX(0, row_w - 2));
                size_t lim = MIN(pl.n, (size_t)4);
                tui_tc_t tone = json_get_str(j, "errorText") ? TUI_TC_ERROR : TUI_TC_DIM;
                for (size_t k = 0; k < lim; k++) {
                    char *t1 = tc_replace_tabs(pl.v[k]);
                    char *t2 = tui_truncate_to_width(t1, cw, NULL);
                    char *t3 = tc_fg(tone, t2);
                    sb_appendf(&item, "\n  %s", t3);
                    free(t3);
                    free(t2);
                    free(t1);
                }
                strvec_free(&pl);
                free(body);
                free(tr);
            }
            strvec_push_own(&items, sb_detach(&item));
            sb_free(&row);
            free(probe2);
            free(lo);
            free(ho);
            free(lab);
            free(lab1);
            free(lab0);
            free(id);
            free(idf);
            free(probe);
            free(suffix);
            free(dd);
            free(du);
            free(tb);
            free(tb0);
            sb_free(&icon);
        }
        tc_tree_list(&items, c->expanded, 8, "job", &all);
        strvec_free(&items);
    }
    for (size_t i = 0; i < all.n; i++) {
        strvec_push_own(out, tui_truncate_to_width(all.v[i], width, NULL));
        if (i == 0) run_rows(c->run, c->expanded, width, out); /* the run's output under the head row */
    }
    strvec_free(&all);
    free(sorted);
    free(header);
    free(desc);
    strvec_free(&meta);
}
