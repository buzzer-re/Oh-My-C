/* usage_reset.c - saved rate-limit resets (ports of omp packages/ai/src/auth/resets.ts for OpenAI Codex and Claude,
 * and coding-agent slash-commands/helpers/reset-usage.ts). omc keeps one auth.json credential per provider; its
 * credentialId is the entry's 1-based position in auth.json. */
#define _GNU_SOURCE
#include "usage.h"

#include "ai/ai.h"
#include "config/auth.h"
#include "session/trace.h"

#include <math.h>

static const char *provider_base_url(const char *provider) {
    /* the first chat row leads: a judge row may live on its own endpoint (OpenCode Go's Jev judge on
     * /inference/systemone serves no /v1/usage, omp d969377c91); judge-only providers resolve through their judges */
    const char *fallback = NULL;
    for (size_t i = 0; i < catalog_count(); i++) {
        const ai_model_t *m = catalog_at(i);
        if (!str_eq(m->provider, provider) || !m->base_url || !*m->base_url) continue;
        if (str_eq(catalog_model_kind(m), "chat")) return m->base_url;
        if (!fallback) fallback = m->base_url;
    }
    return fallback;
}

/* the stored OAuth account of provider: its credentialId, 0 when none is stored */
static int64_t stored_oauth_id(const char *provider) {
    json_t *all = auth_list(), *e;
    int64_t id = 0, found = 0;
    json_arr_foreach(all, i, e) {
        id++;
        if (str_eq(json_get_str(e, "provider"), provider) && str_eq(json_get_str(e, "type"), "oauth")) {
            found = id;
            break;
        }
    }
    json_free(all);
    return found;
}

static json_t *list_account(const char *provider, const char *active_provider) {
    int64_t cid = stored_oauth_id(provider);
    if (!cid) return NULL;
    json_t *cred = auth_get_credential(provider);
    json_t *st = json_obj();
    json_set_int(st, "credentialId", cid);
    static const char *const keys[] = {"accountId", "email", "orgId", "orgName"};
    for (size_t k = 0; k < ARRAY_LEN(keys); k++)
        if (json_get_str(cred, keys[k]) && *json_get_str(cred, keys[k])) json_set_str(st, keys[k], json_get_str(cred, keys[k]));
    json_set_bool(st, "active", str_eq(active_provider, provider));
    json_set_str(st, "provider", provider);
    const char *token = json_get_str(cred, "access");
    bool claude = str_eq(provider, "anthropic");
    json_t *list = !token ? NULL
                   : claude ? usage_claude_list_resets(token, json_get_str(cred, "orgId"), provider_base_url(provider), NULL)
                            : usage_codex_list_resets(token, json_get_str(cred, "accountId"), provider_base_url(provider), 10000);
    if (!token || !list) {
        json_set_int(st, "availableCount", 0);
        json_set(st, "credits", json_arr());
        json_set_str(st, "error", !token ? "Account no longer available" : "Failed to load saved resets");
    } else {
        const char *k;
        json_t *v;
        json_obj_foreach(list, i, k, v) if (strcmp(k, "baseUrl") && strcmp(k, "report")) json_set(st, k, json_clone(v));
    }
    json_free(list);
    json_free(cred);
    return st;
}

json_t *usage_list_reset_credits(const char *active_provider) {
    json_t *out = json_arr(), *st;
    if ((st = list_account("openai-codex", active_provider))) json_push(out, st);
    if ((st = list_account("anthropic", active_provider))) json_push(out, st);
    return out;
}

json_t *usage_list_reset_credits_for(const char *provider, const char *active_provider) {
    json_t *out = json_arr(), *st;
    if ((st = list_account(provider, active_provider))) json_push(out, st);
    return out;
}

/* pickSoonestExpiringCredit */
static const json_t *soonest_credit(const json_t *credits) {
    const json_t *best = NULL, *undated = NULL, *c;
    double best_exp = INFINITY;
    json_arr_foreach(credits, i, c) {
        const char *s = json_get_str(c, "status");
        if (s && strcmp(s, "available")) continue;
        double e;
        const char *x = json_get_str(c, "expiresAt");
        if (!x || !trace_parse_iso_ms(x, &e)) {
            if (!undated) undated = c;
            continue;
        }
        if (e < best_exp) best = c, best_exp = e;
    }
    return best ? best : undated ? undated : json_at(credits, 0);
}

/* isSpendableResetCredit: still unspent and unexpired at `now` */
static bool credit_spendable(const json_t *c, int64_t now) {
    const char *st = json_get_str(c, "status");
    if (str_eq(st, "expired") || str_eq(st, "redeemed")) return false;
    if (json_is_num(json_get(c, "remainingCount")) && json_get_num(c, "remainingCount", 0) == 0) return false;
    double e;
    const char *x = json_get_str(c, "expiresAt");
    return !x || !trace_parse_iso_ms(x, &e) || e > (double)now;
}

/* groupResetCreditsByClears: how many kinds of spendable credit (by the exact set of limits each clears) the list holds;
 * more than one makes which one to spend a choice */
static size_t clear_groups(const json_t *credits, int64_t now) {
    strvec_t keys = {0};
    const json_t *c, *w;
    json_arr_foreach(credits, i, c) {
        if (!credit_spendable(c, now)) continue;
        strvec_t ids = {0};
        json_arr_foreach(json_get_arr(c, "clears"), k, w) if (json_is_str(w) && !strvec_contains(&ids, json_sv(w))) strvec_push(&ids, json_sv(w));
        strvec_sort(&ids);
        char *key = strvec_join(&ids, ",");
        if (!strvec_contains(&keys, key)) strvec_push(&keys, key);
        free(key);
        strvec_free(&ids);
    }
    size_t n = keys.n;
    strvec_free(&keys);
    return n;
}

static json_t *outcome(json_t *out, bool ok, const char *code) {
    json_set_bool(out, "ok", ok);
    json_set_str(out, "code", code);
    return out;
}

static json_t *redeem_reset_credit(const json_t *target) {
    const char *provider = json_get_str(target, "provider");
    json_t *out = json_obj();
    json_set_str(out, "provider", provider ? provider : "");
    bool claude = str_eq(provider, "anthropic");
    if (!claude && !str_eq(provider, "openai-codex")) return outcome(out, false, "unsupported_provider");
    int64_t cid = stored_oauth_id(provider);
    if (!cid || cid != json_get_int(target, "credentialId", -1)) return outcome(out, false, "no_account");
    json_t *cred = auth_get_credential(provider);
    const char *token = json_get_str(cred, "access"), *acc = json_get_str(cred, "accountId");
    if (acc) json_set_str(out, "accountId", acc);
    if (json_get_str(cred, "email")) json_set_str(out, "email", json_get_str(cred, "email"));
    if (json_get_str(cred, "orgId")) json_set_str(out, "orgId", json_get_str(cred, "orgId"));
    const char *base = provider_base_url(provider);
    if (!token) {
        json_free(cred);
        return outcome(out, false, "account_unavailable");
    }
    char *credit = json_get_str(target, "creditId") ? xstrdup(json_get_str(target, "creditId")) : NULL;
    if (claude) {
        json_t *list = usage_claude_list_resets(token, json_get_str(cred, "orgId"), base, NULL);
        if (!list) {
            free(credit);
            json_free(cred);
            return outcome(out, false, "credit_list_failed");
        }
        const char *next = json_get_str(list, "nextCreditId");
        const json_t *sel = NULL, *c;
        json_arr_foreach(json_get_arr(list, "credits"), i, c) if (next && str_eq(json_get_str(c, "id"), next)) sel = c;
        if (credit && !str_eq(credit, next)) {
            json_set_str(out, "creditId", credit);
            outcome(out, false, "offer_changed");
        } else if (!json_get_bool(list, "eligible", false) || !sel || !json_get_bool(sel, "usable", false) ||
                   json_get_num(list, "redeemableCount", 0) < 1) {
            outcome(out, false, json_get_int(list, "availableCount", 0) > 0 ? "ineligible" : "no_credit");
            if (json_get_str(list, "reason")) json_set_str(out, "reason", json_get_str(list, "reason"));
        } else if (!credit && clear_groups(json_get_arr(list, "credits"), now_ms()) > 1) {
            /* grants that clear different limits are different resets: spending whichever the server offers next
             * must be the caller's explicit choice (omp b1bd66a263) */
            outcome(out, false, "credit_choice_required");
        } else {
            const char *org = json_get_str(list, "orgId") ? json_get_str(list, "orgId") : json_get_str(cred, "orgId");
            const char *lb = json_get_str(list, "baseUrl");
            /* the discovery base is the OAuth API root (…/api/oauth); consume resolves the API root from it */
            json_t *r = usage_claude_consume_reset(token, org, lb ? lb : base, sel);
            outcome(out, json_get_bool(r, "ok", false), json_get_str(r, "code"));
            if (json_get_str(r, "reason")) json_set_str(out, "reason", json_get_str(r, "reason"));
            if (json_get(r, "cleared")) json_set(out, "cleared", json_clone(json_get(r, "cleared")));
            json_set_str(out, "creditId", json_get_str(sel, "id"));
            json_free(r);
        }
        json_free(list);
    } else {
        if (!credit) {
            json_t *list = usage_codex_list_resets(token, acc, base, 15000);
            if (!list) {
                json_free(cred);
                return outcome(out, false, "credit_list_failed");
            }
            const json_t *c = soonest_credit(json_get_arr(list, "credits"));
            if (c) credit = xstrdup(json_get_str(c, "id"));
            json_free(list);
            if (!credit) {
                json_free(cred);
                return outcome(out, false, "no_credit");
            }
        }
        json_t *r = usage_codex_consume_reset(token, acc, base, credit);
        outcome(out, json_get_bool(r, "ok", false), json_get_str(r, "code"));
        json_set_str(out, "creditId", credit);
        json_free(r);
    }
    if (json_get_bool(out, "ok", false)) usage_invalidate_after_reset(provider, json_get_arr(out, "cleared"));
    free(credit);
    json_free(cred);
    return out;
}

/* logResetSpend (omp f298a7a9b2, ef971be6a5): every saved-reset spend attempt is logged at info, naming the account by
 * credential id only; omc spends resets only on a user's `/usage reset` / `omc usage reset` (trigger "manual") */
json_t *usage_redeem_reset_credit(const json_t *target) {
    json_t *out = redeem_reset_credit(target);
    json_t *rec = json_obj();
    json_set_str(rec, "provider", json_get_str(target, "provider") ? json_get_str(target, "provider") : "");
    if (json_get(target, "credentialId")) json_set_int(rec, "credentialId", json_get_int(target, "credentialId", 0));
    const char *credit = json_get_str(out, "creditId") ? json_get_str(out, "creditId") : json_get_str(target, "creditId");
    if (credit) json_set_str(rec, "creditId", credit);
    json_set_str(rec, "trigger", "manual");
    json_set_str(rec, "code", json_get_str(out, "code") ? json_get_str(out, "code") : "");
    if (json_get(out, "cleared")) json_set(rec, "cleared", json_clone(json_get(out, "cleared")));
    char *d = json_dump(rec, 0);
    LOGI("reset spend %s", d);
    free(d);
    json_free(rec);
    return out;
}

/* ---------- reset-usage.ts ---------- */

static json_t *reset_account(const json_t *st) {
    const char *provider = json_get_str(st, "provider");
    usage_reset_summary_t s;
    bool has = usage_reset_summary(st, now_ms(), &s);
    int64_t avail = json_get_int(st, "availableCount", 0);
    int64_t advertised = json_is_num(json_get(st, "redeemableCount")) ? json_get_int(st, "redeemableCount", 0) : avail;
    int64_t redeemable = str_eq(provider, "anthropic") && !json_get_str(st, "nextCreditId") ? 0 : advertised;
    const char *identity = json_get_str(st, "email") ? json_get_str(st, "email") : json_get_str(st, "accountId") ? json_get_str(st, "accountId") : "account";
    const char *org = json_get_str(st, "orgName") ? json_get_str(st, "orgName") : json_get_str(st, "orgId");
    json_t *a = json_obj();
    char *label = org ? xasprintf("%s \xc2\xb7 %s", identity, org) : xstrdup(identity);
    json_set_str(a, "label", label);
    free(label);
    json_set_str(a, "provider", provider);
    json_set_str(a, "providerLabel", catalog_provider_display_name(provider));
    json_set_int(a, "availableCount", avail);
    json_set_int(a, "redeemableCount", redeemable);
    json_t *t = json_obj();
    json_set_int(t, "credentialId", json_get_int(st, "credentialId", 0));
    json_set_str(t, "provider", provider);
    static const char *const keys[] = {"accountId", "email", "orgId"};
    for (size_t k = 0; k < ARRAY_LEN(keys); k++)
        if (json_get_str(st, keys[k])) json_set_str(t, keys[k], json_get_str(st, keys[k]));
    if (json_get_str(st, "nextCreditId")) json_set_str(t, "creditId", json_get_str(st, "nextCreditId"));
    json_set(a, "target", t);
    json_set_bool(a, "active", json_get_bool(st, "active", false));
    if (json_get_str(st, "error")) json_set_str(a, "error", json_get_str(st, "error"));
    const char *reason = has ? s.unavailable_reason : NULL;
    if (!reason && str_eq(provider, "anthropic") && advertised > 0 && !json_get_str(st, "nextCreditId"))
        reason = "the provider did not identify a grant that can be safely spent";
    if (!reason && avail > 0 && redeemable == 0) reason = "not usable right now";
    if (reason) json_set_str(a, "unavailableReason", reason);
    if (has && s.soonest_expiry) json_set_str(a, "expiresAt", s.soonest_expiry);
    usage_reset_summary_free(&s);
    json_set(a, "credits", json_get_arr(st, "credits") ? json_clone(json_get_arr(st, "credits")) : json_arr());
    return a;
}

/* describeClears: the limits a credit clears, in words; NULL when the provider does not report them (Codex) */
static char *describe_clears(const json_t *c) {
    const json_t *cl = json_get_arr(c, "clears"), *w;
    if (!json_len(cl)) return NULL;
    sb_t b = SB_INIT;
    sb_append(&b, "clears ");
    json_arr_foreach(cl, i, w) sb_appendf(&b, "%s%s", i ? " + " : "", usage_reset_window_name(json_is_str(w) ? json_sv(w) : ""));
    return sb_detach(&b);
}

/* nameCredit: `<id> “title”` */
static char *name_credit(const json_t *c) {
    char *id = usage_one_line(json_get_str(c, "id") ? json_get_str(c, "id") : "");
    if (!json_get_str(c, "title") || !*json_get_str(c, "title")) return id;
    char *t = usage_one_line(json_get_str(c, "title")), *r = xasprintf("%s \xe2\x80\x9c%s\xe2\x80\x9d", id, t);
    free(id), free(t);
    return r;
}

/* nameCreditWithClears: `<id> “title” (clears …)` */
static char *name_credit_with_clears(const json_t *c) {
    char *n = name_credit(c), *cl = describe_clears(c);
    if (!cl) return n;
    char *r = xasprintf("%s (%s)", n, cl);
    free(n), free(cl);
    return r;
}

static bool credit_unusable(const json_t *c) {
    const json_t *u = json_get(c, "usable");
    const char *st = json_get_str(c, "status");
    return (json_is_bool(u) && !u->u.b) || (st && strcmp(st, "available"));
}

/* formatResetCreditLine: one credit's id, title, what it clears, whether it can be spent now, and expiry */
static char *credit_line(const json_t *a, const json_t *c) {
    const char *next = json_get_str(json_get_obj(a, "target"), "creditId"), *id = json_get_str(c, "id");
    const char *st = json_get_str(c, "status");
    bool claude = str_eq(json_get_str(a, "provider"), "anthropic");
    sb_t usable = SB_INIT;
    if (credit_unusable(c)) {
        char *s = usage_one_line(st ? st : "unavailable");
        sb_appendf(&usable, "not usable now (%s", s);
        free(s);
        if (claude && next && !str_eq(next, id) && !str_eq(st, "redeemed") && !str_eq(st, "expired")) {
            char *n = usage_one_line(next);
            sb_appendf(&usable, ", %s is offered first", n);
            free(n);
        }
        sb_putc(&usable, ')');
    } else sb_append(&usable, "usable now");
    if (claude && next && str_eq(next, id)) sb_append(&usable, ", offered next");
    sb_t b = SB_INIT;
    char *n = name_credit(c), *cl = describe_clears(c);
    sb_append(&b, n);
    if (cl) sb_appendf(&b, " \xc2\xb7 %s", cl);
    sb_appendf(&b, " \xc2\xb7 %s", sb_cstr(&usable));
    if (json_is_num(json_get(c, "remainingCount")) && json_get_num(c, "remainingCount", 1) != 1) {
        sb_append(&b, " \xc2\xb7 ");
        json_js_num_sb(&b, json_get_num(c, "remainingCount", 0));
        sb_append(&b, " left");
    }
    if (json_get_str(c, "expiresAt")) {
        char *e = usage_one_line(json_get_str(c, "expiresAt"));
        sb_appendf(&b, " \xc2\xb7 expires %s", e);
        free(e);
    }
    free(n), free(cl);
    sb_free(&usable);
    return sb_detach(&b);
}

/* creditCommand: `<command> <provider>/<credential id>:<credit id>` */
static char *credit_command(const char *command, const json_t *a, const json_t *c) {
    return xasprintf("%s %s/%lld:%s", command, json_get_str(a, "provider"), (long long)json_get_int(json_get_obj(a, "target"), "credentialId", 0),
                     json_get_str(c, "id") ? json_get_str(c, "id") : "");
}

json_t *usage_reset_credit_choice(const json_t *a) {
    const json_t *credits = json_get_arr(a, "credits"), *c;
    int64_t now = now_ms();
    if (clear_groups(credits, now) <= 1) return NULL;
    json_t *out = json_arr();
    json_arr_foreach(credits, i, c) if (credit_spendable(c, now)) json_push(out, json_clone(c));
    return out;
}


/* selectorCreditUnavailable: why the picker cannot spend `c` now; NULL for the offered, usable grant (owned) */
static char *selector_credit_unavailable(const json_t *a, const json_t *c) {
    const char *st = json_get_str(c, "status"), *next = json_get_str(json_get_obj(a, "target"), "creditId");
    if (str_eq(st, "redeemed") || str_eq(st, "expired")) return xstrdup(st);
    if (str_eq(json_get_str(a, "provider"), "anthropic") && !str_eq(json_get_str(c, "id"), next)) {
        if (!next) return xstrdup("Claude offers no saved reset now");
        char *n = usage_one_line(next), *r = xasprintf("not offered next; Claude offers %s first", n);
        free(n);
        return r;
    }
    if (json_get_int(a, "redeemableCount", 0) <= 0 || credit_unusable(c)) {
        const char *ur = json_get_str(a, "unavailableReason");
        return xstrdup(ur ? ur : st ? st : "not usable now");
    }
    return NULL;
}

json_t *usage_reset_selector_accounts(const json_t *accounts) {
    json_t *out = json_arr(), *a, *c;
    json_arr_foreach(accounts, i, a) {
        json_t *choice = json_get_str(a, "error") ? NULL : usage_reset_credit_choice(a);
        if (!choice) {
            json_t *row = json_clone(a);
            if (!json_get_str(a, "error")) {
                json_t *lines = json_arr();
                json_arr_foreach(json_get_arr(a, "credits"), k, c) json_push(lines, json_str_own(credit_line(a, c)));
                json_set(row, "creditLines", lines);
            }
            json_push(out, row);
            continue;
        }
        json_free(choice);
        /* resets that clear different limits: one row per reset, only the offered usable one confirmable */
        json_arr_foreach(json_get_arr(a, "credits"), k, c) {
            json_t *row = json_clone(a);
            char *un = selector_credit_unavailable(a, c);
            json_set_num(row, "availableCount", json_is_num(json_get(c, "remainingCount")) ? json_get_num(c, "remainingCount", 1) : 1);
            json_set_int(row, "redeemableCount", un ? 0 : 1);
            json_del(row, "unavailableReason");
            if (un) json_set_str(row, "unavailableReason", un);
            json_del(row, "expiresAt");
            if (json_get_str(c, "expiresAt")) json_set_str(row, "expiresAt", json_get_str(c, "expiresAt"));
            json_set(row, "credit", json_clone(c));
            json_t *t = json_get_obj(row, "target");
            json_del(t, "creditId");
            if (!un) json_set_str(t, "creditId", json_get_str(c, "id"));
            json_set(row, "creditLine", json_str_own(credit_line(a, c)));
            free(un);
            json_push(out, row);
        }
    }
    return out;
}

static int cmp_accounts(const void *pa, const void *pb) {
    const json_t *a = *(json_t *const *)pa, *b = *(json_t *const *)pb;
    bool aa = json_get_bool(a, "active", false), ba = json_get_bool(b, "active", false);
    if (aa != ba) return aa ? -1 : 1;
    int64_t ar = json_get_int(a, "redeemableCount", 0), br = json_get_int(b, "redeemableCount", 0);
    if (ar != br) return br > ar ? 1 : -1;
    int64_t av = json_get_int(a, "availableCount", 0), bv = json_get_int(b, "availableCount", 0);
    if (av != bv) return bv > av ? 1 : -1;
    int c = strcmp(json_get_str(a, "provider"), json_get_str(b, "provider"));
    if (c) return c;
    return strcmp(json_get_str(a, "label"), json_get_str(b, "label"));
}

json_t *usage_reset_accounts(const json_t *statuses) {
    size_t n = json_len(statuses);
    json_t **v = xcalloc(n ? n : 1, sizeof *v);
    for (size_t i = 0; i < n; i++) v[i] = reset_account(json_at(statuses, i));
    xqsort(v, n, sizeof *v, cmp_accounts);
    json_t *out = json_arr();
    for (size_t i = 0; i < n; i++) json_push(out, v[i]);
    free(v);
    return out;
}

char *usage_reset_account_line(const json_t *a) {
    sb_t d = SB_INIT;
    if (json_get_str(a, "error")) {
        char *e = usage_one_line(json_get_str(a, "error"));
        sb_appendf(&d, "unavailable (%s)", e);
        free(e);
    } else {
        sb_appendf(&d, "%lld saved, %lld usable now", (long long)json_get_int(a, "availableCount", 0),
                   (long long)json_get_int(a, "redeemableCount", 0));
        if (json_get_str(a, "expiresAt")) {
            char *e = usage_one_line(json_get_str(a, "expiresAt"));
            sb_appendf(&d, ", expires %s", e);
            free(e);
        }
        if (json_get_int(a, "redeemableCount", 0) == 0 && json_get_str(a, "unavailableReason")) {
            char *e = usage_one_line(json_get_str(a, "unavailableReason"));
            sb_appendf(&d, " (%s)", e);
            free(e);
        }
    }
    char *label = usage_one_line(json_get_str(a, "label")), *pl = usage_one_line(json_get_str(a, "providerLabel"));
    sb_t r = SB_INIT;
    sb_appendf(&r, "- %s [%s \xc2\xb7 %s/%lld]: %s%s", label, pl, json_get_str(a, "provider"),
               (long long)json_get_int(json_get_obj(a, "target"), "credentialId", 0), sb_cstr(&d),
               json_get_bool(a, "active", false) ? " (active)" : "");
    /* then one line per credit: its id, title and what it clears */
    const json_t *c;
    if (!json_get_str(a, "error"))
        json_arr_foreach(json_get_arr(a, "credits"), i, c) {
            char *l = credit_line(a, c);
            sb_appendf(&r, "\n    %s", l);
            free(l);
        }
    free(label);
    free(pl);
    sb_free(&d);
    return sb_detach(&r);
}

static const char *normalize_provider(const char *v) {
    char *t = str_trim(v), *l = str_lower(t);
    free(t);
    const char *r = NULL;
    if (!strcmp(l, "anthropic") || !strcmp(l, "claude")) r = "anthropic";
    else if (!strcmp(l, "openai-codex") || !strcmp(l, "codex")) r = "openai-codex";
    free(l);
    return r;
}

json_t *usage_resolve_reset_target(const json_t *accounts, const char *arg, const char *command, char **err) {
    char *text = str_trim(arg ? arg : "");
    char *slash = strchr(text, '/');
    if (!slash || slash == text) {
        *err = xasprintf("Choose an account with `%s <provider>/<credential id>`.", command);
        free(text);
        return NULL;
    }
    *slash = 0;
    const char *provider = normalize_provider(text);
    if (!provider) {
        char *o = usage_one_line(text);
        *err = xasprintf("Unknown reset provider \"%s\". Use anthropic or openai-codex.", o);
        free(o);
        free(text);
        return NULL;
    }
    /* `<provider>/<account>[:<credit id>]`: the exact saved reset to spend */
    char *colon = strchr(slash + 1, ':'), *credit_id = NULL;
    if (colon) {
        *colon = 0;
        credit_id = str_trim(colon + 1);
        if (!*credit_id) {
            *err = xasprintf("Name the saved reset after the colon, as `%s` lists it, or leave the colon out.", command);
            free(credit_id);
            free(text);
            return NULL;
        }
    }
    char *acct_t = str_trim(slash + 1), *acct = str_lower(acct_t);
    free(acct_t);
    bool numeric = *acct != 0;
    for (const char *p = acct; *p; p++)
        if (*p < '0' || *p > '9') numeric = false;
    int64_t cid = numeric ? strtoll(acct, NULL, 10) : -1;
    const json_t *found = NULL, *a;
    json_arr_foreach(accounts, i, a) {
        if (!str_eq(json_get_str(a, "provider"), provider)) continue;
        if (!strcmp(acct, "active") ? json_get_bool(a, "active", false)
                                    : numeric && json_get_int(json_get_obj(a, "target"), "credentialId", -2) == cid) {
            found = a;
            break;
        }
    }
    free(acct);
    if (!found) {
        char *t2 = str_trim(arg), *o = usage_one_line(t2);
        *err = xasprintf("No stored account matches \"%s\". List choices with `%s`.", o, command);
        free(o);
        free(t2);
        free(text);
        free(credit_id);
        return NULL;
    }
    free(text);
    char *label = usage_one_line(json_get_str(found, "label")), *pl = usage_one_line(json_get_str(found, "providerLabel"));
    char *who = xasprintf("%s [%s]", label, pl);
    free(label), free(pl);
    json_t *r = NULL;
    const json_t *credits = json_get_arr(found, "credits"), *c;
    if (json_get_str(found, "error")) {
        char *e = usage_one_line(json_get_str(found, "error"));
        *err = xasprintf("%s: saved resets unavailable (%s), so nothing was spent.", who, e);
        free(e);
    } else if (credit_id) {
        /* a credit id spends exactly that credit */
        const json_t *chosen = NULL, *offered = NULL;
        const char *next = json_get_str(json_get_obj(found, "target"), "creditId");
        json_arr_foreach(credits, i, c) {
            if (str_eq(json_get_str(c, "id"), credit_id)) chosen = c;
            if (next && str_eq(json_get_str(c, "id"), next)) offered = c;
        }
        if (!chosen) {
            strvec_t ids = {0};
            json_arr_foreach(credits, i, c) strvec_push_own(&ids, usage_one_line(json_get_str(c, "id") ? json_get_str(c, "id") : ""));
            char *known = strvec_join(&ids, ", "), *o = usage_one_line(credit_id);
            char *has = *known ? xasprintf(" (it has %s)", known) : xstrdup("");
            *err = xasprintf("%s: no saved reset \"%s\" on this account%s, so nothing was spent. List them with `%s`.", who, o, has, command);
            free(known), free(o), free(has);
            strvec_free(&ids);
        } else if (str_eq(provider, "anthropic") && !str_eq(json_get_str(chosen, "id"), next)) {
            char *ch = name_credit_with_clears(chosen);
            if (offered) {
                char *of = name_credit_with_clears(offered), *cmd = credit_command(command, found, offered);
                *err = xasprintf("%s: Claude offers %s next, not %s. Spend the offered one with `%s`, or wait until it is used or expires. "
                                 "Nothing was spent.",
                                 who, of, ch, cmd);
                free(of), free(cmd);
            } else {
                const char *ur = json_get_str(found, "unavailableReason");
                char *u = ur ? usage_one_line(ur) : NULL, *paren = u ? xasprintf(" (%s)", u) : xstrdup("");
                *err = xasprintf("%s: Claude offers no saved reset to spend right now, so %s can't be spent%s. Nothing was spent.", who, ch, paren);
                free(u), free(paren);
            }
            free(ch);
        } else if (json_get_int(found, "redeemableCount", 0) <= 0 || credit_unusable(chosen)) {
            const char *reason = json_get_str(found, "unavailableReason") ? json_get_str(found, "unavailableReason") : json_get_str(chosen, "status");
            char *n = name_credit(chosen), *u = reason ? usage_one_line(reason) : NULL, *paren = u ? xasprintf(" (%s)", u) : xstrdup("");
            *err = xasprintf("%s: %s is not usable right now%s, so nothing was spent.", who, n, paren);
            free(n), free(u), free(paren);
        } else {
            r = json_clone(found);
            json_set(r, "credit", json_clone(chosen));
            json_set_str(json_get_obj(r, "target"), "creditId", json_get_str(chosen, "id"));
        }
    } else if (json_get_int(found, "redeemableCount", 0) <= 0) {
        const char *ur = json_get_str(found, "unavailableReason");
        char *e = ur ? usage_one_line(ur) : NULL;
        char *reason = e ? xasprintf(" (%s)", e) : xstrdup("");
        *err = xasprintf("%s: no saved resets usable right now%s.", who, reason);
        free(reason);
        free(e);
    } else {
        json_t *choice = usage_reset_credit_choice(found);
        if (choice) {
            /* an account holding credits that clear different limits is refused: a reset type is never picked for the
             * user */
            sb_t b = SB_INIT;
            sb_appendf(&b, "%s: this account holds saved resets that clear different limits, so name the one to spend. Nothing was spent.", who);
            json_arr_foreach(choice, i, c) {
                char *l = credit_line(found, c), *cmd = credit_command(command, found, c);
                sb_appendf(&b, "\n  - %s\n    %s", l, cmd);
                free(l), free(cmd);
            }
            *err = sb_detach(&b);
            json_free(choice);
        } else r = json_clone(found);
    }
    free(who);
    free(credit_id);
    return r;
}

char *usage_describe_redeem(const json_t *o, const char *label) {
    const char *prov = json_get_str(o, "provider");
    char *p = prov && *prov ? xasprintf(" (%s)", catalog_provider_display_name(prov)) : xstrdup("");
    char *reason = json_get_str(o, "reason") ? xasprintf(" \xe2\x80\x94 %s", json_get_str(o, "reason")) : xstrdup("");
    const char *code = json_get_str(o, "code");
    if (!code) code = "";
    char *r;
    if (!strcmp(code, "reset")) {
        const json_t *cl = json_get_arr(o, "cleared");
        size_t n = json_len(cl);
        const char *scope;
        char *own = NULL;
        if (n == 1 && str_eq(json_sv(json_at(cl, 0)), "anthropic:5h")) scope = "Claude's 5h session limit has been refreshed; weekly limits are unchanged";
        else if (n > 0) scope = own = xasprintf("the covered rate-limit window%s been refreshed", n == 1 ? " has" : "s have");
        else scope = "your rate-limit window has been refreshed";
        r = xasprintf("Reset applied for %s%s \xe2\x80\x94 %s.", label, p, scope);
        free(own);
    } else if (!strcmp(code, "already_redeemed")) r = xasprintf("%s%s: that reset was already redeemed.", label, p);
    else if (!strcmp(code, "no_credit")) r = xasprintf("%s%s: no saved resets available to spend%s.", label, p, reason);
    else if (!strcmp(code, "credit_list_failed"))
        r = xasprintf("%s%s: couldn't load this account's saved resets (network/auth) \xe2\x80\x94 nothing was spent, try again.", label, p);
    else if (!strcmp(code, "nothing_to_reset"))
        r = xasprintf("%s%s: nothing to reset right now \xe2\x80\x94 your covered limits aren't constrained, so no credit was spent.", label, p);
    else if (!strcmp(code, "no_account")) r = xasprintf("Could not find the stored account %s%s.", label, p);
    else if (!strcmp(code, "account_unavailable")) r = xasprintf("%s%s: could not authenticate this account \xe2\x80\x94 try /login.", label, p);
    else if (!strcmp(code, "offer_changed")) {
        const char *cid = json_get_str(o, "creditId");
        char *which = cid ? xasprintf(" (%s is not the one offered next)", cid) : xstrdup("");
        r = xasprintf("%s%s: the saved reset offer changed%s, so nothing was spent. List it again with `/usage reset` or `omc usage reset`.",
                      label, p, which);
        free(which);
    } else if (!strcmp(code, "credit_choice_required"))
        r = xasprintf("%s%s: this account holds saved resets that clear different limits, so nothing was spent. Name the one to spend "
                      "with `<provider>/<credential id>:<credit id>`.",
                      label, p);
    else if (!strcmp(code, "reset_in_progress")) r = xasprintf("%s%s: a reset is already in progress.", label, p);
    else if (!strcmp(code, "reset_unconfirmed") || !strcmp(code, "network_error") || !strcmp(code, "malformed_response"))
        r = xasprintf("%s%s: couldn't confirm whether the reset applied \xe2\x80\x94 check /usage before trying again%s.", label, p, reason);
    else r = xasprintf("%s%s: reset was not confirmed (%s)%s.", label, p, code, reason);
    free(p);
    free(reason);
    return r;
}
