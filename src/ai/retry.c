/*
 * retry.c - transport retry helpers shared by the providers:
 *   ai_extract_retry_hint        pi-utils fetch-retry.ts extractRetryHint
 *   ai_retry_after_from_headers  pi-ai utils/retry-after.ts getRetryAfterMsFromHeaders
 *   ai_should_retry_verdict      pi-ai utils/retry-after.ts getShouldRetryFromHeaders
 *   ai_provider_retryable_error  pi-ai error/retryable.ts isProviderRetryableError (substring port of its patterns)
 *   ai_replay_safe_stream        pi-ai utils/empty-completion-retry.ts withReplaySafeStreamRetry
 * The fetch loop itself (fetchWithRetry / anthropic-client.ts) is stream_post_url in ai_common.c.
 */
#define _GNU_SOURCE
#include "ai.h"

#include <ctype.h>
#include <math.h>
#include <strings.h>
#include <time.h>

/* ---------- retry hints ---------- */

/* JS Number(): the whole (trimmed) string is a finite number ("" reads as 0) */
static bool js_number(const char *v, double *out) {
    if (!v) return false;
    while (*v == ' ' || *v == '\t') v++;
    if (!*v) {
        *out = 0;
        return true;
    }
    char *end;
    double d = strtod(v, &end);
    while (*end == ' ' || *end == '\t') end++;
    if (*end || end == v || !isfinite(d)) return false;
    *out = d;
    return true;
}

/* ---------- retry-after date forms (fetch-retry.ts HTTP_DATE / ASCTIME_DATE / ISO_RETRY_DATE patterns) ---------- */

static const char *const WDAY3[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
static const char *const WDAY_FULL[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
static const char *const MON3[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static bool word_ch(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* the first of `list` that p starts with (case-insensitive): the end past it and its index, else NULL */
static const char *one_of(const char *p, const char *const *list, int n, int *idx) {
    for (int i = 0; p && i < n; i++) {
        size_t l = strlen(list[i]);
        if (!strncasecmp(p, list[i], l)) {
            if (idx) *idx = i;
            return p + l;
        }
    }
    return NULL;
}
/* [ \t]+ */
static const char *blanks1(const char *p) {
    if (!p || (*p != ' ' && *p != '\t')) return NULL;
    while (*p == ' ' || *p == '\t') p++;
    return p;
}
/* \d{min,max} (greedy) */
static const char *ndigits(const char *p, int min, int max, int *v) {
    if (!p) return NULL;
    int n = 0, x = 0;
    while (n < max && isdigit((unsigned char)p[n])) x = x * 10 + (p[n++] - '0');
    if (n < min) return NULL;
    *v = x;
    return p + n;
}
static const char *lit(const char *p, char c) { return p && *p == c ? p + 1 : NULL; }
/* \d{2}:\d{2}:\d{2} */
static const char *hms(const char *p, int *h, int *mi, int *s) {
    p = ndigits(p, 2, 2, h);
    p = ndigits(lit(p, ':'), 2, 2, mi);
    return ndigits(lit(p, ':'), 2, 2, s);
}
/* Date.UTC for checked fields (epoch ms), or -1 when a field is out of range */
static int64_t civil_ms(int Y, int Mo, int D, int h, int mi, int s) {
    if (Mo < 1 || Mo > 12 || D < 1 || D > 31 || h > 24 || mi > 59 || s > 59 || (h == 24 && (mi || s))) return -1;
    struct tm tm = {.tm_year = Y - 1900, .tm_mon = Mo - 1, .tm_mday = D, .tm_hour = h, .tm_min = mi, .tm_sec = s};
    return (int64_t)timegm(&tm) * 1000;
}

/* HTTP_DATE_PATTERN at p (IMF-fixdate with GMT/UTC/±hhmm, or RFC 850 with GMT/UTC): the end past it, else NULL */
static const char *http_date_at(const char *p, int64_t *ms) {
    int wd, mo, D, Y, h, mi, s;
    const char *q = one_of(p, WDAY3, 7, &wd);
    if ((q = blanks1(lit(q, ','))) && (q = blanks1(ndigits(q, 1, 2, &D))) && (q = blanks1(one_of(q, MON3, 12, &mo))) &&
        (q = blanks1(ndigits(q, 4, 4, &Y))) && (q = blanks1(hms(q, &h, &mi, &s)))) {
        int off = 0;
        const char *z = one_of(q, (const char *const[]){"GMT", "UTC"}, 2, NULL);
        int zh;
        if (!z && (*q == '+' || *q == '-') && (z = ndigits(q + 1, 4, 4, &zh))) off = (zh / 100 * 60 + zh % 100) * (*q == '-' ? -1 : 1);
        if (z && !word_ch(*z)) {
            int64_t t = civil_ms(Y, mo + 1, D, h, mi, s);
            *ms = t < 0 ? -1 : t - (int64_t)off * 60000;
            return z;
        }
    }
    q = one_of(p, WDAY_FULL, 7, &wd);
    if ((q = blanks1(lit(q, ','))) && (q = lit(ndigits(q, 1, 2, &D), '-')) && (q = lit(one_of(q, MON3, 12, &mo), '-')) &&
        (q = blanks1(ndigits(q, 2, 4, &Y))) && (q = blanks1(hms(q, &h, &mi, &s)))) {
        const char *z = one_of(q, (const char *const[]){"GMT", "UTC"}, 2, NULL);
        if (z && !word_ch(*z)) {
            if (Y < 50) Y += 2000; /* the JS date parser's two-digit years */
            else if (Y < 100) Y += 1900;
            *ms = civil_ms(Y, mo + 1, D, h, mi, s);
            return z;
        }
    }
    return NULL;
}

/* ASCTIME_DATE_PATTERN at p ("Sun Nov  6 08:49:37 1994", zoneless: always GMT) */
static const char *asctime_at(const char *p, int64_t *ms) {
    int wd, mo, D, Y, h, mi, s;
    const char *q = blanks1(one_of(p, WDAY3, 7, &wd));
    if ((q = blanks1(one_of(q, MON3, 12, &mo))) && (q = blanks1(ndigits(q, 1, 2, &D))) && (q = blanks1(hms(q, &h, &mi, &s))) &&
        (q = ndigits(q, 4, 4, &Y)) && !word_ch(*q)) {
        *ms = civil_ms(Y, mo + 1, D, h, mi, s);
        return q;
    }
    return NULL;
}

/* the lookahead ending a body retry-after value: `$|[\s,;"')\]}]|\.(?:\s|$)` */
static bool value_end(const char *p) {
    return !*p || isspace((unsigned char)*p) || strchr(",;\"')]}", *p) || (*p == '.' && (!p[1] || isspace((unsigned char)p[1])));
}

/* ISO_RETRY_DATE_PATTERN at p: a date, or a date and time (`T` or space) with an optional fraction and offset, before
 * value_end (the regex backtracks to shorter forms). *naive: a time without an offset. */
static const char *iso_date_at(const char *p, int64_t *ms, bool *naive) {
    int Y, Mo, D, h, mi, s;
    const char *d = ndigits(lit(ndigits(lit(ndigits(p, 4, 4, &Y), '-'), 2, 2, &Mo), '-'), 2, 2, &D);
    if (!d) return NULL;
    const char *t = (*d == 'T' || *d == 't' || *d == ' ') ? hms(d + 1, &h, &mi, &s) : NULL;
    if (t) {
        const char *f = t;
        if (*f == '.' && isdigit((unsigned char)f[1]))
            for (f++; isdigit((unsigned char)*f); f++) {}
        int zh, zm, off = 0;
        const char *z = NULL;
        if (*f == 'Z' || *f == 'z') z = f + 1;
        else if ((*f == '+' || *f == '-') && (z = ndigits(f + 1, 2, 2, &zh))) {
            z = ndigits(*z == ':' ? z + 1 : z, 2, 2, &zm);
            if (z) off = (zh * 60 + zm) * (*f == '-' ? -1 : 1);
        }
        const char *end = z && value_end(z) ? z : value_end(f) ? f : NULL;
        if (end) {
            *naive = end != z;
            int64_t v = civil_ms(Y, Mo, D, h, mi, s);
            if (v >= 0 && f > t + 1) { /* the fraction's milliseconds */
                double frac = strtod(t, NULL);
                v += (int64_t)floor(frac * 1000);
            }
            *ms = v < 0 ? -1 : v - (end == z ? (int64_t)off * 60000 : 0);
            return end;
        }
    }
    if (!value_end(d)) return NULL;
    *naive = false; /* a date-only stamp is UTC midnight */
    *ms = civil_ms(Y, Mo, D, 0, 0, 0);
    return d;
}

/* parseHttpDateMs / Date.parse for a header value: epoch ms or -1 */
static int64_t http_date_ms(const char *v) {
    if (!v) return -1;
    while (isspace((unsigned char)*v)) v++;
    size_t n = strlen(v);
    while (n && isspace((unsigned char)v[n - 1])) n--;
    char *t = xstrndup(v, n);
    int64_t ms = -1;
    bool naive;
    const char *e = http_date_at(t, &ms);
    if (!e || *e) e = asctime_at(t, &ms);
    if (!e || *e) e = iso_date_at(t, &ms, &naive);
    bool whole = e && !*e;
    free(t);
    return whole ? ms : -1;
}

int64_t ai_retry_after_from_headers(const http_headers_t *h) {
    if (!h) return -1;
    int64_t best = -1, now = now_ms();
    double d;
    const char *v = http_headers_get(h, "retry-after-ms");
    if (v && *v && js_number(v, &d) && d > 0) best = MAX(best, (int64_t)ceil(d));
    if ((v = http_headers_get(h, "retry-after")) && *v) {
        if (js_number(v, &d)) {
            if (d > 0) best = MAX(best, (int64_t)ceil(d * 1000));
        } else {
            int64_t t = http_date_ms(v);
            if (t > now) best = MAX(best, t - now);
        }
    }
    static const char *const resets[] = {"x-ratelimit-reset-ms", "x-ratelimit-reset"};
    for (int i = 0; i < 2; i++) {
        v = http_headers_get(h, resets[i]);
        if (!v || !*v || !js_number(v, &d) || d <= 0) continue;
        double target;
        if (d > 1e12) target = d;
        else if (d > 1e9) target = d * 1000;
        else {
            best = MAX(best, (int64_t)ceil(i == 0 ? d : d * 1000));
            continue;
        }
        if (target > (double)now) best = MAX(best, (int64_t)ceil(target - (double)now));
    }
    return best;
}

int ai_should_retry_verdict(const http_headers_t *h) {
    const char *v = h ? http_headers_get(h, "x-should-retry") : NULL;
    if (str_eq(v, "true")) return 1;
    if (str_eq(v, "false")) return 0;
    return -1;
}

static double unit_ms(const char *u, size_t n, bool days) {
    static const struct {
        const char *name;
        double ms;
    } units[] = {{"ms", 1},         {"s", 1000},       {"sec", 1000},     {"m", 60000},      {"min", 60000},
                 {"mins", 60000},   {"minute", 60000}, {"minutes", 60000}, {"h", 3600000},   {"hr", 3600000},
                 {"hrs", 3600000},  {"hour", 3600000}, {"hours", 3600000}, {"d", 86400000},  {"day", 86400000},
                 {"days", 86400000}};
    for (size_t i = 0; i < ARRAY_LEN(units); i++)
        if (strlen(units[i].name) == n && !strncasecmp(units[i].name, u, n))
            return !days && units[i].ms == 86400000 ? -1 : units[i].ms;
    return -1;
}

static bool ws_ch(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static const char *skip_ws(const char *p) {
    while (ws_ch(*p)) p++;
    return p;
}
/* [0-9.]+ read like parseFloat; NULL when it holds no number */
static const char *read_num(const char *p, double *out) {
    const char *q = p;
    while (isdigit((unsigned char)*q) || *q == '.') q++;
    if (q == p) return NULL;
    char buf[64];
    size_t n = MIN((size_t)(q - p), sizeof buf - 1);
    memcpy(buf, p, n);
    buf[n] = 0;
    char *e;
    *out = strtod(buf, &e);
    return e == buf ? NULL : q;
}
/* "~? <num> <unit>\b" (the TRY_AGAIN / WILL_RESET_IN grammar): ms or -1 */
static double num_unit_after(const char *p, bool days) {
    p = skip_ws(p);
    if (*p == '~') p = skip_ws(p + 1);
    double v;
    const char *q = read_num(p, &v);
    if (!q || !(v > 0)) return -1;
    q = skip_ws(q);
    const char *u = q;
    while (isalpha((unsigned char)*q)) q++;
    if (q == u || word_ch(*q)) return -1;
    double m = unit_ms(u, (size_t)(q - u), days);
    return m < 0 ? -1 : v * m;
}

/* \d+(?:\.\d+)? at p: the end past it, else NULL */
static const char *dec_num(const char *p, double *v) {
    if (!isdigit((unsigned char)*p)) return NULL;
    const char *q = p;
    while (isdigit((unsigned char)*q)) q++;
    if (*q == '.' && isdigit((unsigned char)q[1]))
        for (q++; isdigit((unsigned char)*q); q++) {}
    *v = strtod(p, NULL);
    return q;
}

/* the letters at p, when they spell one of `names` (case-insensitive): the end past them, else NULL */
static const char *unit_in(const char *p, const char *const *names, size_t n) {
    const char *q = p;
    while (isalpha((unsigned char)*q)) q++;
    for (size_t i = 0; q > p && i < n; i++)
        if (strlen(names[i]) == (size_t)(q - p) && !strncasecmp(names[i], p, (size_t)(q - p))) return q;
    return NULL;
}

/* RETRY_AFTER_SECONDS_PATTERN at p: `-?(?:\d+(?:\.\d+)?|\.\d+)` before value_end */
static bool secs_at(const char *p, double *v) {
    const char *q = *p == '-' ? p + 1 : p;
    if (!isdigit((unsigned char)*q) && !(*q == '.' && isdigit((unsigned char)q[1]))) return false;
    while (isdigit((unsigned char)*q)) q++;
    if (*q == '.' && isdigit((unsigned char)q[1]))
        for (q++; isdigit((unsigned char)*q); q++) {}
    if (!value_end(q)) return false;
    *v = strtod(p, NULL);
    return true;
}

/* "YYYY-MM-DD[ T]HH:MM:SS(.f)?(Z|±HH:?MM)?" at p: epoch ms (UTC unless an offset is given) and *has_off */
static int64_t parse_stamp(const char *p, bool *has_off, bool space_only) {
    int Y, Mo, D, h, mi, sec, n = 0;
    char sep;
    *has_off = false;
    if (sscanf(p, "%4d-%2d-%2d%c%2d:%2d:%2d%n", &Y, &Mo, &D, &sep, &h, &mi, &sec, &n) != 7 || n != 19) return -1;
    if (sep != ' ' && (space_only || sep != 'T')) return -1;
    const char *q = p + n;
    if (!space_only && *q == '.' && isdigit((unsigned char)q[1]))
        for (q++; isdigit((unsigned char)*q); q++) {}
    struct tm tm = {.tm_year = Y - 1900, .tm_mon = Mo - 1, .tm_mday = D, .tm_hour = h, .tm_min = mi, .tm_sec = sec};
    int64_t t = (int64_t)timegm(&tm) * 1000;
    if (space_only) return t;
    if (*q == 'Z' || *q == 'z') *has_off = true;
    else if ((*q == '+' || *q == '-') && isdigit((unsigned char)q[1]) && isdigit((unsigned char)q[2])) {
        const char *r = q + 3;
        if (*r == ':') r++;
        if (isdigit((unsigned char)r[0]) && isdigit((unsigned char)r[1])) {
            int64_t off = (int64_t)((q[1] - '0') * 10 + (q[2] - '0')) * 3600000 + (int64_t)((r[0] - '0') * 10 + (r[1] - '0')) * 60000;
            *has_off = true;
            t -= *q == '+' ? off : -off;
        }
    }
    return t;
}

typedef struct {
    double longest, naive;
    bool retry_now;
} hint_acc_t;
static void consider(hint_acc_t *a, double ms) {
    if (ms > 0 && ms > a->longest) a->longest = ms;
}
static void consider_clamped(hint_acc_t *a, double ms) {
    if (ms > 0) consider(a, ms);
    else a->retry_now = true;
}

/* (\d+)<c> at p: the end past <c>, else NULL */
static const char *int_unit(const char *p, char c, long *v) {
    const char *q = p;
    while (isdigit((unsigned char)*q)) q++;
    if (q == p || tolower((unsigned char)*q) != c) return NULL;
    *v = strtol(p, NULL, 10);
    return q + 1;
}

/* `\s*(?:(\d+)h)?(?:(\d+)m)?(\d+(?:\.\d+)?)(ms|s)\b` at p (with the optional groups' backtracking): ms, else -1 */
static double hms_at(const char *p) {
    p = skip_ws(p);
    for (int with_h = 1; with_h >= 0; with_h--) {
        long h = 0;
        const char *a = with_h ? int_unit(p, 'h', &h) : p;
        if (!a) continue;
        for (int with_m = 1; with_m >= 0; with_m--) {
            long m = 0;
            const char *b = with_m ? int_unit(a, 'm', &m) : a;
            if (!b || !isdigit((unsigned char)*b)) continue;
            const char *c = b;
            while (isdigit((unsigned char)*c)) c++;
            if (*c == '.' && isdigit((unsigned char)c[1]))
                for (c++; isdigit((unsigned char)*c); c++) {}
            double secs = strtod(b, NULL);
            bool ms = !strncasecmp(c, "ms", 2);
            const char *e = ms ? c + 2 : (*c == 's' || *c == 'S') ? c + 1 : NULL;
            if (!e || word_ch(*e)) continue;
            return ((double)h * 60 + (double)m) * 60000 + (ms ? secs : secs * 1000);
        }
    }
    return -1;
}

/* (\d+(?:\.\d+)?)<u> at p (u = "h", "m", "ms" or "s"): the end past the unit, else NULL */
static const char *dec_unit(const char *p, const char *u, double *v) {
    const char *q = p;
    while (isdigit((unsigned char)*q)) q++;
    if (q == p) return NULL;
    if (*q == '.' && isdigit((unsigned char)q[1]))
        for (q++; isdigit((unsigned char)*q); q++) {}
    size_t n = strlen(u);
    if (strncasecmp(q, u, n)) return NULL;
    *v = strtod(p, NULL);
    return q + n;
}

/* GOOGLE_RPC_RESET_DELAY_PATTERN: `"quotaResetDelay"\s*:\s*"(<h>?<m>?(<n>(ms|s))?)"` with a non-empty Go duration
 * (`30m`, `17h48m25.5s`, `835ms`): ms, else -1 */
static double rpc_reset_delay_ms(const char *body) {
    for (const char *p = str_istr(body, "\"quotaResetDelay\""); p; p = str_istr(p + 1, "\"quotaResetDelay\"")) {
        const char *q = skip_ws(p + 17);
        if (*q != ':') continue;
        q = skip_ws(q + 1);
        if (*q != '"') continue;
        q++;
        for (int with_h = 1; with_h >= 0; with_h--) {
            double h = 0;
            const char *a = with_h ? dec_unit(q, "h", &h) : q;
            if (!a) continue;
            for (int with_m = 1; with_m >= 0; with_m--) {
                double mi = 0;
                const char *b = with_m ? dec_unit(a, "m", &mi) : a;
                if (!b) continue;
                for (int with_s = 2; with_s >= 0; with_s--) { /* ms, s, none */
                    double sv = 0;
                    const char *c = with_s == 2 ? dec_unit(b, "ms", &sv) : with_s == 1 ? dec_unit(b, "s", &sv) : b;
                    if (!c || *c != '"' || c == q) continue;
                    return floor(h * 3600000 + mi * 60000 + (with_s == 2 ? sv : sv * 1000));
                }
            }
        }
    }
    return -1;
}

/* QUOTA_RESET_PATTERN: the leftmost `reset after` / `resets? in` followed by a duration */
static double quota_reset_ms(const char *body) {
    for (const char *p = body; *p; p++) {
        const char *q = NULL;
        if (!strncasecmp(p, "reset after", 11)) q = p + 11;
        else if (!strncasecmp(p, "reset", 5)) {
            const char *r = p + 5;
            if (*r == 's' || *r == 'S') r++;
            if (ws_ch(*r)) {
                r = skip_ws(r);
                if (!strncasecmp(r, "in", 2)) q = r + 2;
            }
        }
        if (!q) continue;
        double ms = hms_at(q);
        if (ms >= 0) return ms;
    }
    return -1;
}

/* COMPOUND_WAIT_PATTERN from `p` on: a reset or retry wait stated in two or more units ("Resets in 2hr 15min", "try again
 * in 6m50.832s", "Please retry in 1h28m19s", "resets in 9d 7h"), every part added up. The single-unit patterns read at most
 * the leading unit. ms (0 when the units are unknown) with *next past the match, or -1. */
static double compound_wait_ms(const char *p, bool *reset, const char **next) {
    static const struct {
        const char *const names[5];
        double ms;
    } UNITS[] = {{{"days", "day", "d"}, 86400000},
                 {{"hours", "hour", "hrs", "hr", "h"}, 3600000},
                 {{"minutes", "minute", "mins", "min", "m"}, 60000},
                 {{"seconds", "second", "secs", "sec", "s"}, 1000}};
    static const char *const LEADS[] = {"resets", "reset", "try again", "please retry"};
    for (; *p; p++) {
        for (size_t l = 0; l < ARRAY_LEN(LEADS); l++) {
            size_t n = strlen(LEADS[l]);
            if (strncasecmp(p, LEADS[l], n) || !ws_ch(p[n])) continue;
            const char *q = skip_ws(p + n);
            if (strncasecmp(q, "in", 2) || !ws_ch(q[2])) continue;
            q = skip_ws(q + 2);
            if (*q == '~') q = skip_ws(q + 1);
            const char *a = q; /* another number has to follow the first unit */
            while (isdigit((unsigned char)*a) || *a == '.') a++;
            const char *u = a > q ? skip_ws(a) : a;
            const char *ue = u;
            while (isalpha((unsigned char)*ue)) ue++;
            if (a == q || ue == u || !isdigit((unsigned char)ue[strspn(ue, ", \t\r\n\f\v")])) continue;
            double total = 0, v;
            for (size_t k = 0; k < ARRAY_LEN(UNITS); k++) {
                const char *e = dec_num(q, &v);
                e = e ? unit_in(skip_ws(e), UNITS[k].names, UNITS[k].names[3] ? 5 : 3) : NULL;
                if (!e || isalpha((unsigned char)*e)) continue;
                total += v * UNITS[k].ms;
                q = e + strspn(e, ", \t\r\n\f\v");
            }
            *reset = l < 2;
            *next = q;
            return isfinite(total) ? total : 0;
        }
    }
    return -1;
}

/* the body-text half of extractRetryHint */
static int64_t body_retry_hint(const char *body, int64_t now) {
    hint_acc_t a = {-1, -1, false};
    /* structured quota timing (Google RPC quotaResetDelay) wins over a display-oriented reset message */
    double rpc_delay = rpc_reset_delay_ms(body);
    if (rpc_delay >= 0) consider_clamped(&a, rpc_delay);
    /* QUOTA_RESET_PATTERN: "reset after 1h2m3s" / "10m15s" / "39s" / "Resets in 71h48m47s" / "835ms" (the leftmost) */
    double quota = rpc_delay >= 0 ? -1 : quota_reset_ms(body);
    if (quota >= 0) consider(&a, quota);
    /* "(will) reset at <stamp>", "rests until <stamp>" (omp 26d85a648d) and "将在 <stamp> 重置": a naive wall clock
     * (UTC) only as a fallback. WILL_RESET_AT_PATTERN's first match: the leftmost phrase at a word start whose stamp
     * parses. */
    for (const char *from = body;;) {
        const char *r1 = str_istr(from, "reset at"), *r2 = str_istr(from, "rests until");
        const char *p = r1 && (!r2 || r1 < r2) ? r1 : r2;
        if (!p) break;
        size_t plen = p == r1 ? 8 : 11;
        from = p + 1;
        if (p > body && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
        if (!ws_ch(p[plen])) continue;
        bool off;
        int64_t t = parse_stamp(skip_ws(p + plen), &off, false);
        if (t < 0) continue;
        if (t > now) {
            if (off) consider(&a, (double)(t - now));
            else if ((double)(t - now) > a.naive) a.naive = (double)(t - now);
        }
        break;
    }
    const char *cn = strstr(body, "将在");
    if (cn) {
        bool off;
        const char *q = skip_ws(cn + strlen("将在"));
        int64_t t = parse_stamp(q, &off, true);
        if (t > now && strstr(q, "重置") && (double)(t - now) > a.naive) a.naive = (double)(t - now);
    }
    /* only a reset yields to structured quota timing; retry advice still competes */
    bool is_reset;
    double wait;
    for (const char *p = body; (wait = compound_wait_ms(p, &is_reset, &p)) >= 0;)
        if (!is_reset || rpc_delay < 0) consider(&a, wait);
    /* WILL_RESET_IN_PATTERN "(will) reset(s) in <n> <unit>"; not when a structured quota delay was found */
    bool resetin = rpc_delay >= 0;
    for (const char *p = str_istr(body, "reset"); p && !resetin; p = str_istr(p + 1, "reset")) {
        const char *q = p + 5;
        if (*q == 's' || *q == 'S') q++;
        if (!ws_ch(*q)) continue;
        q = skip_ws(q);
        if (strncasecmp(q, "in", 2) || !ws_ch(q[2])) continue;
        q += 2;
        double ms = num_unit_after(q, true);
        if (ms > 0) {
            consider(&a, ms);
            resetin = true;
        }
    }
    /* "retry-after-ms=98497000" */
    for (const char *p = str_istr(body, "retry-after-ms"); p; p = str_istr(p + 1, "retry-after-ms")) {
        if (p > body && word_ch(p[-1])) continue;
        const char *q = skip_ws(p + 14);
        if (*q != ':' && *q != '=') continue;
        q = skip_ws(q + 1);
        const char *e = q;
        while (isdigit((unsigned char)*e)) e++;
        if (e == q || word_ch(*e)) continue;
        consider_clamped(&a, strtod(q, NULL));
        break;
    }
    /* "Please retry in 250ms" / "\"retryDelay\": \"34.07s\"" / "try again in ~5 min" */
    const char *p = str_istr(body, "please retry in ");
    double v;
    const char *q = p ? read_num(p + 16, &v) : NULL;
    if (q && v > 0) {
        if (!strncasecmp(q, "ms", 2)) consider(&a, v);
        else if (*q == 's' || *q == 'S') consider(&a, v * 1000);
    }
    if ((p = str_istr(body, "\"retryDelay\":"))) {
        q = skip_ws(p + 13);
        if (*q == '"' && (q = read_num(q + 1, &v)) && v > 0) {
            if (!strncasecmp(q, "ms\"", 3)) consider(&a, v);
            else if (!strncasecmp(q, "s\"", 2)) consider(&a, v * 1000);
        }
    }
    for (p = str_istr(body, "try again in"); p; p = str_istr(p + 1, "try again in")) {
        if (!ws_ch(p[12])) continue;
        double ms = num_unit_after(p + 12, false);
        if (ms > 0) {
            consider(&a, ms);
            break;
        }
    }
    /* legacy text: every `retry-after: <value>` / `retry-after=<value>` / JSON `"retry-after": "<value>"` (delay
     * seconds, an HTTP date or an ISO stamp), "x-ratelimit-reset-ms: N", "x-ratelimit-reset: N" */
    for (p = str_istr(body, "retry-after"); p; p = str_istr(p + 1, "retry-after")) {
        if (p > body && word_ch(p[-1])) continue;
        q = p + 11;
        if (*q == '\'' || *q == '"') q++;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != ':' && *q != '=') continue;
        for (q++; *q == ' ' || *q == '\t'; q++) {}
        if (*q == '\'' || *q == '"') q++;
        int64_t t = -1;
        bool naive = false;
        if (!http_date_at(q, &t) && !asctime_at(q, &t) && !iso_date_at(q, &t, &naive)) {
            if (secs_at(q, &v)) consider_clamped(&a, v * 1000);
            continue;
        }
        if (t < 0) continue;
        if (!naive) consider_clamped(&a, (double)(t - now));
        else if (t > now && (double)(t - now) > a.naive) a.naive = (double)(t - now);
    }
    static const char *const legacy[] = {"x-ratelimit-reset-ms", "x-ratelimit-reset"};
    for (int i = 0; i < 2; i++) {
        for (p = str_istr(body, legacy[i]); p; p = str_istr(p + 1, legacy[i])) {
            q = skip_ws(p + strlen(legacy[i]));
            if (*q != ':' && *q != '=') continue;
            q = skip_ws(q + 1);
            if (!isdigit((unsigned char)*q)) continue;
            v = strtod(q, NULL);
            if (i == 0) consider_clamped(&a, v > 1e12 ? v - (double)now : v);
            else consider_clamped(&a, v > 1e9 ? v * 1000 - (double)now : v * 1000);
            break;
        }
    }
    if (a.longest > 0) return (int64_t)a.longest;
    if (a.naive > 0) return (int64_t)a.naive;
    return a.retry_now ? 0 : -1;
}

int64_t ai_extract_retry_hint(const http_headers_t *h, const char *body) {
    int64_t now = now_ms();
    if (h) {
        double d;
        const char *v = http_headers_get(h, "retry-after-ms");
        if (v && *v && js_number(v, &d) && d >= 0) return (int64_t)d;
        if ((v = http_headers_get(h, "retry-after")) && *v) {
            if (js_number(v, &d)) return (int64_t)MAX(0.0, d * 1000);
            int64_t t = http_date_ms(v);
            if (t >= 0) return MAX((int64_t)0, t - now);
        }
        if ((v = http_headers_get(h, "x-ratelimit-reset-ms")) && *v && js_number(v, &d) && d > 0) {
            if (d <= 1e9) return (int64_t)d;
            double target = d > 1e12 ? d : d * 1000;
            if (target > (double)now) return (int64_t)(target - (double)now);
        }
        if ((v = http_headers_get(h, "x-ratelimit-reset")) && isdigit((unsigned char)*v)) {
            int64_t delta = strtoll(v, NULL, 10) * 1000 - now;
            if (delta > 0) return delta;
        }
        if ((v = http_headers_get(h, "x-ratelimit-reset-after")) && *v && js_number(v, &d) && d > 0)
            return (int64_t)(d * 1000);
    }
    return body && *body ? body_retry_hint(body, now) : -1;
}

/* ---------- provider error classification ---------- */

static bool any_istr(const char *s, const char *const *pats, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (str_istr(s, pats[i])) return true;
    return false;
}

static int three_digits(const char *p) {
    if (!isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1]) || !isdigit((unsigned char)p[2]) ||
        isdigit((unsigned char)p[3]))
        return 0;
    int v = (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
    return v >= 100 && v <= 599 ? v : 0;
}

/* AIError.status over a message: "503 ...", "error (503)", "error: 503", "status 503", "HTTP 503" */
static int message_status(const char *msg) {
    int v = three_digits(msg);
    if (v) return v;
    static const char *const pre[] = {"error (", "error: ", "error=", "status ", "status: ", "status=", "http "};
    for (size_t i = 0; i < ARRAY_LEN(pre); i++) {
        const char *p = str_istr(msg, pre[i]);
        if (p && (v = three_digits(p + strlen(pre[i])))) return v;
    }
    return 0;
}

/* ZERO_ALLOWANCE_PATTERN `\bx-ratelimit-limit-[a-z0-9-]+:\s*0(?![\d.])` (case-insensitive): a 429 whose
 * x-ratelimit-limit-* header reported 0 (Mistral `x-ratelimit-limit-req-minute: 0` for a model the plan does not
 * cover) is an entitlement wall, not a window. The transport appends the header to the message
 * (ai_zero_allowance_notice) so classifiers of persisted turns see it. */
bool ai_zero_allowance_text(const char *msg) {
    for (const char *p = msg ? str_istr(msg, "x-ratelimit-limit-") : NULL; p; p = str_istr(p + 1, "x-ratelimit-limit-")) {
        if (p > msg && word_ch(p[-1])) continue;
        const char *q = p + 18, *name = q;
        while (isalnum((unsigned char)*q) || *q == '-') q++;
        if (q == name || *q != ':') continue;
        q = skip_ws(q + 1);
        if (*q == '0' && !isdigit((unsigned char)q[1]) && q[1] != '.') return true;
    }
    return false;
}

/* getZeroRateLimitHeader: the first x-ratelimit-limit-* response header whose value is 0 (lowercased name), or NULL */
const char *ai_zero_rate_limit_header(const http_headers_t *h) {
    for (size_t i = 0; h && i < h->n; i++) {
        const char *n = h->v[i].name, *v = h->v[i].value;
        if (!n || strncasecmp(n, "x-ratelimit-limit-", 18) != 0 || !v) continue;
        char *t = str_trim(v);
        bool zero = str_eq(t, "0");
        free(t);
        if (zero) return n;
    }
    return NULL;
}

/* account-level usage/quota limits belong to credential rotation, never to the provider backoff */
/* rate-limit.ts BUDGET_EXCEEDED_PATTERN /\bbudget(?:[\s_-]+has[\s_-]+been)?[\s_-]+exceeded\b/i: LiteLLM rejects a spent
 * virtual key with HTTP 422 "Budget Exceeded" / "Budget has been exceeded!" (omp bba7495658) */
static bool sep(char c) { return isspace((unsigned char)c) || c == '_' || c == '-'; }
static bool wordc(char c) { return isalnum((unsigned char)c) || c == '_'; }
static const char *skip_sep(const char *p) {
    if (!sep(*p)) return NULL;
    while (sep(*p)) p++;
    return p;
}
bool ai_budget_exceeded_text(const char *msg) {
    for (const char *p = msg ? str_istr(msg, "budget") : NULL; p; p = str_istr(p + 1, "budget")) {
        if (p > msg && wordc(p[-1])) continue;
        const char *q = skip_sep(p + 6);
        if (!q) continue;
        if (!strncasecmp(q, "has", 3)) {
            const char *r = skip_sep(q + 3);
            if (r && !strncasecmp(r, "been", 4) && (r = skip_sep(r + 4))) q = r;
        }
        if (!strncasecmp(q, "exceeded", 8) && !wordc(q[8])) return true;
    }
    return false;
}

/* rate-limit.ts QUOTA_CAP_PATTERN: daily and monthly caps worded as a rate limit ("Rate limit exceeded for model …
 * (tokens per month)", "You've reached your monthly Google AI Ultra allowance …", "You've reached today's … limit"):
 * the window reopens only at its reset, so it is quota exhaustion, never a per-minute throttle */
static bool word_at_ci(const char *s, const char *p, const char *w) {
    size_t n = strlen(w);
    return !strncasecmp(p, w, n) && (p == s || !word_ch(p[-1])) && !word_ch(p[n]);
}

bool ai_quota_cap_text(const char *msg) {
    if (!msg) return false;
    static const char *const what[] = {"tokens", "requests", "usage", "allowance"};
    static const char *const span[] = {"day", "month"};
    for (const char *p = str_istr(msg, " per "); p; p = str_istr(p + 1, " per ")) {
        bool unit = false, period = false;
        for (size_t i = 0; i < ARRAY_LEN(what) && !unit; i++) {
            size_t n = strlen(what[i]);
            unit = (size_t)(p - msg) >= n && word_at_ci(msg, p - n, what[i]);
        }
        for (size_t i = 0; i < ARRAY_LEN(span) && !period; i++) period = word_at_ci(msg, p + 5, span[i]);
        if (unit && period) return true;
    }
    static const char *const reached[] = {"reached today's", "reached your monthly"};
    for (size_t r = 0; r < ARRAY_LEN(reached); r++)
        for (const char *p = str_istr(msg, reached[r]); p; p = str_istr(p + 1, reached[r])) {
            if (!word_at_ci(msg, p, "reached")) continue;
            const char *q = p + strlen(reached[r]);
            for (size_t k = 0; k <= 80 && q[k] && q[k] != '\n'; k++)
                if (word_at_ci(msg, q + k, "limit") || word_at_ci(msg, q + k, "allowance")) return true;
        }
    return false;
}

bool ai_usage_limit_text(const char *msg, int status) {
    if (ai_zero_allowance_text(msg)) return true;
    if (ai_budget_exceeded_text(msg)) return true;
    if (ai_quota_cap_text(msg)) return true;
    static const char *const pats[] = {
        "usage limit",       "usage_limit",        "limit_reached",         "quota exceeded",    "quota reached",
        "quota_exceeded",    "insufficient_quota", "insufficient quota",    "resource exhausted", "resource_exhausted",
        /* Devin's account allowance refusal; the weekly form names no reset time */
        "daily usage quota has been exhausted", "weekly usage quota has been exhausted", "insufficient balance", "balance exhausted", "out of credits",
        "spending limit",    "spending-limit",     "out of usage",          "access_terminated_error"};
    if (any_istr(msg, pats, ARRAY_LEN(pats))) return true;
    /* a 429/402 with an opaque body */
    return (status == 429 || status == 402) && (str_istr(msg, "status code (no body)") || str_istr(msg, "(empty response)"));
}

/* a case-insensitive phrase between word boundaries (`/\b<phrase>\b/i`) */
static bool has_phrase(const char *text, const char *phrase) {
    size_t n = strlen(phrase);
    for (const char *p = text ? str_istr(text, phrase) : NULL; p; p = str_istr(p + 1, phrase))
        if ((p == text || !word_ch(p[-1])) && !word_ch(p[n])) return true;
    return false;
}

/* PROMPT_POLICY_REFUSAL_PATTERN */
bool ai_prompt_policy_refusal(const char *text) {
    return has_phrase(text, "your prompt was flagged as potentially violating our usage policy");
}

/* GEMINI_VERIFICATION_REQUIRED_PATTERN */
bool ai_gemini_verification_required(const char *text) {
    return has_phrase(text, "must be verified before it can continue using the Gemini API");
}

bool ai_provider_retryable_error(const char *message, int status) {
    const char *msg = message ? message : "";
    if (!status) status = message_status(msg);
    if (ai_usage_limit_text(msg, status) || ai_prompt_policy_refusal(msg)) return false;
    if (status >= 400 && status < 500 && status != 408 && status != 429) /* ALIYUN_MM_GATEWAY_PATTERN */
        return str_istr(msg, "provided url does not appear to be valid") || str_istr(msg, "download multimodal file timed out");
    static const char *const transient[] = {
        /* unexpected socket closes, TLS corruption, TRANSIENT_TRANSPORT_PATTERN, provider extras, stream drops and
         * truncations, event-order envelopes, pi-utils TRANSIENT_MESSAGE_PATTERN, omc's own transport wording */
        "socket connection closed unexpectedly", "socket connection was closed unexpectedly", "socket is closed",
        ", no response received",
        "bad record mac", "type=server_error", "no capacity", "no_capacity", "no-capacity", "high demand", "peak demand",
        "at capacity", "over capacity", "insufficient capacity", "capacity exceeded", "capacity exhausted",
        "capacity_exceeded", "capacity_exhausted", "peak load", "overloaded", "provider returned error", "rate limit",
        "rate_limit", "rate-limit", "ratelimit", "too many requests", "service unavailable", "service_unavailable",
        "serviceunavailable", "temporarily unavailable", "temporary unavailable", "server error", "server_error",
        "servererror", "internal error", "internal_error", "internalerror", "retry your request", "network error",
        "network_error", "networkerror", "connection error", "connection_error", "connectionerror", "connection refused",
        "connection_refused", "other side closed", "use of closed network connection", "fetch failed",
        "upstream connect", "upstream_connect", "upstream request failed", "reset before headers", "socket hang up",
        "timed out", "time out", "timeout", "terminated", "retry delay", "stream stall", "no error details in response",
        "http2streamreset", "http2refusedstream", "http2enhanceyourcalm", "nghttp2_internal_error",
        "nghttp2_refused_stream", "etimeout", "etimedout", "enotfound", "enetunreach", "ehostunreach", "eai_again",
        "econnaborted", "econnrefused", "econnreset", "epipe", "eproto", "tls handshake failed", "tls handshake timed out",
        "tls handshake timedout", "tls handshake time out", "tls handshake timeout", "tls handshake error", "und_err_body_timeout", "und_err_closed",
        "und_err_connect_timeout", "und_err_headers_timeout", "und_err_socket", "failedtoopensocket",
        "no internet connection", "couldn't reach", "couldnt reach", "couldn't connect to", "couldnt connect to",
        "tls certificate verification failed", "malformed function call", "malformed_function_call",
        "malformedfunctioncall", "unable to connect", "transport error reading codex response body",
        "received from peer", "1302", "unterminated string", "unexpected end of json input", "unexpected end of data",
        "unexpected eof", "end of file", "eof while parsing", "truncated", "stream disconnected before completion",
        "closed before response.completed", "stream was interrupted", "stream interrupted", "stream ended before",
        "socket disconnected before secure tls connection", "upstream_http2_stream_error", "upstream http/2 stream failed",
        "stream event order", "before message_start",
        "connection reset", "connection closed", "aborted"};
    if (any_istr(msg, transient, ARRAY_LEN(transient))) return true;
    /* MALFORMED_RESPONSE_FINISH_PATTERN: Gemini's MALFORMED_RESPONSE finish is a backend fault */
    for (const char *p = str_istr(msg, "finish reason:"); p; p = str_istr(p + 1, "finish reason:")) {
        const char *q = p + strlen("finish reason:");
        while (isspace((unsigned char)*q)) q++;
        if (!strncasecmp(q, "MALFORMED_RESPONSE", 18) && !word_ch(q[18])) return true;
    }
    static const char *const codes[] = {"429", "500", "502", "503", "504", "520", "521", "522", "523", "524"};
    for (size_t i = 0; i < ARRAY_LEN(codes); i++)
        for (const char *p = strstr(msg, codes[i]); p; p = strstr(p + 1, codes[i]))
            if ((p == msg || !word_ch(p[-1])) && !word_ch(p[3])) return true;
    return status == 408 || status == 429 || status >= 500;
}

/* ---------- replay-safe stream retries ---------- */

typedef struct {
    ai_event_t ev;
    char *delta;
    json_t *block, *partial;
    char *reason;
} held_ev_t;

typedef struct {
    ai_event_cb cb;
    void *ud;
    bool committed;
    VEC(held_ev_t) held; /* pre-output events of the running attempt */
    held_ev_t terminal;
    bool has_terminal;
} replay_t;

static void held_clear(held_ev_t *h) {
    free(h->delta);
    json_free(h->block);
    json_free(h->partial);
    free(h->reason);
    memset(h, 0, sizeof *h);
}

static held_ev_t held_copy(const ai_event_t *ev) {
    held_ev_t h = {.ev = *ev};
    if (ev->delta) {
        h.delta = xstrndup(ev->delta, ev->delta_len);
        h.ev.delta = h.delta;
    }
    if (ev->block) h.ev.block = h.block = json_clone(ev->block);
    if (ev->partial) h.ev.partial = h.partial = json_clone(ev->partial);
    if (ev->reason) h.ev.reason = h.reason = xstrdup(ev->reason);
    return h;
}

static void replay_drop(replay_t *r) {
    for (size_t i = 0; i < r->held.n; i++) held_clear(&r->held.v[i]);
    r->held.n = 0;
    if (r->has_terminal) held_clear(&r->terminal);
    r->has_terminal = false;
}

/* callers that only want the final message (ai_complete) pass no callback */
static void replay_emit(const replay_t *r, const ai_event_t *ev) {
    if (r->cb) r->cb(r->ud, ev);
}

static void replay_flush(replay_t *r) {
    for (size_t i = 0; i < r->held.n; i++) {
        replay_emit(r, &r->held.v[i].ev);
        held_clear(&r->held.v[i]);
    }
    r->held.n = 0;
}

/* isMeaningfulCompletionEvent */
static bool meaningful(const ai_event_t *ev) {
    switch (ev->type) {
    case AI_EV_TEXT_DELTA:
    case AI_EV_THINKING_DELTA:
    case AI_EV_TOOLCALL_DELTA: return ev->delta_len > 0;
    case AI_EV_TEXT_END: return !str_empty(json_get_str(ev->block, "text"));
    case AI_EV_THINKING_END: return !str_empty(json_get_str(ev->block, "thinking"));
    default: return false;
    }
}

static void replay_cb(void *ud, const ai_event_t *ev) {
    replay_t *r = ud;
    if (ev->type == AI_EV_DONE || ev->type == AI_EV_ERROR) {
        if (r->has_terminal) held_clear(&r->terminal);
        r->terminal = held_copy(ev);
        r->has_terminal = true;
        return;
    }
    if (!r->committed && !meaningful(ev)) {
        vec_push(&r->held, held_copy(ev));
        return;
    }
    r->committed = true;
    replay_flush(r);
    replay_emit(r, ev);
}

/* hasVisibleAssistantContent */
static bool visible_content(const json_t *msg) {
    json_t *b;
    json_arr_foreach(json_get(msg, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "image") || str_eq(t, "toolCall")) return true;
        if (str_eq(t, "text")) {
            for (const char *s = json_get_str(b, "text"); s && *s; s++)
                if (!isspace((unsigned char)*s)) return true;
        }
    }
    return false;
}

static bool wait_ms_cancellable(const ai_stream_opts_t *o, int64_t ms) {
    int64_t until = mono_ms() + ms;
    while (mono_ms() < until) {
        if (o && o->cancel && *o->cancel) return false;
        sleep_ms(MIN((int64_t)50, MAX((int64_t)1, until - mono_ms())));
    }
    return !(o && o->cancel && *o->cancel);
}

#define REPLAY_BASE_DELAY_MS 500 /* EMPTY_COMPLETION_BASE_DELAY_MS */
#define MAX_EMPTY_COMPLETION_RETRIES 2

json_t *ai_replay_safe_stream(ai_attempt_fn once, void *self, const ai_stream_opts_t *o, ai_event_cb cb, void *ud,
                              bool retry_empty, int max_error_retries) {
    return ai_replay_safe_stream_ex(once, self, o, cb, ud, &retry_empty, max_error_retries);
}

json_t *ai_replay_safe_stream_ex(ai_attempt_fn once, void *self, const ai_stream_opts_t *o, ai_event_cb cb, void *ud,
                                 const bool *retry_empty, int max_error_retries) {
    return ai_replay_safe_stream_hook(once, self, o, cb, ud, retry_empty, max_error_retries, NULL);
}

/* transportExhaustedMessages: the current attempt's error carries a transient HTTP status the transport owned */
static __thread bool tl_transport_exhausted;

void ai_mark_transport_exhausted(void) { tl_transport_exhausted = true; }

json_t *ai_replay_safe_stream_hook(ai_attempt_fn once, void *self, const ai_stream_opts_t *o, ai_event_cb cb, void *ud,
                                   const bool *retry_empty, int max_error_retries,
                                   bool (*rebuild)(void *self, const json_t *msg)) {
    replay_t r = {.cb = cb, .ud = ud};
    int empty_retries = 0, error_retries = 0;
    for (;;) {
        r.committed = o && o->accept_empty_response;
        tl_transport_exhausted = false;
        json_t *msg = once(self, replay_cb, &r);
        bool exhausted = tl_transport_exhausted;
        tl_transport_exhausted = false;
        const char *stop = json_get_str(msg, "stopReason");
        const char *errmsg = json_get_str(msg, "errorMessage");
        const char *sd = json_get_str(json_get(msg, "stopDetails"), "type");
        bool cancelled = o && o->cancel && *o->cancel;
        int64_t delay = -1;
        /* a provider retry that rebuilds the request: immediate, before any meaningful output */
        if (rebuild && !r.committed && !cancelled && rebuild(self, msg)) {
            replay_drop(&r);
            json_free(msg);
            continue;
        }
        if (*retry_empty && !(o && o->accept_empty_response) && !r.committed && str_eq(stop, "stop") &&
            !str_eq(sd, "pause_turn") && !str_eq(sd, "compaction") && !errmsg &&
            json_get_int(json_get(msg, "usage"), "output", 0) <= 1 && !visible_content(msg) &&
            empty_retries < MAX_EMPTY_COMPLETION_RETRIES) {
            delay = (int64_t)REPLAY_BASE_DELAY_MS << empty_retries;
            empty_retries++;
            if (!cancelled) ai_notify_retry(o, empty_retries, MAX_EMPTY_COMPLETION_RETRIES + 1, 0, "empty completion", delay);
        } else if (max_error_retries > 0 && !r.committed && str_eq(stop, "error") && errmsg &&
                   error_retries < max_error_retries && !exhausted &&
                   ai_provider_retryable_error(errmsg, (int)json_get_int(msg, "errorStatus", 0))) {
            delay = (int64_t)REPLAY_BASE_DELAY_MS << error_retries;
            error_retries++;
            if (!cancelled)
                ai_notify_retry(o, error_retries, max_error_retries + 1, (int)json_get_int(msg, "errorStatus", 0), errmsg, delay);
        }
        if (delay >= 0 && !cancelled) {
            if (wait_ms_cancellable(o, delay)) {
                replay_drop(&r);
                json_free(msg);
                continue;
            }
        }
        replay_flush(&r);
        if (r.has_terminal) {
            replay_emit(&r, &r.terminal.ev);
            held_clear(&r.terminal);
            r.has_terminal = false;
        }
        free(r.held.v);
        return msg;
    }
}
