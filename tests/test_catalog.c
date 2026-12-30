/* test_catalog.c - bundled catalog data (omp v18.14.2: providers, role-default chains, keyless built-ins, model
 * kinds), the model_perf aggregates / cell formatting, and the runtime policy of custom models (compat_detect.c:
 * expected values are omp v18.14.2's get_available_models output for the same models.yml entries). */
#include "ai/ai.h"
#include "ai/compat_detect.h"
#include "ai/endpoint_type.h"
#include "ai/provider_openai.h"
#include "ai/thinkprobe.h"
#include "ai/ai_images.h"
#include <limits.h>
#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/symbols.h"
#include "config/model_resolver.h"
#include "tui/theme.h"
#include "ui/modelbrowser.h"

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h> /* mkdtemp: <unistd.h> on macOS, <stdlib.h> on glibc */

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

/* compat_resolve_model on a models.yml entry; returns the resolved object (owned) */
static json_t *resolved(const char *provider, const char *base, const char *model_json) {
    json_t *m = json_parse_str(model_json);
    json_set_str(m, "provider", provider);
    json_set_str(m, "baseUrl", base);
    if (!json_get(m, "api")) json_set_str(m, "api", "openai-completions");
    compat_resolve_model(m);
    return m;
}

static void check_json(const json_t *v, const char *want, const char *what) {
    char *got = v ? json_dump(v, 0) : xstrdup("(none)");
    if (strcmp(got, want)) {
        fprintf(stderr, "FAIL %s: got %s want %s\n", what, got, want);
        fails++;
    }
    free(got);
}

static void test_custom_policy(void) {
    /* omp f31041c637: Muse Ember classifies as meta/muse-ember with the minimal..max ladder */
    {
        json_t *mm = resolved("custom-meta", "https://api.example.com/v1", "{\"id\":\"muse-ember-1.0\",\"reasoning\":true}");
        check_json(json_get(mm, "identity"), "{\"class\":\"meta\",\"family\":\"muse-ember\",\"revision\":\"1.0.0\"}", "muse ember identity");
        check_json(json_get(mm, "thinking"),
                   "{\"mode\":\"effort\",\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\",\"max\"],\"dialectUnverified\":true}",
                   "muse ember ladder");
        json_free(mm);
    }
    /* omp 85cda980cc: session headers are no longer inferred from the base URL (Morph, a custom provider on api.x.ai);
     * models.yml compat names any header, and an xAI endpoint type keeps x-grok-conv-id from its provider rules */
    {
        json_t *mm = resolved("morph", "https://api.morphllm.com/v1", "{\"id\":\"morph-v3-large\"}");
        CHECK(!json_get_str(json_get(mm, "compat"), "promptCacheSessionHeader"));
        json_free(mm);
        mm = resolved("grok-proxy", "https://api.x.ai/v1", "{\"id\":\"grok-4.3\"}");
        CHECK(!json_get_str(json_get(mm, "compat"), "promptCacheSessionHeader"));
        json_free(mm);
        mm = resolved("fal", "https://fal.run/v1", "{\"id\":\"m\",\"api\":\"openai-responses\",\"compat\":"
                                                 "{\"promptCacheSessionHeader\":\"x-fal-runner-hint\",\"sessionHeader\":\"x-conv\"}}");
        CHECK(str_eq(json_get_str(json_get(mm, "compat"), "promptCacheSessionHeader"), "x-fal-runner-hint"));
        CHECK(str_eq(json_get_str(json_get(mm, "compat"), "sessionHeader"), "x-conv"));
        json_free(mm);
        mm = resolved("xai", "https://api.x.ai/v1", "{\"id\":\"grok-4.3\"}");
        CHECK(str_eq(json_get_str(json_get(mm, "compat"), "promptCacheSessionHeader"), "x-grok-conv-id"));
        json_free(mm);
    }
    /* the user's local Qwen: loopback, legacy thinking range */
    json_t *m = resolved("splash", "http://127.0.0.1:9/v1",
                         "{\"id\":\"qwen3.6-27b\",\"reasoning\":true,\"input\":[\"text\",\"image\"],"
                         "\"thinking\":{\"mode\":\"effort\",\"minLevel\":\"low\",\"maxLevel\":\"high\"}}");
    json_t *c = json_get(m, "compat");
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\"],\"dialectUnverified\":true}", "qwen thinking");
    check_json(json_get(m, "identity"), "{\"class\":\"qwen\",\"revision\":\"3.6.0\"}", "qwen identity");
    CHECK(!json_get_bool(c, "supportsStore", true) && str_eq(json_get_str(c, "thinkingFormat"), "qwen"));
    CHECK(str_eq(json_get_str(c, "reasoningDisableMode"), "qwen-enable-thinking-false"));
    CHECK(json_get_bool(c, "qwenPreserveThinking", false) && json_get_bool(c, "replayReasoningContent", false));
    CHECK(json_get_bool(c, "clampOutputToModelMax", false) && str_eq(json_get_str(c, "toolSchemaFlavor"), "grammar"));
    /* a loopback URL keeps the default first-event deadline (omp 3cc1991824) and the local idle floor */
    CHECK(!json_get(c, "streamFirstEventTimeoutMs") && json_get_int(c, "streamIdleTimeoutMs", 0) == 300000);
    json_free(m);
    /* the same id on a remote host: Qwen dialect, no local-backend knobs */
    m = resolved("remote", "https://api.example.com/v1", "{\"id\":\"qwen3.6-27b\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(str_eq(json_get_str(c, "thinkingFormat"), "qwen") && !json_get_bool(c, "qwenPreserveThinking", true));
    CHECK(!json_get(c, "toolSchemaFlavor") && !json_get(c, "streamIdleTimeoutMs"));
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\"],\"dialectUnverified\":true}", "remote qwen thinking");
    json_free(m);
    /* an unclassified reasoning model on the LAN: OpenAI dialect, ladder up to xhigh */
    m = resolved("lan", "http://192.168.1.20:8080/v1", "{\"id\":\"my-model\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(json_get_bool(c, "supportsStore", false) && str_eq(json_get_str(c, "reasoningDisableMode"), "lowest-effort"));
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\"],\"dialectUnverified\":true}", "unknown thinking");
    json_free(m);
    /* models.yml compat overrides win; the disable mode follows the overridden dialect */
    m = resolved("splash", "http://localhost:9/v1", "{\"id\":\"qwen3.6-27b\",\"reasoning\":true,\"compat\":{"
                                                  "\"supportsStore\":true,\"thinkingFormat\":\"openai\",\"junk\":1}}");
    c = json_get(m, "compat");
    CHECK(json_get_bool(c, "supportsStore", false) && str_eq(json_get_str(c, "reasoningDisableMode"), "lowest-effort"));
    CHECK(json_get_bool(c, "qwenPreserveThinking", false) && !json_get(c, "junk"));
    json_free(m);
    /* llama.cpp provider rules (providers/llama.cpp.kdl), pre- and post-3.8 Qwen templates */
    m = resolved("llama.cpp", "http://127.0.0.1:8080/v1", "{\"id\":\"qwen3.6-27b\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(!json_get_bool(c, "supportsReasoningEffort", true) && json_get_bool(c, "omitReasoningEffort", false));
    CHECK(!json_get_bool(c, "supportsNamedToolChoice", true));
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"high\"]}", "llama.cpp qwen thinking");
    json_free(m);
    m = resolved("lm-studio", "http://127.0.0.1:1234/v1", "{\"id\":\"qwen/qwen3.8-27b\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(json_get_bool(c, "qwenTemplateReasoningEffort", false) && str_eq(json_get_str(c, "thinkingFormat"), "qwen"));
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"xhigh\"],\"requiresEffort\":true}",
               "lm-studio qwen 3.8 thinking");
    json_free(m);
    m = resolved("vllm", "http://10.0.0.5:8000/v1", "{\"id\":\"Qwen/Qwen3.6-27B\",\"reasoning\":true}");
    CHECK(str_eq(json_get_str(json_get(m, "compat"), "reasoningDisableMode"), "chat-template-thinking-false"));
    json_free(m);
    /* lineage contracts: DeepSeek reasoning content, Kimi, gpt-oss ladder, distilled Qwen, non-reasoning models */
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"deepseek-v3.2\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(json_get_bool(c, "requiresReasoningContentForAllAssistantTurns", false) && json_get_bool(c, "stripImageInput", false));
    CHECK(str_eq(json_get_str(c, "streamMarkupHealingPattern"), "dsml") && json_get_bool(c, "disableReasoningOnToolChoice", false));
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"high\",\"max\"],\"dialectUnverified\":true}", "deepseek thinking");
    check_json(json_get(m, "identity"), "{\"class\":\"deepseek\",\"family\":\"v3\",\"revision\":\"3.2.0\"}", "deepseek identity");
    json_free(m);
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"kimi-k2.6\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(str_eq(json_get_str(c, "toolSchemaFlavor"), "moonshot-mfjs") && str_eq(json_get_str(c, "streamMarkupHealingPattern"), "kimi"));
    CHECK(json_get_bool(c, "alwaysSendMaxTokens", false) && str_eq(json_get_str(c, "streamRevision"), "possible"));
    /* omp a9edf44553: the "." reasoning filler goes to Moonshot's own hosts only; others replay real reasoning */
    CHECK(json_get_bool(c, "replayReasoningContent", false) && !json_get_bool(c, "requiresReasoningContentForToolCalls", true) &&
          !json_get_bool(c, "requiresAssistantContentForToolCalls", true));
    /* the Kimi Code providers take the kimi healer from their provider rules; the global deployment is a Moonshot host */
    json_free(m);
    m = resolved("kimi-code", "https://api.kimi.com/coding/v1", "{\"id\":\"k3.1-pro\",\"reasoning\":true}");
    CHECK(str_eq(json_get_str(json_get_obj(m, "compat"), "streamMarkupHealingPattern"), "kimi"));
    json_free(m);
    m = resolved("my-kimi", "https://api.kimi.ai/coding/v1", "{\"id\":\"kimi-k2.6\",\"reasoning\":true}");
    CHECK(json_get_bool(json_get_obj(m, "compat"), "requiresReasoningContentForToolCalls", false));
    CHECK(str_eq(json_get_str(json_get_obj(m, "compat"), "toolSchemaFlavor"), "moonshot-mfjs"));
    CHECK(json_get(json_get_obj(m, "compat"), "neutralizeDeepseekSpecialTokens"));
    json_free(m);
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"gpt-oss-120b\",\"reasoning\":true}");
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\"],\"dialectUnverified\":true}", "gpt-oss thinking");
    check_json(json_get(m, "identity"), "{\"class\":\"gpt-oss\",\"family\":\"120b\"}", "gpt-oss identity");
    json_free(m);
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"deepseek-r1-distill-qwen-32b\",\"reasoning\":true}");
    check_json(json_get(m, "identity"), "{\"class\":\"qwen\"}", "distill identity");
    json_free(m);
    /* an explicit vocabulary without a `reasoning` verdict is authoritative (omp 3f8862bf9e) */
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"gemma-3-27b-it\",\"thinking\":{\"mode\":\"effort\",\"efforts\":[\"low\"]}}");
    check_json(json_get_arr(json_get(m, "thinking"), "efforts"), "[\"low\"]", "gemma explicit thinking");
    CHECK(json_get_bool(m, "reasoning", false));
    json_free(m);
    /* ...and `reasoning: false` still rules it out */
    m = resolved("splash", "http://127.0.0.1:9/v1",
                 "{\"id\":\"gemma-3-27b-it\",\"reasoning\":false,\"thinking\":{\"mode\":\"effort\",\"efforts\":[\"low\"]}}");
    CHECK(!json_get(m, "thinking") && !json_get_bool(m, "reasoning", true));
    check_json(json_get(m, "identity"), "{\"class\":\"gemma\",\"revision\":\"3.0.0\"}", "gemma identity");
    json_free(m);
    /* the rule cascade reaches a custom id: DeepSeek keeps text-only input unless the id names vision (classes/deepseek.kdl) */
    m = resolved("splash", "http://127.0.0.1:9/v1", "{\"id\":\"deepseek-ocr\",\"reasoning\":true}");
    CHECK(!json_get_bool(json_get(m, "compat"), "stripImageInput", true));
    json_free(m);
    /* an Anthropic-wire proxy: signed thinking off the official host, Responses endpoint records */
    m = resolved("ant", "https://claude-proxy.example.com", "{\"id\":\"not-claude\",\"api\":\"anthropic-messages\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(!json_get_bool(c, "officialEndpoint", true) && !json_get_bool(c, "signingEndpoint", true) && json_get_bool(c, "replayUnsignedThinking", false));
    json_free(m);
    m = resolved("resp", "http://127.0.0.1:9/v1", "{\"id\":\"local-resp\",\"api\":\"openai-responses\",\"reasoning\":true}");
    c = json_get(m, "compat");
    CHECK(json_get_bool(c, "clampOutputToModelMax", false) && json_get_int(c, "streamIdleTimeoutMs", 0) == 300000);
    json_free(m);
    /* a custom entry inherits what it leaves out from its bundled reference, explicit values win */
    compat_ref_index_t *rx = compat_ref_index_new();
    json_t *row = json_parse_str("{\"id\":\"vendor/qwen9.9-1b\",\"provider\":\"bundled\",\"contextWindow\":777,\"maxTokens\":55,\"reasoning\":true,"
                                 "\"input\":[\"text\",\"image\"],\"cost\":{\"input\":1,\"output\":2,\"cacheRead\":0,\"cacheWrite\":0},"
                                 "\"compatConfig\":{\"supportsDeveloperRole\":true},\"thinking\":{\"mode\":\"effort\",\"efforts\":[\"low\"]}}");
    compat_ref_index_add(rx, row);
    compat_ref_index_finish(rx);
    CHECK(compat_ref_lookup(rx, "vendor/qwen9.9-1b") == row && compat_ref_lookup(rx, "[Kiro] qwen9.9-1b:cloud") == row);
    CHECK(compat_ref_lookup(rx, "other/QWEN9.9-1B-free") == row && !compat_ref_lookup(rx, "@gw/qwen9.9-1b") && !compat_ref_lookup(rx, "unrelated"));
    m = json_parse_str("{\"id\":\"qwen9.9-1b\",\"provider\":\"splash\",\"api\":\"openai-completions\",\"baseUrl\":\"http://127.0.0.1:9/v1\",\"maxTokens\":9}");
    compat_finalize_custom(m, compat_ref_lookup(rx, "qwen9.9-1b"));
    CHECK(json_get_int(m, "contextWindow", 0) == 777 && json_get_int(m, "maxTokens", 0) == 9 && json_get_bool(m, "reasoning", false));
    CHECK(json_get_num(json_get_obj(m, "cost"), "output", 0) == 2 && json_len(json_get_arr(m, "input")) == 2);
    CHECK(json_get_bool(json_get(m, "compat"), "supportsDeveloperRole", false));
    json_free(m);
    /* only a same-provider reference lends its effort pins (omp e5b9f24100) */
    {
        compat_ref_index_t *ex = compat_ref_index_new();
        json_t *er = json_parse_str("{\"id\":\"vendor/qwen9.8-7b\",\"provider\":\"bundled\",\"compatConfig\":{\"supportsDeveloperRole\":true,"
                                    "\"supportsReasoningEffort\":false,\"reasoningEffortMap\":{\"high\":\"max\"}}}");
        compat_ref_index_add(ex, er);
        compat_ref_index_finish(ex);
        for (int same = 0; same < 2; same++) {
            json_t *e = json_parse_str(same ? "{\"id\":\"qwen9.8-7b\",\"provider\":\"bundled\",\"api\":\"openai-completions\",\"baseUrl\":\"https://gw.example.com/v1\"}"
                                            : "{\"id\":\"qwen9.8-7b\",\"provider\":\"gw\",\"api\":\"openai-completions\",\"baseUrl\":\"https://gw.example.com/v1\"}");
            compat_finalize_custom(e, compat_ref_lookup(ex, "qwen9.8-7b"));
            const json_t *ec = json_get(e, "compat");
            CHECK(json_get_bool(ec, "supportsDeveloperRole", false));
            const char *mapped = json_get_str(json_get_obj(ec, "reasoningEffortMap"), "high");
            CHECK(same ? !json_get_bool(ec, "supportsReasoningEffort", true) && str_eq(mapped, "max")
                       : json_get_bool(ec, "supportsReasoningEffort", false) && !mapped);
            json_free(e);
        }
    }
    m = json_parse_str("{\"id\":\"qwen9.9-1b\",\"provider\":\"splash\",\"api\":\"openai-completions\",\"baseUrl\":\"http://127.0.0.1:9/v1\",\"maxTokens\":9}");
    compat_finalize_custom(m, compat_ref_lookup(rx, "qwen9.9-1b"));
    /* thinking comes along only from a same-provider reference */
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\"],\"dialectUnverified\":true}", "reference thinking");
    json_free(m);
    /* no reference: omp's defaults */
    m = json_parse_str("{\"id\":\"plain\",\"provider\":\"splash\",\"api\":\"openai-completions\",\"baseUrl\":\"https://x.example.com/v1\",\"name\":\"Acme: Plain (latest)\"}");
    compat_finalize_custom(m, NULL);
    CHECK(json_get_int(m, "contextWindow", 0) == 128000 && json_get_int(m, "maxTokens", 0) == 16384);
    CHECK(str_eq(json_get_str(m, "name"), "Plain"));
    /* nothing says whether it reasons: a provisional ladder the thinking probe verifies (omp 3f8862bf9e) */
    CHECK(json_get_bool(m, "reasoning", false));
    check_json(json_get(m, "thinking"),
               "{\"mode\":\"effort\",\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\",\"max\"],\"unverified\":true,\"dialectUnverified\":true}",
               "provisional thinking");
    json_free(m);
    /* an explicit `reasoning: false` stays non-reasoning */
    m = json_parse_str("{\"id\":\"plain\",\"provider\":\"splash\",\"api\":\"openai-completions\",\"baseUrl\":\"https://x.example.com/v1\",\"reasoning\":false}");
    compat_finalize_custom(m, NULL);
    CHECK(!json_get_bool(m, "reasoning", true) && !json_get(m, "thinking"));
    json_free(m);
    /* only chat models on the probed APIs get one */
    m = json_parse_str("{\"id\":\"plain\",\"provider\":\"splash\",\"api\":\"bedrock-converse-stream\",\"baseUrl\":\"https://x.example.com\"}");
    compat_finalize_custom(m, NULL);
    CHECK(!json_get_bool(m, "reasoning", true) && !json_get(m, "thinking"));
    json_free(m);
    m = json_parse_str("{\"id\":\"plain\",\"provider\":\"splash\",\"api\":\"openai-completions\",\"kind\":\"embedding\",\"baseUrl\":\"https://x.example.com\"}");
    compat_finalize_custom(m, NULL);
    CHECK(!json_get(m, "thinking"));
    json_free(m);
    json_free(row);
    /* loopback / private ranges */
    CHECK(compat_local_base_url("http://localhost:8080/v1") && compat_local_base_url("http://[::1]:8080"));
    CHECK(compat_local_base_url("http://172.20.0.2/v1") && compat_local_base_url("http://box.local./v1"));
    CHECK(!compat_local_base_url("http://172.32.0.2/v1") && !compat_local_base_url("https://api.openai.com/v1"));
    CHECK(!compat_local_base_url("localhost:8080"));
    /* grammar flavor: bare boolean subschemas widen, boolean additionalProperties stays */
    json_t *sch = json_parse_str("{\"type\":\"object\",\"properties\":{\"a\":true,\"b\":{\"type\":\"array\",\"items\":false}},"
                                 "\"additionalProperties\":false}");
    json_t *g = compat_schema_for_grammar(sch);
    check_json(g, "{\"type\":\"object\",\"properties\":{\"a\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"number\"},"
                  "{\"type\":\"boolean\"},{\"type\":\"object\"},{\"type\":\"array\"},{\"type\":\"null\"}]},\"b\":{\"type\":"
                  "\"array\",\"items\":{\"not\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"number\"},{\"type\":\"boolean\"},"
                  "{\"type\":\"object\"},{\"type\":\"array\"},{\"type\":\"null\"}]}}}},\"additionalProperties\":false}",
               "grammar schema");
    json_free(g);
    json_free(sch);
}

static void check_cell(const char *provider, const char *id, bool full, const char *want) {
    char *c = model_perf_cell(catalog_find(provider, id), full);
    if (strcmp(c, want)) {
        fprintf(stderr, "FAIL perf cell %s/%s: got '%s' want '%s'\n", provider, id, c, want);
        fails++;
    }
    free(c);
}

static int sv_index(const strvec_t *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (str_eq(v->v[i], s)) return (int)i;
    return -1;
}

/* omp e66cb977c7: Claude Fable / Mythos 5.2, discovered-row repairs, Mythos 5.1+ prefix binding, slow-role default */
static void test_fable_52(void) {
    const ai_model_t *f = catalog_find("anthropic", "claude-fable-5-2"), *my = catalog_find("anthropic", "claude-mythos-5-2");
    CHECK(f && my);
    /* /v1/models reports a not-yet-catalogued Fable/Mythos row text-only, non-reasoning and unpriced */
    const char *ids[] = {"claude-fable-5-2", "claude-mythos-5-2"};
    for (size_t i = 0; i < 2; i++) {
        char *js = xasprintf("{\"id\":\"%s\",\"api\":\"anthropic-messages\",\"reasoning\":false,\"input\":[\"text\"],"
                             "\"cost\":{\"input\":0,\"output\":0,\"cacheRead\":0,\"cacheWrite\":0}}",
                             ids[i]);
        json_t *m = resolved("anthropic", "https://api.anthropic.com", js);
        free(js);
        CHECK(json_get_bool(m, "reasoning", false));
        check_json(json_get(m, "input"), "[\"text\",\"image\"]", ids[i]);
        const json_t *c = json_get_obj(m, "cost");
        CHECK(json_get_num(c, "input", 0) == 8 && json_get_num(c, "output", 0) == 40);
        CHECK(json_get_num(c, "cacheRead", 0) == 0.2 && json_get_num(c, "cacheWrite", 0) == 10);
        CHECK(json_get_int(m, "contextWindow", 0) == 1000000 && json_get_int(m, "maxTokens", 0) == 128000);
        CHECK(json_get_bool(json_get_obj(m, "thinking"), "prefixBinding", false));
        json_free(m);
    }
    /* Mythos 5.1 binds the thinking prefix on every account */
    json_t *m = resolved("anthropic", "https://api.anthropic.com",
                         "{\"id\":\"claude-mythos-5-1\",\"api\":\"anthropic-messages\",\"reasoning\":true}");
    CHECK(json_get_bool(json_get_obj(m, "thinking"), "prefixBinding", false));
    json_free(m);
    /* omp 428dbb5bd1: the slow role prefers Opus 5.6 ahead of Fable 5.2; the advisor's own chain prefers Fable 5.2 and
     * then follows the slow chain, so a Claude-only login gets an advisor other than its default model */
    strvec_t slow = mr_role_priority_defaults("slow"), adv = mr_role_priority_defaults("advisor");
    CHECK(sv_index(&slow, "anthropic/claude-opus-5-6") >= 0 &&
          sv_index(&slow, "anthropic/claude-opus-5-6") < sv_index(&slow, "anthropic/claude-fable-5-2"));
    CHECK(sv_index(&adv, "anthropic/claude-fable-5-2") >= 0 &&
          sv_index(&adv, "anthropic/claude-fable-5-2") < sv_index(&adv, "anthropic/claude-opus-5-6"));
    CHECK(adv.n == slow.n); /* the advisor's rows all come from the slow chain too: deduplicated */
    strvec_free(&slow);
    strvec_free(&adv);
    /* Claude 5.6 cannot turn thinking off: Off resolves to its lowest effort (omp 1810e9cf95) */
    const ai_model_t *o56 = catalog_find("anthropic", "claude-opus-5-6");
    CHECK(o56 && !model_can_turn_thinking_off(o56) && model_resolve_off(o56, EFFORT_OFF) == EFFORT_LOW);
    const ai_model_t *o55 = catalog_find("anthropic", "claude-opus-5-5");
    CHECK(o55 && model_can_turn_thinking_off(o55) && model_resolve_off(o55, EFFORT_OFF) == EFFORT_OFF);
    CHECK(o56 && str_eq(json_get_str(o56->thinking, "defaultLevel"), "medium"));
}

/* omp 3cc1991824 / 1ab6723248 / 24b371f737: only the local serving engines' rules make the first event unbounded; a
 * loopback URL alone (possibly a proxy to a remote API) keeps the default deadline and the local idle floor */
/* getEffectiveTokenCost: a row's dated rate card in force replaces its base rates (Jev 1.16, omp 146e0325cc / ee1a743a90) */
static void test_dated_rates(void) {
    const ai_model_t *m = catalog_register(json_parse_str(
        "{\"id\":\"dated-1\",\"provider\":\"dated\",\"api\":\"openai-completions\",\"compat\":{},\"cost\":{\"input\":1,\"output\":1,"
        "\"cacheRead\":0,\"cacheWrite\":0,\"timeBased\":{\"effectiveRates\":[{\"effectiveFrom\":-8640000000000000,\"input\":1,"
        "\"output\":1},{\"effectiveFrom\":0,\"input\":2,\"output\":3},{\"effectiveFrom\":4102444800000,\"input\":9,\"output\":9}],"
        "\"offPeakMultiplier\":1,\"peakWindows\":[]}}}"));
    CHECK(m && m->cost_input == 2 && m->cost_output == 3);
}

static void test_local_first_event(void) {
    static const char *const rows[][3] = {{"ollama", "http://localhost:11434/v1", "0"},
                                          {"llama.cpp", "http://127.0.0.1:8080/v1", "0"},
                                          {"sglang", "http://127.0.0.1:30000/v1", "0"},
                                          {"my-proxy", "http://127.0.0.1:4000/v1", NULL}};
    for (size_t i = 0; i < ARRAY_LEN(rows); i++) {
        json_t *m = resolved(rows[i][0], rows[i][1], "{\"id\":\"some-model\"}");
        const json_t *fe = json_get(json_get(m, "compat"), "streamFirstEventTimeoutMs");
        if (rows[i][2]) CHECK(json_is_num(fe) && json_get_int(json_get(m, "compat"), "streamFirstEventTimeoutMs", -1) == 0);
        else CHECK(fe == NULL || json_is_null(fe));
        CHECK(json_get_int(json_get(m, "compat"), "streamIdleTimeoutMs", 0) == 300000);
        json_free(m);
    }
}

/* omp 503d43fbb5: a models.yml `compat.disabledThinking` on an anthropic-messages model is kept */
static void test_anthropic_disabled_thinking(void) {
    json_t *m = resolved("claude", "https://api.anthropic.com",
                         "{\"id\":\"claude-haiku-5-5\",\"api\":\"anthropic-messages\",\"reasoning\":true,"
                         "\"compat\":{\"disabledThinking\":\"disabled\"}}");
    CHECK(str_eq(json_get_str(json_get(m, "compat"), "disabledThinking"), "disabled"));
    json_free(m);
    /* only the Haiku 5.5 route rule assigns one: other Claude models keep the API's Off handling */
    m = resolved("anthropic", "https://api.anthropic.com", "{\"id\":\"claude-opus-5\",\"api\":\"anthropic-messages\",\"reasoning\":true}");
    CHECK(!json_get(json_get(m, "compat"), "disabledThinking"));
    json_free(m);
    m = resolved("anthropic", "https://api.anthropic.com", "{\"id\":\"claude-haiku-5-5\",\"api\":\"anthropic-messages\",\"reasoning\":true}");
    CHECK(str_eq(json_get_str(json_get(m, "compat"), "disabledThinking"), "disabled"));
    json_free(m);
}

/* omp 8a4a370cfc, f4f11329de: base64SkipThoughtSignature is unset by default and settable from models.yml */
static void test_google_base64_skip(void) {
    json_t *m = resolved("gw", "https://gw.example.com/v1beta", "{\"id\":\"gemini-3-pro\",\"api\":\"google-generative-ai\",\"reasoning\":true}");
    CHECK(!json_get(json_get(m, "compat"), "base64SkipThoughtSignature"));
    json_free(m);
    m = resolved("gw", "https://gw.example.com/v1beta", "{\"id\":\"gemini-3-pro\",\"api\":\"google-generative-ai\",\"reasoning\":true,"
                                                        "\"compat\":{\"base64SkipThoughtSignature\":true}}");
    CHECK(json_get_bool(json_get(m, "compat"), "base64SkipThoughtSignature", false));
    json_free(m);
}

/* omp 8203466db6 (v19.3): the paused Google Antigravity provider is gone; no bundled provider is paused, and the
 * ACP `antigravity-cli` login keeps its warning */
static void test_paused_provider_stream(void) {
    CHECK(catalog_provider_pause_reason("google-antigravity") == NULL);
    CHECK(catalog_provider_login_warning("google-antigravity") == NULL);
    json_t *d;
    /* omp 4be05b88a9: a pause may be scheduled (`disabled ... from=`); it takes effect at its instant */
    json_arr_foreach(catalog_auth_providers(), i, d) {
        if (!json_get_str(d, "disabled")) continue;
        CHECK(json_get(d, "disabledFrom") != NULL);
        bool due = json_get_num(d, "disabledFrom", 0) <= (double)now_ms();
        const char *id = json_get_str(d, "id");
        CHECK(due == (catalog_provider_disabled_reason(id) != NULL) && due == (catalog_provider_pause_reason(id) != NULL));
    }
    d = NULL;
    json_arr_foreach(catalog_auth_providers(), i, d) if (str_eq(json_get_str(d, "id"), "yolo-auto")) break;
    CHECK(d && str_eq(json_get_str(d, "disabled"), "Yolo-Auto shut down on 2026-12-18.") &&
          json_get_num(d, "disabledFrom", 0) == 1797552000000.0);
    CHECK(str_starts(catalog_provider_login_warning("antigravity-cli"), "Google explicitly supports ACP-compatible editors"));
}

/* omp fd41ef6386: the V4.1 Flash carve-out keys on family/revision, so a hyphenated id keeps image input */
static void test_deepseek_hyphen_flash(void) {
    static const char *const ids[] = {"deepseek-v4-1-flash-1017", "deepseek-v4.1-flash"};
    for (size_t i = 0; i < 2; i++) {
        char *js = xasprintf("{\"id\":\"%s\",\"reasoning\":true,\"input\":[\"text\",\"image\"]}", ids[i]);
        json_t *m = resolved("mistral", "https://api.mistral.ai/v1", js);
        free(js);
        CHECK(!json_get_bool(json_get(m, "compat"), "stripImageInput", true));
        json_free(m);
    }
    json_t *m = resolved("mistral", "https://api.mistral.ai/v1", "{\"id\":\"deepseek-v4-flash\",\"reasoning\":true}");
    CHECK(json_get_bool(json_get(m, "compat"), "stripImageInput", false));
    json_free(m);
}

/* catalog axes resolve at runtime for bundled rows */
static void test_catalog_policy(void) {
    const json_t *max = compat_catalog_policy("muse-code", "openai-responses", "muse-spark-1.3", "toolCallNameMaxLength");
    CHECK(json_is_num(max) && (max->is_int ? max->u.num.i : (int64_t)max->u.num.d) == 64);
    const json_t *ws = compat_catalog_policy("openai", "openai-responses", "gpt-5.5", "supportsWebsockets");
    CHECK(json_is_bool(ws) && ws->u.b);
    CHECK(compat_catalog_policy("openai", "openai-completions", "gpt-5.5", "supportsWebsockets") == NULL);
    CHECK(compat_catalog_policy("openai-codex", "openai-codex-responses", "gpt-5.5", "supportsWebsockets") == NULL);
    /* Muse Ember 1.1 text loops: semantic loop guard on every host's 1.1 line, never 1.0 (omp f6866939e2) */
    static const char *const ember[][3] = {{"opencode-go", "muse-ember-1.1-free", "semantic"}, {"meta", "muse-ember-1.1", "semantic"},
                                           {"openrouter", "meta/muse-ember-1.1", "semantic"}, {"meta", "muse-ember-1.0", NULL},
                                           {"opencode-go", "subq-savant-1.4-free", NULL}};
    for (size_t i = 0; i < sizeof ember / sizeof *ember; i++) {
        const ai_model_t *em = catalog_find(ember[i][0], ember[i][1]);
        const char *lg = em ? json_sv(compat_catalog_policy(em->provider, em->api, em->id, "thinkingLoopGuard")) : "missing";
        CHECK(ember[i][2] ? str_eq(lg, ember[i][2]) : lg == NULL);
    }
}

/* thinking-capability.ts: cache key, validation, freshness and the overlay on a provisional ladder (omp 3f8862bf9e) */
/* omp 6160f427fd: endpoint types (closest-value.ts, provider-endpoint-type.ts, endpoint-detection.ts) */
static void test_endpoint_types(void) {
    static const char *const vocab[] = {"omit", "lowest-effort", "none-effort"};
    CHECK(str_eq(et_closest_value("none", vocab, 3, NULL), "none-effort"));
    CHECK(str_eq(et_closest_value("Lowest_Effort", vocab, 3, NULL), "lowest-effort"));
    CHECK(!et_closest_value("xy", vocab, 3, NULL));
    CHECK(str_eq(et_type_of_name("acme-sglang"), "sglang") && str_eq(et_type_of_name("aphrodite-prod"), "vllm"));
    CHECK(!et_type_of_name("vllm-sglang") && !et_type_of_name("my-llm"));
    CHECK(str_eq(et_closest_type("vLLM"), "vllm") && str_eq(et_closest_type("llama_cpp"), "llama.cpp"));
    json_t *pv = json_parse_str("{\"baseUrl\":\"http://10.0.0.5:8000/v1\",\"api\":\"openai-completions\"}");
    CHECK(str_eq(et_resolve("gpu-box-sglang", pv, NULL), "sglang") && str_eq(et_resolve("gpu", pv, "vllm"), "vllm"));
    CHECK(!et_resolve("ollama-cloud", pv, NULL)); /* catalog providers keep their own rules */
    char *u = et_probe_base_url("gpu", pv);
    CHECK(str_eq(u, "http://10.0.0.5:8000/v1"));
    free(u);
    CHECK(!et_probe_base_url("gpu-vllm", pv) && !et_probe_base_url("openai", pv));
    json_free(pv);
    pv = json_parse_str("{\"baseUrl\":\"http://h/v1\",\"discovery\":{\"type\":\"litellm\"}}");
    CHECK(str_eq(et_resolve("gw", pv, NULL), "litellm"));
    json_free(pv);
    u = et_root_url("http://h:8000/v1/?x=1");
    CHECK(str_eq(u, "http://h:8000"));
    free(u);
    u = et_models_url("http://h:8000/v1/");
    CHECK(str_eq(u, "http://h:8000/v1/models"));
    free(u);
    /* the card owner identifies vLLM; a server header outranks a card owner; two types at one level are ambiguous */
    json_t *obs = json_parse_str("{\"models\":{\"status\":200,\"headers\":{},\"body\":\"{\\\"data\\\":[{\\\"id\\\":\\\"m\\\",\\\"owned_by\\\":\\\"vllm\\\"}]}\"},\"root\":{}}");
    json_t *d = et_detect(obs);
    CHECK(str_eq(json_get_str(d, "type"), "vllm") && str_eq(json_get_str(d, "evidence"), "owned-by=\"vllm\""));
    json_free(d);
    json_set(json_get(json_get(obs, "models"), "headers"), "server", json_str("llama.cpp"));
    d = et_detect(obs);
    CHECK(str_eq(json_get_str(d, "type"), "llama.cpp"));
    json_free(d);
    json_free(obs);
    obs = json_parse_str("{\"models\":{\"status\":200,\"headers\":{},\"body\":\"{\\\"data\\\":[{\\\"id\\\":\\\"m\\\"}]}\"},"
                         "\"root\":{\"/\":{\"status\":200,\"headers\":{},\"body\":\"Ollama is running\"}}}");
    d = et_detect(obs);
    CHECK(str_eq(json_get_str(d, "type"), "ollama") && str_eq(json_get_str(d, "evidence"), "get=\"/\" text-prefix=\"Ollama is running\""));
    json_free(d);
    d = et_conclude("http://h/v1", obs, 5); /* undetected rounds conclude only when every planned GET answered */
    CHECK(d && json_get(d, "type"));
    json_free(d);
    json_free(obs);
    obs = json_parse_str("{\"models\":{\"status\":200,\"headers\":{},\"body\":\"{}\"},\"root\":{}}");
    CHECK(!et_conclude("http://h/v1", obs, 5));
    json_free(obs);
    /* the cache: 7 days with a type, 1 day without; a type the rules do not declare is stale */
    json_t *det = json_parse_str("{\"checkedAt\":0,\"type\":\"sglang\",\"evidence\":\"owned-by=\\\"sglang\\\"\"}");
    json_set_int(det, "checkedAt", now_ms() - 3LL * 86400000);
    et_write_detection("gpu", "http://u:p@h:8000/v1/?k=1", det);
    json_t *got = et_read_detection("gpu", "http://h:8000/v1");
    CHECK(got && str_eq(json_get_str(got, "type"), "sglang"));
    json_free(got);
    json_del(det, "type");
    json_del(det, "evidence");
    et_write_detection("gpu", "http://h:8000/v1", det);
    CHECK(!et_read_detection("gpu", "http://h:8000/v1"));
    json_free(det);
    /* a typed provider's models resolve that engine's rules */
    json_t *m = json_parse_str("{\"id\":\"Qwen/Qwen3.6-27B\",\"provider\":\"gpu\",\"providerType\":\"sglang\",\"api\":\"openai-completions\","
                               "\"baseUrl\":\"http://10.0.0.5:8000/v1\",\"reasoning\":true}");
    compat_resolve_model(m);
    CHECK(str_eq(json_get_str(json_get(m, "compat"), "thinkingFormat"), "chat-template"));
    CHECK(!json_get(json_get(m, "thinking"), "dialectUnverified"));
    json_free(m);
}

/* {"enable": <text>} (owned) */
static json_t *enable_cap(const char *text) {
    json_t *c = json_obj();
    json_set(c, "enable", json_parse_str(text));
    return c;
}

static void tp_write_free(const json_t *row, const json_t *c) { json_free(tp_write(row, c)); }

static void test_thinking_capability(void) {
    char *e = tp_endpoint("http://user:pw@Example.COM:80/v1/?key=1#frag");
    CHECK(str_eq(e, "http://example.com/v1"));
    free(e);
    e = tp_endpoint("https://h.example.com:443");
    CHECK(str_eq(e, "https://h.example.com"));
    free(e);
    e = tp_endpoint("http://127.0.0.1:9/Deploy/X//");
    CHECK(str_eq(e, "http://127.0.0.1:9/Deploy/X"));
    free(e);
    CHECK(!tp_endpoint("") && !tp_endpoint("no-scheme") && !tp_endpoint("http://"));

    const char *good = "{\"checkedAt\":1,\"format\":\"openai\",\"efforts\":[\"low\",\"high\"],\"observed\":false,"
                       "\"attempts\":[{\"format\":\"openai\",\"effort\":\"low\",\"accepted\":true,\"observed\":false},"
                       "{\"format\":\"none\",\"accepted\":true,\"observed\":false}]}";
    json_t *c = enable_cap(good);
    CHECK(tp_capability_valid(c));
    json_free(c);
    c = json_parse_str(good); /* the halves are the capability now (omp 6160f427fd) */
    CHECK(!tp_capability_valid(c));
    json_free(c);
    c = json_parse_str("{\"disable\":{\"checkedAt\":1,\"mode\":\"none-effort\",\"partial\":true,"
                       "\"attempts\":[{\"mode\":\"none-effort\",\"accepted\":true,\"observed\":false}]}}");
    CHECK(tp_capability_valid(c));
    json_free(c);
    const char *bad[] = {
        "{\"checkedAt\":1,\"format\":\"openai\",\"efforts\":[\"high\",\"low\"],\"observed\":false,\"attempts\":[]}", /* order */
        "{\"checkedAt\":1,\"format\":\"openai\",\"efforts\":[],\"observed\":false,\"attempts\":[]}",               /* empty */
        "{\"checkedAt\":1,\"format\":\"none\",\"efforts\":[\"low\"],\"observed\":false,\"attempts\":[]}",          /* none + efforts */
        "{\"checkedAt\":1.5,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[]}",               /* not an integer */
        "{\"checkedAt\":1,\"format\":\"bogus\",\"efforts\":[],\"observed\":false,\"attempts\":[]}",
        ("{\"checkedAt\":1,\"format\":\"none\",\"efforts\":[],\"observed\":false,"
         "\"attempts\":[{\"format\":\"none\",\"accepted\":false,\"observed\":true}]}"), /* observed without acceptance */
        "{\"checkedAt\":1,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[],\"partial\":1}",
    };
    for (size_t i = 0; i < ARRAY_LEN(bad); i++) {
        c = enable_cap(bad[i]);
        if (tp_capability_valid(c)) fprintf(stderr, "FAIL capability %zu accepted\n", i), fails++;
        json_free(c);
    }
    c = json_parse_str("{\"disable\":{\"checkedAt\":1,\"mode\":\"bogus\",\"attempts\":[]}}");
    CHECK(!tp_capability_valid(c));
    json_free(c);

    /* the overlay: exact learned ladder and controls, the row's limits kept */
    json_t *row = json_parse_str("{\"id\":\"probe-x\",\"provider\":\"probe\",\"api\":\"openai-completions\","
                                 "\"baseUrl\":\"http://u:p@127.0.0.1:7/v1?k=1\",\"contextWindow\":4321,\"maxTokens\":99}");
    compat_finalize_custom(row, NULL);
    CHECK(tp_unverified(row) && tp_dialect_unverified(row));
    c = enable_cap(good);
    json_t *l = tp_apply_raw(row, c);
    CHECK(l && json_get_bool(l, "reasoning", false) && !tp_unverified(l) && tp_dialect_unverified(l));
    check_json(json_get(l, "thinking"),
               "{\"mode\":\"effort\",\"efforts\":[\"low\",\"high\"],\"effortMap\":{\"low\":\"low\",\"high\":\"high\"},\"dialectUnverified\":true}",
               "learned thinking");
    CHECK(str_eq(json_get_str(json_get(l, "compat"), "thinkingFormat"), "openai"));
    CHECK(str_eq(json_get_str(json_get(l, "compat"), "reasoningDisableMode"), "omit")); /* no learned off switch */
    CHECK(json_get_int(l, "contextWindow", 0) == 4321 && json_get_int(l, "maxTokens", 0) == 99);
    /* a learned off switch on the now-known ladder becomes its reasoningDisableMode; "none" keeps the resolved one */
    json_t *both = json_parse_str("{\"disable\":{\"checkedAt\":1,\"mode\":\"chat-template-thinking-false\",\"attempts\":[]}}");
    json_t *l2 = tp_apply_raw(l, both);
    CHECK(l2 && str_eq(json_get_str(json_get(l2, "compat"), "reasoningDisableMode"), "chat-template-thinking-false"));
    CHECK(l2 && json_len(json_get_arr(json_get(l2, "thinking"), "efforts")) == 2 && tp_dialect_unverified(l2));
    json_free(l2);
    json_free(both);
    both = json_parse_str("{\"disable\":{\"checkedAt\":1,\"mode\":\"none\",\"attempts\":[]}}");
    CHECK(!tp_apply_raw(l, both));
    CHECK(!tp_apply_raw(row, both)); /* an unverified ladder only changes with learned enable controls */
    json_free(both);
    json_free(l);
    json_free(c);
    c = enable_cap("{\"checkedAt\":1,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[]}");
    l = tp_apply_raw(row, c);
    CHECK(l && !json_get_bool(l, "reasoning", true) && !json_get(l, "thinking"));
    CHECK(l && !json_get_bool(json_get(l, "compat"), "supportsReasoningParams", true) &&
          json_get_bool(json_get(l, "compat"), "trustExplicitThinkingOnly", false));
    json_free(l);
    json_free(c);
    /* a toggle format without an accepted effort: on/off only */
    c = enable_cap("{\"checkedAt\":1,\"format\":\"zai\",\"efforts\":[\"high\"],\"observed\":true,"
                   "\"attempts\":[{\"format\":\"zai\",\"accepted\":true,\"observed\":true}]}");
    l = tp_apply_raw(row, c);
    json_t *lc = json_get(l, "compat");
    CHECK(str_eq(json_get_str(lc, "reasoningDisableMode"), "zai-thinking-disabled") && json_get_bool(lc, "omitReasoningEffort", false) &&
          !json_get_bool(lc, "supportsReasoningEffort", true) && !json_get_bool(lc, "zaiReasoningEffortDialect", true));
    json_free(l);
    json_free(c);
    /* omp 43b1ab8bc3: GLM 4.7+ on a Z.ai / Zhipu host resolves zaiPreservedThinking, older GLM and other hosts do not */
    {
        static const char *const rows[][3] = {{"glm-5", "https://api.z.ai/api/paas/v4", "1"},
                                              {"glm-4.7", "https://open.bigmodel.cn/api/paas/v4", "1"},
                                              {"glm-4.6", "https://api.z.ai/api/paas/v4", "0"},
                                              {"glm-5", "http://127.0.0.1:7/v1", "0"}};
        for (size_t i = 0; i < ARRAY_LEN(rows); i++) {
            char *rj = xasprintf("{\"id\":\"%s\",\"provider\":\"custom-glm\",\"api\":\"openai-completions\",\"reasoning\":true,"
                                 "\"baseUrl\":\"%s\"}", rows[i][0], rows[i][1]);
            json_t *r = json_parse_str(rj);
            compat_finalize_custom(r, NULL);
            CHECK(json_get_bool(json_get(r, "compat"), "zaiPreservedThinking", false) == (rows[i][2][0] == '1'));
            json_free(r);
            free(rj);
        }
    }
    /* a known ladder on an unverified dialect keeps its tiers and wire values, narrowed to the accepted tiers */
    json_t *known = json_parse_str("{\"id\":\"known-x\",\"provider\":\"probe\",\"api\":\"openai-completions\",\"reasoning\":true,"
                                   "\"thinking\":{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\"]},"
                                   "\"baseUrl\":\"http://127.0.0.1:7/v1\"}");
    compat_finalize_custom(known, NULL);
    CHECK(!tp_unverified(known) && tp_dialect_unverified(known));
    c = enable_cap(good);
    l = tp_apply_raw(known, c);
    check_json(json_get(l, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"low\",\"high\"],\"dialectUnverified\":true}", "accepted ladder");
    CHECK(!json_get(json_get(l, "compatConfig"), "reasoningEffortMap") && !json_get(json_get(l, "compatConfig"), "reasoningDisableMode"));
    json_free(l);
    json_free(c);
    json_free(known);

    /* the cache: the credential-free endpoint keys it, positive verdicts live 30 days, `none` one day, partial 30 min */
    char *now = xasprintf("{\"checkedAt\":%lld,\"format\":\"openai\",\"efforts\":[\"low\",\"high\"],\"observed\":false,\"attempts\":[]}",
                          (long long)now_ms());
    c = enable_cap(now);
    tp_write_free(row, c);
    json_t *plain = json_clone(row);
    json_set_str(plain, "baseUrl", "http://127.0.0.1:7/v1/");
    json_t *got = tp_read(plain);
    CHECK(got && json_equal(got, c));
    json_free(got);
    l = tp_learned_row(plain);
    CHECK(l && json_len(json_get_arr(json_get(l, "thinking"), "efforts")) == 2);
    json_free(l);
    /* a disable half merges into the stored row; partial evidence never replaces a fresh complete half */
    json_t *dis = json_parse_str("{\"disable\":{\"checkedAt\":0,\"mode\":\"none-effort\",\"attempts\":[]}}");
    json_set_int(json_get(dis, "disable"), "checkedAt", now_ms());
    json_t *merged = tp_write(row, dis);
    CHECK(json_get(merged, "enable") && str_eq(json_get_str(json_get(merged, "disable"), "mode"), "none-effort"));
    json_free(merged);
    json_t *part = json_parse_str("{\"disable\":{\"checkedAt\":0,\"mode\":\"none\",\"attempts\":[],\"partial\":true}}");
    json_set_int(json_get(part, "disable"), "checkedAt", now_ms());
    merged = tp_write(row, part);
    CHECK(str_eq(json_get_str(json_get(merged, "disable"), "mode"), "none-effort"));
    json_free(merged);
    json_free(part);
    json_free(dis);
    json_set_str(plain, "requestModelId", "other-wire");
    CHECK(!tp_read(plain));
    json_free(c);
    free(now);
    /* a legacy row (the enable shape alone) still loads as `enable` */
    json_t *legacy_row = json_clone(row);
    json_set_str(legacy_row, "id", "legacy-x");
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"openai\",\"efforts\":[\"low\"],\"observed\":false,\"attempts\":[]}", (long long)now_ms());
    c = enable_cap(now);
    tp_write_free(legacy_row, c);
    json_free(c);
    char *cpath = omc_agent_path("thinking-capability.json");
    char *text = fs_read(cpath, NULL);
    json_t *file = json_parse_str(text), *r;
    json_arr_foreach(json_get_arr(file, "rows"), i, r) if (str_eq(json_get_str(r, "wire_model_id"), "legacy-x")) json_set_str(r, "capability", now);
    char *out = json_dump(file, 0);
    fs_write_atomic(cpath, out, strlen(out), 0644);
    free(out);
    free(text);
    free(cpath);
    json_free(file);
    got = tp_read(legacy_row);
    CHECK(got && str_eq(json_get_str(json_get(got, "enable"), "format"), "openai"));
    json_free(got);
    json_free(legacy_row);
    free(now);
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"openai\",\"efforts\":[\"low\"],\"observed\":false,\"attempts\":[]}",
                    (long long)(now_ms() - 31LL * 86400000));
    c = enable_cap(now);
    json_t *stale = json_clone(row);
    json_set_str(stale, "id", "stale-x");
    tp_write_free(stale, c);
    CHECK(!tp_read(stale)); /* stale */
    json_free(c);
    free(now);
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[]}",
                    (long long)(now_ms() - 2LL * 86400000));
    c = enable_cap(now);
    json_set_str(stale, "id", "none-x");
    tp_write_free(stale, c);
    CHECK(!tp_read(stale)); /* `none` expires after a day */
    json_free(c);
    free(now);
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"openai\",\"efforts\":[\"low\"],\"observed\":false,\"attempts\":[],\"partial\":true}",
                    (long long)(now_ms() - 3600000));
    c = enable_cap(now);
    json_set_str(stale, "id", "partial-x");
    tp_write_free(stale, c);
    CHECK(!tp_read(stale)); /* partial evidence expires after 30 minutes */
    json_free(c);
    free(now);
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[]}",
                    (long long)(now_ms() - 3600000));
    c = enable_cap(now);
    json_set_str(stale, "id", "none-y");
    tp_write_free(stale, c);
    got = tp_read(stale);
    CHECK(got && str_eq(json_get_str(json_get(got, "enable"), "format"), "none"));
    json_free(got);
    json_free(c);
    free(now);
    json_free(stale);
    /* a discovered row registers with its learned capability (#finalizeModels): here, plain requests only */
    now = xasprintf("{\"checkedAt\":%lld,\"format\":\"none\",\"efforts\":[],\"observed\":false,\"attempts\":[]}", (long long)now_ms());
    c = enable_cap(now);
    tp_write_free(row, c);
    json_free(c);
    free(now);
    json_t *disc = json_parse_str("{\"id\":\"probe-x\",\"provider\":\"probe\",\"api\":\"openai-completions\",\"baseUrl\":\"http://127.0.0.1:7/v1\","
                                  "\"input\":[\"text\"],\"cost\":{\"input\":0,\"output\":0,\"cacheRead\":0,\"cacheWrite\":0},"
                                  "\"contextWindow\":8000,\"maxTokens\":800}");
    const ai_model_t *dm = catalog_register(disc);
    CHECK(dm && !dm->reasoning && !dm->thinking && !tp_unverified(dm->raw));
    json_free(plain);
    json_free(row);
}

/* omp 0aa5f2359f: `provider/model` lists the prefixed providers' models first (exact provider ahead of a prefix),
 * matched on the model part alone; whole-text matches follow so openrouter's `vendor/model` ids stay reachable */
static void test_scoped_model_search(void) {
    static ai_model_t ms[4];
    const char *pv[] = {"openrouter", "openai", "openai-codex", "anthropic"};
    const char *id[] = {"openai/gpt-5", "gpt-5", "gpt-5-codex", "claude-opus"};
    ui_model_browser_t *b = ui_model_browser_new();
    for (int i = 0; i < 4; i++) {
        ms[i].provider = (char *)pv[i];
        ms[i].id = (char *)id[i];
        ms[i].name = (char *)id[i];
        ui_model_browser_add(b, &ms[i]);
    }
    ui_model_browser_done_adding(b);
    ui_model_browser_set_query(b, "openai/gpt");
    CHECK(b->visible.n >= 3);
    if (b->visible.n >= 3) {
        CHECK(str_eq(b->items.v[b->visible.v[0]].selector, "openai/gpt-5"));
        CHECK(str_eq(b->items.v[b->visible.v[1]].selector, "openai-codex/gpt-5-codex"));
        CHECK(str_eq(b->items.v[b->visible.v[2]].selector, "openrouter/openai/gpt-5"));
    }
    ui_model_browser_set_query(b, "anth/");
    CHECK(b->visible.n >= 1 && str_eq(b->items.v[b->visible.v[0]].selector, "anthropic/claude-opus"));
    ui_model_browser_free(b);
}

/* the reasoning effort a Responses request for a bundled model sends with thinking off (NULL: none sent) */
static char *disabled_effort(const char *provider, const char *id) {
    const ai_model_t *m = catalog_find(provider, id);
    if (!m) return NULL;
    json_t *msgs = json_parse_str("[{\"role\":\"user\",\"content\":\"hi\",\"timestamp\":1}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.disable_reasoning = true;
    json_t *p = oair_build_request(m, &ctx, &o);
    const char *e = json_get_str(json_get_obj(p, "reasoning"), "effort");
    char *r = e ? xstrdup(e) : NULL;
    json_free(p);
    json_free(msgs);
    return r;
}

/* omp v19.1.1 catalog rules the code acts on: Llama 3 splitToolCalls (02eb912b76), GPT-6.2 prefix binding on the Responses
 * APIs only (0da37d35a1), GPT-6.1 Terra's `none` effort when thinking is off (03f6225894) */
static void test_v1911_rules(void) {
    json_t *m = resolved("splash", "https://api.example.com/v1", "{\"id\":\"llama-3.1-8b-instruct\"}");
    CHECK(json_get_bool(json_get(m, "compat"), "splitToolCalls", false));
    json_free(m);
    m = resolved("splash", "https://api.example.com/v1", "{\"id\":\"meta-llama/llama-4-scout-17b-16e-instruct\"}");
    CHECK(json_get(json_get(m, "compat"), "splitToolCalls") && !json_get_bool(json_get(m, "compat"), "splitToolCalls", true));
    json_free(m);
    const ai_model_t *bm = catalog_find("cerebras", "llama3.1-8b");
    CHECK(bm && json_get_bool(bm->compat, "splitToolCalls", false));
    m = resolved("openai-codex", "https://chatgpt.com/backend-api",
                 "{\"id\":\"gpt-6.2-sol\",\"api\":\"openai-codex-responses\",\"reasoning\":true}");
    CHECK(json_get_bool(json_get(m, "thinking"), "prefixBinding", false));
    json_free(m);
    m = resolved("amazon-bedrock", "https://bedrock-runtime.us-east-1.amazonaws.com",
                 "{\"id\":\"openai.gpt-6.2-sol\",\"api\":\"bedrock-converse-stream\",\"reasoning\":true}");
    CHECK(!json_get_bool(json_get(m, "thinking"), "prefixBinding", false));
    json_free(m);
    bm = catalog_find("openai", "gpt-6.2-sol");
    CHECK(bm && json_get_bool(bm->thinking, "prefixBinding", false));
    m = resolved("openai", "https://api.openai.com/v1", "{\"id\":\"gpt-6.1-terra\",\"api\":\"openai-responses\",\"reasoning\":true}");
    CHECK(str_eq(json_get_str(json_get(m, "compat"), "reasoningDisableMode"), "none-effort"));
    json_free(m);
    char *e = disabled_effort("openai", "gpt-6.1-terra");
    CHECK(str_eq(e, "none"));
    free(e);
    e = disabled_effort("openai", "gpt-6.1-sol");
    CHECK(str_eq(e, "low"));
    free(e);
    /* omp 9af58ea411: Bedrock's Kimi K3.1 inference profiles take the documented low..max ladder, max by default */
    bm = catalog_find("amazon-bedrock", "us.moonshotai.kimi-k3.1");
    CHECK(bm && str_eq(json_get_str(bm->thinking, "mode"), "effort") && str_eq(json_get_str(bm->thinking, "defaultLevel"), "max"));
    m = resolved("amazon-bedrock", "https://bedrock-runtime.eu-west-1.amazonaws.com",
                 "{\"id\":\"eu.moonshotai.kimi-k3.1\",\"api\":\"bedrock-converse-stream\",\"reasoning\":true}");
    check_json(json_get(m, "thinking"), "{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\",\"xhigh\",\"max\"],"
                                        "\"defaultLevel\":\"max\",\"requiresEffort\":true}", "bedrock kimi k3.1 thinking");
    json_free(m);
}

/* models.yml root fallbackImageCountBudget (omp bdccb0f20c): the image budget of a host no catalog rule or model entry
 * covers; a reload without it restores the default 5 */
static void test_fallback_image_budget(const char *dir) {
    ai_model_t m = {.provider = "gateway-x", .id = "some-model", .api = "openai-completions"};
    CHECK(ai_image_count_budget(&m) == 5);
    char *yml = path_join(dir, "models.yml");
    fs_write(yml, "fallbackImageCountBudget: 50\n", 29);
    catalog_reload_models_file();
    CHECK(ai_image_count_budget(&m) == 50);
    /* images.evictionStep (default 25%): 51 or 55 images over a budget of 50 drop the oldest 12 alike, so requests keep
     * extending the same prefix until the next step (omp steppedExcess) */
    m.input_image = true;
    for (int n = 50; n <= 55; n += 5) {
        int total = n == 50 ? 51 : n;
        json_t *msgs = json_arr();
        for (int i = 0; i < total; i++) {
            json_t *msg = json_parse_str("{\"role\":\"user\",\"content\":[{\"type\":\"image\",\"data\":\"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==\",\"mimeType\":\"image/png\"}]}");
            json_push(msgs, msg);
        }
        ai_prepare_context_images(msgs, &m, NULL, NULL, NULL);
        int left = 0;
        json_t *msg, *b;
        json_arr_foreach(msgs, i, msg) json_arr_foreach(json_get_arr(msg, "content"), k, b) left += str_eq(json_get_str(b, "type"), "image");
        CHECK(left == total - 12);
        json_free(msgs);
    }
    /* ImageEvictionMemory (omp fa42b655ce): images dropped for the count budget stay dropped while the memory holds,
     * so a later request with fewer images (a pruned result) does not bring the oldest ones back */
    {
        json_t *evicted = json_obj();
        for (int pass = 0; pass < 2; pass++) {
            int total = pass == 0 ? 55 : 45;
            json_t *msgs = json_arr();
            for (int i = 0; i < total; i++) {
                char *s = xasprintf("{\"role\":\"user\",\"timestamp\":%d,\"content\":[{\"type\":\"image\",\"data\":\"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==\",\"mimeType\":\"image/png\"}]}", i + 1);
                json_push(msgs, json_parse_str(s));
                free(s);
            }
            ai_prepare_context_images(msgs, &m, NULL, NULL, evicted);
            int left = 0;
            json_t *msg, *b;
            json_arr_foreach(msgs, i, msg) json_arr_foreach(json_get_arr(msg, "content"), k, b) left += str_eq(json_get_str(b, "type"), "image");
            CHECK(left == total - 12);
            CHECK(json_len(evicted) == 12);
            json_free(msgs);
        }
        /* a message that loses images to the memory and to the count carries one note (omp 245ba4cb4a) */
        json_t *msgs = json_arr();
        for (int i = 0; i < 65; i++) {
            char *s = xasprintf("{\"role\":\"user\",\"timestamp\":%d,\"content\":[{\"type\":\"text\",\"text\":\"t\"},"
                                "{\"type\":\"image\",\"data\":\"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==\","
                                "\"mimeType\":\"image/png\"}%s]}", i + 1,
                                i ? "" : ",{\"type\":\"image\",\"data\":\"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQUDAAAACkAGE0Zn1yAAAAAElFTkSuQmCC\",\"mimeType\":\"image/png\"}");
            json_push(msgs, json_parse_str(s));
            free(s);
        }
        ai_prepare_context_images(msgs, &m, NULL, NULL, evicted);
        const json_t *c = json_get(json_at(msgs, 0), "content");
        CHECK(json_len(c) == 2);
        CHECK(str_eq(json_get_str(json_at(c, 1), "text"), "[2 images omitted: provider image limit]"));
        json_free(msgs);
        json_free(evicted);
    }
    m.input_image = false;
    m.provider = "openrouter";
    CHECK(ai_image_count_budget(&m) == 90); /* a catalog rule outranks it */
    m.provider = "gateway-x";
    fs_write(yml, "fallbackImageCountBudget: off\n", 30);
    catalog_reload_models_file();
    CHECK(ai_image_count_budget(&m) == INT_MAX);
    unlink(yml);
    catalog_reload_models_file();
    CHECK(ai_image_count_budget(&m) == 5);
    free(yml);
}

int main(void) {
    char tmpl[] = "/tmp/omc-test-catalog.XXXXXX";
    char *dir = mkdtemp(tmpl);
    setenv("OMC_CODING_AGENT_DIR", dir, 1);
    setenv("OMC_NO_LOCAL_DISCOVERY", "1", 1);
    test_scoped_model_search();
    test_local_first_event();
    test_dated_rates();

    test_catalog_policy();
    test_fable_52();
    test_anthropic_disabled_thinking();
    test_google_base64_skip();
    test_paused_provider_stream();
    test_deepseek_hyphen_flash();
    test_v1911_rules();
    test_fallback_image_budget(dir);

    /* omp f31041c637 / 895d5838f8: bundled Muse Ember rows, max-capable ladder, >200K long-context card */
    {
        const ai_model_t *me = catalog_find("meta", "muse-ember-1.0");
        CHECK(me && catalog_find("muse-code", "muse-ember-1.0"));
        if (me) {
            const json_t *ef = json_get_arr(me->thinking, "efforts");
            CHECK(json_len(ef) == 6 && str_eq(json_sv(json_at(ef, 5)), "max"));
            CHECK(me->context_window_ext == 1048576 && me->context_window_std == 200000);
        }
    }
    /* clampThinkingLevelForModel follows an effortMap alias onto a served tier (refuseless low/high/max: medium -> high) */
    {
        const ai_model_t *rl = catalog_find("refuseless", "glm-5.3-abliterated");
        CHECK(rl && model_clamp_effort(rl, EFFORT_MEDIUM) == EFFORT_HIGH && model_clamp_effort(rl, EFFORT_XHIGH) == EFFORT_MAX);
        CHECK(rl && model_clamp_effort(rl, EFFORT_MINIMAL) == EFFORT_LOW);
        /* omp 01f5149569: DeepSeek V4 folds medium and xhigh into high (`thinking-effort-aliases`), discovered rows too */
        json_t *ds = resolved("deepseek", "https://api.deepseek.com", "{\"id\":\"deepseek-v4-pro\",\"reasoning\":true}");
        check_json(json_get(json_get(ds, "thinking"), "effortMap"), "{\"medium\":\"high\",\"xhigh\":\"high\"}", "deepseek v4 aliases");
        json_free(ds);
        /* omp af1af5eaf9: Gemini Helium keeps the minimal level the other Gemini 4 tiers reject, default high */
        json_t *he = resolved("google", "https://generativelanguage.googleapis.com/v1beta",
                              "{\"id\":\"gemini-helium\",\"api\":\"google-generative-ai\",\"reasoning\":true}");
        check_json(json_get(json_get(he, "thinking"), "efforts"), "[\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\"]", "helium ladder");
        CHECK(str_eq(json_get_str(json_get(he, "thinking"), "defaultLevel"), "high"));
        json_free(he);
    }
    /* providers present in omp's catalog but absent from its bundled rows */
    CHECK(catalog_find("charm-hyper", "glm-5.3") || catalog_find("charm-hyper", "deepseek-v4-flash-0731"));
    /* omp 291e2dfde6 removed Factory Droid; Stencil (omp-hosted) is not ported: neither loads, logs in or heads a chain */
    for (size_t i = 0; i < catalog_count(); i++)
        CHECK(!str_eq(catalog_at(i)->provider, "factory-droid") && !str_eq(catalog_at(i)->provider, "stencil"));
    CHECK(!catalog_provider_info("stencil"));
    json_t *au;
    json_arr_foreach(catalog_auth_providers(), i, au) CHECK(!str_eq(json_get_str(au, "id"), "stencil") &&
                                                             !str_eq(json_get_str(au, "id"), "factory-droid"));

    /* built-in local / web pseudo-providers: keyless, with omp's kinds */
    CHECK(catalog_provider_keyless("local") && catalog_provider_keyless("web") && catalog_provider_keyless("ollama"));
    CHECK(!catalog_provider_keyless("anthropic"));
    const ai_model_t *kokoro = catalog_find("local", "phonon-31m"), *par = catalog_find("local", "parakeet-tdt-0.6b-v2");
    CHECK(kokoro && str_eq(catalog_model_kind(kokoro), "tts") && catalog_model_available(kokoro));
    CHECK(par && str_eq(catalog_model_kind(par), "stt"));
    CHECK(str_eq(catalog_model_kind(catalog_find("local", "lfm2.5-230m")), "tiny"));
    CHECK(str_eq(catalog_model_kind(catalog_find("web", "duckduckgo")), "search"));
    CHECK(str_eq(catalog_model_kind(catalog_find("anthropic", "claude-opus-4-8")), "chat"));
    CHECK(!json_get_bool(catalog_provider_info("apple"), "automaticDefault", true));

    /* role-default chains (behavior.kdl role-defaults) */
    json_t *rd = catalog_role_defaults();
    CHECK(str_eq(json_sv(json_at(json_get_arr(rd, "smol"), 0)), "claude-haiku-5-5"));
    CHECK(str_eq(json_sv(json_at(json_get_arr(rd, "web"), 0)), "web/parallel"));
    CHECK(str_eq(json_sv(json_at(json_get_arr(rd, "judge"), 5)), "@tiny")); /* after the OpenCode jev models (omp f73d0a7662) */
    CHECK(json_get_arr(rd, "slow") && json_get_arr(rd, "image") && json_get_arr(rd, "speech") &&
          json_get_arr(rd, "dictation"));

    /* model_perf: tps over total duration, ttft only when 0 < ttft < duration */
    double tps, ttft, n;
    CHECK(!model_perf_get("anthropic/claude-opus-4-8", &tps, &ttft, &n));
    check_cell("anthropic", "claude-opus-4-8", true, "~84t/s"); /* the bundled output speed (omp 19e696e080; v19.9.0 catalog) */
    check_cell("anthropic", "claude-sonnet-4-5", true, "");      /* no bundled speed */
    model_perf_record("anthropic/claude-opus-4-8", 500, 4000, 800);
    model_perf_record("anthropic/claude-opus-4-8", 100, 1000, 5000); /* bogus ttft ignored */
    CHECK(model_perf_get("anthropic/claude-opus-4-8", &tps, &ttft, &n));
    CHECK(n == 2 && tps == 120.0 && ttft == 800.0);
    check_cell("anthropic", "claude-opus-4-8", true, "0.8s 120t/s");
    check_cell("anthropic", "claude-opus-4-8", false, "120t/s");
    model_perf_record("openai/gpt-5.5@priority", 90, 10000, 12000); /* only the tier row: fastest tier shown */
    check_cell("openai", "gpt-5.5", true, "9.0t/s priority");
    json_t *msg = json_parse_str("{\"role\":\"assistant\",\"provider\":\"xai\",\"model\":\"grok-4.5\",\"stopReason\":\"stop\","
                                 "\"usage\":{\"output\":42},\"duration\":2000,\"ttft\":12000}");
    model_perf_record_message(msg);
    json_set_str(msg, "stopReason", "error");
    model_perf_record_message(msg); /* errored turns measure nothing */
    json_free(msg);
    CHECK(model_perf_get("xai/grok-4.5", &tps, &ttft, &n) && n == 1 && tps == 21.0 && ttft < 0);
    check_cell("xai", "grok-4.5", true, "21t/s");
    /* decay: past 256 samples every new one halves the sums first */
    for (int i = 0; i < 257; i++) model_perf_record("k/decay", 10, 1000, 0);
    CHECK(model_perf_get("k/decay", &tps, &ttft, &n) && n == 129 && tps == 10.0);
    /* persisted for other sessions */
    char *path = omc_agent_path("model-perf.json");
    CHECK(fs_is_file(path));
    free(path);

    /* models.yml edited mid-session (ModelRegistry.refreshIfStale): a new provider appears, legacy
     * minLevel/maxLevel thinking normalizes to efforts, removed models retire, unchanged config is a no-op */
    char *yml = omc_agent_path("models.yml");
    const char *v1 = "providers:\n  splash:\n    baseUrl: http://127.0.0.1:8000/v1\n    api: openai-completions\n"
                     "    apiKey: K1\n    models:\n      - id: org/Model-gguf:PQ2_0\n        reasoning: true\n"
                     "        thinking:\n          minLevel: low\n          maxLevel: xhigh\n          mode: effort\n"
                     "      - id: other\n";
    CHECK(!catalog_find("splash", "org/Model-gguf:PQ2_0"));
    fs_write(yml, v1, strlen(v1));
    CHECK(catalog_refresh_if_stale());
    const ai_model_t *sm = catalog_find("splash", "org/Model-gguf:PQ2_0");
    CHECK(sm && str_eq(sm->base_url, "http://127.0.0.1:8000/v1"));
    CHECK(sm && !model_supports_effort(sm, EFFORT_MINIMAL) && model_supports_effort(sm, EFFORT_LOW) &&
          model_supports_effort(sm, EFFORT_XHIGH) && !model_supports_effort(sm, EFFORT_MAX));
    CHECK(catalog_resolve("splash/org/Model-gguf:PQ2_0") == sm);
    CHECK(str_eq(json_get_str(catalog_provider_info("splash"), "configApiKey"), "K1"));
    CHECK(!catalog_refresh_if_stale()); /* unchanged */
    const char *v2 = "providers:\n  splash:\n    baseUrl: http://127.0.0.1:8001/v1\n    api: openai-completions\n"
                     "    apiKey: K2\n    models:\n      - id: org/Model-gguf:PQ2_0\n";
    fs_write(yml, v2, strlen(v2));
    struct timespec ts[2] = {{0, UTIME_OMIT}, {time(NULL) + 5, 0}}; /* force a different mtime */
    utimensat(AT_FDCWD, yml, ts, 0);
    CHECK(catalog_refresh_if_stale());
    CHECK(catalog_find("splash", "org/Model-gguf:PQ2_0") == sm && str_eq(sm->base_url, "http://127.0.0.1:8001/v1"));
    CHECK(!catalog_find("splash", "other")); /* removed from models.yml */
    CHECK(str_eq(json_get_str(catalog_provider_info("splash"), "configApiKey"), "K2"));
    free(yml);

    test_custom_policy();
    test_thinking_capability();
    test_endpoint_types();

    fs_rm_rf(dir);
    if (fails) return 1;
    printf("catalog: ok\n");
    return 0;
}
