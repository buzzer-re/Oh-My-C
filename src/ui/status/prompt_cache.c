/* prompt_cache.c - what the next message finds in the prompt cache, in words: `/session`'s Prompt Cache rows and the hover card of
 * the composer's cache fact (port of omp modes/view-model/status-line/prompt-cache.ts). */
#include "ui/status/status.h"

#include <time.h>

static void month_day_time(int64_t at, int64_t now, sb_t *b) {
    time_t a = (time_t)(at / 1000), n = (time_t)(now / 1000);
    struct tm ta, tn;
    localtime_r(&a, &ta);
    localtime_r(&n, &tn);
    bool same = ta.tm_year == tn.tm_year && ta.tm_yday == tn.tm_yday;
    int h = ta.tm_hour % 12 ? ta.tm_hour % 12 : 12;
    char mon[8] = "";
    strftime(mon, sizeof mon, "%b", &ta);
    if (!same) sb_appendf(b, "%s %d, ", mon, ta.tm_mday);
    sb_appendf(b, "%d:%02d %s", h, ta.tm_min, ta.tm_hour < 12 ? "AM" : "PM");
}

static bool same_day(int64_t at, int64_t now) {
    time_t a = (time_t)(at / 1000), n = (time_t)(now / 1000);
    struct tm ta, tn;
    localtime_r(&a, &ta);
    localtime_r(&n, &tn);
    return ta.tm_year == tn.tm_year && ta.tm_yday == tn.tm_yday;
}

/* relative: ` (in 41 min)` / ` (3 h ago)` / ` (12 days ago)` */
static void relative_span(int64_t at, int64_t now, sb_t *b) {
    int64_t diff = at >= now ? at - now : now - at;
    int64_t minutes = (diff + 30000) / 60000;
    if (minutes == 0) {
        sb_append(b, at >= now ? " (in under a minute)" : " (just now)");
        return;
    }
    char span[32];
    if (minutes < 60) snprintf(span, sizeof span, "%lld min", (long long)minutes);
    else if (minutes < 48 * 60) snprintf(span, sizeof span, "%lld h", (long long)((minutes + 30) / 60));
    else snprintf(span, sizeof span, "%lld days", (long long)((minutes + 12 * 60) / (24 * 60)));
    if (at >= now) sb_appendf(b, " (in %s)", span);
    else sb_appendf(b, " (%s ago)", span);
}

/* Why the next message re-sends the prefix, as one phrase. An expiry says when, unless `now` is 0: the hover card omits it, since
 * the terminal shows the card later without drawing it again. */
static char *cold_reason_text(const cache_status_t *st, int64_t now) {
    const char *k = st->reason;
    sb_t b = SB_INIT;
    if (!strcmp(k, "expired")) {
        sb_append(&b, now ? "expired " : "expired");
        if (now && same_day(st->reason_at, now)) sb_append(&b, "at ");
        if (now) month_day_time(st->reason_at, now, &b), relative_span(st->reason_at, now, &b);
    } else if (!strcmp(k, "refresh-missed")) sb_append(&b, "omp's refresh found the entry gone");
    else if (!strcmp(k, "model") || !strcmp(k, "thinking")) {
        char *f = status_text(st->reason_from ? st->reason_from : ""), *t = status_text(st->reason_to ? st->reason_to : "");
        sb_appendf(&b, "%s changed: %s \xe2\x86\x92 %s", !strcmp(k, "model") ? "model" : "thinking level", f, t);
        free(f);
        free(t);
    } else if (!strcmp(k, "tools")) sb_append(&b, "tool set changed");
    else if (!strcmp(k, "system-prompt")) sb_append(&b, "system prompt changed");
    else if (!strcmp(k, "retention")) sb_append(&b, "cache retention setting changed");
    else if (!strcmp(k, "compaction")) sb_append(&b, "context was compacted");
    return sb_detach(&b);
}

/* resendText: a lapsed entry, a missed refresh, another model or another tool set leaves nothing to read; any other change keeps
 * the cached blocks ahead of it, whose share omp cannot see, so the whole prompt is only the most it re-sends */
static char *resend_text(const cache_status_t *st) {
    char *n = fmt_number((double)st->next_tokens, -1);
    const char *k = st->reason ? st->reason : "";
    bool all = !strcmp(k, "expired") || !strcmp(k, "refresh-missed") || !strcmp(k, "model") || !strcmp(k, "tools");
    char *r = xasprintf("re-sends %s~%s", all ? "" : "up to ", n);
    free(n);
    return r;
}

static void push_row(strvec_t *out, const char *label, char *value, bool warning) {
    strvec_push(out, label);
    strvec_push_own(out, value);
    strvec_push(out, warning ? "w" : "");
}

static void push_warming(const cache_status_t *st, int64_t now, strvec_t *out) {
    if (!st->has_warming) return;
    sb_t b = SB_INIT;
    if (str_eq(st->warming_state, "scheduled")) {
        if (st->next_warm_at < 0) sb_append(&b, "refresh scheduled");
        else {
            sb_append(&b, "next refresh ");
            month_day_time(st->next_warm_at, now, &b);
        }
        if (st->stops_at >= 0) {
            sb_append(&b, ", gives up by ");
            month_day_time(st->stops_at, now, &b);
        }
    } else if (str_eq(st->warming_state, "refreshing")) sb_append(&b, "refreshing now");
    else {
        char *r = st->warming_reason ? status_text(st->warming_reason) : xstrdup("");
        if (*r) sb_appendf(&b, "off: %s", r);
        else sb_append(&b, "off");
        free(r);
    }
    push_row(out, "Warming", sb_detach(&b), false);
}

void ui_prompt_cache_brief(const cache_status_t *st, int64_t now, char *out[2]) {
    if (st->cold) {
        char *why = st->reason ? cold_reason_text(st, 0) : NULL, *resend = resend_text(st);
        out[0] = xasprintf("Not cached%s%s", why ? " \xe2\x80\x94 " : "", why ? why : "");
        out[1] = xasprintf("Next message %s", resend);
        free(why), free(resend);
        return;
    }
    sb_t b = SB_INIT;
    sb_append(&b, st->inferred ? "Likely cached" : "Cached");
    if (st->expires_at < 0) sb_append(&b, ", no expiry");
    else sb_append(&b, " until "), month_day_time(st->expires_at, now, &b);
    out[0] = sb_detach(&b);
    char *reads = fmt_number((double)MIN(st->cached_tokens, st->next_tokens), -1);
    out[1] = xasprintf("Next message reads ~%s from cache", reads);
    free(reads);
}

/* promptCacheDetails: label, value, tone triples, in display order */
void ui_prompt_cache_details(const cache_status_t *st, int64_t now, strvec_t *out) {
    char *tier = st->ttl_ms < 0 ? xstrdup("no expiry") : fmt_duration((double)st->ttl_ms);
    if (st->cold) {
        push_row(out, "State", xstrdup("Not cached"), true);
        if (st->reason) push_row(out, "Why not cached", cold_reason_text(st, now), true);
        push_row(out, "Tier", tier, false);
        push_warming(st, now, out);
        char *rs = resend_text(st);
        push_row(out, "Next message", xasprintf("%s uncached", rs), false);
        free(rs);
        return;
    }
    push_row(out, "State", xstrdup(st->inferred ? "Likely cached" : "Cached"), false);
    if (st->ttl_ms < 0) push_row(out, "Expires", xstrdup("never (the provider keeps it)"), false);
    else {
        sb_t b = SB_INIT;
        int64_t at = st->expires_at;
        month_day_time(at, now, &b);
        relative_span(at, now, &b);
        push_row(out, "Expires", sb_detach(&b), false);
    }
    push_row(out, "Tier", tier, false);
    push_warming(st, now, out);
    int64_t reads = MIN(st->cached_tokens, st->next_tokens);
    char *r = fmt_number((double)reads, -1), *n = fmt_number((double)(st->next_tokens - reads), -1);
    push_row(out, "Next message", xasprintf("reads ~%s from cache, sends ~%s new", r, n), false);
    free(r);
    free(n);
}

