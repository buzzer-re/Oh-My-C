/* schedule.c - /schedule'd prompts (port of omp session/scheduled-prompts.ts). See schedule.h. */
#include "coding/schedule.h"

#include "ai/anthropic_slow.h"
#include "config/usage.h"
#include "session/session.h"
#include "tui/ansi.h"

#include <ctype.h>
#include <math.h>
#include <time.h>

void sched_free(sched_t *s) {
    for (size_t i = 0; i < s->prompts.n; i++) free(s->prompts.v[i].text);
    vec_free(&s->prompts);
    s->next_id = 1;
}

static int by_soonest(const void *a, const void *b) {
    const sched_prompt_t *x = a, *y = b;
    if (x->due_at != y->due_at) return x->due_at < y->due_at ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

static bool num_int(const json_t *v, int64_t *out) {
    if (!json_is_num(v)) return false;
    *out = v->is_int ? v->u.num.i : (int64_t)v->u.num.d;
    return v->is_int || (isfinite(v->u.num.d) && floor(v->u.num.d) == v->u.num.d);
}

static bool num_finite(const json_t *v, int64_t *out) {
    if (!json_is_num(v)) return false;
    if (v->is_int) *out = v->u.num.i;
    else {
        if (!isfinite(v->u.num.d)) return false;
        *out = (int64_t)v->u.num.d;
    }
    return true;
}

void sched_load(sched_t *s, const app_t *a) {
    sched_free(s);
    s->next_id = 1;
    const json_t *entries = a && a->session ? a->session->entries : NULL;
    for (size_t i = json_len(entries); i-- > 0;) {
        const json_t *e = json_at(entries, i);
        if (!str_eq(json_get_str(e, "type"), "custom") || !str_eq(json_get_str(e, "customType"), SCHEDULED_PROMPTS_CUSTOM_TYPE))
            continue;
        const json_t *d = json_get(e, "data"), *p;
        int64_t highest = 0;
        json_arr_foreach(json_get_arr(d, "prompts"), k, p) {
            sched_prompt_t sp = {0};
            if (!num_int(json_get(p, "id"), &sp.id) || !json_is_str(json_get(p, "text")) ||
                !num_finite(json_get(p, "dueAt"), &sp.due_at) || !num_finite(json_get(p, "createdAt"), &sp.created_at))
                continue;
            sp.text = xstrdup(json_get_str(p, "text"));
            if (sp.id > highest) highest = sp.id;
            vec_push(&s->prompts, sp);
        }
        int64_t next;
        s->next_id = num_int(json_get(d, "nextId"), &next) ? MAX(next, highest + 1) : highest + 1;
        break;
    }
    if (s->prompts.n) xqsort(s->prompts.v, s->prompts.n, sizeof *s->prompts.v, by_soonest);
}

static void persist(sched_t *s, app_t *a) {
    if (!a || !a->session) return;
    json_t *d = json_obj(), *arr = json_arr();
    json_set_int(d, "nextId", s->next_id);
    for (size_t i = 0; i < s->prompts.n; i++) {
        json_t *p = json_obj();
        json_set_int(p, "id", s->prompts.v[i].id);
        json_set_str(p, "text", s->prompts.v[i].text);
        json_set_int(p, "dueAt", s->prompts.v[i].due_at);
        json_set_int(p, "createdAt", s->prompts.v[i].created_at);
        json_push(arr, p);
    }
    json_set(d, "prompts", arr);
    session_append_custom(a->session, SCHEDULED_PROMPTS_CUSTOM_TYPE, d);
    /* a fresh session is written lazily at its first answer: a prompt scheduled before one must survive a quit */
    if (s->prompts.n && a->session->persist) session_ensure_on_disk(a->session);
}

const sched_prompt_t *sched_add(sched_t *s, app_t *a, const char *text, int64_t due_at) {
    sched_prompt_t p = {s->next_id++, xstrdup(text), due_at, now_ms()};
    int64_t id = p.id;
    vec_push(&s->prompts, p);
    xqsort(s->prompts.v, s->prompts.n, sizeof *s->prompts.v, by_soonest);
    persist(s, a);
    for (size_t i = 0; i < s->prompts.n; i++)
        if (s->prompts.v[i].id == id) return &s->prompts.v[i];
    return NULL;
}

bool sched_cancel(sched_t *s, app_t *a, int64_t id) {
    for (size_t i = 0; i < s->prompts.n; i++) {
        if (s->prompts.v[i].id != id) continue;
        free(s->prompts.v[i].text);
        memmove(&s->prompts.v[i], &s->prompts.v[i + 1], (s->prompts.n - i - 1) * sizeof *s->prompts.v);
        s->prompts.n--;
        persist(s, a);
        return true;
    }
    return false;
}

size_t sched_cancel_all(sched_t *s, app_t *a) {
    size_t n = s->prompts.n;
    if (!n) return 0;
    for (size_t i = 0; i < n; i++) free(s->prompts.v[i].text);
    s->prompts.n = 0;
    persist(s, a);
    return n;
}

void sched_pop(sched_t *s, app_t *a) {
    if (!s->prompts.n) return;
    free(s->prompts.v[0].text);
    memmove(&s->prompts.v[0], &s->prompts.v[1], (s->prompts.n - 1) * sizeof *s->prompts.v);
    s->prompts.n--;
    persist(s, a);
}

int sched_parse(const char *args, char **when, char **rest) {
    *when = *rest = NULL;
    char *t = str_trim(args ? args : "");
    size_t split = strcspn(t, " \t\r\n\v\f");
    char *head = xstrndup(t, split), *r = str_trim(t + split);
    free(t);
    char *lh = xstrdup(head);
    for (char *p = lh; *p; p++) *p = (char)tolower((unsigned char)*p);
    int kind;
    if (!*head || !strcmp(lh, "list")) {
        kind = 0;
        free(head), free(r);
    } else if (!strcmp(lh, "cancel")) {
        kind = 1;
        free(head);
        *rest = r;
    } else {
        kind = 2;
        *when = head;
        *rest = r;
    }
    free(lh);
    return kind;
}

/* DURATION: ^(?:(\d+)d)?(?:(\d+)h)?(?:(\d+)m)?(?:(\d+)s)?$ */
static bool parse_duration(const char *t, int64_t *ms) {
    static const struct {
        char unit;
        int64_t mult;
    } U[] = {{'d', 86400000}, {'h', 3600000}, {'m', 60000}, {'s', 1000}};
    const char *p = t;
    int64_t total = 0;
    size_t u = 0;
    while (*p) {
        if (!isdigit((unsigned char)*p)) return false;
        int64_t n = 0;
        while (isdigit((unsigned char)*p)) {
            if (n > INT64_MAX / 10 - 10) return false;
            n = n * 10 + (*p++ - '0');
        }
        while (u < ARRAY_LEN(U) && U[u].unit != *p) u++;
        if (u == ARRAY_LEN(U)) return false;
        total += n * U[u].mult;
        p++, u++;
    }
    *ms = total;
    return true;
}

int sched_resolve_when(const char *when, int64_t now, int64_t reset_at_ms, int64_t *due_at, char **err) {
    *err = NULL;
    char *tt = str_trim(when ? when : "");
    for (char *p = tt; *p; p++) *p = (char)tolower((unsigned char)*p);
    int rc = -1;
    int64_t ms;
    if (!strcmp(tt, "reset") || !strcmp(tt, "limit")) {
        if (reset_at_ms <= now)
            *err = xstrdup("omc does not know when the current provider's rate limit resets. Use a duration (2h30m) or a "
                           "clock time (14:05).");
        else {
            *due_at = reset_at_ms + SCHEDULE_RESET_GRACE_MS;
            rc = 0;
        }
    } else if (*tt && parse_duration(tt, &ms)) {
        if (ms > 0) {
            *due_at = now + ms;
            rc = 0;
        } else *err = xstrdup("A duration must be longer than zero.");
    } else {
        /* CLOCK: ^(\d{1,2})(?::(\d{2}))?\s*(am|pm)?$; a bare number is ambiguous */
        const char *p = tt;
        int hour = 0, minute = 0, digits = 0;
        bool has_min = false, has_mer = false, pm = false, ok = true;
        while (isdigit((unsigned char)*p) && digits < 3) hour = hour * 10 + (*p++ - '0'), digits++;
        if (digits < 1 || digits > 2) ok = false;
        if (ok && *p == ':') {
            p++;
            if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1])) {
                minute = (p[0] - '0') * 10 + (p[1] - '0');
                p += 2;
                has_min = true;
            } else ok = false;
        }
        while (ok && isspace((unsigned char)*p)) p++;
        if (ok && (!strcmp(p, "am") || !strcmp(p, "pm"))) {
            has_mer = true;
            pm = p[0] == 'p';
            p += 2;
        }
        if (ok && !*p && (has_min || has_mer)) {
            bool valid = true;
            if (has_mer) {
                if (hour < 1 || hour > 12) valid = false;
                else hour = hour % 12 + (pm ? 12 : 0);
            }
            if (!valid || hour > 23 || minute > 59) *err = xasprintf("\"%s\" is not a valid clock time.", when);
            else {
                time_t base = (time_t)(now / 1000);
                struct tm tm;
                localtime_r(&base, &tm);
                tm.tm_hour = hour, tm.tm_min = minute, tm.tm_sec = 0, tm.tm_isdst = -1;
                int64_t at = (int64_t)mktime(&tm) * 1000;
                if (at <= now) { /* the next day's date first, then the time: a DST change keeps the wall clock */
                    localtime_r(&base, &tm);
                    tm.tm_mday += 1;
                    tm.tm_hour = hour, tm.tm_min = minute, tm.tm_sec = 0, tm.tm_isdst = -1;
                    at = (int64_t)mktime(&tm) * 1000;
                }
                *due_at = at;
                rc = 0;
            }
        } else {
            *err = xasprintf("Unknown time \"%s\". Use a duration (2h30m), a clock time (14:05) or reset.", when);
        }
    }
    free(tt);
    return rc;
}

/* countdown: whole minutes above one, whole seconds below */
static char *countdown(int64_t ms) {
    if (ms >= 60000) return usage_fmt_duration((double)(((ms + 59999) / 60000) * 60000));
    return xasprintf("%llds", (long long)((ms + 999) / 1000));
}

static char *when_label(int64_t due_at, int64_t now) {
    int64_t remaining = due_at - now;
    if (remaining <= 0) return xstrdup("sending");
    char *clock = anthropic_slow_reset_clock((due_at + 500) / 1000), *cd = countdown(remaining);
    char *r = xasprintf("%s (in %s)", clock, cd);
    free(clock), free(cd);
    return r;
}

char *sched_format_list(const sched_t *s, int64_t now) {
    if (!s->prompts.n) return xstrdup("No scheduled prompts. Schedule one with /schedule <2h30m|14:05|reset> <prompt>.");
    sb_t b = SB_INIT;
    for (size_t i = 0; i < s->prompts.n; i++) {
        const sched_prompt_t *p = &s->prompts.v[i];
        char *when = when_label(p->due_at, now);
        sb_t one = SB_INIT; /* singleLine(sanitizeText(text)).trim() */
        bool sp = false;
        for (const char *c = p->text; *c; c++) {
            unsigned char ch = (unsigned char)*c;
            if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') sp = one.len > 0;
            else if (ch < 0x20 || ch == 0x7f) continue;
            else {
                if (sp) sb_putc(&one, ' ');
                sp = false;
                sb_putc(&one, (char)ch);
            }
        }
        char *preview = tui_truncate_to_width(sb_cstr(&one), 80, "\xe2\x80\xa6");
        sb_appendf(&b, "#%lld  %s  %s\n", (long long)p->id, when, preview);
        free(when), free(preview);
        sb_free(&one);
    }
    sb_append(&b, "\nCancel one with /schedule cancel <id>, or all with /schedule cancel all.");
    return sb_detach(&b);
}

char *sched_format_status(const sched_t *s, int64_t now) {
    if (!s->prompts.n) return NULL;
    char *when = when_label(s->prompts.v[0].due_at, now);
    char *r = s->prompts.n == 1 ? xasprintf("scheduled %s", when) : xasprintf("%zu scheduled \xc2\xb7 next %s", s->prompts.n, when);
    free(when);
    return r;
}

int64_t sched_status_refresh_ms(const sched_t *s, int64_t now) {
    if (!s->prompts.n) return -1;
    int64_t remaining = s->prompts.v[0].due_at - now;
    if (remaining <= 0) return -1;
    int64_t unit = remaining > 60000 ? 60000 : 1000;
    return remaining % unit ? remaining % unit : unit;
}

char *sched_format_confirmation(const sched_prompt_t *p, int64_t now) {
    char *clock = anthropic_slow_reset_clock((p->due_at + 500) / 1000), *cd = countdown(p->due_at - now);
    char *r = xasprintf("Scheduled prompt #%lld for %s (in %s).", (long long)p->id, clock, cd);
    free(clock), free(cd);
    return r;
}

char *sched_cancel_reply(sched_t *s, app_t *a, const char *target) {
    if (str_eq(target, "all")) {
        size_t n = sched_cancel_all(s, a);
        return n ? xasprintf("Cancelled %zu scheduled prompt%s.", n, n == 1 ? "" : "s") : xstrdup("No scheduled prompts to cancel.");
    }
    const char *t = target && *target == '#' ? target + 1 : target;
    char *end = NULL;
    long long id = t && *t ? strtoll(t, &end, 10) : 0;
    if (!t || !*t || (end && *end)) return xstrdup("Usage: /schedule cancel <id>|all");
    return sched_cancel(s, a, id) ? xasprintf("Cancelled scheduled prompt #%lld.", id)
                                  : xasprintf("No scheduled prompt #%lld; /schedule lists them.", id);
}
