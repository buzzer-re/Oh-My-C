/* test_usage.c - WP-24 provider usage: the shared formatters (pi-utils formatDuration / formatNumber, chrome
 * formatCoarseDuration, Intl compact), resolveUsedFraction, saved-reset summaries, unreported accounts, the
 * `/usage` text (helpers/usage-report.ts), the classic detail report and the per-turn usage row (strings
 * checked against omp v18.14.2 with tests/tui/compare.sh and tests/e2e/mock_usage.py), and the activity scan
 * behind the heatmap. */
#include "ai/ai.h"
#include "config/usage.h"
#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/symbols.h"
#include "tui/theme.h"
#include "ui/overlays/usage.h"

#include <ctype.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

static void eqs(char *got, const char *want, const char *what) {
    CHECK(got && !strcmp(got, want), "%s: got [%s] want [%s]", what, got ? got : "(null)", want);
    free(got);
}

static void test_formatters(void) {
    /* formatRemaining (omp 21af7a4888): an overdrawn dollar balance reads as debt */
    eqs(usage_format_remaining(-1.5, "usd"), "$1.50 debt", "usd debt");
    eqs(usage_format_remaining(9.2, "usd"), "$9.20 left", "usd left");
    eqs(usage_fmt_duration(0), "0ms", "duration 0");
    /* shownWindowLabel (omp c8e1540739): no period named ("Quota window", "Allowance") or the label already names it */
    CHECK(usage_window_shown("Claude Max", "5 Hour"), "a period shows");
    CHECK(!usage_window_shown("Flash Lite", "Allowance"), "allowance names no period");
    CHECK(!usage_window_shown("Requests", "Quota window"), "quota window names no period");
    CHECK(!usage_window_shown("Weekly limit", "weekly"), "the label names the window");
    CHECK(!usage_window_shown("Requests", NULL), "no window");
    eqs(usage_fmt_duration(999), "999ms", "duration ms");
    eqs(usage_fmt_duration(59960), "1m", "duration tenths rounding");
    eqs(usage_fmt_duration(6500), "6.5s", "duration s");
    eqs(usage_fmt_duration(2 * 3600000.0 + 30000), "2h", "duration h");
    eqs(usage_fmt_duration(3 * 86400000.0 + 3 * 3600000.0), "3d3h", "duration d");
    eqs(usage_fmt_duration(16 * 86400000.0 + 16 * 3600000.0 + 5000), "16d16h", "duration 16d16h");
    eqs(usage_fmt_coarse(17300), "17s", "coarse s");
    eqs(usage_fmt_coarse(90 * 60000.0), "2h", "coarse h");
    eqs(usage_fmt_coarse(72 * 3600000.0), "3d", "coarse d");
    eqs(fmt_number(100, -1), "100", "number small");
    eqs(fmt_number(1500, -1), "1.5K", "number 1.5K");
    eqs(fmt_number(25000, -1), "25K", "number 25K");
    eqs(fmt_number(12.345, 2), "12.35", "number frac");
    /* the suffix moves up where the rounded value would reach 1000 */
    eqs(fmt_number(999499, -1), "999K", "number 999K");
    eqs(fmt_number(999500, -1), "1M", "number 999.5K reads 1M");
    eqs(fmt_number(999499999, -1), "999M", "number 999M");
    eqs(fmt_number(999999999, -1), "1B", "number 1B");
    eqs(fmt_number(1500000000, -1), "1.5B", "number 1.5B");
    eqs(usage_fmt_grouped(1234.5, 0), "1,235", "grouped");
    eqs(usage_fmt_grouped(58, 1), "58", "grouped int");
    eqs(usage_fmt_compact(5600), "5.6K", "compact");
    eqs(usage_fmt_compact(12), "12", "compact small");
    /* providerDisplayName (omp b587436d9b): connected-name, then name, then the exact id */
    eqs(xstrdup(catalog_provider_display_name("google-ai-ultra")), "Google AI Ultra", "provider display override");
    eqs(xstrdup(catalog_provider_display_name("openai-codex-device")), "Codex", "provider display codex");
    eqs(xstrdup(catalog_provider_display_name("google")), "Gemini API key", "provider auth name");
    eqs(xstrdup(catalog_provider_display_name("my.Custom-provider")), "my.Custom-provider", "provider id verbatim");
    eqs(usage_one_line("a\nb\tc"), "a b c", "one line");
}

static json_t *limit(const char *json) { return json_parse_str(json); }

static void test_fractions(void) {
    double f;
    json_t *l = limit("{\"id\":\"x\",\"label\":\"L\",\"scope\":{\"provider\":\"p\"},\"amount\":{\"used\":25,\"limit\":100,\"unit\":\"requests\"}}");
    CHECK(usage_used_fraction(l, &f) && f == 0.25, "used/limit fraction %g", f);
    json_free(l);
    l = limit("{\"amount\":{\"used\":42,\"unit\":\"percent\"}}");
    CHECK(usage_used_fraction(l, &f) && f == 0.42, "percent fraction %g", f);
    json_free(l);
    l = limit("{\"amount\":{\"remainingFraction\":0.75,\"unit\":\"unknown\"}}");
    CHECK(usage_used_fraction(l, &f) && f == 0.25, "remaining fraction %g", f);
    json_free(l);
    l = limit("{\"amount\":{\"used\":12.5,\"unit\":\"usd\"}}");
    CHECK(!usage_used_fraction(l, &f) && usage_used_only_amount(l), "used-only usd");
    const json_t *arr[1] = {l};
    eqs(usage_absolute_only_amount(arr, 1), "$12.50 used", "absolute only usd");
    json_free(l);
    l = limit("{\"label\":\"Claude 7 Day (Fable)\",\"scope\":{\"tier\":\"fable\"},\"amount\":{\"unit\":\"percent\"}}");
    eqs(usage_limit_title(l), "Claude 7 Day (Fable)", "title keeps a named tier");
    json_free(l);
    l = limit("{\"label\":\"Premium Requests\",\"scope\":{\"tier\":\"individual\"},\"amount\":{\"unit\":\"requests\"}}");
    eqs(usage_limit_title(l), "Premium Requests (individual)", "title adds the tier");
    json_free(l);
}

static void test_resets(void) {
    /* omp d502479ba7: a Fable launch reset names the Fable weekly cap it clears */
    CHECK(!strcmp(usage_reset_window_name("anthropic:7d:fable"), "Claude Fable weekly"), "fable window name");
    CHECK(!strcmp(usage_reset_window_name("anthropic:7d:sonnet"), "Claude Sonnet weekly"), "sonnet window name");
    char *exp = iso8601_from_ms(now_ms() + 5 * 86400000LL);
    char *js = xasprintf("{\"availableCount\":2,\"credits\":[{\"grantedAt\":\"2026-10-01T00:00:00.000Z\",\"expiresAt\":\"%s\","
                         "\"status\":\"available\"}]}",
                         exp);
    json_t *rc = json_parse_str(js);
    usage_reset_summary_t s;
    CHECK(usage_reset_summary(rc, now_ms(), &s), "summary");
    CHECK(s.banked == 2 && s.redeemable == 2 && s.soonest_expiry && !strcmp(s.soonest_expiry, exp) && !s.unavailable_reason,
          "summary fields %lld %lld %s %s", (long long)s.banked, (long long)s.redeemable, s.soonest_expiry, s.unavailable_reason);
    usage_reset_summary_free(&s);
    json_free(rc);
    rc = json_parse_str("{\"availableCount\":1,\"redeemableCount\":0,\"eligible\":false,\"credits\":[]}");
    CHECK(usage_reset_summary(rc, now_ms(), &s) && s.unavailable_reason && !strcmp(s.unavailable_reason, "not eligible"), "ineligible: %s",
          s.unavailable_reason);
    usage_reset_summary_free(&s);
    json_free(rc);
    /* purchased credits: what they hold, whether they pay, and the cap that stops them (omp d2d973a042, 04babeabea) */
    static const char *const CREDITS[][3] = {
        {"{\"balance\":\"1234.567\",\"hasCredits\":true,\"funding\":\"credits\"}", "1,234.57 credits \xc2\xb7 paying for requests", "1,234.57 credits \xc2\xb7 paying"},
        {"{\"balance\":\"0.004\",\"hasCredits\":true,\"funding\":\"included\"}", "<0.01 credits", "<0.01 credits"},
        {"{\"balance\":null,\"unlimited\":true,\"spendCapReached\":true,\"funding\":\"blocked\"}", "unlimited credits \xc2\xb7 spend cap reached", "unlimited credits \xc2\xb7 capped"},
        {"{\"balance\":\"0\",\"hasCredits\":false,\"overageLimitReached\":true,\"funding\":\"blocked\"}", "0 credits", "0 credits"},
        {"{\"balance\":null,\"funding\":\"blocked\"}", "credit balance unknown", "credit balance unknown"},
        {"{\"balance\":\"0\",\"hasCredits\":false,\"funding\":\"included\"}", NULL, NULL},
    };
    for (size_t i = 0; i < ARRAY_LEN(CREDITS); i++) {
        usage_credits_summary_t cs;
        json_t *c = json_parse_str(CREDITS[i][0]);
        bool shown = usage_credits_summary(c, &cs);
        CHECK(shown == (CREDITS[i][1] != NULL) && (!shown || (!strcmp(cs.text, CREDITS[i][1]) && !strcmp(cs.brief, CREDITS[i][2]))), "credits %zu: %s / %s", i,
              cs.text, cs.brief);
        CHECK(cs.paying == (i == 0) && cs.stopped == (i == 2), "credits %zu tone", i);
        usage_credits_summary_free(&cs);
        json_free(c);
    }
    /* reset-usage.ts rows and messages */
    json_t *st = json_parse_str("[{\"provider\":\"openai-codex\",\"credentialId\":3,\"email\":\"a@b.c\",\"active\":false,"
                                "\"availableCount\":2,\"credits\":[{\"id\":\"rc_1\",\"status\":\"available\"}]}]");
    json_t *acc = usage_reset_accounts(st);
    eqs(usage_reset_account_line(json_at(acc, 0)), "- a@b.c [OpenAI Codex \xc2\xb7 openai-codex/3]: 2 saved, 2 usable now\n    rc_1 \xc2\xb7 usable now",
        "account line");
    char *err = NULL;
    json_t *hit = usage_resolve_reset_target(acc, "codex/3", "/usage reset", &err);
    CHECK(hit && json_get_int(json_get_obj(hit, "target"), "credentialId", 0) == 3 && !err, "resolve codex/3");
    json_free(hit);
    hit = usage_resolve_reset_target(acc, "codex/3:rc_1", "/usage reset", &err);
    CHECK(hit && str_eq(json_get_str(json_get_obj(hit, "target"), "creditId"), "rc_1"), "resolve a named codex credit");
    json_free(hit);
    CHECK(!usage_resolve_reset_target(acc, "codex/3:", "/usage reset", &err) && err &&
              !strcmp(err, "Name the saved reset after the colon, as `/usage reset` lists it, or leave the colon out."),
          "empty credit: %s", err);
    free(err);
    err = NULL;
    CHECK(!usage_resolve_reset_target(acc, "codex/9", "/usage reset", &err) && err &&
              !strcmp(err, "No stored account matches \"codex/9\". List choices with `/usage reset`."),
          "unknown account: %s", err);
    free(err);
    err = NULL;
    CHECK(!usage_resolve_reset_target(acc, "gemini/1", "/usage reset", &err) && err &&
              !strcmp(err, "Unknown reset provider \"gemini\". Use anthropic or openai-codex."),
          "unknown provider: %s", err);
    free(err);
    json_t *o = json_parse_str("{\"ok\":true,\"code\":\"reset\",\"provider\":\"openai-codex\"}");
    eqs(usage_describe_redeem(o, "a@b.c"), "Reset applied for a@b.c (OpenAI Codex) \xe2\x80\x94 your rate-limit window has been refreshed.", "redeem ok");
    json_free(o);
    o = json_parse_str("{\"ok\":true,\"code\":\"reset\",\"provider\":\"anthropic\",\"cleared\":[\"anthropic:5h\"]}");
    eqs(usage_describe_redeem(o, "x"), "Reset applied for x (Anthropic) \xe2\x80\x94 Claude's 5h session limit has been refreshed; weekly limits are unchanged.",
        "redeem claude 5h");
    json_free(o);
    json_free(acc);
    json_free(st);
    /* Claude grants that clear different limits (omp b1bd66a263): a bare target is refused with one line and command per
     * reset; a named one that is not offered next points at the offered one; per-reset picker rows */
    char *cs = xasprintf("[{\"provider\":\"anthropic\",\"credentialId\":5,\"email\":\"c@d.e\",\"active\":true,\"availableCount\":2,"
                         "\"redeemableCount\":1,\"eligible\":true,\"nextCreditId\":\"g5h\",\"credits\":["
                         "{\"id\":\"g5h\",\"title\":\"Session reset\",\"status\":\"available\",\"usable\":true,\"remainingCount\":1,"
                         "\"clears\":[\"anthropic:5h\"]},"
                         "{\"id\":\"fable\",\"title\":\"Fable reset\",\"status\":\"available\",\"usable\":true,\"remainingCount\":1,"
                         "\"clears\":[\"anthropic:7d:fable\"],\"expiresAt\":\"%s\"}]}]",
                         exp);
    st = json_parse_str(cs);
    acc = usage_reset_accounts(st);
    char *want = xasprintf("- c@d.e [Anthropic \xc2\xb7 anthropic/5]: 2 saved, 1 usable now, expires %s (active)\n"
                           "    g5h \xe2\x80\x9cSession reset\xe2\x80\x9d \xc2\xb7 clears Claude 5h \xc2\xb7 usable now, offered next\n"
                           "    fable \xe2\x80\x9c" "Fable reset\xe2\x80\x9d \xc2\xb7 clears Claude Fable weekly \xc2\xb7 usable now \xc2\xb7 expires %s",
                           exp, exp);
    eqs(usage_reset_account_line(json_at(acc, 0)), want, "claude account line");
    free(want);
    CHECK(!usage_resolve_reset_target(acc, "anthropic/5", "/usage reset", &err) && err &&
              str_starts(err, "c@d.e [Anthropic]: this account holds saved resets that clear different limits, so name the one to spend. "
                              "Nothing was spent.\n  - g5h ") &&
              strstr(err, "\n    /usage reset anthropic/5:g5h\n") && str_ends(err, "\n    /usage reset anthropic/5:fable"),
          "choice required: %s", err);
    free(err);
    err = NULL;
    CHECK(!usage_resolve_reset_target(acc, "anthropic/active:fable", "/usage reset", &err) && err &&
              !strcmp(err, "c@d.e [Anthropic]: Claude offers g5h \xe2\x80\x9cSession reset\xe2\x80\x9d (clears Claude 5h) next, not fable "
                           "\xe2\x80\x9c" "Fable reset\xe2\x80\x9d (clears Claude Fable weekly). Spend the offered one with `/usage reset "
                           "anthropic/5:g5h`, or wait until it is used or expires. Nothing was spent."),
          "not offered next: %s", err);
    free(err);
    err = NULL;
    hit = usage_resolve_reset_target(acc, "anthropic/5:g5h", "/usage reset", &err);
    CHECK(hit && str_eq(json_get_str(json_get_obj(hit, "target"), "creditId"), "g5h") &&
              str_eq(json_get_str(json_get_obj(hit, "credit"), "id"), "g5h"),
          "spend the offered grant");
    json_free(hit);
    json_t *rows = usage_reset_selector_accounts(acc);
    CHECK(json_len(rows) == 2 && json_get_int(json_at(rows, 0), "redeemableCount", -1) == 1 &&
              str_eq(json_get_str(json_get_obj(json_at(rows, 0), "target"), "creditId"), "g5h") &&
              json_get_int(json_at(rows, 1), "redeemableCount", -1) == 0 &&
              !json_get_str(json_get_obj(json_at(rows, 1), "target"), "creditId") &&
              str_eq(json_get_str(json_at(rows, 1), "unavailableReason"), "not offered next; Claude offers g5h first"),
          "per-reset rows");
    json_free(rows);
    o = json_parse_str("{\"ok\":false,\"code\":\"credit_choice_required\",\"provider\":\"anthropic\"}");
    eqs(usage_describe_redeem(o, "c@d.e"), "c@d.e (Anthropic): this account holds saved resets that clear different limits, so nothing was spent. "
                                           "Name the one to spend with `<provider>/<credential id>:<credit id>`.",
        "choice required outcome");
    json_free(o);
    json_free(acc);
    json_free(st);
    free(cs);
    free(js);
    free(exp);
}

/* accounts of one provider told apart by organization */
static void test_unreported_orgs(void) {
    json_t *reports = json_parse_str("[{\"provider\":\"anthropic\",\"limits\":[],\"metadata\":{\"email\":\"a@x\",\"orgId\":\"O1\"}},"
                                     "{\"provider\":\"anthropic\",\"limits\":[],\"metadata\":{\"email\":\"c@x\"}}]");
    json_t *accounts = json_parse_str("[{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\",\"orgId\":\"o1\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"b@x\",\"orgId\":\"o1\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\",\"orgId\":\"o2\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"orgId\":\"o1\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"c@x\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\"}]");
    json_t *u = usage_unreported_accounts(reports, accounts);
    char *got = json_dump(u, 0);
    eqs(got, "[{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"b@x\",\"orgId\":\"o1\"},"
             "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\",\"orgId\":\"o2\"},"
             "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\"}]", "unreported by organization");
    json_free(u);
    json_free(accounts);
    json_free(reports);
}

static void test_unreported(void) {
    json_t *reports = json_parse_str("[{\"provider\":\"anthropic\",\"fetchedAt\":1,\"limits\":[],\"metadata\":{\"email\":\"a@x\"}}]");
    json_t *accounts = json_parse_str("[{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"a@x\"},"
                                      "{\"provider\":\"anthropic\",\"type\":\"oauth\",\"email\":\"b@x\"},"
                                      "{\"provider\":\"zai\",\"type\":\"api_key\"}]");
    json_t *u = usage_unreported_accounts(reports, accounts);
    CHECK(json_len(u) == 2 && str_eq(json_get_str(json_at(u, 0), "email"), "b@x") && str_eq(json_get_str(json_at(u, 1), "provider"), "zai"),
          "unreported: %zu", json_len(u));
    eqs(usage_account_label(json_at(u, 1)), "API key", "api key label");
    json_free(u);
    json_free(accounts);
    json_free(reports);
}

static const char *REPORTS =
    "[{\"provider\":\"zai\",\"fetchedAt\":%lld,\"limits\":[{\"id\":\"zai:tokens:5h\",\"label\":\"ZAI 5 Hours Token Quota\","
    "\"scope\":{\"provider\":\"zai\",\"windowId\":\"5h\",\"shared\":true},\"window\":{\"id\":\"5h\",\"label\":\"5 Hours\","
    "\"durationMs\":18000000,\"resetsAt\":%lld},\"amount\":{\"usedFraction\":0.12,\"remainingFraction\":0.88,\"unit\":\"tokens\"},"
    "\"status\":\"ok\"}],\"metadata\":{\"planType\":\"pro\"}}]";

static void test_report_text(void) {
    int64_t now = 1800000000000LL;
    char *js = xasprintf(REPORTS, (long long)now - 17000, (long long)now + 3 * 3600000LL + 30000);
    json_t *reports = json_parse_str(js);
    char *t = usage_report_text(reports, now, NULL, NULL, NULL);
    const char *want = "```\nUsage (17s ago)\n\nZ.AI (API Key)\n- ZAI 5 Hours Token Quota\n  account 1: 12.00 tokens used (88.0% left)\n"
                       "  [\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91"
                       "\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91"
                       "\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91\xe2\x96\x91] 12%\n  resets in 3h\n```";
    CHECK(!strcmp(t, want), "report text:\n%s", t);
    free(t);
    json_t *paid = json_parse_str("[{\"provider\":\"openai-codex\",\"limits\":[],\"credits\":{\"balance\":\"12.5\",\"hasCredits\":true,"
                                  "\"funding\":\"credits\"},\"metadata\":{\"email\":\"a@b.c\"}}]");
    t = usage_report_text(paid, now, NULL, NULL, NULL);
    CHECK(strstr(t, "\n- a@b.c: 12.5 credits \xc2\xb7 paying for requests"), "credits in the report:\n%s", t);
    free(t);
    t = ui_usage_detail(paid, (double)now, 116, NULL, NULL, NULL, NULL);
    char *shown = tui_strip_ansi(t);
    CHECK(strstr(shown, "  Purchased credits\n    \xe2\x80\xa2 a@b.c: 12.5 credits \xc2\xb7 paying for requests"), "credits in the details:\n%s", shown);
    free(shown), free(t);
    ucards_t cards = {0};
    usage_cards(paid, (double)now, NULL, true, &cards);
    CHECK(cards.n == 1 && cards.v[0].credits.n == 1 && !cards.v[0].idle && !strcmp(cards.v[0].credits.v[0].account, "a@b.c"), "credits on the card");
    usage_cards_free(&cards);
    json_free(paid);
    /* classic detail report (plain text of the themed lines) */
    char *d = ui_usage_detail(reports, (double)now, 116, NULL, NULL, NULL, NULL);
    char *plain = tui_strip_ansi(d);
    CHECK(strstr(plain, "Usage (17.0s ago)\n\nZ.AI (API Key)\n") && strstr(plain, "ZAI 5 Hours Token Quota\n") && strstr(plain, "88% free") &&
              strstr(plain, "(3h)") && strstr(plain, "  resets in 3h"),
          "detail:\n%s", plain);
    free(plain);
    free(d);
    json_free(reports);
    free(js);
    /* past a limit (omp 268d05b421): the plain bar stays full while its label counts on; one account's overage takes
     * nothing from the others' free share; every account past it reads as the used share in red */
    const char *over = "[{\"provider\":\"zai\",\"fetchedAt\":%lld,\"limits\":[{\"id\":\"q\",\"label\":\"Quota\","
                       "\"scope\":{\"provider\":\"zai\",\"windowId\":\"5h\"},\"window\":{\"id\":\"5h\",\"label\":\"5 Hours\"},"
                       "\"amount\":{\"usedFraction\":%s,\"unit\":\"tokens\"}}],\"metadata\":{\"email\":\"a@x\"}},"
                       "{\"provider\":\"zai\",\"fetchedAt\":%lld,\"limits\":[{\"id\":\"q\",\"label\":\"Quota\","
                       "\"scope\":{\"provider\":\"zai\",\"windowId\":\"5h\"},\"window\":{\"id\":\"5h\",\"label\":\"5 Hours\"},"
                       "\"amount\":{\"usedFraction\":1.07,\"unit\":\"tokens\"}}],\"metadata\":{\"email\":\"b@x\"}}]";
    for (int k = 0; k < 2; k++) {
        js = xasprintf(over, (long long)now - 17000, k ? "1.07" : "0.5", (long long)now - 17000);
        reports = json_parse_str(js);
        t = usage_report_text(reports, now, NULL, NULL, NULL);
        CHECK(strstr(t, "\xe2\x96\x88\xe2\x96\x88] 107%") != NULL, "over-limit bar:\n%s", t);
        d = ui_usage_detail(reports, (double)now, 116, NULL, NULL, NULL, NULL);
        plain = tui_strip_ansi(d);
        if (k) {
            char *red = tui_fgs(NULL, TUI_TC_ERROR, "107% used");
            CHECK(strstr(d, red) != NULL, "all over: red used share:\n%s", plain);
            free(red);
        } else CHECK(strstr(plain, "25% free") != NULL, "one over: others keep their share:\n%s", plain);
        free(plain), free(d), free(t), free(js);
        json_free(reports);
    }
    /* the Google AI Ultra allowance: the account on its own row, its bar with `N% used (M% remaining)`, red in the last
     * 5%, then each model's share; a missing report reads as temporarily unavailable (omp 7d68550689) */
    char *uj = xasprintf("[{\"provider\":\"google-ai-ultra\",\"fetchedAt\":%lld,\"limits\":[{\"id\":\"ultra:monthly\","
                         "\"label\":\"Monthly allowance\",\"scope\":{\"provider\":\"google-ai-ultra\",\"windowId\":\"monthly\"},"
                         "\"window\":{\"id\":\"monthly\",\"label\":\"Monthly\",\"resetsAt\":%lld},\"amount\":{\"usedFraction\":0.962,"
                         "\"remainingFraction\":0.038,\"unit\":\"percent\"},\"status\":\"warning\",\"modelUsages\":["
                         "{\"modelId\":\"gemini-3-pro\",\"usedPercentage\":70.5},{\"modelId\":\"gemini-3-flash\",\"usedPercentage\":29.5}]}],"
                         "\"metadata\":{\"email\":\"u@example.com\"}}]",
                         (long long)now - 17000, (long long)now + 3 * 3600000LL);
    json_t *ur = json_parse_str(uj);
    json_t *unav = json_parse_str("[{\"provider\":\"google-ai-ultra\",\"label\":\"other@example.com\"}]");
    d = ui_usage_detail(ur, (double)now, 116, NULL, NULL, NULL, unav);
    plain = tui_strip_ansi(d);
    CHECK(strstr(plain, "96.2% used (3.8% remaining)") && strstr(plain, "  Share of usage by model:\n    gemini-3-pro: 70.5%\n"
                                                                       "    gemini-3-flash: 29.5%") &&
              strstr(plain, "other@example.com \xe2\x80\x94 Usage temporarily unavailable") && strstr(plain, "u@example.com"),
          "ultra detail:\n%s", plain);
    CHECK(strstr(d, tui_fg_seq(NULL, TUI_TC_ERROR)) != NULL, "critical allowance reads red");
    free(plain), free(d), free(uj);
    json_free(ur), json_free(unav);
    json_t *st = json_parse_str("{\"input\":10,\"output\":5,\"cacheRead\":0,\"cacheWrite\":0,\"totalTokens\":15,\"premiumRequests\":0,\"cost\":0.001}");
    eqs(usage_session_text(st),
        "Usage\nInput tokens: 10\nOutput tokens: 5\nCache read tokens: 0\nCache write tokens: 0\nTotal tokens: 15\nPremium requests: 0\nCost: $0.001000",
        "session tallies");
    json_free(st);
}

static void test_usage_row(void) {
    unsigned all = UI_USAGE_REQUEST;
    json_t *u = json_parse_str("{\"input\":90,\"output\":20,\"cacheRead\":0,\"cacheWrite\":10}");
    char *r = ui_usage_row(u, 0, 40, 0, 22, all);
    char *want = xasprintf("\xce\x94 22ms  %s 100  %s 20  %s 0.0s", tui_sym("icon.input"), tui_sym("icon.output"), tui_sym("icon.time"));
    CHECK(r && !strcmp(r, want), "row: [%s] want [%s]", r, want);
    free(r);
    free(want);
    /* items pick the facts; selected items with nothing to show draw no row */
    r = ui_usage_row(u, 0, 40, 0, 22, UI_USAGE_REQ_OUTPUT);
    want = xasprintf("%s 20", tui_sym("icon.output"));
    CHECK(r && !strcmp(r, want), "output only: [%s] want [%s]", r, want);
    free(r);
    free(want);
    CHECK(!ui_usage_row(u, 0, 0, 0, 0, UI_USAGE_REQ_CACHE | UI_USAGE_REQ_TTFT | UI_USAGE_REQ_COST), "nothing to show draws no row");
    CHECK(!ui_usage_row(u, 0, 40, 0, 22, UI_USAGE_TURN), "turn items draw no request row");
    json_free(u);
    u = json_parse_str("{\"input\":1500,\"output\":300,\"cacheRead\":12000,\"cacheWrite\":0}");
    r = ui_usage_row(u, 2000, 0, 0, 0, all);
    want = xasprintf("took 2.0s  %s 1.5K  %s 300  %s 12K  %s 150.0/s", tui_sym("icon.input"), tui_sym("icon.output"), tui_sym("icon.cache"),
                     tui_sym("icon.throughput"));
    CHECK(r && !strcmp(r, want), "row throughput: [%s] want [%s]", r, want);
    free(r);
    free(want);
    json_free(u);
    /* orchestration tokens count in input, output and cache; the rate stays the request's own output; cost formatCost */
    u = json_parse_str("{\"input\":100,\"output\":50,\"cacheRead\":0,\"cacheWrite\":0,\"cost\":{\"total\":0.0421},"
                       "\"orchestration\":{\"input\":900,\"output\":50,\"cacheRead\":2000}}");
    r = ui_usage_row(u, 1000, 0, 0, 0, UI_USAGE_REQ_INPUT | UI_USAGE_REQ_OUTPUT | UI_USAGE_REQ_CACHE | UI_USAGE_REQ_COST | UI_USAGE_REQ_RATE);
    want = xasprintf("%s 1K  %s 100  %s 2K  $0.042  %s 50.0/s", tui_sym("icon.input"), tui_sym("icon.output"), tui_sym("icon.cache"),
                     tui_sym("icon.throughput"));
    CHECK(r && !strcmp(r, want), "row orchestration: [%s] want [%s]", r, want);
    free(r);
    free(want);
    json_free(u);
    /* the turn line: time, tokens and cost of the selected turn items */
    eqs(ui_usage_turn_line(4000, 2500, 500, 0.02, UI_USAGE_TURN), "4.0s \xc2\xb7 3K tok \xc2\xb7 $0.02 this turn", "turn line");
    eqs(ui_usage_turn_line(0, 20, 5, 0.001, UI_USAGE_TURN), "25 tok \xc2\xb7 <$0.01 this turn", "turn line without a clock");
    eqs(ui_usage_turn_line(4000, 20, 5, 0, UI_USAGE_TURN_TIME | UI_USAGE_REQ_INPUT), "4.0s this turn", "turn time only");
    CHECK(!ui_usage_turn_line(4000, 20, 5, 1, UI_USAGE_REQUEST), "no turn item draws no line");
}

static void test_activity(void) {
    char *dir = fs_mktempdir("omc-usage-test");
    char *sub = path_join(dir, "--work--");
    fs_mkdir_p(sub, 0700);
    char *file = path_join(sub, "s.jsonl");
    int64_t ts = now_ms();
    char *lines = xasprintf("{\"type\":\"session\",\"id\":\"h\"}\n"
                            "{\"type\":\"message\",\"id\":\"m1\",\"message\":{\"role\":\"user\",\"timestamp\":%lld}}\n"
                            "{\"type\":\"message\",\"id\":\"m2\",\"message\":{\"role\":\"assistant\",\"timestamp\":%lld,\"usage\":{\"cost\":{\"total\":0.5}}}}\n"
                            "{\"type\":\"message\",\"id\":\"m3\",\"message\":{\"role\":\"assistant\",\"timestamp\":%lld,\"usage\":{\"cost\":{\"total\":0.25}}}}\n",
                            (long long)ts, (long long)ts, (long long)ts);
    fs_write(file, lines, strlen(lines));
    /* a fork copying the same entries counts them once */
    char *fork = path_join(sub, "f.jsonl");
    fs_write(fork, lines, strlen(lines));
    json_t *pts = NULL;
    ui_usage_load_activity(dir, &pts);
    CHECK(json_len(pts) == 1 && json_get_num(json_at(pts, 0), "requests", 0) == 2 && json_get_num(json_at(pts, 0), "cost", 0) == 0.75,
          "activity: %s", json_dump(pts, 0));
    json_free(pts);
    fs_rm_rf(dir);
    free(lines), free(file), free(fork), free(sub), free(dir);
}

/* matchesUsageAccount for the active-account marker (omp 074f59e73b) */
static void test_active_account(void) {
    json_t *r = json_parse_str("{\"provider\":\"openai-codex\",\"metadata\":{\"email\":\"a@x.io\",\"accountId\":\"team-1\"},"
                               "\"limits\":[{\"id\":\"l\",\"scope\":{\"accountId\":\"team-1\"}}]}");
    const json_t *l = json_at(json_get_arr(r, "limits"), 0);
    json_t *same = json_parse_str("{\"email\":\"A@x.io\",\"accountId\":\"team-1\"}");
    json_t *member = json_parse_str("{\"email\":\"b@x.io\",\"accountId\":\"team-1\"}"); /* a Team seat sharing the workspace */
    json_t *acct = json_parse_str("{\"accountId\":\"team-1\"}");
    json_t *other = json_parse_str("{\"email\":\"a@x.io\",\"accountId\":\"team-2\"}");
    json_t *orged = json_parse_str("{\"email\":\"a@x.io\",\"orgId\":\"o1\"}");
    CHECK(usage_limit_matches_active(r, l, same), "same account");
    CHECK(!usage_limit_matches_active(r, l, member), "a shared workspace does not override an email mismatch");
    CHECK(usage_limit_matches_active(r, l, acct), "account id alone");
    CHECK(!usage_limit_matches_active(r, l, other), "every comparable id must agree");
    CHECK(!usage_limit_matches_active(r, l, orged), "org presence must agree");
    json_t *ro = json_parse_str("{\"provider\":\"anthropic\",\"metadata\":{\"orgId\":\"O1\"},\"limits\":[{\"scope\":{}}]}");
    json_t *org_only = json_parse_str("{\"orgId\":\"o1\"}");
    CHECK(usage_limit_matches_active(ro, json_at(json_get_arr(ro, "limits"), 0), org_only), "org-only identity");
    json_free(r), json_free(same), json_free(member), json_free(acct), json_free(other), json_free(orged), json_free(ro),
        json_free(org_only);
}

/* claudeProfilePlan: the organization type picks the plan, the tier adds the multiplier (omp 2103fa779d, 608867f8f5) */
static void test_claude_plan(void) {
    static const struct {
        const char *profile, *want;
    } cases[] = {
        {"{\"organization\":{\"organization_type\":\"claude_team\",\"rate_limit_tier\":\"default_claude_max_5x\"}}", "Team 5x"},
        {"{\"organization\":{\"organization_type\":\"claude_max\",\"rate_limit_tier\":\"default_claude_max_20x\"}}", "Max 20x"},
        {"{\"organization\":{\"organization_type\":\"constructor\",\"rate_limit_tier\":\"default_claude_max_5x\"}}", "Max 5x"},
        {"{\"organization\":{\"organization_type\":\"claude_pro\"}}", "Pro"},
        {"{\"organization\":{\"organization_type\":\"other\"}}", NULL},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        json_t *p = json_parse_str(cases[i].profile);
        char *got = claude_profile_plan(p);
        CHECK(cases[i].want ? got && !strcmp(got, cases[i].want) : !got, "claude plan %zu: %s", i, got ? got : "(null)");
        free(got);
        json_free(p);
    }
}

/* omp eb43ac06e9, 29e100c25f: an invalidation while a 429 holds the endpoint keeps the hold and the reports, which are owed a
 * refresh; another provider's are dropped */
static void test_invalidate_under_hold(void) {
    char *path = omc_agent_path("usage-cache.json"), *dir = path_dirname(path);
    fs_mkdir_p(dir, 0700);
    long long now = (long long)now_ms();
    char *text = xasprintf("{\"anthropic|a\":{\"provider\":\"anthropic\",\"report\":{\"fetchedAt\":%lld},\"expiresAt\":%lld,\"retryAfter\":0},"
                           "\"zai|a\":{\"provider\":\"zai\",\"report\":{\"fetchedAt\":%lld},\"expiresAt\":%lld,\"retryAfter\":0},"
                           "\"usage-throttle:anthropic\":{\"provider\":\"anthropic\",\"expiresAt\":0,\"retryAfter\":%lld}}",
                           now, now + 60000, now, now + 60000, now + 3600000);
    fs_write_atomic(path, text, strlen(text), 0600);
    free(text);
    usage_invalidate(NULL);
    size_t n = 0;
    char *after = fs_read(path, &n);
    json_t *j = after ? json_parse(after, n, NULL) : NULL;
    const json_t *e = json_get_obj(j, "anthropic|a");
    CHECK(json_get_obj(e, "report") && json_get_int(e, "expiresAt", -1) == 0 && json_get_bool(e, "refreshOwed", false), "held report");
    CHECK(json_get(j, "usage-throttle:anthropic") && !json_get(j, "zai|a"), "held endpoint");
    json_free(j);
    unlink(path);
    free(after), free(dir), free(path);
}

/* omp bba269f272 / d539a7edfd: a confirmed reset spend expires the provider's reports and lifts its 429 hold; the spent
 * account's last good report keeps the limits the reset did not restore, without its reset inventory */
static void test_reset_spend_cache(void) {
    char *path = omc_agent_path("usage-cache.json");
    char *dir = path_dirname(path);
    fs_mkdir_p(dir, 0700);
    char *text = xasprintf("{\"anthropic|oauth|acct\":{\"provider\":\"anthropic\",\"report\":{\"provider\":\"anthropic\",\"fetchedAt\":%lld,"
                           "\"limits\":[{\"id\":\"anthropic:5h\"},{\"id\":\"anthropic:7d\"}],\"resetCredits\":{\"banked\":1}},"
                           "\"expiresAt\":%lld,\"retryAfter\":%lld},"
                           "\"usage-throttle:anthropic\":{\"provider\":\"anthropic\",\"expiresAt\":0,\"retryAfter\":%lld}}",
                           (long long)now_ms(), (long long)now_ms() + 60000, (long long)now_ms() + 60000, (long long)now_ms() + 3600000);
    fs_write_atomic(path, text, strlen(text), 0600);
    free(text);
    json_t *cleared = json_parse_str("[\"anthropic:5h\"]");
    usage_invalidate_after_reset("anthropic", cleared);
    json_free(cleared);
    size_t n = 0;
    char *after = fs_read(path, &n);
    json_t *j = after ? json_parse(after, n, NULL) : NULL;
    const json_t *e = json_get_obj(j, "anthropic|oauth|acct");
    CHECK(e && json_get_int(e, "expiresAt", -1) == 0 && json_get_int(e, "retryAfter", -1) == 0, "reset spend cache");
    const json_t *limits = json_get_arr(json_get_obj(e, "report"), "limits");
    CHECK(json_len(limits) == 1 && str_eq(json_get_str(json_at(limits, 0), "id"), "anthropic:7d"), "reset spend cache");
    CHECK(!json_get(json_get_obj(e, "report"), "resetCredits"), "reset spend cache");
    CHECK(!json_get(j, "usage-throttle:anthropic"), "reset spend cache");
    json_free(j);
    free(after);
    free(dir);
    free(path);
}

/* ---------- the sheet of a Tern terminal ---------- */

static int by_name(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

/* compact JSON with sorted keys, as tests/parity/tsp_doc.py prints it */
static void print_json(const json_t *j, sb_t *out) {
    if (json_is_obj(j)) {
        strvec_t keys = {0};
        const char *k;
        json_t *v;
        json_obj_foreach(j, i, k, v) strvec_push(&keys, k);
        qsort(keys.v, keys.n, sizeof *keys.v, by_name);
        sb_putc(out, '{');
        for (size_t i = 0; i < keys.n; i++) {
            sb_appendf(out, "%s\"%s\":", i ? "," : "", keys.v[i]);
            print_json(json_get(j, keys.v[i]), out);
        }
        sb_putc(out, '}');
        strvec_free(&keys);
    } else if (json_is_arr(j)) {
        const json_t *v;
        sb_putc(out, '[');
        json_arr_foreach(j, i, v) {
            if (i) sb_putc(out, ',');
            print_json(v, out);
        }
        sb_putc(out, ']');
    } else {
        char *s = json_dump(j, 0);
        sb_append(out, s);
        free(s);
    }
}

static void print_node(const tui_node_t *n, int depth, sb_t *out) {
    json_t *props = json_clone(tui_node_props(n));
    const char *role = json_get_str(props, "role");
    sb_appendf(out, "%*s%s%s%s", depth * 2, "", tui_node_kind(n), role ? " " : "", role ? role : "");
    json_del(props, "role");
    if (json_len(props)) {
        sb_putc(out, ' ');
        print_json(props, out);
    }
    sb_putc(out, '\n');
    json_free(props);
    for (size_t i = 0; i < tui_node_count(n); i++) print_node(tui_node_at(n, i), depth + 1, out);
}

static const tui_node_t *by_role(const tui_node_t *n, const char *role) {
    if (str_eq(tui_node_role(n), role)) return n;
    const tui_node_t *found = NULL;
    for (size_t i = 0; i < tui_node_count(n) && !found; i++) found = by_role(tui_node_at(n, i), role);
    return found;
}

/* `HH:MM` and ISO dates as the fixture has them */
static char *without_times(const char *s) {
    sb_t b = SB_INIT;
    for (; *s; s++) {
#define D(i) isdigit((unsigned char)s[i])
        if (D(0) && D(1) && s[2] == ':' && D(3) && D(4)) sb_append(&b, "<time>"), s += 4;
        else if (D(0) && D(1) && D(2) && D(3) && s[4] == '-' && D(5) && D(6) && s[7] == '-' && D(8) && D(9)) sb_append(&b, "<date>"), s += 9;
        else sb_putc(&b, *s);
#undef D
    }
    return sb_detach(&b);
}

/* Two logins of one person in different organizations, one of them with its week spent, and a third whose sign-in expired: the documents
 * omp 19.8.14 made of the same reports (tests/fixtures/usage). */
static void test_accounts_sheet(void) {
    setenv("TZ", "UTC", 1);
    tzset();
    size_t n;
    char *text = fs_read("tests/fixtures/usage/accounts.json", &n), *want = fs_read("tests/fixtures/usage/accounts.omp.txt", &n);
    json_t *in = json_parse_str(text);
    udash_t d = {.reports = json_get(in, "reports"), .unavailable = json_get(in, "unavailable"), .now = json_get_num(in, "now", 0)};
    usage_cards(d.reports, d.now, d.unavailable, true, &d.cards);
    sb_t got = SB_INIT;
    for (int detail = 0; detail < 2; detail++) {
        d.detail = detail;
        tui_node_t *sheet = udash_sheet(&d);
        sb_append(&got, detail ? "== details\n" : "== overview\n");
        print_node(by_role(sheet, detail ? "omp.usage.body" : "omp.usage.quotas"), 0, &got);
        tui_node_unref(sheet);
    }
    char *plain = without_times(sb_cstr(&got));
    const char *a = plain, *b = want ? want : "";
    for (int row = 1; *a || *b; row++) {
        int la = (int)strcspn(a, "\n"), lb = (int)strcspn(b, "\n");
        CHECK(la == lb && !strncmp(a, b, (size_t)la), "accounts sheet, line %d:\n   got %.*s\n  want %.*s", row, la, a, lb, b);
        a += la + (a[la] == '\n'), b += lb + (b[lb] == '\n');
    }
    free(plain);
    sb_free(&got);
    usage_cards_free(&d.cards);
    json_free(in);
    free(text);
    free(want);
}

int main(void) {
    test_invalidate_under_hold();
    test_reset_spend_cache();
    test_claude_plan();
    test_active_account();
    test_formatters();
    test_fractions();
    test_resets();
    test_unreported();
    test_unreported_orgs();
    test_report_text();
    test_usage_row();
    test_activity();
    test_accounts_sheet();
    if (failures) fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
