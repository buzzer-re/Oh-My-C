/* qaredact.c - identifier and user-identity redaction of auto-QA reports (omp tools/report-tool-issue.ts
 * redactIdentifiers + redactUserIdentity, applied by normalizeGrievance before a report is recorded). */
#include "qaredact.h"

#include "coding/record.h"
#include "core/fs.h"
#include "text/regex.h"
#include "text/rxbt.h"

#include <ctype.h>
#include <pthread.h>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif

typedef enum { R_FIXED, R_URL_CRED, R_IPV4, R_IPV6, R_OPAQUE } rule_kind_t;

typedef struct {
    rxbt_t *rx;
    rule_kind_t kind;
    const char *with; /* R_FIXED replacement */
} rule_t;

static VEC(rule_t) g_rules;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void add(const char *src, int flags, rule_kind_t kind, const char *with) {
    rxbt_t *rx = rxbt_compile(src, flags, NULL);
    if (!rx) return;
    rule_t r = {rx, kind, with};
    vec_push(&g_rules, r);
}

/* IDENTIFIER_RULES, applied in order: `local://` names and credentials first, so later rules never see them split */
static void rules_init(void) {
    add("\\blocal://[^\\s\"'`,;)\\]}>]+", 0, R_FIXED, "local://***");
    const char *src;
    int flags;
    for (size_t i = 0; record_credential_pattern(i, &src, &flags); i++) add(src, flags, R_FIXED, "<secret>");
    /* (?<=\b[a-z][\w+.-]*://)[^\s/?#@]+(?=@): the scheme is group 1, the credentials group 2 */
    add("\\b([a-z][\\w+.-]*://)([^\\s/?#@]+)(?=@)", RX_ICASE, R_URL_CRED, NULL);
    add("[\\w.%+-]+@(?:[a-z\\d-]+\\.)+[a-z]{2,}\\b", RX_ICASE, R_FIXED, "<email>");
    add("\\b[\\da-f]{8}(?:-[\\da-f]{4}){3}-[\\da-f]{12}\\b", RX_ICASE, R_FIXED, "<uuid>");
    add("(?<![\\w.])(?:(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)\\.){3}(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)(?!\\w|\\.\\d)", 0, R_IPV4, NULL);
    add("(?<![\\w:.])[\\da-f]{0,4}(?::[\\da-f]{0,4}){2,7}(?![\\w:])", RX_ICASE, R_IPV6, NULL);
    add("(?<![\\w:-])[\\da-f]{2}([:-])(?:[\\da-f]{2}\\1){4}[\\da-f]{2}(?![\\w:-])", RX_ICASE, R_FIXED, "<mac>");
    add("[\\w-]{16,}", 0, R_OPAQUE, NULL);
}

/* isLocalAddress: loopback and unspecified addresses name no machine */
static bool local_address(const char *ip) {
    return str_starts(ip, "127.") || str_eq(ip, "0.0.0.0") || str_eq(ip, "::") || str_eq(ip, "::1");
}

/* net.isIPv6 for the shapes the rule matches (hex groups and colons): at most 8 groups, one `::` that stands for at
 * least one group, no empty group elsewhere */
static bool is_ipv6(const char *s) {
    const char *dbl = strstr(s, "::");
    if (dbl && strstr(dbl + 1, "::")) return false;
    int groups = 0;
    const char *p = s;
    while (*p) {
        if (*p == ':') {
            if (p == dbl) {
                p += 2;
                continue;
            }
            if (p == s || !p[1]) return false; /* a single leading or trailing colon */
            p++;
            continue;
        }
        size_t n = 0;
        while (isxdigit((unsigned char)p[n])) n++;
        if (n == 0 || n > 4) return false;
        groups++;
        p += n;
    }
    return dbl ? groups <= 7 : groups == 8;
}

/* isOpaqueSegment: a long letter-and-digit run that does not read as camel-cased words and numbers */
static bool opaque_segment(const char *s, size_t n) {
    if (n < 16) return false;
    bool digit = false, alpha = false;
    for (size_t i = 0; i < n; i++) digit |= isdigit((unsigned char)s[i]), alpha |= isalpha((unsigned char)s[i]);
    if (!digit || !alpha) return false;
    /* CAMEL_WORDS_RE ^[A-Za-z][a-z]+(?:[A-Z][a-z]+|\d+)*$ */
    size_t i = 0;
    if (!isalpha((unsigned char)s[i++])) return true;
    size_t k = i;
    while (i < n && islower((unsigned char)s[i])) i++;
    if (i == k) return true;
    while (i < n) {
        if (isupper((unsigned char)s[i])) {
            k = ++i;
            while (i < n && islower((unsigned char)s[i])) i++;
            if (i == k) return true;
        } else if (isdigit((unsigned char)s[i])) {
            while (i < n && isdigit((unsigned char)s[i])) i++;
        } else {
            return true;
        }
    }
    return false;
}

static bool any_opaque(const char *run, size_t n) {
    size_t st = 0;
    for (size_t i = 0; i <= n; i++)
        if (i == n || run[i] == '-' || run[i] == '_') {
            if (opaque_segment(run + st, i - st)) return true;
            st = i + 1;
        }
    return false;
}

static char *apply_rule(const rule_t *r, const char *s) {
    int ng = rxbt_ngroups(r->rx);
    ptrdiff_t *caps = xcalloc((size_t)ng * 2, sizeof *caps);
    size_t len = strlen(s), pos = 0, last = 0;
    sb_t b = SB_INIT;
    while (pos <= len && rxbt_search(r->rx, s, len, pos, caps, ng * 2)) {
        size_t ms = (size_t)caps[0], me = (size_t)caps[1];
        sb_appendn(&b, s + last, ms - last);
        char *m = xstrndup(s + ms, me - ms);
        switch (r->kind) {
        case R_FIXED: sb_append(&b, r->with); break;
        case R_URL_CRED:
            sb_appendn(&b, s + caps[2], (size_t)(caps[3] - caps[2]));
            sb_append(&b, "<credentials>");
            break;
        case R_IPV4: sb_append(&b, local_address(m) ? m : "<ip>"); break;
        case R_IPV6: sb_append(&b, is_ipv6(m) && !local_address(m) ? "<ip>" : m); break;
        case R_OPAQUE: sb_append(&b, any_opaque(m, me - ms) ? "<id>" : m); break;
        }
        free(m);
        last = me;
        pos = me > ms ? me : me + 1;
    }
    sb_appendn(&b, s + last, len - last);
    free(caps);
    return sb_detach(&b);
}

static char *redact_identifiers(const char *text) {
    pthread_once(&g_once, rules_init);
    char *cur = xstrdup(text);
    for (size_t i = 0; i < g_rules.n; i++) {
        char *next = apply_rule(&g_rules.v[i], cur);
        free(cur);
        cur = next;
    }
    return cur;
}

/* RegExp.escape for a literal inside a pattern */
static void js_rx_escape(sb_t *b, const char *s) {
    for (; *s; s++) {
        if (strchr("\\^$.|?*+()[]{}", *s)) sb_putc(b, '\\');
        sb_putc(b, *s);
    }
}

static char *user_name(void) {
#ifdef _WIN32
    const char *u = getenv("USERNAME");
    return u && *u ? xstrdup(u) : NULL;
#else
    struct passwd *pw = getpwuid(getuid());
    return pw && pw->pw_name && *pw->pw_name ? xstrdup(pw->pw_name) : NULL;
#endif
}

static char *replace_all(const char *src, int flags, const char *text, const char *with) {
    rxbt_t *rx = rxbt_compile(src, flags, NULL);
    if (!rx) return xstrdup(text);
    rule_t r = {rx, R_FIXED, with};
    char *out = apply_rule(&r, text);
    rxbt_free(rx);
    return out;
}

/* redactUserIdentity: the home directory becomes `~`, the login name `<user>` where it names the user (a home path
 * the first rewrite missed, `~<user>`, a reverse-DNS label, `<user>@host`); `root` names no one */
static char *redact_user_identity(const char *text) {
    char *cur = xstrdup(text);
    const char *home = home_dir();
    if (home && strlen(home) > 1) {
        char *fwd = str_replace(home, "\\", "/");
        const char *forms[] = {home, fwd};
        for (size_t i = 0; i < (str_eq(home, fwd) ? 1u : 2u); i++) {
            sb_t p = SB_INIT;
            sb_append(&p, "(?<![\\p{L}\\p{N}_.-])");
            js_rx_escape(&p, forms[i]);
            sb_append(&p, "(?![\\p{L}\\p{N}_-]|\\.[\\p{L}\\p{N}])");
            char *next = replace_all(sb_cstr(&p), RX_ICASE, cur, "~");
            sb_free(&p);
            free(cur);
            cur = next;
        }
        free(fwd);
    }
    char *user = user_name();
    if (user && !str_eq(user, "root")) {
        sb_t n = SB_INIT;
        js_rx_escape(&n, user);
        char *pat = xasprintf("(?<=(?<![\\p{L}\\p{N}])(?:Users|home)[/\\\\-]|~|(?<![\\p{L}\\p{N}])(?:com|org|net|io|dev)\\.)%s"
                              "(?![\\p{L}\\p{N}])|(?<![\\p{L}\\p{N}])%s(?=@)",
                              sb_cstr(&n), sb_cstr(&n));
        char *next = replace_all(pat, RX_ICASE, cur, "<user>");
        free(pat);
        sb_free(&n);
        free(cur);
        cur = next;
    }
    free(user);
    return cur;
}

char *autoqa_redact(const char *text) {
    char *ids = redact_identifiers(text ? text : "");
    char *r = redact_user_identity(ids);
    free(ids);
    return r;
}
