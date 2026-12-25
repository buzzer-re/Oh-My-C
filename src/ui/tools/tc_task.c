/* tc_task.c - task, subagent spawns (port of omp ui/tools/task.tsx, ui/tools/task/{model,rows}.ts and ui/styles/tools/task.ts):
 * the batch's shared context, then one `agent` node per subagent: pending while the call streams, live from progress
 * snapshots, settled from results. A Tern terminal animates and counts them itself; the look draws the classic card from the
 * call's raw facts (`term.task`). Review and yield output and nested task trees are not ported (omc's subagents do not produce
 * them), nor the thread an agent unfolds in Tern's tray. */
#include "tools/jobtext.h"
#include "tui/agentcolor.h"
#include "tui/ansi.h"
#include "tui/markdown.h"
#include "ui/tools/tc_common.h"

#include <ctype.h>
#include <strings.h>

static char *flatten(const char *s) {
    sb_t b = SB_INIT;
    bool ws = false;
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v') ws = true;
        else {
            if (ws && b.len) sb_putc(&b, ' ');
            ws = false;
            sb_putc(&b, *p);
        }
    }
    return sb_detach(&b);
}

/* previewLine: flattened + truncated */
static char *preview_line(const char *s, int max) {
    char *f = flatten(s);
    char *r = tui_truncate_to_width(f, max, NULL);
    free(f);
    return r;
}

static char *first_line(const char *s) {
    char *t = str_trim(s ? s : "");
    char *nl = strchr(t, '\n');
    if (nl) *nl = 0;
    return t;
}

#define MISSING_YIELD "SYSTEM WARNING: Subagent exited without calling yield tool"

/* the warning of a run that ended without yielding heads its output (owned), and where the output starts */
static char *missing_yield(const char *output, const char **rest) {
    char *first = first_line(output);
    *rest = output;
    if (!str_starts(first, MISSING_YIELD)) {
        free(first);
        return NULL;
    }
    const char *nl = strchr(output, '\n');
    *rest = nl ? nl + 1 + strspn(nl + 1, "\n \t") : "";
    return first;
}

/* formatTaskId: "Anna.Bob" -> "Anna>Bob" */
static char *task_id(const char *id) {
    char *r = xstrdup(id ? id : "");
    for (char *p = r; *p; p++)
        if (*p == '.') *p = '>';
    return r;
}

static char *badge(const char *label, tui_tc_t slot) {
    char *t = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), label, tc_sym("format.bracketRight"));
    char *r = tc_fg(slot, t);
    free(t);
    return r;
}

/* agentTypeBadge: dim ` ⟨agent⟩` for non-default agents */
static char *agent_badge(const char *agent) {
    char *t = agent ? str_trim(agent) : xstrdup("");
    if (!*t || !strcmp(t, "task")) {
        free(t);
        return xstrdup("");
    }
    char *b = badge(t, TUI_TC_DIM);
    char *r = xasprintf(" %s", b);
    free(b);
    free(t);
    return r;
}

/* Markdown(text, 0, 0, theme, muted) at width - 3 */
static void md_section(const char *text, int width, tc_section_t *sec) {
    char *t = str_trim(text ? text : "");
    if (*t) {
        tui_md_opts_t mo;
        tui_md_opts_default(&mo);
        mo.text_slot = TUI_TC_MUTED;
        tui_md_render(t, MAX(1, width - 3), &mo, &sec->lines);
    }
    free(t);
}

static char *trunc_row(const char *s, int width) { return tui_truncate_to_width(s, MAX(0, width), ""); }

/* formatAgentStatRun */
static void stat_run(sb_t *b, const json_t *st) {
    const char *dot = tc_sym("sep.dot");
    int64_t tools = json_get_int(st, "toolCount", 0), req = json_get_int(st, "requests", 0);
    double ctx = json_get_num(st, "contextTokens", 0), win = json_get_num(st, "contextWindow", 0);
    double cost = json_get_num(st, "cost", 0);
    if (!json_get(st, "cost")) cost = json_get_num(json_get_obj(json_get_obj(st, "usage"), "cost"), "total", 0);
    if (tools) {
        char *n = fmt_number((double)tools, -1);
        char *t = xasprintf("%s %s", n, tc_sym("icon.extensionTool"));
        char *d = tc_fg(TUI_TC_DIM, t);
        sb_appendf(b, "%s%s", dot, d);
        free(d);
        free(t);
        free(n);
    }
    if (req) {
        char *n = fmt_number((double)req, -1);
        char *t = xasprintf("%s req", n);
        char *d = tc_fg(TUI_TC_DIM, t);
        sb_appendf(b, "%s%s", dot, d);
        free(d);
        free(t);
        free(n);
    }
    if (ctx > 0) {
        char *t;
        if (win > 0) {
            char *w = fmt_number(win, -1);
            t = xasprintf("%.1f%%/%s", ctx / win * 100.0, w);
            free(w);
        } else t = fmt_number(ctx, -1);
        char *d = tc_fg(TUI_TC_DIM, t);
        sb_appendf(b, "%s%s", dot, d);
        free(d);
        free(t);
    }
    if (cost > 0) {
        char *t = xasprintf("$%.2f", cost);
        char *d = tc_fg(TUI_TC_STATUS_LINE_COST, t);
        sb_appendf(b, "%s%s", dot, d);
        free(d);
        free(t);
    }
}

static void description_lines(const char *desc, const char *prefix, int width, strvec_t *out) {
    char *bp = tui_truncate_to_width(prefix, MAX(0, width - 1), "");
    strvec_t w = {0};
    tui_wrap_text_with_ansi(desc, MAX(1, width - tui_visible_width(bp)), &w);
    for (size_t i = 0; i < w.n; i++) {
        char *d = tc_fg(TUI_TC_DIM, w.v[i]);
        strvec_push_own(out, xasprintf("%s%s", bp, d));
        free(d);
    }
    strvec_free(&w);
    free(bp);
}

/* renderAgentTreeRow (presentation "task") */
static char *agent_row(const json_t *p, int width, bool frozen, bool *desc_shown) {
    const char *status = json_get_str(p, "status") ? json_get_str(p, "status") : "pending";
    bool live = str_eq(status, "pending") || str_eq(status, "running");
    bool failed = str_eq(status, "failed") || str_eq(status, "aborted");
    tui_tc_t name_color = live && frozen ? TUI_TC_DIM : str_eq(status, "completed") ? TUI_TC_TEXT : TUI_TC_ACCENT;
    /* task rows draw a static glyph (their bytes hold across spinner frames); a frozen snapshot of a live
     * row dims its glyph with its name, so it stops reading as in flight */
    char *icon;
    if (live && frozen) icon = tc_styled_sym(str_eq(status, "running") ? "status.running" : "status.pending", TUI_TC_DIM);
    else
        icon = tc_status_icon(str_eq(status, "failed")      ? TC_ST_ERROR
                              : str_eq(status, "completed") ? TC_ST_SUCCESS
                              : str_eq(status, "aborted")   ? TC_ST_ABORTED
                              : str_eq(status, "running")   ? TC_ST_RUNNING
                                                            : TC_ST_PENDING,
                              -1);
    char *lead = xasprintf("%s ", icon);
    char *sbadge = NULL;
    if (json_get(p, "retryState") && str_eq(status, "running") && !(live && frozen)) {
        char *b = badge("retrying", TUI_TC_WARNING);
        sbadge = xasprintf(" %s", b);
        free(b);
    } else if (json_get(p, "retryFailure") && failed) {
        char *b = badge("rate-limited", TUI_TC_ERROR);
        sbadge = xasprintf(" %s", b);
        free(b);
    } else if (failed) {
        char *b = badge(status, TUI_TC_ERROR);
        sbadge = xasprintf(" %s", b);
        free(b);
    } else sbadge = xstrdup("");
    char *id0 = task_id(json_get_str(p, "id"));
    char *id = tui_truncate_to_width(id0, MAX(0, width - tui_visible_width(lead) - tui_visible_width(sbadge)), NULL);
    char *rb0 = agent_badge(json_get_str(p, "agent"));
    char *rb = tui_truncate_to_width(rb0, MAX(0, width - tui_visible_width(lead) - tui_visible_width(id) - tui_visible_width(sbadge)), NULL);
    char *badges = xasprintf("%s%s", rb, sbadge);
    char *desc = NULL;
    if (json_get_str(p, "description")) {
        char *t = tc_replace_tabs(json_get_str(p, "description"));
        desc = str_trim(t);
        free(t);
        if (!*desc) {
            free(desc);
            desc = NULL;
        }
    }
    bool shown = false;
    if (desc) {
        char *probe = xasprintf("%s%s: %s%s", lead, id, desc, badges);
        shown = tui_visible_width(probe) <= width;
        free(probe);
    }
    *desc_shown = shown;
    char *title;
    /* the agent's identity colour on its name (omp e696bb732b); a frozen snapshot of a live row stays dim */
    const char *identity = live && frozen ? NULL : json_get_str(p, "id");
    if (identity) {
        char *bi = shown ? tc_bold(id) : xstrdup(id);
        char *name = tui_agent_colored(identity, bi);
        if (shown) {
            char *c = tc_fg(name_color, ":"), *d = tc_fg(name_color, desc);
            title = xasprintf("%s%s %s", name, c, d);
            free(c);
            free(d);
            free(name);
        } else title = name;
        free(bi);
    } else if (live && shown) {
        char *bi = tc_bold(id);
        char *a = tc_fg(name_color, bi), *c = tc_fg(name_color, ":"), *d = tc_fg(name_color, desc);
        title = xasprintf("%s%s %s", a, c, d);
        free(a);
        free(c);
        free(d);
        free(bi);
    } else if (shown) {
        char *bi = tc_bold(id);
        char *t = xasprintf("%s: %s", bi, desc);
        title = tc_fg(name_color, t);
        free(t);
        free(bi);
    } else title = tc_fg(name_color, id);
    sb_t line = SB_INIT;
    sb_appendf(&line, "%s%s%s", lead, title, badges);
    if (str_eq(status, "running") && !desc) {
        const char *src = json_get_str(p, "assignment") ? json_get_str(p, "assignment") : json_get_str(p, "task");
        char *pv = preview_line(src ? src : "", 40);
        char *m = tc_fg(TUI_TC_MUTED, pv);
        sb_appendf(&line, " %s", m);
        free(m);
        free(pv);
    }
    if (live && json_get(p, "completionPercent")) {
        char *t = xasprintf("%lld%%", (long long)json_get_int(p, "completionPercent", 0));
        char *a = tc_fg(TUI_TC_ACCENT, t);
        sb_appendf(&line, "%s%s", tc_sym("sep.dot"), a);
        free(a);
        free(t);
    }
    if (str_eq(status, "running") || str_eq(status, "completed")) stat_run(&line, p);
    char *r = trunc_row(sb_cstr(&line), width);
    sb_free(&line);
    free(title);
    free(desc);
    free(badges);
    free(rb);
    free(rb0);
    free(id);
    free(id0);
    free(sbadge);
    free(lead);
    free(icon);
    return r;
}

static void task_section(const char *task, const char *cont, bool expanded, strvec_t *out) {
    if (!expanded) return;
    char *t = str_trim(task ? task : "");
    if (*t) {
        char *l = tc_fg(TUI_TC_DIM, "Task");
        strvec_push_own(out, xasprintf("%s%s", cont, l));
        free(l);
        strvec_t lines = {0};
        tc_split_lines(t, &lines);
        for (size_t i = 0; i < lines.n && i < 20; i++) {
            char *r = tc_replace_tabs(lines.v[i]);
            char *d = tc_fg(TUI_TC_DIM, r);
            strvec_push_own(out, xasprintf("%s  %s", cont, d));
            free(d);
            free(r);
        }
        if (lines.n > 20) {
            char *m = tc_more_items((int64_t)(lines.n - 20), "line");
            char *d = tc_fg(TUI_TC_DIM, m);
            strvec_push_own(out, xasprintf("%s  %s", cont, d));
            free(d);
            free(m);
        }
        strvec_free(&lines);
    }
    free(t);
}

static void agent_progress(const json_t *p, bool expanded, int width, bool frozen, int64_t now_ms, strvec_t *out) {
    const char *cont = "  ";
    bool shown;
    strvec_push_own(out, agent_row(p, width, frozen, &shown));
    const char *status = json_get_str(p, "status");
    if (json_get_str(p, "description") && !shown) {
        char *t = tc_replace_tabs(json_get_str(p, "description"));
        char *d = str_trim(t);
        if (*d) description_lines(d, cont, width, out);
        free(d);
        free(t);
    }
    if (json_get_str(p, "resolvedModelRoute")) {
        char *t = xasprintf("routed: %s", json_get_str(p, "resolvedModelRoute"));
        char *d = tc_fg(TUI_TC_DIM, t);
        char *l = xasprintf("%s%s", cont, d);
        strvec_push_own(out, trunc_row(l, width));
        free(l);
        free(d);
        free(t);
    }
    task_section(json_get_str(p, "assignment") ? json_get_str(p, "assignment") : json_get_str(p, "task"), cont, expanded, out);
    if (str_eq(status, "running")) {
        if (json_get_str(p, "stage")) {
            char *m = tc_fg(TUI_TC_MUTED, json_get_str(p, "stage"));
            char *l = xasprintf("%s%s", cont, m);
            strvec_push_own(out, trunc_row(l, width));
            free(l);
            free(m);
        }
        const char *cur = json_get_str(p, "currentTool");
        const json_t *recent = json_at(json_get_arr(p, "recentTools"), 0);
        if (cur || recent) {
            const char *name = cur ? cur : json_get_str(recent, "tool");
            const char *intent = cur ? json_get_str(p, "currentToolIntent") : json_get_str(recent, "intent");
            const char *args = cur ? json_get_str(p, "currentToolArgs") : json_get_str(recent, "args");
            char *nm = tc_fg(cur ? TUI_TC_MUTED : TUI_TC_DIM, name ? name : "");
            sb_t l = SB_INIT;
            sb_appendf(&l, "%s%s %s", cont, tc_sym("tree.hook"), nm);
            char *ilabel = intent && *intent ? tool_intent_label(intent) : NULL;
            const char *detail = ilabel ? ilabel : args;
            if (detail && *detail) {
                char *pv = preview_line(detail, 40);
                char *d = tc_fg(TUI_TC_DIM, pv);
                sb_appendf(&l, ": %s", d);
                free(d);
                free(pv);
            }
            free(ilabel);
            /* a frozen card keeps its agent's last activity; only the ticking elapsed clock stops (omp b2cb220842) */
            int64_t st = json_get_int(p, "currentToolStartMs", 0);
            if (cur && st && !frozen && now_ms - st > 5000) {
                char *du = fmt_duration(now_ms - st);
                char *w = tc_fg(TUI_TC_WARNING, du);
                sb_appendf(&l, "%s%s", tc_sym("sep.dot"), w);
                free(w);
                free(du);
            }
            strvec_push_own(out, sb_detach(&l));
            free(nm);
        }
    }
    const json_t *rf = json_get_obj(p, "retryFailure");
    if (rf && !str_eq(status, "running")) {
        int64_t at = json_get_int(rf, "attempt", 0);
        char *pv = preview_line(json_get_str(rf, "errorMessage"), 80);
        char *t = xasprintf("auto-retry gave up after %lld attempt%s: %s", (long long)at, at == 1 ? "" : "s", pv);
        char *e = tc_fg(TUI_TC_ERROR, t);
        strvec_push_own(out, xasprintf("%s%s %s", cont, tc_sym("tree.hook"), e));
        free(e);
        free(t);
        free(pv);
    }
}

/* renderOutputSection (no warning / structured forms) */
static void output_section(const char *output, const char *cont, bool expanded, int max_c, int max_e, const char *warning,
                           strvec_t *out) {
    char *trim = tc_trim_end(output ? output : "");
    if (!*trim && !warning) {
        free(trim);
        return;
    }
    char *ol = tc_fg(TUI_TC_DIM, "Output");
    strvec_push_own(out, xasprintf("%s%s", cont, ol));
    free(ol);
    const char *ind = "  ";
    if (warning) {
        char *ic = tc_status_icon(TC_ST_WARNING, -1);
        char *w = expanded ? xstrdup(warning) : tui_truncate_to_width(warning, 80, NULL);
        char *wd = tc_fg(TUI_TC_DIM, w);
        strvec_push_own(out, xasprintf("%s  %s %s", cont, ic, wd));
        free(wd);
        free(w);
        free(ic);
    }
    if (*trim) {
        strvec_t lines = {0};
        tc_split_lines(trim, &lines);
        size_t pc = (size_t)(expanded ? max_e : max_c);
        for (size_t i = 0; i < lines.n && i < pc; i++) {
            char *r = tc_replace_tabs(lines.v[i]);
            char *c = expanded ? xstrdup(r) : tui_truncate_to_width(r, 70, NULL);
            char *d = tc_fg(TUI_TC_DIM, c);
            strvec_push_own(out, xasprintf("%s%s%s", cont, ind, d));
            free(d);
            free(c);
            free(r);
        }
        if (lines.n > pc) {
            char *m = tc_more_items((int64_t)(lines.n - pc), "line");
            char *d = tc_fg(TUI_TC_DIM, m);
            strvec_push_own(out, xasprintf("%s%s%s", cont, ind, d));
            free(d);
            free(m);
        }
        strvec_free(&lines);
    }
    free(trim);
}

static bool result_problem(const json_t *r) {
    return json_get_bool(r, "aborted", false) || json_get_int(r, "exitCode", 0) != 0 || json_get_str(r, "error");
}

static void agent_result(const json_t *r, bool expanded, int width, strvec_t *out) {
    const char *cont = "  ";
    const char *output = json_get_str(r, "output") ? json_get_str(r, "output") : "";
    const char *rest;
    char *warning = missing_yield(output, &rest);
    bool aborted = json_get_bool(r, "aborted", false);
    int64_t exit = json_get_int(r, "exitCode", 0);
    const char *err = json_get_str(r, "error");
    bool merge_failed = !aborted && exit == 0 && err;
    bool success = !aborted && exit == 0 && !err;
    bool needs_warning = warning && success;
    tui_tc_t color = needs_warning ? TUI_TC_WARNING : success ? TUI_TC_SUCCESS : merge_failed ? TUI_TC_WARNING : TUI_TC_ERROR;
    /* a merge failure is a warning: the agent's work succeeded, only folding it back did not */
    char *icon = tc_status_icon(aborted ? TC_ST_ABORTED : needs_warning || merge_failed ? TC_ST_WARNING : success ? TC_ST_SUCCESS : TC_ST_ERROR, -1);
    const char *st = aborted ? "aborted" : needs_warning ? "warning" : success ? "done" : merge_failed ? "merge failed" : "failed";
    char *b0 = badge(st, color);
    char *sbadge = xasprintf(" %s", b0);
    free(b0);
    char *probe = xasprintf("%s %s", icon, sbadge);
    char *id0 = task_id(json_get_str(r, "id"));
    char *id = tui_truncate_to_width(id0, MAX(0, width - tui_visible_width(probe)), NULL);
    char *probe2 = xasprintf("%s %s%s", icon, id, sbadge);
    char *rb0 = agent_badge(json_get_str(r, "agent"));
    char *rb = tui_truncate_to_width(rb0, MAX(0, width - tui_visible_width(probe2)), NULL);
    char *badges = xasprintf("%s%s", rb, sbadge);
    char *desc = NULL;
    if (json_get_str(r, "description")) {
        char *t = tc_replace_tabs(json_get_str(r, "description"));
        desc = str_trim(t);
        free(t);
        if (!*desc) {
            free(desc);
            desc = NULL;
        }
    }
    bool shown = false;
    if (desc) {
        char *p = xasprintf("%s %s: %s%s", icon, id, desc, badges);
        shown = tui_visible_width(p) <= width;
        free(p);
    }
    /* the name keeps the agent's identity colour on finished rows (omp e77c4109a9) */
    char *bi = shown ? tc_bold(id) : xstrdup(id);
    char *tt = tui_agent_colored(json_get_str(r, "id"), bi);
    free(bi);
    if (shown) {
        char *dp = xasprintf(": %s", desc);
        char *dd = tc_fg(success && !needs_warning ? TUI_TC_TEXT : TUI_TC_ACCENT, dp);
        char *t2 = xasprintf("%s%s", tt, dd);
        free(tt);
        free(dd);
        free(dp);
        tt = t2;
    }
    char *ic = tc_fg(color, icon);
    sb_t line = SB_INIT;
    sb_appendf(&line, "%s %s%s", ic, tt, badges);
    stat_run(&line, r);
    char *du = fmt_duration(json_get_int(r, "durationMs", 0));
    char *dd = tc_fg(TUI_TC_DIM, du);
    sb_appendf(&line, "%s%s", tc_sym("sep.dot"), dd);
    if (json_get_bool(r, "truncated", false)) {
        char *w = tc_fg(TUI_TC_WARNING, "[truncated]");
        sb_appendf(&line, " %s", w);
        free(w);
    }
    strvec_push_own(out, trunc_row(sb_cstr(&line), width));
    if (desc && !shown) description_lines(desc, cont, width, out);
    task_section(json_get_str(r, "assignment") ? json_get_str(r, "assignment") : json_get_str(r, "task"), cont, expanded, out);
    const char *ar = json_get_str(r, "abortReason");
    if (aborted && ar) {
        char *e = tc_status_icon(TC_ST_ABORTED, -1);
        char *f = flatten(ar);
        char *c = expanded ? xstrdup(f) : tui_truncate_to_width(f, 80, NULL);
        char *d = tc_fg(TUI_TC_DIM, c);
        strvec_push_own(out, xasprintf("%s%s %s", cont, e, d));
        free(d);
        free(c);
        free(f);
        free(e);
    }
    output_section(rest, cont, expanded, 3, 12, warning, out);
    if (err && (!success || merge_failed) && (!aborted || !str_eq(err, ar))) {
        char *f = flatten(err);
        char *c = expanded ? xstrdup(f) : tui_truncate_to_width(f, 70, NULL);
        char *e = tc_fg(merge_failed ? TUI_TC_WARNING : TUI_TC_ERROR, c);
        strvec_push_own(out, xasprintf("%s%s", cont, e));
        free(e);
        free(c);
        free(f);
    }
    sb_free(&line);
    free(dd);
    free(du);
    free(tt);
    free(ic);
    free(desc);
    free(badges);
    free(rb);
    free(rb0);
    free(probe2);
    free(id);
    free(id0);
    free(probe);
    free(sbadge);
    free(icon);
    free(warning);
}

static int cmp_dur(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    double dx = json_get_num(x, "durationMs", 0), dy = json_get_num(y, "durationMs", 0);
    if (dx != dy) return dx < dy ? -1 : 1;
    double ix = json_get_num(x, "index", 0), iy = json_get_num(y, "index", 0);
    return ix < iy ? -1 : ix > iy;
}

static bool is_unfinished(const json_t *p) {
    const char *s = json_get_str(p, "status");
    return !s || str_eq(s, "pending") || str_eq(s, "running");
}

/* orderProgressForDisplay: finished by runtime, then unfinished in dispatch order */
static size_t order_progress(const json_t *arr, const json_t **outv) {
    size_t n = 0, nf = 0;
    json_t *p;
    json_arr_foreach(arr, i, p) if (!is_unfinished(p)) outv[n++] = p;
    nf = n;
    xqsort(outv, nf, sizeof *outv, cmp_dur);
    json_arr_foreach(arr, i, p) if (is_unfinished(p)) outv[n++] = p;
    return n;
}

static char *hidden_progress_line(const json_t **v, size_t n) {
    size_t done = 0, running = 0, pending = 0, failed = 0, aborted = 0;
    for (size_t i = 0; i < n; i++) {
        const char *s = json_get_str(v[i], "status");
        if (str_eq(s, "completed")) done++;
        else if (str_eq(s, "running")) running++;
        else if (str_eq(s, "failed")) failed++;
        else if (str_eq(s, "aborted")) aborted++;
        else pending++;
    }
    strvec_t parts = {0};
    char buf[64];
    if (done) snprintf(buf, sizeof buf, "%zu done", done), strvec_push_own(&parts, tc_fg(TUI_TC_DIM, buf));
    if (running) snprintf(buf, sizeof buf, "%zu running", running), strvec_push_own(&parts, tc_fg(TUI_TC_DIM, buf));
    if (pending) snprintf(buf, sizeof buf, "%zu pending", pending), strvec_push_own(&parts, tc_fg(TUI_TC_DIM, buf));
    if (failed) snprintf(buf, sizeof buf, "%zu failed", failed), strvec_push_own(&parts, tc_fg(TUI_TC_ERROR, buf));
    if (aborted) snprintf(buf, sizeof buf, "%zu aborted", aborted), strvec_push_own(&parts, tc_fg(TUI_TC_ERROR, buf));
    char *sep = tc_fg(TUI_TC_DIM, tc_sym("sep.dot"));
    char *j = strvec_join(&parts, sep);
    char *op = tc_fg(TUI_TC_DIM, " ("), *cp = tc_fg(TUI_TC_DIM, ")");
    char *m = tc_more_items((int64_t)n, "agent");
    char *md = tc_fg(TUI_TC_DIM, m);
    char *hint = tc_expand_hint();
    char *r = parts.n ? xasprintf("%s%s%s%s %s", md, op, j, cp, hint) : xasprintf("%s %s", md, hint);
    free(hint);
    free(md);
    free(m);
    free(op);
    free(cp);
    free(j);
    free(sep);
    strvec_free(&parts);
    return r;
}

typedef struct {
    int64_t aborted, failed, merge_failed, ok, requests;
} tally_t;

static tally_t run_tally(const json_t *results) {
    tally_t t = {0};
    const json_t *r;
    json_arr_foreach(results, i, r) {
        t.requests += json_get_int(r, "requests", 0);
        if (json_get_bool(r, "aborted", false)) t.aborted++;
        else if (json_get_int(r, "exitCode", 0) != 0) t.failed++;
        else if (json_get_str(r, "error")) t.merge_failed++;
        else t.ok++;
    }
    return t;
}

/* ---------- the presenter ---------- */

/* taskSummary: a brief on one line, without the subagent prompt's fixed preamble (owned) */
static char *task_summary(const char *text) {
    static const char LEAD[] = "Complete assignment thoroughly:";
    if (!text) return xstrdup("");
    const char *p = text, *s = p + strspn(p, " \t\r\n");
    if (!strncasecmp(s, LEAD, strlen(LEAD))) {
        s += strlen(LEAD);
        p = s + strspn(s, " \t\r\n");
    }
    char *t = tc_clean_text(p);
    size_t n = 0;
    for (const char *q = t; *q; q++) {
        bool brk = *q == '\n' || *q == '\r';
        if (brk && n && t[n - 1] == ' ' && (q[-1] == '\n' || q[-1] == '\r')) continue;
        t[n++] = brk ? ' ' : *q;
    }
    t[n] = 0;
    return t;
}

/* a brief as Markdown: an agent's first child, and its row's hover card */
static void add_assignment(tui_node_t *agent, const char *raw, bool child) {
    char *plain = pt_sanitize(raw ? raw : ""), *text = str_trim(plain);
    if (*text) {
        json_t *card = json_obj(), *props = json_obj();
        json_set_str(props, "role", "omp.task.assignment");
        json_set_str(props, "text", text);
        json_set_str(card, "k", "md");
        json_set(card, "p", props);
        tui_node_set(agent, "hovercard", card);
        if (child) {
            tui_node_t *md = tc_text_node("md", text);
            tui_node_set_str(md, "role", "omp.task.assignment");
            tui_node_add(agent, md);
        }
    }
    free(text), free(plain);
}

/* the batch context as one quiet line above the agents */
static void add_context(tc_view_t *v, const json_t *args) {
    char *plain = pt_sanitize(json_get_str(args, "context") ? json_get_str(args, "context") : ""), *line = flatten(plain);
    if (*line) {
        tui_node_t *n = tc_spans_role("omp.tool.context", tc_spans(line, "muted"), "word");
        tui_node_set_int(n, "lines", 2);
        tc_view_add(v, n);
    }
    free(line), free(plain);
}

static void add_badge(json_t **badges, const char *text, const char *tone) {
    json_t *b = json_obj();
    json_set_str(b, "text", text);
    if (tone) json_set_str(b, "tone", tone);
    if (!*badges) *badges = json_arr();
    json_push(*badges, b);
}

/* a positive count of a snapshot as a stat */
static void add_stat(json_t *stats, const char *name, const json_t *v) {
    if (json_is_num(v) && v->u.num.d > 0) json_set(stats, name, json_clone(v));
}

/* the context's fill and its `19K / 200K` label */
static void add_context_stats(json_t *stats, const json_t *a) {
    double tokens = json_get_num(a, "contextTokens", 0), window = json_get_num(a, "contextWindow", 0);
    if (tokens <= 0) return;
    char *t = fmt_number(tokens, -1);
    if (window > 0) {
        char *w = fmt_number(window, -1);
        json_set_num(stats, "context", MIN(1, tokens / window));
        json_set(stats, "contextLabel", json_str_own(xasprintf("%s / %s", t, w)));
        free(w);
    } else json_set_str(stats, "contextLabel", t);
    free(t);
}

/* what a spawn and its result have in common: name, type, model, brief */
static tui_node_t *agent_node(const json_t *a, const char *status, const char *stage, bool expanded) {
    tui_node_t *n = tui_node_new("agent");
    const char *id = json_get_str(a, "id"), *type = json_get_str(a, "agent"), *desc = json_get_str(a, "description"),
               *assignment = json_get_str(a, "assignment"), *task = json_get_str(a, "task");
    const char *model = json_get_str(a, "resolvedModelIdentity") ? json_get_str(a, "resolvedModelIdentity") : json_get_str(a, "resolvedModel");
    const char *route = json_get_str(a, "resolvedModelRoute"), *level = json_get_str(a, "resolvedThinkingLevel");
    char *name = task_id(id), *summary = task_summary(desc && *desc ? desc : assignment && *assignment ? assignment : task);
    tui_node_set_key(n, id);
    tui_node_set_str(n, "name", name);
    if (type && *type) tui_node_set_str(n, "agent", type);
    if (stage && *stage && *summary) {
        char *tail = xasprintf(" \xc2\xb7 %s", stage);
        json_t *spans = tc_spans(summary, NULL);
        json_push(spans, tc_span(tail, "muted"));
        tui_node_set(n, "task", spans);
        free(tail);
    } else if (*summary || (stage && *stage)) {
        tui_node_set(n, "task", json_str_own(pt_sanitize(*summary ? summary : stage)));
    }
    tui_node_set_str(n, "status", status);
    if (model) tui_node_set_str(n, "model", model);
    if (level && *level && !str_eq(level, "off") && !str_eq(level, "auto") && !str_eq(level, "inherit")) {
        char *token = xasprintf("thinking%c%s", toupper((unsigned char)*level), level + 1);
        tui_node_set_str(n, "thinking", token);
        free(token);
    }
    tui_node_set_bool(n, "collapsible", true);
    tui_node_set_bool(n, "collapsed", !expanded);
    add_assignment(n, assignment ? assignment : task, true);
    if (route && *route) tui_node_add(n, tc_note_node(route, "dim"));
    free(summary), free(name);
    return n;
}

static void add_error(tui_node_t *agent, char *owned, const char *tone) {
    tui_node_add(agent, tc_spans_role("omp.tool.error", tc_spans(owned, tone), "word"));
    free(owned);
}

/* the tool a running agent works with: its name, what it is for and how long it has run */
static json_t *current_tool(const json_t *p, int64_t now) {
    const char *name = json_get_str(p, "currentTool"), *intent = json_get_str(p, "currentToolIntent"), *args = json_get_str(p, "currentToolArgs");
    if (!name || !*name) return NULL;
    json_t *t = json_obj();
    char *what = intent && *intent ? tool_intent_label(intent) : xstrdup(args ? args : ""), *plain = pt_sanitize(what), *shown = tc_shorten_embedded_paths(plain);
    int64_t start = json_get_int(p, "currentToolStartMs", 0);
    json_set_str(t, "name", name);
    if (*shown) json_set_str(t, "intent", shown);
    if (start) json_set_int(t, "age", MAX(0, now - start));
    free(shown), free(plain), free(what);
    return t;
}

static tui_node_t *progress_node(const tc_call_t *c, const json_t *p, bool background, int64_t now) {
    const char *status = json_get_str(p, "status") ? json_get_str(p, "status") : "pending";
    bool live = str_eq(status, "running") || str_eq(status, "pending"), running = str_eq(status, "running") && !c->frozen;
    const json_t *retry = json_get_obj(p, "retryState"), *failure = json_get_obj(p, "retryFailure");
    tui_node_t *n = agent_node(p, str_eq(status, "completed") ? "done" : live && c->frozen && c->sealed ? "aborted" : status,
                               running ? json_get_str(p, "stage") : NULL, c->expanded);
    json_t *stats = json_obj(), *tool = running ? current_tool(p, now) : NULL, *badges = NULL;
    if (tool) tui_node_set(n, "tool", tool);
    add_stat(stats, "tools", json_get(p, "toolCount"));
    add_stat(stats, "requests", json_get(p, "requests"));
    add_stat(stats, "tokens", json_get(p, "tokens"));
    add_context_stats(stats, p);
    if (running && json_get(p, "completionPercent")) json_set_num(stats, "done", json_get_num(p, "completionPercent", 0) / 100);
    add_stat(stats, "cost", json_get(p, "cost"));
    json_set_int(stats, running ? "age" : "took", MAX(0, json_get_int(p, "durationMs", 0)));
    tui_node_set(n, "stats", stats);
    if (running && retry) {
        json_t *r = json_obj();
        json_set_int(r, "attempt", json_get_int(retry, "attempt", 0));
        json_set_int(r, "max", json_get_int(retry, "maxAttempts", 0));
        json_set_int(r, "age", MAX(0, now - json_get_int(retry, "startedAtMs", 0)));
        json_set_int(r, "delay", json_get_int(retry, "delayMs", 0));
        json_set(r, "error", json_str_own(pt_sanitize(json_get_str(retry, "errorMessage") ? json_get_str(retry, "errorMessage") : "")));
        tui_node_set(n, "retry", r);
    }
    if (background && !c->frozen) add_badge(&badges, "background", NULL);
    if (badges) tui_node_set(n, "badges", badges);
    if (!running && failure) {
        int64_t at = json_get_int(failure, "attempt", 0);
        const char *why = json_get_str(failure, "errorMessage");
        add_error(n, xasprintf("auto-retry gave up after %lld attempt%s: %s", (long long)at, at == 1 ? "" : "s", why ? why : ""), "error");
    }
    return n;
}

static tui_node_t *result_node(const tc_call_t *c, const json_t *r, bool background) {
    const char *output = json_get_str(r, "output") ? json_get_str(r, "output") : "", *error = json_get_str(r, "error"),
               *reason = json_get_str(r, "abortReason"), *branch = json_get_str(r, "branchName"), *patch = json_get_str(r, "patchPath"),
               *errout = json_get_str(r, "stderr"), *rest;
    const json_t *failure = json_get_obj(r, "retryFailure");
    bool aborted = json_get_bool(r, "aborted", false), clean = !aborted && json_get_int(r, "exitCode", 0) == 0;
    bool success = clean && !(error && *error), merge_failed = clean && !success;
    char *warning = missing_yield(output, &rest);
    tui_node_t *n = agent_node(r, aborted ? "aborted" : clean ? "done" : "failed", NULL, c->expanded);
    json_t *stats = json_obj(), *badges = NULL, *artifacts = json_arr();
    if (background) add_badge(&badges, "background", NULL);
    if (json_get_bool(r, "isolated", false)) add_badge(&badges, "isolated", NULL);
    if (merge_failed) add_badge(&badges, "merge failed", "warning");
    else if (warning && success) add_badge(&badges, "warning", "warning");
    if (json_get_bool(r, "truncated", false)) add_badge(&badges, "truncated", "warning");
    if (badges) tui_node_set(n, "badges", badges);
    add_stat(stats, "requests", json_get(r, "requests"));
    add_stat(stats, "tokens", json_get(r, "tokens"));
    add_context_stats(stats, r);
    add_stat(stats, "cost", json_get(json_get_obj(json_get_obj(r, "usage"), "cost"), "total"));
    json_set_int(stats, "took", json_get_int(r, "durationMs", 0));
    tui_node_set(n, "stats", stats);
    if (aborted && reason && *reason) add_error(n, xstrdup(reason), "error");
    if (warning) add_error(n, xstrdup(warning), "warning");
    if (error && *error) add_error(n, xstrdup(error), "error");
    if (failure) add_error(n, xasprintf("auto-retry gave up: %s", json_get_str(failure, "errorMessage") ? json_get_str(failure, "errorMessage") : ""), "error");
    const json_t *data = json_get(json_get_obj(r, "structuredOutput"), "data");
    char *plain = pt_sanitize(rest), *shown = str_trim(plain);
    if (data) {
        tui_node_t *j = tui_node_new("json");
        tui_node_set(j, "value", json_clone(data));
        tui_node_set_int(j, "open", 1);
        tui_node_add(n, j);
    } else if (*shown) {
        tui_node_t *md = tc_text_node("md", shown);
        tui_node_set_str(md, "role", "omp.task.output");
        tui_node_add(n, md);
    }
    if (errout && errout[strspn(errout, " \t\r\n")] && !success) {
        tui_node_t *a = tc_text_node("ansi", errout);
        tui_node_set(a, "preview", tc_preview_lines(6));
        tui_node_add(n, a);
    }
    char *path = patch && json_get_bool(r, "hasRootChanges", true) ? tc_shorten_path(patch) : NULL;
    const char *const FACTS[][2] = {{"Patch", path}, {"Branch", branch}};
    for (size_t i = 0; success && i < ARRAY_LEN(FACTS); i++) {
        if (!FACTS[i][1] || !*FACTS[i][1]) continue;
        json_t *it = json_obj();
        json_set(it, "k", tc_spans(FACTS[i][0], "muted"));
        json_set(it, "v", json_str_own(pt_sanitize(FACTS[i][1])));
        json_push(artifacts, it);
    }
    if (json_len(artifacts)) {
        tui_node_t *kv = tui_node_new("kv");
        tui_node_set(kv, "items", artifacts);
        tui_node_add(n, kv);
    } else json_free(artifacts);
    free(path), free(shown), free(plain), free(warning);
    return n;
}

/* a spawn the call's args ask for (they stream in, so every field is checked); `index` 0: the flat call */
static tui_node_t *spawn_node(const json_t *a, size_t index) {
    const json_t *steps = json_get_arr(a, "steps");
    const char *task = json_get_str(a, "task") ? json_get_str(a, "task") : json_sv(json_at(steps, 0)), *type = json_get_str(a, "agent");
    char *id = str_trim(json_get_str(a, "name") ? json_get_str(a, "name") : ""), *brief = first_line(task), *name = task_id(id), *summary = task_summary(task);
    tui_node_t *n = NULL;
    if (index || *id || *brief) {
        char *key = *id ? xstrdup(id) : index ? xasprintf("#%zu", index) : xstrdup("agent"), *agent = str_trim(type ? type : "");
        json_t *badges = NULL;
        n = tui_node_new("agent");
        tui_node_set_key(n, key);
        tui_node_set_str(n, "name", *id ? name : key);
        if (*agent) tui_node_set_str(n, "agent", agent);
        if (*summary) tui_node_set_str(n, "task", summary);
        tui_node_set_str(n, "status", "pending");
        if (json_get_bool(a, "isolated", false)) add_badge(&badges, "isolated", NULL);
        if (badges) tui_node_set(n, "badges", badges);
        add_assignment(n, task, false);
        free(agent), free(key);
    }
    free(summary), free(name), free(brief), free(id);
    return n;
}

static void agents_target(tc_view_t *v, size_t agents, const json_t *args) {
    const char *type = json_get_str(args, "agent");
    char *label = agents ? tc_format_count("agent", (int64_t)agents) : str_trim(type ? type : "");
    if (*label) {
        tc_head_str(v, "target", label);
        tc_head_str(v, "targetKind", "text");
    }
    free(label);
}

static void call_view(const json_t *args, tc_view_t *v) {
    const json_t *tasks = json_get_arr(args, "tasks"), *t;
    add_context(v, args);
    size_t before = v->body.n;
    tc_view_add(v, args ? spawn_node(args, 0) : NULL);
    json_arr_foreach(tasks, i, t) tc_view_add(v, spawn_node(t, i + 1));
    size_t n = v->body.n - before;
    agents_target(v, n > 1 ? n : 0, args);
}

/* the trailing notices of a run's text (patch application, system notifications), blank lines left out */
static void notice_lines(const char *text, strvec_t *out) {
    strvec_t all = {0};
    tc_split_lines(text, &all);
    size_t at = 0;
    while (at < all.n && !strstr(all.v[at], "<system-notification>") && !str_starts(all.v[at], "Applied patches:") &&
           !str_starts(all.v[at], "No changes to apply."))
        at++;
    for (; at < all.n; at++)
        if (all.v[at][strspn(all.v[at], " \t")]) strvec_push(out, all.v[at]);
    strvec_free(&all);
}

/* a result without agents: an aborted or synthetic one persists details without `results`, and draws as its text */
static void plain_view(const tc_call_t *c, const char *text, tc_view_t *v) {
    char *t = str_trim(text);
    agents_target(v, 0, c->args);
    add_context(v, c->args);
    if (c->is_error) {
        v->tone = "error";
        tc_view_add(v, tc_error_node(*t ? t : "Task failed"));
    } else if (*t) tc_view_add(v, tc_note_node(t, "dim"));
    free(t);
}

static char *run_summary(const tally_t *t, int64_t duration) {
    strvec_t parts = {0};
    if (t->ok) strvec_push_own(&parts, xasprintf("%lld succeeded", (long long)t->ok));
    if (t->failed) strvec_push_own(&parts, xasprintf("%lld failed", (long long)t->failed));
    if (t->aborted) strvec_push_own(&parts, xasprintf("%lld aborted", (long long)t->aborted));
    if (t->requests) {
        char *n = fmt_number((double)t->requests, -1);
        strvec_push_own(&parts, xasprintf("%s req", n));
        free(n);
    }
    strvec_push_own(&parts, fmt_duration(duration));
    char *r = strvec_join(&parts, " \xc2\xb7 ");
    strvec_free(&parts);
    return r;
}

static void result_view(const tc_call_t *c, const char *text, int64_t now, tc_view_t *v) {
    const json_t *results = json_get_arr(c->details, "results"), *progress = json_get_arr(c->details, "progress"), *r;
    size_t nres = json_len(results), nprog = json_len(progress), agents = 0;
    bool background = json_get(c->details, "async") != NULL;
    const json_t **ord = xcalloc(MAX(nprog, nres) + 1, sizeof *ord);
    tally_t t = run_tally(results);
    add_context(v, c->args);
    for (size_t i = 0; i < nres; i++) ord[i] = json_at(results, i);
    xqsort(ord, nres, sizeof *ord, cmp_dur);
    for (size_t i = 0; i < nres; i++, agents++) tc_view_add(v, result_node(c, ord[i], background));
    nprog = order_progress(progress, ord);
    for (size_t i = 0; i < nprog; i++) {
        bool settled = false;
        json_arr_foreach(results, k, r) settled |= str_eq(json_get_str(r, "id"), json_get_str(ord[i], "id"));
        if (settled) continue;
        tc_view_add(v, progress_node(c, ord[i], background, now));
        agents++;
    }
    free(ord);
    agents_target(v, agents, c->args);
    if (nres) {
        char *summary = run_summary(&t, json_get_int(c->details, "totalDurationMs", 0));
        tc_head_meta(v, summary);
        free(summary);
    }
    json_t *badges = NULL;
    if (background && !c->frozen) add_badge(&badges, "background", NULL);
    if (badges) json_set(tc_view_head(v), "badges", badges);
    if (t.aborted + t.failed) v->tone = "error";
    v->preview = json_str("none");
    char *plain = str_trim(text);
    if (!agents) tc_view_add(v, tc_note_node(*plain ? plain : "No results", "dim"));
    free(plain);
    strvec_t notices = {0};
    notice_lines(text, &notices);
    if (notices.n) {
        char *trailer = strvec_join(&notices, "\n");
        tc_view_add(v, tc_spans_role("omp.tool.stats", tc_spans(trailer, "muted"), "word"));
        free(trailer);
    }
    strvec_free(&notices);
}

static bool task_present(const tc_call_t *c, tc_view_t *v) {
    json_t *facts = json_obj();
    tc_head_str(v, "title", "Task");
    tc_set_copy(facts, "args", c->args);
    if (c->has_result) {
        int64_t now = c->now_ms > 0 ? c->now_ms : now_ms();
        char *text = tc_text_of(c->content);
        if (json_is_arr(json_get(c->details, "results"))) result_view(c, text, now, v);
        else plain_view(c, text, v);
        json_set_str(facts, "text", text);
        tc_set_copy(facts, "details", c->details);
        json_set_int(facts, "nowMs", now);
        json_set_bool(facts, "frozen", c->frozen);
        free(text);
    } else call_view(c->args, v);
    json_set(tc_view_term(v), "task", facts);
    return true;
}

/* ---------- the look ---------- */

/* Identity slots go to agents in the order the expanded card lists them, hidden rows included: omp paints the
 * card's agents before the collapsed cut, so an agent folded into `… N more agents` still takes its slot first */
static void claim_colors(const json_t **v, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (json_get_str(v[i], "id")) (void)tui_agent_color(tui_theme(), json_get_str(v[i], "id"));
}

static void call_paint(const json_t *a, int width, strvec_t *out) {
    char *ov = tc_styled_sym("tool.task", TUI_TC_ACCENT);
    char *agent = json_get_str(a, "agent") ? str_trim(json_get_str(a, "agent")) : NULL;
    tc_status_line_t sl = {.icon_override = ov, .spinner = -1, .title = "Task", .title_slot = -1,
                           .description = agent && *agent ? agent : NULL};
    char *h = tc_status_line(&sl);
    tc_section_t secs[3] = {0};
    size_t ns = 0;
    md_section(json_get_str(a, "context"), width, &secs[ns]);
    if (secs[ns].lines.n) ns++;
    md_section(json_get_str(a, "task"), width, &secs[ns]);
    if (secs[ns].lines.n) ns++;
    /* renderTaskCallLines */
    strvec_t *cl = &secs[ns].lines;
    char *bullet = tc_fg(TUI_TC_DIM, "\xe2\x80\xa2");
    {
        char *nm = json_get_str(a, "name") ? str_trim(json_get_str(a, "name")) : xstrdup("");
        char *id = *nm ? task_id(nm) : xstrdup("");
        char *brief = first_line(json_get_str(a, "task"));
        if (*id || *brief) {
            char *bi = tc_bold(*id ? id : "agent");
            char *ia = tc_fg(TUI_TC_ACCENT, bi);
            sb_t l = SB_INIT;
            sb_appendf(&l, "%s %s", bullet, ia);
            if (*brief) {
                char *pv = preview_line(brief, 64);
                char *m = tc_fg(TUI_TC_MUTED, pv);
                sb_appendf(&l, ": %s", m);
                free(m);
                free(pv);
            }
            char *ab = agent_badge(json_get_str(a, "agent"));
            sb_append(&l, ab);
            free(ab);
            strvec_push_own(cl, sb_detach(&l));
            free(ia);
            free(bi);
        }
        free(brief);
        free(id);
        free(nm);
    }
    const json_t *tasks = json_get_arr(a, "tasks");
    size_t nt = json_len(tasks), cap = MIN(nt, (size_t)4);
    for (size_t i = 0; i < cap; i++) {
        const json_t *it = json_at(tasks, i);
        char *nm = json_get_str(it, "name") ? str_trim(json_get_str(it, "name")) : xstrdup("");
        char *id = *nm ? task_id(nm) : xasprintf("#%zu", i + 1);
        char *bi = tc_bold(id);
        char *ia = tc_fg(TUI_TC_ACCENT, bi);
        sb_t l = SB_INIT;
        sb_appendf(&l, "%s %s", bullet, ia);
        char *brief = first_line(json_get_str(it, "task"));
        if (*brief) {
            char *pv = preview_line(brief, 64);
            char *m = tc_fg(TUI_TC_MUTED, pv);
            sb_appendf(&l, ": %s", m);
            free(m);
            free(pv);
        }
        char *ab = agent_badge(json_get_str(it, "agent"));
        sb_append(&l, ab);
        if (json_get_bool(it, "isolated", false)) {
            char *d = tc_fg(TUI_TC_DIM, " [isolated]");
            sb_append(&l, d);
            free(d);
        }
        strvec_push_own(cl, sb_detach(&l));
        free(ab);
        free(brief);
        free(ia);
        free(bi);
        free(id);
        free(nm);
    }
    if (cap < nt) {
        char *m = tc_more_items((int64_t)(nt - cap), "agent");
        char *d = tc_fg(TUI_TC_DIM, m);
        strvec_push_own(cl, xasprintf("%s %s", bullet, d));
        free(d);
        free(m);
    }
    free(bullet);
    if (cl->n) secs[ns++].separator = true;
    tc_block_t blk = {.header = h, .header_meta = json_get_bool(a, "isolated", false) ? "isolated" : NULL, .state = TC_STATE_PENDING,
                      .sections = secs, .nsections = ns, .width = width, .pad_left = -1, .pad_right = -1,
                      .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    for (size_t i = 0; i < 3; i++) strvec_free(&secs[i].lines);
    free(h);
    free(agent);
    free(ov);
}

static void task_paint(tui_node_t *node, tui_paint_t *cx, tui_block_t *block) {
    tc_facts_t look = tc_facts(node, cx);
    const json_t *facts = tc_look_term(node, "task"), *a = json_get(facts, "args"), *d = json_get(facts, "details");
    strvec_t *out = &block->rows;
    int width = look.width;
    if (!json_get_str(facts, "text")) {
        call_paint(a, width, out);
        return;
    }
    int cw = tc_block_content_width(width, -1, -1);
    char *agent = json_get_str(a, "agent") ? str_trim(json_get_str(a, "agent")) : NULL;
    if (agent && !*agent) {
        free(agent);
        agent = NULL;
    }
    char *text = xstrdup(json_get_str(facts, "text"));
    bool frozen = json_get_bool(facts, "frozen", false);
    tc_section_t secs[3] = {0};
    size_t ns = 0;
    md_section(json_get_str(a, "context"), width, &secs[ns]);
    if (secs[ns].lines.n) ns++;
    md_section(json_get_str(a, "task"), width, &secs[ns]);
    if (secs[ns].lines.n) ns++;
    /* an aborted or synthetic result persists details without `results` (`{}`, `{"__synthetic":true,…}`): it draws as
     * the plain result, its text cleaned (control characters out, tabs as spaces) and home shortened (omp 6c24e5233d,
     * 07d3024a73, 82cb9baeb5) */
    if (!d || !json_is_arr(json_get(d, "results"))) {
        tc_status_line_t sl = {.icon = look.failed ? TC_ST_ERROR : TC_ST_SUCCESS, .spinner = -1, .title = "Task", .title_slot = -1,
                               .description = agent};
        char *h = tc_status_line(&sl);
        char *ct = tc_clean_text(text);
        free(text);
        text = tc_shorten_embedded_paths(ct);
        free(ct);
        if (*text) {
            char *t = tui_truncate_to_width(text, width, NULL);
            strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_DIM, t));
            free(t);
            secs[ns++].separator = true;
        }
        tc_block_t blk = {.header = h, .state = look.failed ? TC_STATE_ERROR : TC_STATE_SUCCESS, .sections = secs, .nsections = ns,
                          .width = width, .pad_left = -1, .pad_right = -1,
                          .border_slot = look.failed ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
        tc_output_block(&blk, out);
        for (size_t i = 0; i < 3; i++) strvec_free(&secs[i].lines);
        free(h);
        free(text);
        free(agent);
        return;
    }
    const json_t *results = json_get_arr(d, "results"), *progress = json_get_arr(d, "progress");
    size_t nres = json_len(results), nprog = json_len(progress);
    const json_t *r;
    tally_t tally = run_tally(results);
    int64_t aborted = tally.aborted, fail = tally.failed, merge = tally.merge_failed, ok = tally.ok, req = tally.requests;
    bool is_error = aborted || fail;
    size_t count = nres ? nres : nprog;
    char *cnt = count ? xasprintf("%zu %s", count, count == 1 ? "agent" : "agents") : NULL;
    const char *meta_label = cnt ? cnt : agent;
    tc_status_t st = look.active ? TC_ST_RUNNING : is_error ? TC_ST_ERROR : merge ? TC_ST_WARNING : TC_ST_SUCCESS;
    /* while agents are in flight the header shows the dispatch glyph, not a spinner */
    char *ov = st == TC_ST_RUNNING ? tc_styled_sym("tool.task", TUI_TC_ACCENT) : NULL;
    const char *m[] = {meta_label};
    tc_status_line_t sl = {.icon = st, .icon_override = ov, .spinner = -1, .title = "Task", .title_slot = -1,
                           .meta = m, .nmeta = meta_label ? 1 : 0};
    char *header = tc_status_line(&sl);
    strvec_t lines = {0};
    int64_t now = json_get_int(facts, "nowMs", 0);
    const json_t **ord = xcalloc(MAX(nprog, nres) + 1, sizeof *ord);
    if (nprog && !nres) {
        size_t n = order_progress(progress, ord);
        claim_colors(ord, n);
        size_t start = look.expanded || n <= 4 ? 0 : n - 4;
        if (start) strvec_push_own(&lines, hidden_progress_line(ord, start));
        for (size_t i = start; i < n; i++) agent_progress(ord[i], look.expanded, cw, frozen, now, &lines);
    } else if (nres) {
        for (size_t i = 0; i < nres; i++) ord[i] = json_at(results, i);
        xqsort(ord, nres, sizeof *ord, cmp_dur);
        claim_colors(ord, nres);
        bool *pick = xcalloc(nres, sizeof(bool));
        size_t picked = 0;
        if (look.expanded || nres <= 4) {
            for (size_t i = 0; i < nres; i++) pick[i] = true;
            picked = nres;
        } else {
            for (size_t i = 0; i < nres && picked < 4; i++)
                if (result_problem(ord[i])) pick[i] = true, picked++;
            for (size_t i = 0; i < nres && picked < 4; i++)
                if (!pick[i]) pick[i] = true, picked++;
        }
        for (size_t i = 0; i < nres; i++)
            if (pick[i]) agent_result(ord[i], look.expanded, cw, &lines);
        if (picked < nres) {
            char *mi = tc_more_items((int64_t)(nres - picked), "agent");
            char *md = tc_fg(TUI_TC_DIM, mi);
            char *hint = tc_expand_hint();
            strvec_push_own(&lines, xasprintf("%s %s", md, hint));
            free(hint);
            free(md);
            free(mi);
        }
        free(pick);
        /* async spawns of a mixed call keep their progress rows, in display order */
        const json_t **live = xcalloc(nprog + 1, sizeof *live);
        size_t nl = order_progress(progress, live), kept = 0;
        for (size_t i = 0; i < nl; i++) {
            bool in = false;
            json_arr_foreach(results, k, r) in |= str_eq(json_get_str(r, "id"), json_get_str(live[i], "id"));
            if (!in) live[kept++] = live[i];
        }
        claim_colors(live, kept);
        for (size_t i = 0; i < kept; i++) agent_progress(live[i], look.expanded, cw, frozen, now, &lines);
        free(live);
        strvec_t parts = {0};
        char buf[64];
        if (aborted) snprintf(buf, sizeof buf, "%lld aborted", (long long)aborted), strvec_push_own(&parts, tc_fg(TUI_TC_ERROR, buf));
        if (ok) snprintf(buf, sizeof buf, "%lld succeeded", (long long)ok), strvec_push_own(&parts, tc_fg(TUI_TC_SUCCESS, buf));
        if (merge) snprintf(buf, sizeof buf, "%lld merge failed", (long long)merge), strvec_push_own(&parts, tc_fg(TUI_TC_WARNING, buf));
        if (fail) snprintf(buf, sizeof buf, "%lld failed", (long long)fail), strvec_push_own(&parts, tc_fg(TUI_TC_ERROR, buf));
        if (req > 0) {
            char *n = fmt_number((double)req, -1);
            char *t = xasprintf("%s req", n);
            strvec_push_own(&parts, tc_fg(TUI_TC_DIM, t));
            free(t);
            free(n);
        }
        char *du = fmt_duration(json_get_int(d, "totalDurationMs", 0));
        strvec_push_own(&parts, tc_fg(TUI_TC_DIM, du));
        free(du);
        char *sep = tc_fg(TUI_TC_DIM, tc_sym("sep.dot"));
        char *j = strvec_join(&parts, sep);
        char *bl = tc_fg(TUI_TC_DIM, tc_sym("format.bracketLeft")), *br = tc_fg(TUI_TC_DIM, tc_sym("format.bracketRight"));
        strvec_push_own(&lines, xasprintf("%s%s%s", bl, j, br));
        free(bl);
        free(br);
        free(j);
        free(sep);
        strvec_free(&parts);
    }
    free(ord);
    tc_state_t state = look.active ? TC_STATE_PENDING : is_error ? TC_STATE_ERROR : merge ? TC_STATE_WARNING : TC_STATE_SUCCESS;
    int border = is_error ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED;
    if (!lines.n) {
        const char *t = strspn(text, " \t\r\n") != strlen(text) ? text : "No results";
        char *tt = tui_truncate_to_width(t, width, NULL);
        strvec_push_own(&secs[ns].lines, tc_fg(TUI_TC_DIM, tt));
        free(tt);
        secs[ns++].separator = true;
    } else {
        /* trailing notices of the fallback text (patches, system notifications) */
        strvec_t notices = {0};
        notice_lines(text, &notices);
        for (size_t i = 0; i < notices.n; i++) strvec_push_own(&lines, tc_fg(TUI_TC_DIM, notices.v[i]));
        strvec_free(&notices);
        size_t skip = 0;
        while (skip < lines.n) {
            char *p = tui_strip_ansi(lines.v[skip]);
            bool blank = strspn(p, " \t") == strlen(p);
            free(p);
            if (!blank) break;
            skip++;
        }
        for (size_t i = skip; i < lines.n; i++) strvec_push(&secs[ns].lines, lines.v[i]);
        if (secs[ns].lines.n) secs[ns++].separator = true;
    }
    tc_block_t blk = {.header = header, .state = state, .sections = secs, .nsections = ns, .width = width, .pad_left = -1,
                      .pad_right = -1, .border_slot = border};
    tc_output_block(&blk, out);
    for (size_t i = 0; i < 3; i++) strvec_free(&secs[i].lines);
    strvec_free(&lines);
    free(header);
    free(ov);
    free(cnt);
    free(text);
    free(agent);
}

void tc_task_init(void) {
    static const tc_presenter_t TASK = {.present = task_present};
    static const tc_look_t LOOK = {.paint = task_paint, .margin = true};
    tc_presenter_define("task", &TASK);
    tc_look_define("task", &LOOK);
}
