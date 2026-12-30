#include "coding/loginexpiry.h"

#include <ctype.h>
#include <string.h>

#include "ai/ai.h"
#include "config/auth.h"
#include "core/fs.h"
#include "tui/ansi.h"

#define DAY_MS (24LL * 3600000)
#define NOTICE_DAYS 3
#define NOTICE_LABEL_MAX 80

int64_t login_deadline(const json_t *cred, int64_t grant_ttl_ms) {
    int64_t stated = json_get_int(cred, "refreshExpires", 0), authorized = json_get_int(cred, "authorizedAt", 0);
    if (grant_ttl_ms <= 0 || !json_get_str(cred, "access") || (!stated && !authorized)) return 0;
    /* the current access token keeps working past the grant's end: for a long-lived login its own expiry a year out */
    return MAX(stated ? stated : authorized + grant_ttl_ms, json_get_int(cred, "expires", 0));
}

/* loginIdForScope: the /login id that mints a credential stored under `provider` with exactly these granted scopes */
static const char *login_id_for_scope(const char *provider, const char *scope) {
    if (!scope) return provider;
    size_t granted = 0;
    for (const char *p = scope; *p; p += strcspn(p, " "), p += strspn(p, " ")) granted++;
    const json_t *d, *s;
    json_arr_foreach(auth_oauth_providers(), i, d) {
        const json_t *login = json_get_obj(d, "login"), *scopes = json_get_arr(login, "scopes");
        if (!str_eq(json_get_str(d, "storeAs"), provider) || !str_eq(json_get_str(login, "kind"), "oauth-code") ||
            json_len(scopes) != granted)
            continue;
        bool all = true;
        json_arr_foreach(scopes, k, s) {
            const char *want = json_sv(s) ? json_sv(s) : "", *p = scope;
            size_t n = strlen(want);
            bool hit = false;
            for (; *p && !hit; p += strcspn(p, " "), p += strspn(p, " ")) hit = strcspn(p, " ") == n && !strncmp(p, want, n);
            all = all && hit;
        }
        if (all) return json_get_str(d, "id");
    }
    return provider;
}

/* noticeAccountLabel: provider-supplied email and organization on one inert, bounded row (owned) */
static char *account_label(const json_t *cred) {
    static const char *const BASE[] = {"email", "accountId", "projectId"};
    const char *base = NULL, *org = json_get_str(cred, "orgName");
    for (size_t i = 0; i < ARRAY_LEN(BASE) && str_empty(base); i++) base = json_get_str(cred, BASE[i]);
    if (str_empty(base)) return xstrdup("");
    if (str_empty(org)) org = json_get_str(cred, "orgId");
    char *raw = !str_empty(org) && strcmp(org, base) ? xasprintf("%s (%s)", base, org) : xstrdup(base), *clean = tui_strip_ansi(raw);
    for (unsigned char *p = (unsigned char *)clean; *p; p++)
        if (*p < ' ' || *p == 0x7f) *p = ' ';
    char *t = str_trim(clean), *out = tui_truncate_to_width(t, NOTICE_LABEL_MAX, NULL);
    free(t);
    free(clean);
    free(raw);
    return out;
}

strvec_t login_expiry_notices(int64_t now) {
    strvec_t out = {0};
    char *path = omc_agent_path("login-notices.json");
    size_t n = 0;
    char *text = fs_read(path, &n);
    json_t *claims = text ? json_parse(text, n, NULL) : NULL;
    free(text);
    if (!json_is_obj(claims)) {
        json_free(claims);
        claims = json_obj();
    }
    const json_t *d;
    json_arr_foreach(auth_oauth_providers(), i, d) {
        const char *provider = json_get_str(d, "id");
        int64_t ttl = json_get_int(d, "grantTtlMs", 0);
        json_t *cred = ttl > 0 ? auth_get_credential_raw(provider) : NULL;
        int64_t ends = login_deadline(cred, ttl), remaining = ends - now;
        int64_t days = remaining > 0 ? (remaining + DAY_MS - 1) / DAY_MS : 0;
        if (ends && days >= 1 && days <= NOTICE_DAYS) {
            const char *id = json_get_str(cred, "accountId") ? json_get_str(cred, "accountId") : json_get_str(cred, "email");
            const char *org = json_get_str(cred, "orgId");
            char *key = xasprintf("login-expiry|%s|%s|%s|%lld", provider, id ? id : "", org ? org : "", (long long)days);
            if (json_get_int(claims, key, 0) <= now) {
                /* a last token refresh can push the deadline back by hours; the claim must outlive that */
                json_set_int(claims, key, ends + DAY_MS);
                char *label = account_label(cred), *left = ai_format_duration(remaining);
                strvec_push_own(&out, xasprintf("%s login%s%s expires in %s. Run /login %s to renew it.",
                                                catalog_provider_display_name(provider), *label ? " for " : "", label, left,
                                                login_id_for_scope(provider, json_get_str(cred, "scope"))));
                free(label);
                free(left);
            }
            free(key);
        }
        json_free(cred);
    }
    if (out.n) {
        json_t *kept = json_obj(), *v;
        const char *k;
        json_obj_foreach(claims, i, k, v) if (json_is_num(v) && v->u.num.d > (double)now) json_set(kept, k, json_clone(v));
        char *s = json_dump(kept, 0);
        fs_write_atomic(path, s, strlen(s), 0600);
        free(s);
        json_free(kept);
    }
    json_free(claims);
    free(path);
    return out;
}
