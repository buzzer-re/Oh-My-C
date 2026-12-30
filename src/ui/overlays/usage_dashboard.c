/* usage_dashboard.c - `/usage` as a sheet of a Tern terminal (port of omp coding-agent/src/ui/overlays/panels/usage-dashboard.tsx and
 * the figures of usage-dashboard-model.ts): a toolbar (Overview/Details, how old the reports are, Refresh), then the Overview (headline
 * figures, a row per provider with quotas, footnotes naming the rest, a year of daily activity) or Details (each provider's limits in a
 * table), and Close. The state and the terminal's page are in ui/usage.c. */
#include "ui/overlays/usage.h"

#include "session/trace.h"

#include <math.h>

#define CALENDAR_WEEKS 53
#define MONTH_DAYS 30
#define SEP " \xc2\xb7 "

static json_t *dim(const char *t) { return msg_span(NULL, t, "dim"); }

static char *line(const char *s) { return usage_one_line(s ? s : ""); }

static json_t *line_str(const char *s) {
    char *one = line(s);
    json_t *out = msg_str(one);
    free(one);
    return out;
}

static tui_node_t *ends(tui_node_t *n, const char *at) {
    tui_node_set_str(n, "truncate", at);
    return n;
}

static tui_node_t *words(tui_node_t *n) {
    tui_node_set_str(n, "wrap", "word");
    return n;
}

static tui_node_t *lay(tui_node_t *n, const char *gap, const char *align) {
    tui_node_set_str(n, "gap", gap);
    tui_node_set_str(n, "align", align);
    return n;
}

static void grow(tui_node_t *parent) { tui_node_set_int(msg_node(parent, "spacer", NULL, NULL), "grow", 1); }

/* a span whose text is printed */
static json_t *spanf(json_t *spans, const char *style, const char *fmt, ...) PRINTF_LIKE(3, 4);
static json_t *spanf(json_t *spans, const char *style, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *t = xvasprintf(fmt, ap);
    va_end(ap);
    spans = msg_span(spans, t, style);
    free(t);
    return spans;
}

static const char *s_of(double n) { return n == 1 ? "" : "s"; }

/* ---------- status ---------- */

static bool is(const char *status, const char *what) { return str_eq(status, what); }

/* pressureTone: none while it only informs */
static const char *pressure(const char *status) { return is(status, "exhausted") ? "error" : is(status, "warning") ? "warning" : NULL; }

static void status_dot(tui_node_t *parent, const char *status) {
    const char *token = is(status, "exhausted") ? "error" : is(status, "warning") ? "warning" : is(status, "ok") ? "success" : "dim";
    const char *label = is(status, "exhausted") ? "Exhausted" : is(status, "warning") ? "Under pressure" : is(status, "ok") ? "OK" : "Unknown";
    tui_node_t *n = msg_spans(parent, NULL, "omp.usage.dot", msg_span(NULL, "\xe2\x97\x8f", token));
    tui_node_set_str(n, "title", label);
    tui_node_set_str(n, "aria", label);
}

/* `62%` and a quiet `left` */
static json_t *left_spans(double fraction, const char *status) {
    const char *tone = is(status, "exhausted") ? "mono error" : is(status, "warning") ? "mono warning" : "mono";
    return msg_span(spanf(NULL, tone, "%.0f%%", MAX(0.0, floor((1 - fraction) * 100 + 0.5))), " left", "dim");
}

static json_t *allowance_spans(const json_t *limit) {
    const char *status = json_get_str(limit, "status");
    char *t = usage_format_allowance(limit);
    json_t *out = msg_span(NULL, t ? t : "", usage_allowance_critical(limit) ? "error" : pressure(status) ? pressure(status) : "success");
    free(t);
    return out;
}

/* a bucket without a fraction: its amount, else exhausted or no data */
static json_t *amount_spans(const char *amount, const char *status) {
    return msg_span(NULL, amount ? amount : is(status, "exhausted") ? "Exhausted" : "No data", pressure(status) ? pressure(status) : "muted");
}

/* ---------- dates and figures ---------- */

static char *short_date(time_t t) { /* `Mon 28 Sep` */
    static const char *const DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    struct tm tm;
    localtime_r(&t, &tm);
    return xasprintf("%s %d %s", DAYS[tm.tm_wday], tm.tm_mday, USAGE_MONTHS[tm.tm_mon]);
}

static char *reset_title(double at_ms) { /* `Resets Tue 14 Nov 2023, 23:13` */
    time_t t = (time_t)(at_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    char *date = short_date(t), *out = xasprintf("Resets %s %d, %02d:%02d", date, tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
    free(date);
    return out;
}

/* `$1,234`, `$84.20`, `$0` */
static char *cost_text(double cost) {
    if (cost <= 0) return xstrdup("$0");
    if (cost < 100) return xasprintf("$%.2f", cost);
    char *whole = usage_fmt_grouped(cost, 0), *out = xasprintf("$%s", whole);
    free(whole);
    return out;
}

static char *requests_text(double n) {
    char *count = usage_fmt_compact(n), *out = xasprintf("%s request%s", count, s_of(n));
    free(count);
    return out;
}

typedef struct {
    time_t date;
    double cost, requests;
} day_t;

typedef struct {
    ucalendar_t calendar;
    upoints_t points;
    bool priced; /* any day is, else the figures count requests */
    day_t month[MONTH_DAYS], busiest;
    double month_cost, month_requests;
    int active_days, longest_streak;
} figures_t;

static day_t day_at(const figures_t *f, time_t date) {
    char iso[11];
    usage_day_iso(date, iso);
    const upoint_t *p = usage_point(&f->points, iso);
    return (day_t){date, p ? p->cost : 0, p ? p->requests : 0};
}

static void figures(const json_t *activity, figures_t *f) {
    memset(f, 0, sizeof *f);
    usage_points(activity, &f->points);
    usage_calendar(&f->points, CALENDAR_WEEKS, time(NULL), &f->calendar);
    f->priced = f->calendar.total_cost > 0;
    for (int i = 0; i < MONTH_DAYS; i++) {
        f->month[i] = day_at(f, usage_day(f->calendar.today, i - MONTH_DAYS + 1));
        f->month_cost += f->month[i].cost;
        f->month_requests += f->month[i].requests;
    }
    int streak = 0;
    for (time_t t = f->calendar.start; t <= f->calendar.today; t = usage_day(t, 1)) {
        day_t d = day_at(f, t);
        if (d.cost <= 0 && d.requests <= 0) {
            streak = 0;
            continue;
        }
        f->active_days++;
        streak++;
        f->longest_streak = MAX(f->longest_streak, streak);
        if (!f->busiest.date || (f->priced ? d.cost > f->busiest.cost : d.requests > f->busiest.requests)) f->busiest = d;
    }
}

/* ---------- parts ---------- */

/* a headline figure; its row is returned, for a chart beside the value */
static tui_node_t *headline(tui_node_t *parent, const char *id, const char *label, json_t *value, json_t *sub, const char *title) {
    tui_node_t *n = msg_node(parent, "col", id, "omp.usage.stat");
    tui_node_set_str(n, "gap", "xs");
    if (title) tui_node_set(n, "title", msg_str(title));
    ends(msg_spans(n, NULL, "omp.usage.stat.label", msg_span(NULL, label, NULL)), "end");
    tui_node_t *figure = lay(msg_node(n, "row", "figure", NULL), "md", "end");
    ends(msg_spans(figure, NULL, "omp.usage.stat.value", value), "end");
    ends(msg_spans(n, NULL, "omp.usage.stat.sub", sub), "end");
    return figure;
}

static tui_node_t *section_head(tui_node_t *parent, const char *title) {
    tui_node_t *n = lay(msg_node(parent, "row", "head", "omp.usage.section"), "sm", "center");
    msg_spans(n, NULL, "omp.usage.section.title", msg_span(NULL, title, NULL));
    grow(n);
    return n;
}

static tui_node_t *spinner(tui_node_t *parent, const char *key, json_t *label) {
    tui_node_t *n = msg_node(parent, "spinner", key, NULL);
    tui_node_set_str(n, "style", "dots");
    tui_node_set(n, "label", label);
    return n;
}

static void head(tui_node_t *parent, const udash_t *d) {
    tui_node_t *n = lay(msg_node(parent, "row", "head", "omp.usage.head"), "md", "center"), *tabs = msg_node(n, "tabs", "tabs", NULL);
    static const char *const TABS[][2] = {{"overview", "Overview"}, {"detail", "Details"}};
    json_t *items = json_arr(), *r;
    for (size_t i = 0; i < ARRAY_LEN(TABS); i++) {
        json_t *it = json_obj();
        json_set_str(it, "id", TABS[i][0]);
        json_set_str(it, "label", TABS[i][1]);
        json_push(items, it);
    }
    tui_node_set(tabs, "items", items);
    tui_node_set_str(tabs, "active", TABS[d->detail][0]);
    tui_node_set_str(tabs, "variant", ov_segmented());
    grow(n);
    tui_node_t *checked = lay(msg_node(n, "row", "checked", NULL), "xs", "baseline");
    tui_node_set_int(checked, "shrink", 1);
    double latest = 0;
    json_arr_foreach(d->reports, i, r) latest = MAX(latest, json_get_num(r, "fetchedAt", 0));
    if (d->refreshing) {
        spinner(checked, NULL, dim("Refreshing\xe2\x80\xa6"));
    } else if (d->refresh_error) {
        char *error = line(d->refresh_error);
        tui_node_t *t = ends(msg_spans(checked, NULL, NULL, spanf(NULL, "warning", "Refresh failed: %s", error)), "end");
        tui_node_set(t, "title", msg_str(error));
        free(error);
    } else if (latest > 0) {
        msg_spans(checked, NULL, NULL, dim("Updated"));
        tui_node_t *age = msg_node(checked, "elapsed", NULL, NULL);
        tui_node_set_int(age, "age", (int64_t)MAX(0.0, (double)now_ms() - latest));
        tui_node_set_str(age, "format", "short");
        msg_spans(checked, NULL, NULL, dim("ago"));
    }
    ov_button(n, "refresh", "Refresh", &(ov_button_t){.title = "Refresh  r", .keycap = "r"});
}

/* ---------- the overview ---------- */

static void quota_stat(tui_node_t *parent, const udash_t *d, const ucard_t *const *framed, size_t n) {
    const ucard_t *card = NULL;
    const uquota_t *row = NULL;
    for (size_t i = 0; i < n; i++)
        for (size_t w = 0; w < framed[i]->windows.n; w++) {
            const uquota_t *q = &framed[i]->windows.v[w];
            if (q->has_f && (!row || q->f > row->f)) card = framed[i], row = q;
        }
    if (!row) {
        headline(parent, "quota", "Tightest quota", dim("\xe2\x80\x94"), dim(d->cards.n ? "Every quota untouched" : "No quotas reported"), NULL);
        return;
    }
    char *label = line(row->label), *where = xasprintf("%s" SEP "%s", label, card->name);
    char *reset = row->has_reset ? reset_title(d->now + row->reset_ms) : NULL, *title = reset ? xasprintf("%s" SEP "%s", where, reset) : xstrdup(where);
    headline(parent, "quota", "Tightest quota", row->allowance ? allowance_spans(row->allowance) : left_spans(row->f, row->status), dim(where), title);
    free(label), free(where), free(reset), free(title);
}

static json_t *amount(const figures_t *f, double cost, double requests) {
    char *t = f->priced ? cost_text(cost) : usage_fmt_compact(requests);
    json_t *out = msg_span(NULL, t, NULL);
    free(t);
    return out;
}

static json_t *counted(const figures_t *f, double requests) {
    char *t = f->priced ? requests_text(requests) : xasprintf("request%s", s_of(requests));
    json_t *out = dim(t);
    free(t);
    return out;
}

static void stats(tui_node_t *parent, const udash_t *d, const ucard_t *const *framed, size_t nframed, const figures_t *f) {
    tui_node_t *n = msg_node(parent, "row", "stats", "omp.usage.stats");
    tui_node_set_bool(n, "wrap", true);
    quota_stat(n, d, framed, nframed);
    if (!f) {
        const char *why = d->activity_error ? "History unavailable" : "Loading\xe2\x80\xa6";
        headline(n, "year", "Past year", dim("\xe2\x80\x94"), dim(why), NULL);
        headline(n, "month", "Last 30 days", dim("\xe2\x80\x94"), dim(why), NULL);
        headline(n, "busiest", "Busiest day", dim("\xe2\x80\x94"), dim(why), NULL);
        return;
    }
    const ucalendar_t *c = &f->calendar;
    headline(n, "year", "Past year", amount(f, c->total_cost, c->total_requests), counted(f, c->total_requests), NULL);
    tui_node_t *figure = headline(n, "month", "Last 30 days", amount(f, f->month_cost, f->month_requests), counted(f, f->month_requests), NULL);
    if (f->month_cost > 0 || f->month_requests > 0) {
        json_t *series = json_arr();
        for (int i = 0; i < MONTH_DAYS; i++) {
            const day_t *day = &f->month[i];
            char *date = short_date(day->date), *cost = cost_text(day->cost), *requests = requests_text(day->requests);
            json_t *x = json_obj();
            json_set_num(x, "value", f->priced ? day->cost : day->requests);
            json_set(x, "title", json_str_own(xasprintf("%s" SEP "%s" SEP "%s", date, cost, requests)));
            json_push(series, x);
            free(date), free(cost), free(requests);
        }
        tui_node_t *spark = msg_node(figure, "chart", "spark", NULL);
        tui_node_set_str(spark, "kind", "spark");
        tui_node_set_str(spark, "token", "accent");
        tui_node_set(spark, "series", series);
    }
    if (!f->busiest.date) {
        headline(n, "busiest", "Busiest day", dim("\xe2\x80\x94"), dim("No activity yet"), NULL);
        return;
    }
    char *date = short_date(f->busiest.date), *requests = requests_text(f->busiest.requests);
    char *sub = f->priced ? xasprintf("%s" SEP "%s", date, requests) : xasprintf("requests" SEP "%s", date);
    headline(n, "busiest", "Busiest day", amount(f, f->busiest.cost, f->busiest.requests), dim(sub), NULL);
    free(date), free(requests), free(sub);
}

static void quota_window(tui_node_t *parent, const udash_t *d, const uquota_t *q, size_t index) {
    char key[32], *label = line(q->label);
    snprintf(key, sizeof key, "w%zu", index);
    tui_node_t *n = lay(msg_node(parent, "row", key, "omp.usage.window"), "md", "center");
    json_t *spans = msg_span(NULL, label, NULL);
    if (q->tag) {
        char *tag = line(q->tag);
        spans = spanf(spans, "dim", " %s", tag);
        free(tag);
    }
    tui_node_set(ends(msg_spans(n, NULL, "omp.usage.label", spans), "end"), "title", msg_str(label));
    free(label);
    if (!q->has_f) {
        ends(msg_spans(n, NULL, "omp.usage.amount", amount_spans(q->used_text, q->status)), "end");
        return;
    }
    tui_node_t *meter = msg_node(n, "meter", NULL, NULL);
    tui_node_set(meter, "value", json_num(MIN(MAX(q->f, 0.0), 1.0)));
    tui_node_set_str(meter, "style", "bar");
    tui_node_set_str(meter, "size", "md");
    tui_node_set_str(meter, "tone",
                     (q->allowance && usage_allowance_critical(q->allowance)) || is(q->status, "exhausted") ? "error"
                     : is(q->status, "warning")                                                            ? "warning"
                     : is(q->status, "ok")                                                                 ? "accent"
                                                                                                           : "muted");
    if (q->allowance) msg_spans(n, NULL, NULL, allowance_spans(q->allowance));
    else msg_spans(n, NULL, "omp.usage.pct", left_spans(q->f, q->status));
    if (!q->has_reset) return;
    char *in = usage_fmt_duration(q->reset_ms), *title = reset_title(d->now + q->reset_ms);
    tui_node_set_str(msg_spans(n, NULL, "omp.usage.reset", spanf(NULL, "dim", "resets in %s", in)), "title", title);
    free(in), free(title);
}

static tui_node_t *meta(tui_node_t *parent, json_t *spans) { return msg_spans(parent, NULL, "omp.usage.provider.meta", spans); }

static const char *missing(const char *provider) { return !strcmp(provider, ULTRA) ? "Usage temporarily unavailable" : "no usage data"; }

/* the banked resets of a provider's accounts, what limits them on hover */
static void resets_meta(tui_node_t *who, const ucard_t *c) {
    char *label = xasprintf("%lld reset%s banked", (long long)c->banked, s_of((double)c->banked));
    sb_t title = SB_INIT;
    sb_append(&title, label);
    if (c->redeemable != c->banked) sb_appendf(&title, SEP "%lld usable now", (long long)c->redeemable);
    if (c->has_exp && c->exp_ms > 0) {
        char *in = usage_fmt_duration(c->exp_ms);
        sb_appendf(&title, SEP "expires in %s", in);
        free(in);
    } else if (c->has_exp) {
        sb_append(&title, SEP "expired");
    }
    if (!c->redeemable && c->reasons.n) {
        char *all = strvec_join(&c->reasons, " \xe2\x80\xa2 "), *one = line(all);
        sb_appendf(&title, SEP "unavailable: %s", one);
        free(all), free(one);
    }
    tui_node_set(meta(who, msg_span(NULL, label, c->redeemable > 0 ? "success" : "warning")), "title", msg_str(sb_cstr(&title)));
    sb_free(&title);
    free(label);
}

static void provider(tui_node_t *parent, const udash_t *d, const ucard_t *c) {
    tui_node_t *n = lay(msg_node(parent, "row", c->provider, "omp.usage.provider"), "lg", "start");
    tui_node_t *who = msg_node(n, "col", "who", "omp.usage.provider.head");
    tui_node_set_str(who, "gap", "xs");
    tui_node_t *name = lay(msg_node(who, "row", "name", NULL), "sm", "center");
    status_dot(name, usage_card_status(c));
    tui_node_set(ends(msg_spans(name, NULL, "omp.usage.provider.name", msg_span(NULL, c->name, NULL)), "end"), "title", msg_str(c->name));
    if (c->accounts > 1) meta(who, spanf(NULL, "dim", "%d accounts", c->accounts));
    if (c->has_resets) resets_meta(who, c);
    for (size_t i = 0; i < c->credits.n; i++) {
        const ucredits_t *k = &c->credits.v[i];
        char *account = line(k->account), *owner = c->accounts > 1 ? xasprintf(SEP "%s", account) : xstrdup("");
        char *title = xasprintf("Purchased credits" SEP "%s%s", k->s.text, owner);
        json_t *spans = msg_span(msg_span(NULL, k->s.brief, k->s.paying ? "warning" : "error"), owner, "muted");
        tui_node_set(words(meta(who, spans)), "title", msg_str(title));
        free(account), free(owner), free(title);
    }
    for (size_t i = 0; i < c->daybreak.n; i++) {
        char *account = line(c->daybreak.v[i]), *title = xasprintf("Daybreak access" SEP "%s", account);
        tui_node_set(ends(meta(who, spanf(NULL, "success", "Daybreak" SEP "%s", account)), "middle"), "title", msg_str(title));
        free(account), free(title);
    }
    for (size_t i = 0; i < c->unavailable.n; i++) {
        char *account = line(c->unavailable.v[i]), *text = xasprintf("%s: %s", account, missing(c->provider));
        tui_node_set(ends(meta(who, msg_span(NULL, text, "warning")), "middle"), "title", msg_str(text));
        free(account), free(text);
    }
    tui_node_t *windows = msg_node(n, "col", "windows", "omp.usage.windows");
    tui_node_set_int(windows, "grow", 1);
    if (c->unlimited) {
        msg_spans(windows, NULL, "omp.usage.none", msg_span(NULL, "No quotas reported", "muted"));
        return;
    }
    for (size_t i = 0; i < c->windows.n && i < CARD_MAX_WINDOWS; i++) quota_window(windows, d, &c->windows.v[i], i);
    if (c->windows.n <= CARD_MAX_WINDOWS) return;
    tui_node_t *more = msg_spans(windows, NULL, "omp.usage.more", spanf(NULL, "dim", "%zu more in Details", c->windows.n - CARD_MAX_WINDOWS));
    char *title = dock_tooltip("Details lists every quota per account", dock_key("tui.select.confirm", "enter"));
    tui_node_set_str(more, "title", title);
    free(title);
}

/* `label  Provider, Provider` */
static void footnote(tui_node_t *parent, const char *id, const char *label, const ucard_t *const *cards, size_t n, const char *title) {
    tui_node_t *row = msg_node(parent, "row", id, "omp.usage.footnote");
    tui_node_set_str(row, "align", "baseline");
    if (title) tui_node_set(row, "title", line_str(title));
    msg_spans(row, NULL, "omp.usage.footnote.k", dim(label));
    sb_t names = SB_INIT;
    for (size_t i = 0; i < n; i++) sb_appendf(&names, "%s%s", i ? ", " : "", cards[i]->name);
    words(msg_spans(row, NULL, NULL, msg_span(NULL, sb_cstr(&names), NULL)));
    sb_free(&names);
}

static void heatmap(tui_node_t *parent, const figures_t *f, const char *summary) {
    const ucalendar_t *c = &f->calendar;
    json_t *cells = json_arr(), *tips = json_arr(), *cols = json_arr(), *rows = json_arr();
    for (int day = 0; day < 7; day++) {
        json_t *levels = json_arr(), *titles = json_arr();
        for (int week = 0; week < c->weeks; week++) {
            int level = c->cells[day][week];
            json_push(levels, level < 0 ? json_null() : json_num(level / 4.0));
            if (level < 0) {
                json_push(titles, json_null());
                continue;
            }
            day_t at = day_at(f, usage_day(c->start, week * 7 + day));
            char *date = short_date(at.date), *tip;
            if (at.cost <= 0 && at.requests <= 0) tip = xasprintf("%s" SEP "No activity", date);
            else tip = xasprintf(at.cost >= 100 ? "%s" SEP "$%.0f" SEP "%.0f request%s" : "%s" SEP "$%.2f" SEP "%.0f request%s", date, at.cost,
                                 at.requests, s_of(at.requests));
            json_push(titles, json_str_own(tip));
            free(date);
        }
        json_push(cells, levels);
        json_push(tips, titles);
        json_push_str(rows, day == 0 ? "M" : day == 2 ? "W" : day == 4 ? "F" : "");
    }
    /* a month's label needs two free columns before the next one */
    for (int week = 0; week < c->weeks; week++) {
        int next = week + 1;
        while (next < c->weeks && !c->month_labels[next]) next++;
        if (!c->month_labels[week] || (next < c->weeks && next - week <= 2)) continue;
        json_t *x = json_obj();
        json_set_int(x, "at", week);
        json_set_str(x, "label", c->month_labels[week]);
        json_push(cols, x);
    }
    tui_node_t *n = msg_node(parent, "chart", "heatmap", NULL);
    tui_node_set_str(n, "kind", "heatmap");
    tui_node_set(n, "cells", cells);
    tui_node_set(n, "cols", cols);
    tui_node_set(n, "rows", rows);
    tui_node_set(n, "tips", tips);
    tui_node_set_str(n, "token", "accent");
    tui_node_set_str(n, "summary", summary);
    tui_node_set_str(n, "size", "md");
}

/* activityErrorDetail: one line, home as `~`, no trailing dots */
static char *error_detail(const char *error) {
    char *one = line(error), *t = msg_trim(one);
    size_t n = strlen(t);
    while (n && t[n - 1] == '.') t[--n] = 0;
    free(one);
    return t;
}

static void activity(tui_node_t *parent, const udash_t *d, const figures_t *f) {
    tui_node_t *n = msg_node(parent, "col", "activity", "omp.usage.activity"), *top = section_head(n, "Activity");
    if (d->syncing && d->activity) {
        spinner(top, NULL, dim("Syncing"));
    } else if (f) {
        struct tm from, to;
        localtime_r(&f->calendar.start, &from);
        localtime_r(&f->calendar.today, &to);
        msg_spans(top, NULL, "omp.usage.section.meta",
                  spanf(NULL, "dim", "%d %s %d \xe2\x80\x93 %d %s %d", from.tm_mday, USAGE_MONTHS[from.tm_mon], from.tm_year + 1900, to.tm_mday,
                        USAGE_MONTHS[to.tm_mon], to.tm_year + 1900));
    }
    if (d->activity_error) {
        char *detail = error_detail(d->activity_error);
        words(msg_spans(n, NULL, "omp.usage.none",
                        *detail ? spanf(NULL, "muted", "Usage history unavailable (%s).", detail) : msg_span(NULL, "Usage history unavailable.", "muted")));
        free(detail);
        return;
    }
    if (!f) {
        spinner(n, "loading", msg_span(NULL, "Loading usage history\xe2\x80\xa6", "muted"));
        return;
    }
    const ucalendar_t *c = &f->calendar;
    char *quiet = xasprintf("No activity in the last %d weeks", CALENDAR_WEEKS), *summary;
    if (c->total_requests > 0 || c->total_cost > 0) {
        char *grouped = usage_fmt_grouped(c->total_cost, 0), *count = usage_fmt_compact(c->total_requests);
        char *cost = c->total_cost >= 1 ? xasprintf("$%s", grouped) : xasprintf("$%.2f", c->total_cost);
        summary = xasprintf("%s" SEP "%s requests" SEP "last %d weeks", cost, count, CALENDAR_WEEKS);
        free(grouped), free(count), free(cost);
    } else {
        summary = xstrdup(quiet);
    }
    heatmap(n, f, summary);
    tui_node_t *foot = lay(msg_node(n, "row", "foot", "omp.usage.activity.foot"), "md", "center");
    ends(msg_spans(foot, NULL, NULL,
                   f->active_days ? spanf(NULL, "dim", "%d active day%s" SEP "longest streak %d day%s", f->active_days, s_of(f->active_days),
                                          f->longest_streak, s_of(f->longest_streak))
                                  : dim(quiet)),
         "end");
    free(quiet), free(summary);
    grow(foot);
    tui_node_t *legend = lay(msg_node(foot, "row", "legend", "omp.usage.legend"), "sm", "center"), *scale;
    msg_spans(legend, NULL, NULL, dim("Less"));
    json_t *levels = json_arr(), *cells = json_arr();
    for (int i = 0; i <= 4; i++) json_push(levels, json_num(i / 4.0));
    json_push(cells, levels);
    scale = msg_node(legend, "chart", "scale", NULL);
    tui_node_set_str(scale, "kind", "heatmap");
    tui_node_set(scale, "cells", cells);
    tui_node_set_str(scale, "token", "accent");
    tui_node_set_str(scale, "size", "md");
    msg_spans(legend, NULL, NULL, dim("More"));
}

typedef struct {
    const ucard_t **v;
    size_t n;
} group_t;

static void footnotes(tui_node_t *parent, const group_t *untouched, const group_t *unreported, const group_t *unmetered) {
    if (untouched->n) footnote(parent, "idle", "Untouched", untouched->v, untouched->n, NULL);
    if (unreported->n) {
        sb_t who = SB_INIT;
        for (size_t i = 0; i < unreported->n; i++)
            for (size_t a = 0; a < unreported->v[i]->unavailable.n; a++)
                sb_appendf(&who, "%s%s (%s)", who.len ? ", " : "", unreported->v[i]->name, unreported->v[i]->unavailable.v[a]);
        char *title = xasprintf("No usage report came back for %s: the sign-in expired, the request failed, or the plan has no quotas", sb_cstr(&who));
        footnote(parent, "unreported", "No usage data", unreported->v, unreported->n, title);
        sb_free(&who);
        free(title);
    }
    if (unmetered->n) {
        sb_t why = SB_INIT;
        for (size_t i = 0; i < unmetered->n; i++)
            for (size_t a = 0; a < unmetered->v[i]->notes.n; a++)
                sb_appendf(&why, "%s%s: %s", why.len ? " \xe2\x80\xa2 " : "", unmetered->v[i]->name, unmetered->v[i]->notes.v[a]);
        footnote(parent, "unmetered", "No quotas reported", unmetered->v, unmetered->n,
                 why.len ? why.s : "These providers report no quota windows to track");
        sb_free(&why);
    }
}

static void overview(tui_node_t *body, const udash_t *d) {
    size_t n = d->cards.n;
    const ucard_t **room = xcalloc(4 * n + 1, sizeof *room);
    group_t framed = {room, 0}, untouched = {room + n, 0}, unreported = {room + 2 * n, 0}, unmetered = {room + 3 * n, 0};
    for (size_t i = 0; i < n; i++) {
        const ucard_t *c = &d->cards.v[i];
        bool shown = c->windows.n || c->has_resets || c->credits.n || c->daybreak.n;
        group_t *g = shown ? (c->idle ? &untouched : &framed) : c->unavailable.n ? &unreported : &unmetered;
        g->v[g->n++] = c;
    }
    size_t notes = untouched.n + unreported.n + unmetered.n;
    figures_t figs, *f = NULL;
    if (d->activity) figures(d->activity, f = &figs);
    if (!framed.n && f && f->calendar.total_cost <= 0 && f->calendar.total_requests <= 0) {
        tui_node_t *empty = lay(msg_node(body, "col", "empty", "omp.usage.empty"), "sm", "center");
        msg_icon(empty, "icon", NULL, "gauge");
        msg_spans(empty, NULL, "omp.usage.empty.title", msg_span(NULL, "No usage yet", NULL));
        words(msg_spans(empty, NULL, "omp.usage.empty.body",
                        msg_span(NULL, "Quotas show here once a signed-in provider reports usage, and the calendar fills in as you work.", "muted")));
        if (notes) {
            tui_node_t *col = msg_node(empty, "col", "footnotes", NULL);
            tui_node_set_str(col, "gap", "xs");
            footnotes(col, &untouched, &unreported, &unmetered);
        }
    } else {
        stats(body, d, framed.v, framed.n, f);
        tui_node_t *quotas = msg_node(body, "col", "quotas", "omp.usage.quotas"), *top = section_head(quotas, "Quotas");
        int accounts = 0;
        for (size_t i = 0; i < framed.n; i++) accounts += framed.v[i]->accounts;
        if (framed.n) {
            char *more = accounts > (int)framed.n ? xasprintf(SEP "%d accounts", accounts) : xstrdup("");
            tui_node_t *t = msg_spans(top, NULL, "omp.usage.section.meta", spanf(NULL, "dim", "%zu provider%s%s", framed.n, s_of((double)framed.n), more));
            tui_node_set_str(t, "title", "Each quota shows the mean across a provider's accounts; it resets with the fullest one");
            free(more);
        }
        for (size_t i = 0; i < framed.n; i++) provider(quotas, d, framed.v[i]);
        if (!framed.n)
            words(msg_spans(quotas, NULL, "omp.usage.none", msg_span(NULL, n ? "Nothing used on any quota yet." : "No usage data available.", "muted")));
        footnotes(quotas, &untouched, &unreported, &unmetered);
        activity(body, d, f);
    }
    if (f) vec_free(&f->points);
    free(room);
}

/* ---------- details ---------- */

/* accountLabel: email, id or project of a report, with its organization */
static char *account_label(const json_t *report, const json_t *limit, size_t index) {
    static const char *const KEYS[] = {"email", "accountId", "projectId"};
    const json_t *md = json_get_obj(report, "metadata");
    const char *id = NULL, *org = json_get_str(md, "orgName");
    for (size_t i = 0; i < ARRAY_LEN(KEYS) && !(id && *id); i++) id = json_get_str(md, KEYS[i]);
    if (!id || !*id) id = json_get_str(json_get_obj(limit, "scope"), "projectId");
    char *own = id && *id ? xstrdup(id) : xasprintf("account %zu", index + 1);
    char *full = org && *org && strcmp(org, own) ? xasprintf("%s (%s)", own, org) : xstrdup(own), *out = line(full);
    free(own), free(full);
    return out;
}

static void fact(json_t *facts, json_t *k, json_t *v) {
    json_t *x = json_obj();
    json_set(x, "k", k);
    json_set(x, "v", v);
    json_push(facts, x);
}

static void reset_fact(json_t *facts, const json_t *report, size_t index, double now) {
    usage_reset_summary_t s;
    if (usage_reset_summary(json_get_obj(report, "resetCredits"), (int64_t)now, &s) && s.banked > 0) {
        json_t *v = spanf(NULL, s.redeemable > 0 ? "success" : "warning", "%lld saved reset%s", (long long)s.banked, s_of((double)s.banked));
        double at;
        if (s.redeemable != s.banked) v = spanf(v, "muted", SEP "%lld usable now", (long long)s.redeemable);
        if (s.soonest_expiry && trace_parse_iso_ms(s.soonest_expiry, &at)) {
            char *in = at > now ? usage_fmt_duration(at - now) : NULL;
            v = in ? spanf(v, "muted", SEP "expires in %s (%.10s)", in, s.soonest_expiry) : spanf(v, "muted", SEP "expired (%.10s)", s.soonest_expiry);
            free(in);
        }
        if (!s.redeemable && s.unavailable_reason) {
            char *why = line(s.unavailable_reason);
            v = spanf(v, "muted", SEP "unavailable: %s", why);
            free(why);
        }
        char *who = account_label(report, json_at(json_get_arr(report, "limits"), 0), index);
        fact(facts, spanf(NULL, "muted", "Resets" SEP "%s", who), v);
        free(who);
    }
    usage_reset_summary_free(&s);
}

typedef struct {
    char *key, *label, *window;
    json_t *rows; /* the cells but `limit` */
} bucket_t;
typedef VEC(bucket_t) buckets_t;

static bucket_t *bucket_of(buckets_t *all, const json_t *limit) {
    char *title = usage_limit_title(limit), *label = line(title);
    const json_t *scope = json_get_obj(limit, "scope"), *window = json_get_obj(limit, "window");
    const char *group = json_get_str(scope, "sharedGroup"), *id = json_get_str(window, "id"), *own = json_get_str(limit, "id");
    if (!id) id = json_get_str(scope, "windowId");
    char *key = group ? xstrdup(group) : xasprintf("%s|%s|%s", label, id ? id : "default", own ? own : "");
    free(title);
    for (size_t i = 0; i < all->n; i++)
        if (!strcmp(all->v[i].key, key)) {
            free(key), free(label);
            return &all->v[i];
        }
    const char *shown = json_get_str(window, "label") ? json_get_str(window, "label") : id;
    bucket_t b = {key, label, shown && usage_window_shown(label, shown) ? line(shown) : NULL, json_arr()};
    vec_push(all, b);
    return &all->v[all->n - 1];
}

static void limits_table(tui_node_t *parent, const json_t *const *reports, size_t n, double now) {
    buckets_t all = {0};
    strvec_t notes = {0};
    json_t *l, *x;
    for (size_t i = 0; i < n; i++)
        json_arr_foreach(json_get_arr(reports[i], "limits"), k, l) {
            bucket_t *b = bucket_of(&all, l);
            const json_t *window = json_get_obj(l, "window");
            const char *status = json_get_str(l, "status"), *named = json_get_str(window, "resetLabel");
            char *who = account_label(reports[i], l, i);
            json_t *cells = json_obj();
            double f, at = json_get_num(window, "resetsAt", 0);
            json_set(cells, "account", msg_span(NULL, who, "muted"));
            if (usage_used_fraction(l, &f)) {
                json_set(cells, "left", left_spans(f, status));
            } else {
                const json_t *one = l;
                char *amount = usage_absolute_only_amount(&one, 1);
                json_set(cells, "left", amount_spans(amount, status));
                free(amount);
            }
            if (at > now) {
                char *in = usage_fmt_duration(at - now);
                json_set(cells, "reset", spanf(NULL, "dim", "%s in %s", named ? named : "resets", in));
                free(in);
            } else {
                json_set_str(cells, "reset", "");
            }
            json_push(b->rows, cells);
            free(who);
            json_arr_foreach(json_get_arr(l, "notes"), q, x) {
                char *note = line(json_sv(x));
                if (!strvec_contains(&notes, note)) strvec_push(&notes, note);
                free(note);
            }
        }
    static const struct {
        const char *id, *head, *align, *truncate;
        int grow, priority;
    } COLS[] = {{"limit", "Limit", NULL, NULL, 1, 4}, {"account", "Account", NULL, "middle", 0, 1}, {"left", "Left", "end", NULL, 0, 3},
                {"reset", "Resets", "end", NULL, 0, 2}};
    json_t *cols = json_arr(), *rows = json_arr();
    for (size_t i = 0; i < ARRAY_LEN(COLS); i++) {
        json_t *c = json_obj();
        json_set_str(c, "id", COLS[i].id);
        json_set_str(c, "head", COLS[i].head);
        if (COLS[i].align) json_set_str(c, "align", COLS[i].align);
        if (COLS[i].truncate) json_set_str(c, "truncate", COLS[i].truncate);
        if (COLS[i].grow) json_set_int(c, "grow", COLS[i].grow);
        json_set_int(c, "priority", COLS[i].priority);
        json_push(cols, c);
    }
    for (size_t i = 0; i < all.n; i++) {
        json_arr_foreach(all.v[i].rows, k, x) { /* the first row of a bucket names it */
            json_t *r = json_obj(), *cells = json_clone(x), *name = json_arr();
            if (!k) name = msg_span(name, all.v[i].label, NULL);
            if (!k && all.v[i].window) name = spanf(name, "dim", " %s", all.v[i].window);
            json_set(cells, "limit", name);
            json_set(r, "id", json_str_own(xasprintf("r%zu", json_len(rows))));
            json_set(r, "cells", cells);
            json_push(rows, r);
        }
        free(all.v[i].key), free(all.v[i].label), free(all.v[i].window);
        json_free(all.v[i].rows);
    }
    vec_free(&all);
    tui_node_t *table = msg_node(parent, "table", "limits", "omp.usage.limits");
    tui_node_set(table, "cols", cols);
    tui_node_set(table, "rows", rows);
    for (size_t i = 0; i < notes.n; i++) words(msg_spans(parent, NULL, NULL, msg_span(NULL, notes.v[i], "muted")));
    strvec_free(&notes);
}

/* each model's share of what a pooled allowance has spent so far: the track is not the monthly cap */
static void model_shares(tui_node_t *parent, const json_t *shares) {
    static const char *const COLORS[] = {"accent", "info", "success", "user", "muted"};
    static const char WHAT[] = "Share of monthly usage by model";
    double total = 0;
    json_t *x, *parts = json_arr();
    json_arr_foreach(shares, i, x) total += json_get_num(x, "usedPercentage", 0);
    if (total <= 0) {
        json_free(parts);
        return;
    }
    tui_node_t *n = msg_node(parent, "col", NULL, NULL), *meter, *legend;
    tui_node_set_str(n, "gap", "xs");
    msg_spans(n, NULL, NULL, dim(WHAT));
    meter = msg_node(n, "meter", NULL, NULL);
    legend = msg_node(n, "row", NULL, NULL);
    tui_node_set_str(legend, "gap", "sm");
    tui_node_set_bool(legend, "wrap", true);
    json_arr_foreach(shares, i, x) {
        double used = json_get_num(x, "usedPercentage", 0);
        const char *token = COLORS[i % ARRAY_LEN(COLORS)];
        char *name = line(json_get_str(x, "modelId")), *label = xasprintf("%s: %.15g%%", name, used);
        json_t *part = json_obj();
        json_set_num(part, "value", used / total);
        json_set_str(part, "token", token);
        json_set(part, "label", msg_str(label));
        json_push(parts, part);
        words(msg_spans(legend, NULL, NULL, msg_span(msg_span(NULL, "\xe2\x97\x8f ", token), label, NULL)));
        free(name), free(label);
    }
    tui_node_set_int(meter, "value", 1);
    tui_node_set(meter, "parts", parts);
    tui_node_set_str(meter, "style", "bar");
    tui_node_set_str(meter, "size", "sm");
    tui_node_set_str(meter, "aria", WHAT);
}

static void detail_report(tui_node_t *parent, const udash_t *d, const json_t *shown, const ucard_t *c) {
    VEC(const json_t *) own = {0};
    json_t *r, *x, *facts = json_arr();
    json_arr_foreach(shown, i, r) if (str_eq(json_get_str(r, "provider"), c->provider)) vec_push(&own, r);
    tui_node_t *n = msg_node(parent, "col", c->provider, "omp.usage.report");
    tui_node_set_str(n, "gap", "sm");
    tui_node_t *top = lay(msg_node(n, "row", "head", "omp.usage.report.head"), "sm", "baseline");
    status_dot(top, usage_card_status(c));
    ends(msg_spans(top, NULL, "omp.usage.provider.name", msg_span(NULL, c->name, NULL)), "end");
    if (c->accounts > 1) meta(top, spanf(NULL, "dim", "%d accounts", c->accounts));
    for (size_t i = 0; i < c->unavailable.n; i++) {
        char *account = line(c->unavailable.v[i]);
        words(msg_spans(n, NULL, NULL, spanf(NULL, "muted", "%s: %s", account, missing(c->provider))));
        free(account);
    }
    if (c->notes.n) {
        char *all = strvec_join(&c->notes, " \xe2\x80\xa2 ");
        fact(facts, msg_span(NULL, "Notes", "muted"), line_str(all));
        free(all);
    }
    size_t limits = 0;
    json_t *peers = json_arr();
    for (size_t i = 0; i < own.n; i++) json_push(peers, json_clone(own.v[i]));
    for (size_t i = 0; i < own.n; i++) {
        usage_credits_summary_t s;
        if (usage_credits_summary(json_get_obj(own.v[i], "credits"), &s)) {
            char *raw = usage_credit_account(own.v[i], peers, i), *who = line(raw);
            fact(facts, spanf(NULL, "muted", "Credits" SEP "%s", who), msg_span(NULL, s.text, s.paying ? "warning" : s.stopped ? "error" : "muted"));
            free(raw), free(who);
        }
        usage_credits_summary_free(&s);
    }
    json_free(peers);
    for (size_t i = 0; i < own.n; i++) {
        reset_fact(facts, own.v[i], i, d->now);
        limits += json_len(json_get_arr(own.v[i], "limits"));
    }
    if (json_len(facts)) {
        tui_node_t *kv = msg_node(n, "kv", "facts", "omp.usage.facts");
        tui_node_set(kv, "items", facts);
        tui_node_set_str(kv, "layout", "grid");
    } else {
        json_free(facts);
    }
    if (!strcmp(c->provider, ULTRA)) {
        for (size_t i = 0; i < c->windows.n; i++) {
            char key[32];
            snprintf(key, sizeof key, "account%zu", i);
            tui_node_t *col = msg_node(n, "col", key, NULL);
            quota_window(col, d, &c->windows.v[i], i);
            if ((x = json_get_arr(c->windows.v[i].allowance, "modelUsages"))) model_shares(col, x);
        }
    } else if (limits) {
        limits_table(n, own.v, own.n, d->now);
    } else if (!c->unavailable.n) {
        ends(msg_spans(n, NULL, NULL, msg_span(NULL, "No quotas reported", "muted")), "end");
    }
    vec_free(&own);
}

static void details(tui_node_t *body, const udash_t *d) {
    if (!d->cards.n) msg_spans(body, NULL, "omp.usage.none", msg_span(NULL, "No usage data available.", "muted"));
    json_t *shown = usage_collapse_shared(d->reports);
    usage_bind_exhausted(shown);
    for (size_t i = 0; i < d->cards.n; i++) detail_report(body, d, shown, &d->cards.v[i]);
    json_free(shown);
}

/* ---------- the sheet ---------- */

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    udash_t *d = ud;
    if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        bool detail = str_eq(ev->item, "detail");
        if (!detail && !str_eq(ev->item, "overview")) return false;
        if (detail != d->detail) udash_view(d, detail);
    } else if (dock_click(ev, "refresh")) {
        udash_refresh(d);
    } else if (dock_click(ev, "close")) {
        udash_close(d);
        return true;
    } else {
        return false;
    }
    tui_component_request_render(&d->base);
    return true;
}

tui_node_t *udash_sheet(const udash_t *d) {
    tui_node_t *sheet = ov_sheet("omp.overlay.usage", NULL), *col = msg_node(sheet, "col", NULL, NULL);
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set_str(sheet, "head", "Usage");
    tui_node_set_str(col, "gap", "lg");
    head(col, d);
    tui_node_t *body = msg_node(col, "col", d->detail ? "detail" : "overview", "omp.usage.body");
    tui_node_set_str(body, "gap", "lg");
    tui_node_set_scroll(body, d->scrolled);
    if (d->detail) details(body, d);
    else overview(body, d);
    tui_node_t *actions = ov_actions(col);
    if (d->detail) ov_button(actions, "close", "Close", NULL);
    else ov_close_button(actions);
    return sheet;
}

static tui_node_t *describe(tui_component_t *c) {
    if (!tui_native_rendering()) return NULL;
    tui_node_t *sheet = udash_sheet((udash_t *)c);
    ov_handle(sheet, c, on_event);
    return sheet;
}

static uint64_t version(tui_component_t *c, int width) {
    UNUSED(width);
    return tui_native_rendering() ? ((udash_t *)c)->rev + 1 : 0;
}

void udash_native(udash_t *d) {
    d->base.describe = describe;
    d->base.version = version;
}
