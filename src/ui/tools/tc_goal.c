/* tc_goal.c - goal (port of omp ui/tools/goal.tsx and ui/styles/tools/goal.ts): `Goal set "objective" budget 50K` for a call;
 * a result is a card with the goal's status, its objective, its token and time usage and a completion report. */
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

#include <math.h>

/* cells of the objective a pending call and a card show */
#define CALL_OBJECTIVE 60
#define CARD_OBJECTIVE 100

static const char *op_label(const char *op) {
    if (str_eq(op, "create")) return "set";
    if (str_eq(op, "get")) return "check";
    return op ? op : "?";
}

/* STATUS_STYLE; an unknown status is muted */
static const char *status_style(const char *st) {
    if (str_eq(st, "active")) return "accent strong";
    if (str_eq(st, "complete")) return "success strong";
    if (str_eq(st, "budget-limited")) return "warning strong";
    if (str_eq(st, "dropped")) return "error strong";
    return "muted strong";
}

static tui_tc_t badge_color(const char *style) {
    if (str_starts(style, "accent")) return TUI_TC_ACCENT;
    if (str_starts(style, "success")) return TUI_TC_SUCCESS;
    if (str_starts(style, "warning")) return TUI_TC_WARNING;
    if (str_starts(style, "error")) return TUI_TC_ERROR;
    return TUI_TC_MUTED;
}

/* tokens(): `12K`, `950`, `1.5M` (whole thousands, millions to one decimal) */
static char *goal_tokens(double n) {
    if (n >= 1e6) {
        double m = floor(n / 1e5 + 0.5) / 10;
        return m == floor(m) ? xasprintf("%.0fM", m) : xasprintf("%.1fM", m);
    }
    if (n >= 1000) return xasprintf("%.0fK", floor(n / 1000 + 0.5));
    return xasprintf("%.0f", n);
}

/* duration(): `45s`, `1m15s`, `2h3m` */
static char *goal_duration(double seconds) {
    long long s = (long long)floor(seconds);
    if (s < 60) return xasprintf("%llds", s);
    long long m = s / 60;
    if (m < 60) return xasprintf("%lldm%llds", m, s % 60);
    return xasprintf("%lldh%lldm", m / 60, m % 60);
}

static char *clean_objective(const json_t *o) {
    char *t = tc_replace_tabs(json_get_str(o, "objective")), *r = str_trim(t);
    free(t);
    return r;
}

static void head_part(tc_view_t *v, const char *text, const char *style) {
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(text, style));
}

static json_t *quoted(const char *text) {
    char *q = xasprintf("\"%s\"", text);
    json_t *r = tc_spans(q, "muted");
    free(q);
    return r;
}

/* `950 / 50K tokens (49K left) · 1m15s elapsed` */
static char *usage_text(const json_t *goal) {
    sb_t b = SB_INIT;
    double used = json_get_num(goal, "tokensUsed", 0), seconds = json_get_num(goal, "timeUsedSeconds", 0);
    char *u = goal_tokens(used);
    if (json_get(goal, "tokenBudget")) {
        double budget = json_get_num(goal, "tokenBudget", 0);
        char *t = goal_tokens(budget), *l = goal_tokens(MAX(0, budget - used));
        sb_appendf(&b, "%s / %s tokens (%s left)", u, t, l);
        free(l), free(t);
    } else sb_appendf(&b, "%s tokens", u);
    if (seconds != 0) {
        char *d = goal_duration(seconds);
        sb_appendf(&b, " \xc2\xb7 %s elapsed", d);
        free(d);
    }
    free(u);
    return sb_detach(&b);
}

static bool goal_present(const tc_call_t *c, tc_view_t *v) {
    const char *op = c->has_result && json_get_str(c->details, "op") ? json_get_str(c->details, "op") : json_get_str(c->args, "op");
    json_t *term = tc_view_term(v);
    op = op_label(op);
    json_set_str(term, "look", "goal");
    json_set_str(term, "op", op);
    v->label = tc_spans("Goal", "toolTitle strong");
    head_part(v, op, "muted");
    if (!c->has_result) {
        char *objective = clean_objective(c->args);
        if (*objective) {
            char *q = xasprintf("\"%s\"", objective);
            head_part(v, q, "muted");
            json_set_str(term, "objective", objective);
            free(q);
        }
        if (json_is_num(json_get(c->args, "token_budget"))) {
            char *n = goal_tokens(json_get_num(c->args, "token_budget", 0)), *b = xasprintf("budget %s", n);
            head_part(v, b, "muted");
            json_set_str(term, "budget", b);
            free(b), free(n);
        }
        free(objective);
        return true;
    }
    json_set_bool(term, "result", true);
    if (c->is_error) {
        char *text = tc_result_text(c->content), *clean = tc_clean_text(text), *t = str_trim(clean);
        const char *message = *t ? t : "Goal tool failed";
        v->tone = "error";
        tc_view_add(v, tc_spans_role("omp.tool.error", tc_spans(message, "error"), "word"));
        json_set_str(term, "message", message);
        free(t), free(clean), free(text);
        return true;
    }
    const json_t *goal = json_get_obj(c->details, "goal");
    if (!goal) {
        head_part(v, "no active goal", "muted");
        v->tone = "warning";
        json_set_str(term, "empty", "no active goal");
        return true;
    }
    const char *status = json_get_str(goal, "status") ? json_get_str(goal, "status") : "active";
    const char *report = json_get_str(c->details, "completionBudgetReport");
    char *objective = clean_objective(goal), *usage = usage_text(goal);
    head_part(v, status, status_style(status));
    if (*objective) tc_view_add(v, tc_spans_node(quoted(objective), "word"));
    tc_view_add(v, tc_spans_node(tc_spans(usage, "dim"), "word"));
    if (report && *report) {
        tui_node_t *s = tui_node_new("section");
        tui_node_set_key(s, "report");
        tui_node_set(s, "head", tc_spans("Report", "toolTitle"));
        tui_node_add(s, tc_spans_node(tc_spans(report, "muted"), "word"));
        tc_view_add(v, s);
        json_set_str(term, "report", report);
    }
    json_set_str(term, "objective", objective);
    json_set_str(term, "status", status);
    json_set_str(term, "statusStyle", status_style(status));
    json_set_str(term, "usage", usage);
    free(usage), free(objective);
    return true;
}

/* the objective, quoted, muted and slanted, cut to `max` cells */
static const char *quote_row(tui_paint_t *cx, const char *text, int max) {
    return pt_keep(cx, tc_italic(pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "\"%s\"", pt_cut(cx, text, max, NULL)))));
}

static void goal_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *op = tc_term_str(&p, "op"), *objective = tc_term_str(&p, "objective"), *error = tc_term_str(&p, "message"),
               *empty = tc_term_str(&p, "empty"), *report = tc_term_str(&p, "report");
    tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "Goal", .title_slot = -1, .description = op};
    if (!tc_term_flag(&p, "result") || empty) {
        const char *meta[2];
        if (empty) {
            sl.icon = TC_ST_WARNING;
            meta[sl.nmeta++] = empty;
        } else {
            if (objective) meta[sl.nmeta++] = quote_row(cx, objective, CALL_OBJECTIVE);
            if (tc_term_str(&p, "budget")) meta[sl.nmeta++] = tc_term_str(&p, "budget");
        }
        sl.meta = meta;
        char *h = tc_status_line(&sl);
        tc_push_wrapped(&out->rows, h, p.width);
        free(h);
        return;
    }
    tc_section_t secs[2] = {0};
    size_t ns = 1;
    const char *status = tc_term_str(&p, "status"), *style = tc_term_str(&p, "statusStyle");
    if (error) {
        strvec_t ml = {0};
        sl.icon = TC_ST_ERROR;
        tc_split_lines(error, &ml);
        for (size_t i = 0; i < ml.n; i++) strvec_push(&secs[0].lines, pt_fmt(cx, "%s%s", i ? "" : "  ", pt_fg(cx, TUI_TC_ERROR, ml.v[i])));
        strvec_free(&ml);
    } else {
        sl.icon_override = pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.goal"));
        sl.badge = status;
        sl.badge_slot = badge_color(style ? style : "");
        if (objective && *objective) strvec_push(&secs[0].lines, quote_row(cx, objective, CARD_OBJECTIVE));
        strvec_push(&secs[0].lines, pt_fg(cx, TUI_TC_DIM, tc_term_str(&p, "usage")));
        if (report) {
            strvec_t rl = {0};
            tc_split_lines(report, &rl);
            secs[ns].label = "Report";
            for (size_t i = 0; i < rl.n; i++) strvec_push(&secs[ns].lines, pt_fg(cx, TUI_TC_MUTED, rl.v[i]));
            strvec_free(&rl);
            ns++;
        }
    }
    char *h = tc_status_line(&sl);
    tc_block_t blk = {.header = h, .state = error ? TC_STATE_ERROR : TC_STATE_SUCCESS, .sections = secs, .nsections = ns, .width = p.width,
                      .pad_left = -1, .pad_right = -1, .border_slot = error ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, &out->rows);
    for (size_t i = 0; i < ns; i++) strvec_free(&secs[i].lines);
    free(h);
}

void tc_goal_init(void) {
    static const tc_presenter_t GOAL = {.present = goal_present};
    static const tc_look_t LOOK = {.paint = goal_paint, .margin = true};
    tc_presenter_define("goal", &GOAL);
    tc_look_define("goal", &LOOK);
}
