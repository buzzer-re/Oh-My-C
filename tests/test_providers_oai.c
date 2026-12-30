/* test_providers_oai.c - offline tests for the OpenAI-family providers (request building + stream decoding). */
#include <time.h>
#include "coding/turn_recovery.h"
#include "ai/leaked_thinking.h"
#include "ai/markup_defuse.h"
#include "ai/think_heal.h"
#include "ai/provider_openai.h"
#include "ai/tool_input_loop.h"
#include "ai/toolschema.h"
#include "core/fs.h"
#include <unistd.h>

#include <math.h>
#include <pthread.h>

static int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        g_checks++;                                                               \
        if (!(c)) {                                                               \
            g_fail++;                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
        }                                                                         \
    } while (0)
#define CHECK_STR(a, b)                                                                                   \
    do {                                                                                                  \
        const char *a_ = (a), *b_ = (b);                                                                  \
        g_checks++;                                                                                       \
        if (!str_eq(a_, b_)) {                                                                            \
            g_fail++;                                                                                     \
            fprintf(stderr, "%s:%d: expected \"%s\", got \"%s\" (%s)\n", __FILE__, __LINE__, b_ ? b_ : "(null)", \
                    a_ ? a_ : "(null)", #a);                                                              \
        }                                                                                                 \
    } while (0)

/* ---------- catalog stubs ---------- */
ai_effort_t model_clamp_effort(const ai_model_t *m, ai_effort_t e) { return e; }
char *ai_env_api_key(const char *provider) { return NULL; }
bool model_supports_effort(const ai_model_t *m, ai_effort_t e) { return true; }

/* ---------- helpers ---------- */
static json_t *J(const char *s) {
    char *err = NULL;
    json_t *j = json_parse(s, strlen(s), &err);
    if (!j) {
        fprintf(stderr, "bad test json: %s\n%s\n", err ? err : "?", s);
        exit(2);
    }
    return j;
}

typedef struct {
    json_t *raw;
    ai_model_t m;
} tmodel_t;

static void model_init(tmodel_t *t, const char *json) {
    t->raw = J(json);
    memset(&t->m, 0, sizeof(t->m));
    t->m.raw = t->raw;
    t->m.id = json_get_str(t->raw, "id");
    t->m.api = json_get_str(t->raw, "api");
    t->m.provider = json_get_str(t->raw, "provider");
    t->m.base_url = json_get_str(t->raw, "baseUrl");
    t->m.reasoning = json_get_bool(t->raw, "reasoning", false);
    t->m.input_image = json_get_bool(t->raw, "image", false);
    t->m.max_tokens = json_get_int(t->raw, "maxTokens", 0);
    t->m.context_window = 200000;
    t->m.cost_input = 1.0;
    t->m.cost_output = 2.0;
    t->m.compat = json_get_obj(t->raw, "compat");
    t->m.thinking = json_get_obj(t->raw, "thinking");
    t->m.headers = json_get_obj(t->raw, "headers");
}

typedef struct {
    int counts[AI_EV_ERROR + 1];
    sb_t text, thinking, args;
} evlog_t;

static void on_ev(void *ud, const ai_event_t *ev) {
    evlog_t *l = ud;
    l->counts[ev->type]++;
    if (ev->type == AI_EV_TEXT_DELTA) sb_appendn(&l->text, ev->delta, ev->delta_len);
    if (ev->type == AI_EV_THINKING_DELTA) sb_appendn(&l->thinking, ev->delta, ev->delta_len);
    if (ev->type == AI_EV_TOOLCALL_DELTA && ev->delta) sb_appendn(&l->args, ev->delta, ev->delta_len);
    CHECK(ev->partial != NULL);
}

static void evlog_free(evlog_t *l) {
    sb_free(&l->text);
    sb_free(&l->thinking);
    sb_free(&l->args);
}

static json_t *block_of(const json_t *msg, const char *type, int nth) {
    json_t *b;
    json_arr_foreach(json_get(msg, "content"), i, b) {
        if (str_eq(json_get_str(b, "type"), type) && nth-- == 0) return b;
    }
    return NULL;
}

static int feed_sse(ai_sse_cb cb, void *st, const char *raw, size_t chunk) {
    sse_parser_t p;
    sse_init(&p, (sse_event_cb)cb, st);
    size_t n = strlen(raw);
    int rc = 0;
    for (size_t off = 0; off < n && !rc; off += chunk) rc = sse_feed(&p, raw + off, MIN(chunk, n - off));
    if (!rc) rc = sse_finish(&p);
    sse_free(&p);
    return rc;
}

static const char *CTX_MESSAGES =
    "["
    "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"look\"},{\"type\":\"image\",\"data\":\"QUJD\",\"mimeType\":\"image/png\"}],\"timestamp\":1},"
    "{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"test\",\"model\":\"m1\",\"stopReason\":\"toolUse\","
    " \"content\":[{\"type\":\"thinking\",\"thinking\":\"hmm\",\"thinkingSignature\":\"reasoning_content\"},"
    "  {\"type\":\"text\",\"text\":\"calling\"},"
    "  {\"type\":\"toolCall\",\"id\":\"call_abc-123_xyz\",\"name\":\"read\",\"arguments\":{\"path\":\"a.txt\"}}]},"
    "{\"role\":\"toolResult\",\"toolCallId\":\"call_abc-123_xyz\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"file body\"}],\"isError\":false},"
    "{\"role\":\"user\",\"content\":\"thanks\",\"timestamp\":2}"
    "]";

static const char *TOOLS =
    "[{\"name\":\"read\",\"description\":\"Read a file\",\"parameters\":{\"type\":\"object\",\"properties\":"
    "{\"path\":{\"type\":\"string\",\"description\":\"p\"},\"limit\":{\"type\":\"integer\",\"description\":\"max lines\"}},"
    "\"required\":[\"path\"]}}]";

/* ====================================================================== */

static void test_completions_request(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"reasoning\":true,\"image\":true,"
                   "\"maxTokens\":32000,\"thinking\":{\"efforts\":[\"minimal\",\"low\",\"medium\",\"high\"]},"
                   "\"compat\":{\"supportsDeveloperRole\":true,\"supportsStrictMode\":true,\"maxTokensField\":\"max_completion_tokens\","
                   "\"thinkingFormat\":\"openai\",\"reasoningDisableMode\":\"lowest-effort\",\"supportsUsageInStreaming\":true,"
                   "\"supportsStore\":true,\"replayReasoningContent\":true}}");
    json_t *msgs = J(CTX_MESSAGES), *sys = J("[\"You are helpful.\",\"  \"]"), *tools = J(TOOLS);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_HIGH;
    o.temperature = 0.5;
    json_t *tc = J("{\"type\":\"tool\",\"name\":\"read\"}");
    o.tool_choice = tc;
    json_t *p = oaic_build_request(&t.m, &ctx, &o);

    CHECK_STR(json_get_str(p, "model"), "m1");
    CHECK(json_get_bool(p, "stream", false));
    CHECK(json_get_bool(json_get(p, "stream_options"), "include_usage", false));
    CHECK(json_get(p, "store") && !json_get_bool(p, "store", true));
    CHECK_STR(json_get_str(p, "reasoning_effort"), "high");
    CHECK(json_get_int(p, "max_completion_tokens", 0) == 32000);
    CHECK(fabs(json_get_num(p, "temperature", 0) - 0.5) < 1e-9);
    CHECK_STR(json_get_str(json_get_obj(json_get_obj(p, "tool_choice"), "function"), "name"), "read");

    json_t *m = json_get(p, "messages");
    CHECK(json_len(m) == 5);
    CHECK_STR(json_get_str(json_at(m, 0), "role"), "developer");
    CHECK_STR(json_get_str(json_at(m, 0), "content"), "You are helpful.");
    json_t *u = json_at(m, 1);
    CHECK_STR(json_get_str(u, "role"), "user");
    CHECK_STR(json_get_str(json_at(json_get(u, "content"), 1), "type"), "image_url");
    CHECK_STR(json_get_str(json_get_obj(json_at(json_get(u, "content"), 1), "image_url"), "url"), "data:image/png;base64,QUJD");
    json_t *a = json_at(m, 2);
    CHECK_STR(json_get_str(a, "role"), "assistant");
    CHECK_STR(json_get_str(a, "content"), "calling");
    CHECK_STR(json_get_str(a, "reasoning_content"), "hmm");
    json_t *call = json_at(json_get(a, "tool_calls"), 0);
    CHECK_STR(json_get_str(call, "id"), "call_abc-123_xyz");
    CHECK_STR(json_get_str(json_get_obj(call, "function"), "arguments"), "{\"path\":\"a.txt\"}");
    json_t *tr = json_at(m, 3);
    CHECK_STR(json_get_str(tr, "role"), "tool");
    CHECK_STR(json_get_str(tr, "tool_call_id"), "call_abc-123_xyz");
    CHECK_STR(json_get_str(tr, "content"), "file body");
    CHECK(json_get(tr, "name") == NULL);
    CHECK_STR(json_get_str(json_at(m, 4), "content"), "thanks");

    json_t *fn = json_get_obj(json_at(json_get(p, "tools"), 0), "function");
    CHECK(json_get_bool(fn, "strict", false));
    json_t *params = json_get_obj(fn, "parameters");
    CHECK(json_get(params, "additionalProperties") && !json_get_bool(params, "additionalProperties", true));
    CHECK(json_len(json_get(params, "required")) == 2);
    json_t *limit = json_get_obj(json_get_obj(params, "properties"), "limit");
    CHECK(json_len(json_get(limit, "anyOf")) == 2);
    CHECK_STR(json_get_str(limit, "description"), "max lines");

    /* caller-disabled reasoning on lowest-effort mode -> lowest effort */
    o.reasoning = EFFORT_OFF;
    o.disable_reasoning = true;
    json_t *p2 = oaic_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(p2, "reasoning_effort"), "minimal");
    json_free(p2);

    json_free(p);
    json_free(tc);
    json_free(msgs);
    json_free(sys);
    json_free(tools);
    json_free(t.raw);
}

/* neutralizeDeepseekSpecialTokens: the defused wire copy (markup_defuse.c, omp 33862d0492) breaks `<｜…｜>` and `｜DSML｜`
 * with a zero-width space; ASCII spellings stay */
static void test_completions_deepseek_tokens(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"deepseek-v4.1\",\"api\":\"openai-completions\",\"provider\":\"deepseek\",\"reasoning\":false,"
                   "\"maxTokens\":8192,\"compat\":{\"neutralizeDeepseekSpecialTokens\":true}}");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"quote <\uff5cdeepseek_image\uff5c> and \uff5cDSML\uff5c and <|EOT|> and <\uff5c\uff5c>\"},"
                     "{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"deepseek\",\"model\":\"deepseek-v4.1\","
                     "\"stopReason\":\"toolUse\",\"content\":[{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"ls\","
                     "\"arguments\":{\"q\":\"<\uff5cend\u2581of\u2581sentence\uff5c>\"}}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"toolName\":\"ls\",\"content\":[{\"type\":\"text\",\"text\":\"<\uff5cUser\uff5c>\"}]}]");
    ai_context_t in = {.messages = msgs}, ctx;
    md_wire_t *w = md_wire_defuse(&t.m, &in, &ctx);
    CHECK(w && ctx.markup_defused);
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    json_t *m = json_get(p, "messages");
    CHECK_STR(json_get_str(json_at(m, 0), "content"),
              "quote <\xe2\x80\x8b\xef\xbd\x9c" "deepseek_image\xef\xbd\x9c> and \xef\xbd\x9c\xe2\x80\x8b" "DSML\xef\xbd\x9c and <|EOT|> and "
              "<\xef\xbd\x9c\xef\xbd\x9c>");
    const char *args = json_get_str(json_get_obj(json_at(json_get(json_at(m, 1), "tool_calls"), 0), "function"), "arguments");
    CHECK(args && strstr(args, "<\xe2\x80\x8b\xef\xbd\x9c" "end"));
    CHECK_STR(json_get_str(json_at(m, 2), "content"), "<\xe2\x80\x8b\xef\xbd\x9cUser\xef\xbd\x9c>");
    /* stored history is untouched; a call copying a defused token gets it back as written */
    CHECK(!strstr(json_get_str(json_at(msgs, 0), "content"), "\xe2\x80\x8b"));
    json_t *call = J("{\"type\":\"toolCall\",\"id\":\"c2\",\"name\":\"ls\",\"arguments\":{\"q\":\"<\u200b\uff5cUser\uff5c>\"}}");
    md_wire_restore_call(w, call);
    md_wire_restore_call(w, call);
    CHECK_STR(json_get_str(json_get(call, "arguments"), "q"), "<\xef\xbd\x9cUser\xef\xbd\x9c>");
    json_free(call);
    md_wire_free(w);
    json_free(p);
    json_free(msgs);
    json_free(t.raw);
}

/* tool-markup-defuse.ts (omp 33862d0492, 3f218ff424, 7ba1777765, ad7bc27711): openers the reply's scanners act on reach
 * the model with a zero-width space, which comes back out of what it copies */
#define ZW "\xe2\x80\x8b"
static void check_pass(const ai_model_t *m, bool edit, const char *layer, const char *in, const char *want) {
    char *got = md_defuse_text(m, edit, layer, in);
    if (!want) {
        CHECK(got == NULL);
    } else {
        CHECK_STR(got, want);
        char *back = got ? md_restore_text(m, edit, str_eq(layer, "editResults") ? "content" : layer, got) : NULL;
        if (!str_eq(layer, "editResults")) CHECK_STR(back, in);
        free(back);
    }
    free(got);
}

static void test_markup_defuse(void) {
    tmodel_t official, gateway, ds, enc;
    model_init(&official, "{\"id\":\"gpt-5\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"compat\":{\"officialEndpoint\":true}}");
    model_init(&gateway, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"x\",\"compat\":{\"streamMarkupHealingPattern\":\"thinking\"}}");
    model_init(&ds, "{\"id\":\"deepseek-v4\",\"api\":\"openai-completions\",\"provider\":\"x\",\"compat\":{\"streamMarkupHealingPattern\":\"dsml\"}}");
    model_init(&enc, "{\"id\":\"deepseek-v4\",\"api\":\"openai-completions\",\"provider\":\"deepseek\","
                     "\"compat\":{\"officialEndpoint\":true,\"neutralizeDeepseekSpecialTokens\":true}}");
    /* nothing the official endpoint writes is parsed: no layer, no space anywhere */
    check_pass(&official.m, false, "content", "<think>x</think> @@:open a", NULL);
    /* reasoning tags off the official endpoint; an existing space is kept and one more added */
    check_pass(&gateway.m, false, "content", "a <think>x</think> <thinking> ```thinking\ny <" ZW "think>",
               "a <" ZW "think>x<" ZW "/think> <" ZW "thinking> `" ZW "``thinking\ny <" ZW ZW "think>");
    check_pass(&gateway.m, false, "content", "@@:open a <tool_call>", NULL);
    /* an edit payload tool: its headers in messages, but not in the system prompt */
    check_pass(&official.m, true, "content", "@@:open a\nx @@:repn\n@@:opener", "@@" ZW ":open a\nx @@" ZW ":repn\n@@:opener");
    check_pass(&official.m, true, "instructions", "@@:open a", NULL);
    /* the edit tool's results keep column-zero headers (after backslashes) live: copy-ready retries */
    check_pass(&official.m, true, "editResults", "@@:open a\n\\\\@@:find\n  12 | @@:rep", "@@:open a\n\\\\@@:find\n  12 | @@" ZW ":rep");
    /* DeepSeek's call grammar: DSML at its bar, template tokens in every spelling, calls written as text cover edits */
    check_pass(&ds.m, false, "content", "<\xef\xbd\x9c" "DSML\xef\xbd\x9ctool_calls> <|DSML|invoke> <tool_calls_begin\xef\xbd\x9c> @@:find",
               "<\xef\xbd\x9c" ZW "DSML\xef\xbd\x9ctool_calls> <|" ZW "DSML|invoke> <" ZW "tool_calls_begin\xef\xbd\x9c> @@" ZW ":find");
    /* DeepSeek's moved spellings are restored, never written */
    char *r = md_restore_text(&ds.m, false, "content", "<" ZW "\xef\xbd\x9c" "DSML\xef\xbd\x9c <" ZW "\xef\xbd\x9cUser\xef\xbd\x9c>");
    CHECK_STR(r, "<\xef\xbd\x9c" "DSML\xef\xbd\x9c <\xef\xbd\x9cUser\xef\xbd\x9c>");
    free(r);
    /* an encoder host on its official endpoint: only the encoder's tokens, ASCII ones stay */
    check_pass(&enc.m, false, "content", "<\xef\xbd\x9c" "foo\xef\xbd\x9c> <|EOT|> <think>",
               "<" ZW "\xef\xbd\x9c" "foo\xef\xbd\x9c> <|EOT|> <think>");
    /* text written as tool calls: a call grammar, or no tool calling at all */
    CHECK(md_writes_tool_calls_as_text(&ds.m));
    CHECK(!md_writes_tool_calls_as_text(&gateway.m));
    json_set_bool(gateway.raw, "supportsTools", false);
    CHECK(md_writes_tool_calls_as_text(&gateway.m));

    /* the wire copy: stored history untouched, a refused call and its result shown as written, tools never defused */
    json_t *sys = J("[\"<think> is a tag\"]");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"ok\"},"
                     "{\"role\":\"assistant\",\"content\":[{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"bash\","
                     "\"arguments\":{\"__parseError\":\"bad\",\"__rawJson\":\"<think>\"}},"
                     "{\"type\":\"toolCall\",\"id\":\"c2\",\"name\":\"edit\",\"arguments\":{\"input\":\"@@:open a <think>\"}}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"toolName\":\"bash\",\"content\":[{\"type\":\"text\",\"text\":\"<think>\"}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"c2\",\"toolName\":\"edit\",\"content\":[{\"type\":\"text\",\"text\":\"@@:open a\\n> @@:find\"}]}]");
    ai_context_t in = {.system_prompt = sys, .messages = msgs, .edit_payload_tool = "edit"}, out;
    md_wire_t *w = md_wire_defuse(&gateway.m, &in, &out);
    CHECK(w && out.markup_defused && out.messages != msgs && json_at(out.messages, 0) == json_at(msgs, 0));
    CHECK_STR(json_sv(json_at(out.system_prompt, 0)), "<" ZW "think> is a tag");
    json_t *asst = json_at(out.messages, 1);
    CHECK(json_at(out.messages, 2) == json_at(msgs, 2));
    CHECK_STR(json_get_str(json_get(json_at(json_get(asst, "content"), 0), "arguments"), "__rawJson"), "<think>");
    CHECK_STR(json_get_str(json_get(json_at(json_get(asst, "content"), 1), "arguments"), "input"), "@@:open a <" ZW "think>");
    CHECK_STR(json_get_str(json_at(json_get(json_at(out.messages, 3), "content"), 0), "text"), "@@:open a\n> @@" ZW ":find");
    CHECK_STR(json_get_str(json_get(json_at(json_get(json_at(msgs, 1), "content"), 1), "arguments"), "input"), "@@:open a <think>");
    /* a copied header stays defused in the edit's own call, comes back for any other tool */
    json_t *edit = J("{\"type\":\"toolCall\",\"name\":\"edit\",\"arguments\":{\"input\":\"@@" ZW ":open b <" ZW "think>\"}}");
    json_t *bash = J("{\"type\":\"toolCall\",\"name\":\"bash\",\"arguments\":{\"cmd\":\"@@" ZW ":open b\"}}");
    md_wire_restore_call(w, edit);
    md_wire_restore_call(w, bash);
    CHECK_STR(json_get_str(json_get(edit, "arguments"), "input"), "@@" ZW ":open b <think>");
    CHECK_STR(json_get_str(json_get(bash, "arguments"), "cmd"), "@@:open b");
    json_free(edit);
    json_free(bash);
    md_wire_free(w);
    /* nothing to defuse: dispatched as it is (marked defused, so no inner layer defuses it again) */
    json_t *plain = J("[{\"role\":\"user\",\"content\":\"hello\"}]");
    ai_context_t pin = {.messages = plain}, pout;
    CHECK(md_wire_defuse(&gateway.m, &pin, &pout) == NULL && pout.messages == plain && pout.markup_defused);
    json_free(plain);
    /* the reply's visible text comes back too */
    json_t *reply = J("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"<" ZW "think> and @@" ZW ":find\"}]}");
    md_restore_reply_text(reply, &gateway.m, true);
    CHECK_STR(json_get_str(json_at(json_get(reply, "content"), 0), "text"), "<think> and @@:find");
    json_free(reply);
    /* omp e052424fe5: a signed Anthropic Messages turn goes back as the model wrote it; what it copied stays defused, what it
     * wrote itself is not touched. Offsets are omp's UTF-16 units. */
    tmodel_t proxy;
    model_init(&proxy, "{\"id\":\"claude-x\",\"api\":\"anthropic-messages\",\"provider\":\"proxy\",\"baseUrl\":\"https://p.example\",\"compat\":{}}");
    json_t *turn = J("{\"role\":\"assistant\",\"api\":\"anthropic-messages\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"t\","
                     "\"thinkingSignature\":\"sig\"},{\"type\":\"text\",\"text\":\"\xf0\x9f\x98\x80 <" ZW "think> or <think>\"}]}");
    md_restore_reply_text(turn, &proxy.m, false);
    json_t *tb = json_at(json_get(turn, "content"), 1);
    CHECK_STR(json_get_str(tb, "text"), "\xf0\x9f\x98\x80 <think> or <think>");
    char *rm = json_dump(json_get(tb, "restoredMarkup"), 0);
    CHECK_STR(rm, "{\"length\":21,\"offsets\":[4]}");
    free(rm);
    json_t *hist = json_arr();
    json_push(hist, turn);
    ai_context_t sin = {.messages = hist}, sout;
    md_wire_t *sw = md_wire_defuse(&proxy.m, &sin, &sout);
    CHECK(sw != NULL);
    CHECK_STR(json_get_str(json_at(json_get(json_at(sout.messages, 0), "content"), 1), "text"),
              "\xf0\x9f\x98\x80 <" ZW "think> or <think>");
    md_wire_free(sw);
    json_free(hist);
    json_free(proxy.raw);
    char *payload = md_restore_edit_payload("@@" ZW ":find <" ZW "think>", &gateway.m);
    CHECK_STR(payload, "@@" ZW ":find <think>");
    free(payload);
    json_free(sys);
    json_free(msgs);
    json_free(official.raw);
    json_free(gateway.raw);
    json_free(ds.raw);
    json_free(enc.raw);
}
#undef ZW

/* an unresolved blob:sha256 image (bare or data-URL-wrapped, no url) goes out as a text placeholder (omp 8222377c47,
 * fb80ddbb5c); a url wins over stale blob data */
static void test_completions_blob_images(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m-img\",\"api\":\"openai-completions\",\"provider\":\"test\",\"reasoning\":false,\"image\":true,"
                   "\"maxTokens\":8192,\"compat\":{}}");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"look\"},"
                     "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"blob:sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
                     "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"data:image/png;base64,blob:sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
                     "{\"type\":\"image\",\"mimeType\":\"image/png\",\"url\":\"https://x/a.png\",\"data\":\"blob:sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}]}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    json_t *c = json_get(json_at(json_get(p, "messages"), 0), "content");
    CHECK(json_len(c) == 4);
    CHECK_STR(json_get_str(json_at(c, 1), "text"), "[image omitted: unresolved blob reference]");
    CHECK_STR(json_get_str(json_at(c, 2), "text"), "[image omitted: unresolved blob reference]");
    CHECK_STR(json_get_str(json_get_obj(json_at(c, 3), "image_url"), "url"), "https://x/a.png");
    json_free(p);
    json_free(msgs);
    json_free(t.raw);
}

static void test_completions_mistral(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"devstral\",\"api\":\"openai-completions\",\"provider\":\"mistral\",\"reasoning\":false,"
                   "\"maxTokens\":8192,\"compat\":{\"requiresMistralToolIds\":true,\"requiresToolResultName\":true,"
                   "\"requiresAssistantAfterToolResult\":true,\"requiresThinkingAsText\":true,\"maxTokensField\":\"max_tokens\","
                   "\"supportsStrictMode\":false,\"supportsUsageInStreaming\":false}}");
    /* same-api history from the same model so thinking survives transform */
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"},"
                     "{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"mistral\",\"model\":\"devstral\",\"stopReason\":\"toolUse\","
                     " \"content\":[{\"type\":\"thinking\",\"thinking\":\"plan\"},{\"type\":\"toolCall\",\"id\":\"call_1|fc_x\",\"name\":\"ls\",\"arguments\":{}}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"call_1|fc_x\",\"toolName\":\"ls\",\"content\":[{\"type\":\"text\",\"text\":\"a\"}]},"
                     "{\"role\":\"user\",\"content\":\"next\"}]");
    json_t *tools = J(TOOLS);
    ai_context_t ctx = {.messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    CHECK(json_get(p, "stream_options") == NULL);
    CHECK(json_get_int(p, "max_tokens", 0) == 8192);
    CHECK(json_get(p, "max_completion_tokens") == NULL);
    CHECK(json_get(json_get_obj(json_at(json_get(p, "tools"), 0), "function"), "strict") == NULL);
    json_t *m = json_get(p, "messages");
    CHECK(json_len(m) == 5);
    json_t *a = json_at(m, 1);
    CHECK_STR(json_get_str(a, "content"), "<think>\nplan\n</think>");
    const char *id = json_get_str(json_at(json_get(a, "tool_calls"), 0), "id");
    CHECK(id && strlen(id) == 9);
    CHECK_STR(id, "call1fcxA");
    json_t *tr = json_at(m, 2);
    CHECK_STR(json_get_str(tr, "tool_call_id"), id);
    CHECK_STR(json_get_str(tr, "name"), "ls");
    CHECK_STR(json_get_str(json_at(m, 3), "role"), "assistant");
    CHECK_STR(json_get_str(json_at(m, 3), "content"), "I have processed the tool results.");
    CHECK_STR(json_get_str(json_at(m, 4), "role"), "user");
    json_free(p);
    json_free(msgs);
    json_free(tools);
    json_free(t.raw);

    /* Mistral Medium 3.5 reads thinking from content parts: a loop-guard cut and its continuation fold into one leading
     * ThinkChunk, one TextChunk per block, then the text parts (omp c1944ade19) */
    model_init(&t, "{\"id\":\"mistral-medium-3.5\",\"api\":\"openai-completions\",\"provider\":\"mistral\",\"reasoning\":true,"
                   "\"maxTokens\":8192,\"compat\":{\"mistralReasoningContentParts\":true}}");
    msgs = J("[{\"role\":\"user\",\"content\":\"hi\"},"
             "{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"mistral\",\"model\":\"mistral-medium-3.5\","
             " \"stopReason\":\"stop\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"first\"},{\"type\":\"text\",\"text\":\"A\"},"
             " {\"type\":\"thinking\",\"thinking\":\"second\"},{\"type\":\"text\",\"text\":\"B\"}]},"
             "{\"role\":\"user\",\"content\":\"next\"}]");
    ctx = (ai_context_t){.messages = msgs};
    p = oaic_build_request(&t.m, &ctx, &o);
    json_t *ac = json_get(json_at(json_get(p, "messages"), 1), "content");
    CHECK(json_len(ac) == 3);
    CHECK_STR(json_get_str(json_at(ac, 0), "type"), "thinking");
    CHECK_STR(json_get_str(json_at(json_get(json_at(ac, 0), "thinking"), 1), "text"), "second");
    CHECK_STR(json_get_str(json_at(ac, 1), "text"), "A");
    CHECK_STR(json_get_str(json_at(ac, 2), "text"), "B");
    json_free(p);
    json_free(msgs);
    json_free(t.raw);
}

static void test_completions_dialects(void) {
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_MEDIUM;

    tmodel_t orr;
    model_init(&orr, "{\"id\":\"anthropic/claude\",\"api\":\"openrouter\",\"provider\":\"openrouter\",\"reasoning\":true,\"maxTokens\":64000,"
                     "\"compat\":{\"thinkingFormat\":\"openrouter\",\"reasoningDisableMode\":\"openrouter-enabled-false\",\"isOpenRouterHost\":true,"
                     "\"cacheControlFormat\":\"anthropic\"}}");
    json_t *p = oaic_build_request(&orr.m, &ctx, &o);
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "effort"), "medium");
    CHECK(json_get(p, "reasoning_effort") == NULL);
    CHECK(json_get(p, "max_completion_tokens") == NULL); /* openrouter: catalog default omitted */
    json_t *um = json_at(json_get(p, "messages"), 0);
    CHECK_STR(json_get_str(json_get_obj(json_at(json_get(um, "content"), 0), "cache_control"), "type"), "ephemeral");
    json_free(p);
    o.reasoning = EFFORT_OFF;
    o.disable_reasoning = true;
    p = oaic_build_request(&orr.m, &ctx, &o);
    CHECK(json_get(json_get_obj(p, "reasoning"), "enabled") && !json_get_bool(json_get_obj(p, "reasoning"), "enabled", true));
    json_free(p);
    json_free(orr.raw);

    tmodel_t zai;
    model_init(&zai, "{\"id\":\"glm-5\",\"api\":\"openai-completions\",\"provider\":\"zai\",\"reasoning\":true,"
                     "\"compat\":{\"thinkingFormat\":\"zai\",\"reasoningDisableMode\":\"zai-thinking-disabled\",\"supportsReasoningEffort\":false}}");
    o.disable_reasoning = false;
    o.reasoning = EFFORT_HIGH;
    p = oaic_build_request(&zai.m, &ctx, &o);
    CHECK_STR(json_get_str(json_get_obj(p, "thinking"), "type"), "enabled");
    CHECK(json_get(p, "reasoning_effort") == NULL);
    CHECK(json_get(json_get_obj(p, "thinking"), "clear_thinking") == NULL);
    json_free(p);
    json_free(zai.raw);
    /* omp 43b1ab8bc3: zaiPreservedThinking keeps GLM 4.7+ reasoning in context on Z.ai hosts */
    model_init(&zai, "{\"id\":\"glm-5\",\"api\":\"openai-completions\",\"provider\":\"zai\",\"reasoning\":true,"
                     "\"compat\":{\"thinkingFormat\":\"zai\",\"reasoningDisableMode\":\"zai-thinking-disabled\",\"supportsReasoningEffort\":false,"
                     "\"zaiPreservedThinking\":true}}");
    o.reasoning = EFFORT_HIGH;
    p = oaic_build_request(&zai.m, &ctx, &o);
    CHECK(json_is_bool(json_get(json_get_obj(p, "thinking"), "clear_thinking")) &&
          !json_get_bool(json_get_obj(p, "thinking"), "clear_thinking", true));
    json_free(p);
    o.reasoning = EFFORT_OFF; /* not requested -> implicit disable */
    p = oaic_build_request(&zai.m, &ctx, &o);
    CHECK_STR(json_get_str(json_get_obj(p, "thinking"), "type"), "disabled");
    json_free(p);
    json_free(zai.raw);

    tmodel_t qwen;
    model_init(&qwen, "{\"id\":\"qwen3\",\"api\":\"openai-completions\",\"provider\":\"dashscope\",\"reasoning\":true,"
                      "\"compat\":{\"thinkingFormat\":\"qwen\",\"supportsMultipleSystemMessages\":false}}");
    o.reasoning = EFFORT_LOW;
    json_t *sys = J("[\"a\",\"b\"]");
    ctx.system_prompt = sys;
    p = oaic_build_request(&qwen.m, &ctx, &o);
    CHECK(json_get_bool(p, "enable_thinking", false));
    CHECK_STR(json_get_str(json_at(json_get(p, "messages"), 0), "content"), "a\n\nb");
    CHECK_STR(json_get_str(json_at(json_get(p, "messages"), 0), "role"), "system");
    json_free(p);
    json_free(sys);
    json_free(qwen.raw);
    json_free(msgs);
}

/* reasoning_details (omp 5759bdacc9, 4a064201a9, 67ccb2ca07, 25c2fb8211, e1cffa057e): Bifrost streams Gemini thinking
 * only as reasoning.text entries; a plain field arriving after them is a mirror; the entries replay verbatim */
/* omp c901ebe54f / 482af2ba1a: GitHub Copilot's `reasoning_opaque` (reasoning-opaque-replay) is kept with the turn and
 * replayed with the `reasoning_text` summary to the model that issued it; not when its call ids were rewritten */
/* omp 095302eeaa / 1b89fe0b08: SubQ's encrypted `rt1.` reasoning traces are held, stored as redacted thinking and replayed
 * on the reasoning field; plain reasoning that stops matching flushes as thinking; other models stream them as text */
/* omp fe49f72a2f / 66a3f86a38 / 2995eb3ae7: LiteLLM's Chat Completions `usage.cost` (streaming too) replaces the
 * token-price estimate, split across the components by share; a missing or invalid cost keeps the estimate */
static void test_litellm_reported_cost(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"claude-opus-5-5\",\"api\":\"openai-completions\",\"provider\":\"litellm\","
                   "\"cost\":{\"input\":3,\"output\":15,\"cacheRead\":0,\"cacheWrite\":0},\"compat\":{}}");
    CHECK(ai_reports_completions_cost(&t.m));
    static const char *const frames[] = {
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":1000,\"cost\":1.7e308}}\n\ndata: [DONE]\n\n",
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1000000,\"completion_tokens\":1000000,\"cost\":-1}}\n\ndata: [DONE]\n\n"};
    for (int i = 0; i < 2; i++) {
        oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
        int rc = feed_sse(oaic_stream_on_sse, st, frames[i], 4096);
        json_t *msg = oaic_stream_finish(st, rc, NULL);
        const json_t *c = json_get_obj(json_get_obj(msg, "usage"), "cost");
        double in = json_get_num(c, "input", 0), out = json_get_num(c, "output", 0);
        if (i == 0) /* a share of the charge, never charge * scale: no overflow */
            CHECK(json_get_num(c, "total", 0) == 1.7e308 && isfinite(in) && in > 0 && isfinite(out) && out > in);
        else
            CHECK(json_get_num(c, "total", 0) == in + out && in > 0);
        json_free(msg);
    }
    json_free(t.raw);
}

/* createInBandProviderError (omp 01b9519460, b69ca0449b, fad7254dac): a throttle or overload inside the 200 stream keeps
 * omp's wording: a reported 429/5xx leads, a code the text lacks follows in parentheses, and the turn is transient */
static void test_in_band_errors(void) {
    static const struct {
        const char *frame, *want;
        int status;
    } cases[] = {
        {"{\"error\":{\"message\":\"Overloaded: provider returned error\",\"type\":\"server_error\"}}",
         "Overloaded: provider returned error (server_error)", 0},
        {"{\"error\":{\"message\":\"busy\",\"code\":429}}", "429 busy", 429},
        {"{\"error\":{\"message\":\"slow down\",\"type\":\"rate_limit_error\"}}", "429 slow down (rate_limit_error)", 429},
        {"{\"code\":429}", "429 Provider returned an in-band provider error", 429},
        {"{\"error\":{\"error\":{\"message\":\"503 Service Unavailable\",\"status\":503}}}", "503 Service Unavailable", 503},
        {"{\"error\":{\"message\":\"Rate limit hit\",\"code\":\"insufficient_quota\"}}", NULL, 0},
        {"{\"error\":{\"message\":\"bad schema\",\"type\":\"invalid_request_error\"}}", NULL, 0},
        {"{\"id\":\"c\",\"choices\":[]}", NULL, 0},
    };
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        json_t *f = J(cases[i].frame);
        int st = -1;
        char *m = ai_in_band_error(f, &st);
        CHECK(cases[i].want ? m && !strcmp(m, cases[i].want) : m == NULL);
        CHECK(st == cases[i].status);
        free(m);
        json_free(f);
    }
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"custom\",\"compat\":{}}");
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st,
                      "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"part\"}}]}\n\n"
                      "data: {\"error\":{\"message\":\"Overloaded: provider returned error\",\"type\":\"server_error\"}}\n\n",
                      4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "errorMessage"), "Overloaded: provider returned error (server_error)");
    CHECK(json_get_int(msg, "errorId", 0) == (0x1000 | 0x20000) && !json_get(msg, "errorStatus"));
    json_free(msg);
    json_free(t.raw);
}

static void test_encrypted_reasoning_trace(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"subq-savant-1.4\",\"api\":\"openai-completions\",\"provider\":\"subq\",\"reasoning\":true,"
                   "\"compat\":{\"reasoningContentField\":\"reasoning\",\"encryptedReasoningTrace\":true}}");
    const char *sse =
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"rt1.\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"2.QUJD\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"RA==\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    json_t *c = json_get(msg, "content");
    CHECK(json_len(c) == 2);
    CHECK_STR(json_get_str(json_at(c, 0), "type"), "redactedThinking");
    CHECK_STR(json_get_str(json_at(c, 0), "data"), "rt1.2.QUJDRA==");
    CHECK_STR(json_get_str(json_at(c, 1), "text"), "hi");
    json_t *msgs = json_arr();
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"hi\"}"));
    json_push(msgs, msg);
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"again\"}"));
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(json_at(json_get(p, "messages"), 1), "reasoning"), "rt1.2.QUJDRA==");
    json_free(p);
    json_free(msgs);
    /* reasoning that stops looking like a trace flushes whole as thinking */
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"rt\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"hm, plan\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "rthm, plan");
    json_free(msg);
    /* a run is classified whole (omp b74e6928ac, ed5dcc48e8): once plain, trace-shaped prose later in it stays visible,
     * and a trace followed by prose in the same run is prose */
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"Plan: \"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"rt1.2.QUJD\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "Plan: rt1.2.QUJD");
    json_free(msg);
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"rt1.2.QUJD\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\" then\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "rt1.2.QUJD then");
    json_free(msg);
    /* replay: only a turn's first trace, and it wins the reasoning field over plain reasoning (omp 8d8f95e6c1) */
    msgs = json_arr();
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"hi\"}"));
    json_push(msgs, J("{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"subq\",\"model\":\"subq-savant-1.4\","
                      "\"stopReason\":\"stop\",\"content\":[{\"type\":\"redactedThinking\",\"data\":\"rt1.2.QUFB\"},"
                      "{\"type\":\"thinking\",\"thinking\":\"plain\",\"thinkingSignature\":\"reasoning\"},"
                      "{\"type\":\"redactedThinking\",\"data\":\"rt1.3.QkJC\"},{\"type\":\"text\",\"text\":\"ok\"}]}"));
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"again\"}"));
    ctx = (ai_context_t){.messages = msgs};
    json_set_bool(t.m.compat, "replayReasoningContent", true);
    p = oaic_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(json_at(json_get(p, "messages"), 1), "reasoning"), "rt1.2.QUFB");
    json_free(p);
    json_free(msgs);
    json_del(t.m.compat, "replayReasoningContent");
    /* a trace held when the stream drops is content: the turn is incomplete */
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st, "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"rt1.2.QU\"}}]}\n\n", 4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "errorMessage"), "OpenAI completions stream closed before a finish_reason was received");
    json_free(msg);
    json_del(t.m.compat, "encryptedReasoningTrace");
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "rt1.2.QUJDRA==");
    json_free(msg);
    json_free(t.raw);
}

static void test_reasoning_opaque(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gemini-3.5-pro\",\"api\":\"openai-completions\",\"provider\":\"github-copilot\",\"reasoning\":true,"
                   "\"compat\":{\"reasoningOpaqueReplay\":true}}");
    const char *sse =
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"Plan.\",\"reasoning_text\":\"Plan.\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_opaque\":\"OPQ1\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"read\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_opaque\":\"OPQ2\"},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_opaque\":\"\"}}]}\n\n"
        "data: [DONE]\n\n";
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    json_t *th = block_of(msg, "thinking", 0);
    CHECK_STR(json_get_str(th, "thinking"), "Plan.");
    CHECK_STR(json_get_str(th, "thinkingSignature"), "{\"reasoningOpaque\":\"OPQ2\",\"field\":\"reasoning_text\"}");
    json_t *msgs = json_arr();
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"hi\"}"));
    json_push(msgs, msg);
    json_push(msgs, J("{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"isError\":false}"));
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    json_t *am = json_at(json_get(p, "messages"), 1);
    CHECK_STR(json_get_str(am, "reasoning_opaque"), "OPQ2");
    CHECK_STR(json_get_str(am, "reasoning_text"), "Plan.");
    json_free(p);
    /* another model never receives the state */
    json_set_str(msg, "model", "gpt-5.2");
    p = oaic_build_request(&t.m, &ctx, &o);
    CHECK(!json_get(json_at(json_get(p, "messages"), 1), "reasoning_opaque"));
    json_free(p);
    json_free(msgs);
    /* an errored turn persists no opaque state */
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\",\"reasoning_opaque\":\"OPQ\"}}]}\n\n"
                  "data: {\"error\":{\"message\":\"boom\",\"code\":500}}\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK(!block_of(msg, "thinking", 0));
    CHECK_STR(json_get_str(msg, "errorMessage"), "500 boom");
    json_free(msg);
    /* omp e22e9b5d74: an in-band `server_error` frame carries the 500 a host would answer, so it classifies transient;
     * a code that is no status and an unmapped type leave the message bare */
    static const char *const inband[][2] = {
        {"{\"error\":{\"message\":\"stream_interrupted: malformed answer\",\"type\":\"server_error\",\"code\":\"stream_interrupted\"}}",
         "500 stream_interrupted: malformed answer"},
        {"{\"error\":{\"message\":\"slow\",\"code\":\" 429 \"}}", "429 slow"},
        {"{\"error\":{\"message\":\"odd\",\"type\":\"invalid_request_error\",\"code\":\"bad_thing\"}}", "odd"},
        {"{\"error\":{\"type\":\"server_error\"}}", "500 Provider returned an in-band OpenAI completions stream error"}};
    for (size_t i = 0; i < ARRAY_LEN(inband); i++) {
        char *frame = xasprintf("data: %s\n\n", inband[i][0]);
        st = oaic_stream_new(&t.m, NULL, NULL);
        rc = feed_sse(oaic_stream_on_sse, st, frame, 4096);
        msg = oaic_stream_finish(st, rc, NULL);
        CHECK_STR(json_get_str(msg, "errorMessage"), inband[i][1]);
        if (i == 0) CHECK(ai_provider_retryable_error(json_get_str(msg, "errorMessage"), 0));
        json_free(msg);
        free(frame);
    }
    json_free(t.raw);
}

/* omp c2a5976c46: the Copilot AI-credit frame on Chat Completions, read once the reply finished (Gemini's all-zero
 * placeholder on earlier chunks is not), from the finishing or a trailing usage-only chunk; a reports-aiu reply without
 * one is unknown spend, and a late error chunk while only the frame is outstanding does not fail the reply */
static void test_copilot_aiu_chat(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gemini-3.1-pro-preview\",\"api\":\"openai-completions\",\"provider\":\"github-copilot\",\"compat\":{}}");
    const bool reports = ai_reports_aiu(&t.m);
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st,
                      "data: {\"id\":\"c\",\"copilot_usage\":{\"total_nano_aiu\":0},\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}]}\n\n"
                      "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                      "data: {\"id\":\"c\",\"choices\":[],\"usage\":{\"prompt_tokens\":5,\"completion_tokens\":1},"
                      "\"copilot_usage\":{\"total_nano_aiu\":1500}}\n\n"
                      "data: [DONE]\n\n",
                      4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    CHECK(json_get_num(json_get_obj(json_get_obj(msg, "usage"), "aiu"), "nano", -1) == 1500);
    CHECK_STR(json_get_str(msg, "stopReason"), "stop");
    json_free(msg);
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"copilot_usage\":{\"total_nano_aiu\":0},\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}]}\n\n"
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":5,\"completion_tokens\":1}}\n\n"
                  "data: {\"error\":{\"message\":\"late\",\"code\":500}}\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK(!json_get(json_get_obj(msg, "usage"), "aiu"));
    if (reports) {
        CHECK_STR(json_get_str(msg, "stopReason"), "stop");
        CHECK(json_get_bool(json_get_obj(msg, "usage"), "aiuMissing", false));
    }
    json_free(msg);
    json_free(t.raw);
    CHECK(reports);
}

static void test_reasoning_details(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gemini-3.5-flash\",\"api\":\"openai-completions\",\"provider\":\"bifrost\",\"reasoning\":true,\"compat\":{}}");
    const char *sse =
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"index\":0,\"text\":\"Think \"}]}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"mirror\",\"reasoning_details\":[{\"type\":\"reasoning.text\",\"index\":0,\"text\":\"hard.\",\"signature\":\"SIG\"}]}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"read\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"id\":\"call_1\",\"signature\":\"BLOB\"}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    json_t *th = block_of(msg, "thinking", 0);
    CHECK_STR(json_get_str(th, "thinking"), "Think hard.");
    json_t *env = json_parse_str(json_get_str(th, "thinkingSignature"));
    char *d = json_dump(json_get(env, "reasoningDetails"), 0);
    CHECK_STR(d, "[{\"type\":\"reasoning.text\",\"index\":0,\"text\":\"Think hard.\",\"signature\":\"SIG\"},"
                 "{\"type\":\"reasoning.encrypted\",\"id\":\"call_1\",\"signature\":\"BLOB\"}]");
    free(d);
    CHECK_STR(json_get_str(env, "field"), "reasoning");
    json_free(env);
    CHECK(json_get_str(block_of(msg, "toolCall", 0), "thoughtSignature") != NULL); /* the encrypted entry stays on its call */
    /* replay: the entries go back verbatim on the same model's turn */
    json_set_str(msg, "provider", "bifrost");
    json_t *msgs = json_arr();
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"hi\"}"));
    json_push(msgs, msg);
    json_push(msgs, J("{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"isError\":false}"));
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    json_t *am = json_at(json_get(p, "messages"), 1);
    d = json_dump(json_get(am, "reasoning_details"), 0);
    /* the model's own unsigned thinking text would be dropped where its thinking is not sent; signed text stays */
    CHECK_STR(d, "[{\"type\":\"reasoning.text\",\"index\":0,\"text\":\"Think hard.\",\"signature\":\"SIG\"},"
                 "{\"type\":\"reasoning.encrypted\",\"id\":\"call_1\",\"signature\":\"BLOB\"}]");
    free(d);
    json_free(p);
    json_free(msgs);
    /* an encrypted-only turn stays empty, so the empty-stop retry still runs */
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st,
                  "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"data\":\"X\"}]},"
                  "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n",
                  4096);
    msg = oaic_stream_finish(st, rc, NULL);
    CHECK(json_len(json_get(msg, "content")) == 0);
    json_free(msg);
    json_free(t.raw);
}

/* one streamed tool-call turn whose first delta is `delta_json`, replayed in the next request: the assistant message */
static json_t *gemini_sig_replay(tmodel_t *t, const char *delta_json, json_t **streamed) {
    char *sse = xasprintf("data: {\"id\":\"chatcmpl-gemini\",\"choices\":[{\"index\":0,\"delta\":%s}]}\n\n"
                          "data: {\"id\":\"chatcmpl-gemini\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
                          "data: [DONE]\n\n",
                          delta_json);
    oaic_stream_t *st = oaic_stream_new(&t->m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    free(sse);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    *streamed = json_clone(msg);
    json_t *msgs = json_arr();
    json_push(msgs, J("{\"role\":\"user\",\"content\":\"Read README.md\",\"timestamp\":1}"));
    /* the restored history: the turn round-trips through JSON like a session file */
    char *d = json_dump(msg, 0);
    json_free(msg);
    json_push(msgs, J(d));
    free(d);
    json_push(msgs, J("{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\","
                      "\"text\":\"README contents\"}],\"isError\":false,\"timestamp\":2}"));
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t->m, &ctx, &o);
    json_t *am = NULL, *x;
    json_arr_foreach(json_get(p, "messages"), i, x) if (!am && str_eq(json_get_str(x, "role"), "assistant")) am = x;
    json_t *out = json_clone(am);
    json_free(p);
    json_free(msgs);
    return out;
}

/* omp 7e3718f535 (openai-completions-thought-signature.test.ts): Gemini signatures on the OpenAI-compatible wire round-trip
 * from each place they arrive (extra_content google/vertex, function.thought_signature, a message-level field), and all
 * three together on one call */
static void test_gemini_thought_signatures(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gemini-3.7-flash\",\"api\":\"openai-completions\",\"provider\":\"gemini\","
                   "\"baseUrl\":\"https://generativelanguage.googleapis.com/v1beta/openai\",\"reasoning\":true,\"compat\":{}}");
    static const char CALL[] = "\"index\":0,\"id\":\"call_1\",\"type\":\"function\"";
    json_t *st, *am;
    char *delta;
    for (int ns = 0; ns < 2; ns++) {
        const char *n = ns ? "vertex" : "google";
        delta = xasprintf("{\"role\":\"assistant\",\"tool_calls\":[{%s,\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":"
                          "\\\"README.md\\\"}\"},\"extra_content\":{\"%s\":{\"thought_signature\":\"opaque-signature\"}}}]}",
                          CALL, n);
        am = gemini_sig_replay(&t, delta, &st);
        char *want = xasprintf("{\"%s\":{\"thought_signature\":\"opaque-signature\"}}", n);
        char *got = json_dump(json_get(json_at(json_get(am, "tool_calls"), 0), "extra_content"), 0);
        CHECK_STR(got, want);
        free(got);
        free(want);
        json_free(am);
        json_free(st);
        free(delta);
    }
    delta = xasprintf("{\"role\":\"assistant\",\"tool_calls\":[{%s,\"function\":{\"name\":\"read\",\"arguments\":\"{}\","
                      "\"thought_signature\":\"opaque-signature\"}}]}",
                      CALL);
    am = gemini_sig_replay(&t, delta, &st);
    CHECK_STR(json_get_str(block_of(st, "toolCall", 0), "thoughtSignature"), "{\"function\":\"opaque-signature\"}");
    json_t *tc = json_at(json_get(am, "tool_calls"), 0);
    char *fn = json_dump(json_get(tc, "function"), 0);
    CHECK_STR(fn, "{\"name\":\"read\",\"arguments\":\"{}\",\"thought_signature\":\"opaque-signature\"}");
    free(fn);
    CHECK(!json_get(tc, "extra_content") && !json_get(am, "reasoning_details"));
    json_free(am);
    json_free(st);
    free(delta);
    static const char *const fields[] = {"thinking_signature", "thought_signature", "reasoning_signature"};
    for (size_t f = 0; f < ARRAY_LEN(fields); f++) {
        delta = xasprintf("{\"role\":\"assistant\",\"%s\":\"opaque-signature\",\"tool_calls\":[{%s,\"function\":{\"name\":\"read\","
                          "\"arguments\":\"{}\"}}]}",
                          fields[f], CALL);
        am = gemini_sig_replay(&t, delta, &st);
        CHECK_STR(json_get_str(am, fields[f]), "opaque-signature");
        for (size_t g = 0; g < ARRAY_LEN(fields); g++)
            if (g != f) CHECK(!json_get(am, fields[g]));
        json_free(am);
        json_free(st);
        free(delta);
    }
    /* all three on one call: each kept beside the others */
    am = gemini_sig_replay(&t,
                           "{\"role\":\"assistant\",\"thinking_signature\":\"message-sig\",\"tool_calls\":[{\"index\":0,\"id\":\"call_1\","
                           "\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{}\",\"thought_signature\":\"function-sig\"},"
                           "\"extra_content\":{\"google\":{\"thought_signature\":\"per-call-sig\"}}}]}",
                           &st);
    CHECK_STR(json_get_str(block_of(st, "toolCall", 0), "thoughtSignature"),
              "{\"perCall\":{\"google\":{\"thought_signature\":\"per-call-sig\"}},\"function\":\"function-sig\","
              "\"message\":{\"thinking_signature\":\"message-sig\"}}");
    CHECK_STR(json_get_str(am, "thinking_signature"), "message-sig");
    tc = json_at(json_get(am, "tool_calls"), 0);
    CHECK_STR(json_get_str(json_get(tc, "function"), "thought_signature"), "function-sig");
    CHECK_STR(json_get_str(json_get(json_get(tc, "extra_content"), "google"), "thought_signature"), "per-call-sig");
    json_free(am);
    json_free(st);
    /* a message-level signature that streams before the call waits for it; a legacy raw extra_content still replays */
    oaic_stream_t *s = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, s,
                      "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_signature\":\"early\"}}]}\n\n"
                      "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":"
                      "{\"name\":\"read\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n",
                      4096);
    json_t *msg = oaic_stream_finish(s, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "toolCall", 0), "thoughtSignature"), "{\"message\":{\"reasoning_signature\":\"early\"}}");
    json_free(msg);
    json_free(t.raw);
}

static void test_completions_stream(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"reasoning\":true,\"compat\":{}}");
    const char *sse =
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"Let me \"}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"think.\"}}]}\n\n"
        ": keepalive\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello \"}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"world\"}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_A\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"x.c\\\"}\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"call_B\",\"function\":{\"name\":\"ls\",\"arguments\":\"{\\\"dir\\\"\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"function\":{\"arguments\":\":\\\"src\\\"}\"}}]}}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,"
        "\"prompt_tokens_details\":{\"cached_tokens\":40},\"completion_tokens_details\":{\"reasoning_tokens\":7}}}\n\n"
        "data: [DONE]\n\n";
    size_t chunks[] = {1, 7, 4096};
    for (int ci = 0; ci < 3; ci++) {
        evlog_t l = {0};
        oaic_stream_t *st = oaic_stream_new(&t.m, on_ev, &l);
        int rc = feed_sse(oaic_stream_on_sse, st, sse, chunks[ci]);
        CHECK(rc == OAI_STREAM_STOP);
        json_t *msg = oaic_stream_finish(st, rc, NULL);
        CHECK_STR(json_get_str(msg, "stopReason"), "toolUse");
        CHECK_STR(json_get_str(msg, "responseId"), "chatcmpl-1");
        json_t *th = block_of(msg, "thinking", 0);
        CHECK_STR(json_get_str(th, "thinking"), "Let me think.");
        CHECK_STR(json_get_str(th, "thinkingSignature"), "reasoning_content");
        CHECK_STR(json_get_str(block_of(msg, "text", 0), "text"), "Hello world");
        json_t *a = block_of(msg, "toolCall", 0), *b = block_of(msg, "toolCall", 1);
        CHECK_STR(json_get_str(a, "id"), "call_A");
        CHECK_STR(json_get_str(a, "name"), "read");
        CHECK_STR(json_get_str(json_get(a, "arguments"), "path"), "x.c");
        CHECK_STR(json_get_str(b, "id"), "call_B");
        CHECK_STR(json_get_str(json_get(b, "arguments"), "dir"), "src");
        json_t *u = json_get(msg, "usage");
        CHECK(json_get_int(u, "input", -1) == 60);
        CHECK(json_get_int(u, "cacheRead", -1) == 40);
        CHECK(json_get_int(u, "output", -1) == 20);
        CHECK(json_get_int(u, "reasoningTokens", -1) == 7);
        CHECK(json_get_int(u, "totalTokens", -1) == 120);
        CHECK(fabs(json_get_num(json_get(u, "cost"), "input", 0) - 60e-6) < 1e-12);
        CHECK(l.counts[AI_EV_START] == 1 && l.counts[AI_EV_DONE] == 1 && l.counts[AI_EV_ERROR] == 0);
        CHECK(l.counts[AI_EV_TOOLCALL_START] == 2 && l.counts[AI_EV_TOOLCALL_END] == 2);
        CHECK(l.counts[AI_EV_TEXT_END] == 1 && l.counts[AI_EV_THINKING_END] == 1);
        CHECK_STR(sb_cstr(&l.text), "Hello world");
        json_free(msg);
        evlog_free(&l);
    }
    json_free(t.raw);
}

/* omp c41cbf78df / c421ddc031 / ce66d11365: Responses cache writes come from input_tokens_details.cache_write_tokens,
 * else the numeric TTL buckets of cache_write_tokens_details (nested or top-level) */
static int64_t responses_cache_write(const char *usage) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-5.2\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"compat\":{}}");
    oair_stream_t *st = oair_stream_new(&t.m, NULL, NULL);
    char *sse = xasprintf("data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\",\"usage\":%s}}\n\n", usage);
    int rc = feed_sse(oair_stream_on_sse, st, sse, 4096);
    json_t *msg = oair_stream_finish(st, rc, NULL);
    int64_t w = json_get_int(json_get(msg, "usage"), "cacheWrite", -1);
    json_free(msg);
    free(sse);
    json_free(t.raw);
    return w;
}

/* omp d38b8d5e20: Codex cuts off a tool call whose streamed input makes no progress: one block of lines repeated back
 * to back (a 256-row table of identical rows stays clear), or a run of whitespace-only argument deltas */
static void test_codex_degenerate_tool_input(void) {
    tool_loop_t d;
    tool_loop_hit_t hit = {0};
    tool_loop_init(&d, "\n");
    bool looped = false;
    for (int i = 0; i < 256 && !looped; i++) looped = tool_loop_push(&d, "same row\n", 9, &hit);
    CHECK(!looped);
    tool_loop_free(&d);
    tool_loop_init(&d, "\\n");
    for (int i = 0; i < 500 && !looped; i++) looped = tool_loop_push(&d, "*** End Patch\\n@@:end \\n .\\n", strlen("*** End Patch\\n@@:end \\n .\\n"), &hit);
    CHECK(looped && hit.period == 3 && hit.lines >= 1024 && hit.repeats == hit.lines / 3);
    tool_loop_free(&d);
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-5.6-luna\",\"api\":\"openai-codex-responses\",\"provider\":\"openai-codex\",\"compat\":{}}");
    oair_stream_t *st = oair_stream_new(&t.m, NULL, NULL);
    sb_t sse = SB_INIT;
    sb_append(&sse, "data: {\"type\":\"response.created\",\"response\":{\"id\":\"r1\"}}\n\n"
                    "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"function_call\","
                    "\"id\":\"fc_1\",\"call_id\":\"call_1\",\"name\":\"read\",\"arguments\":\"\"}}\n\n");
    for (int i = 0; i < 300; i++)
        sb_appendf(&sse, "data: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\",\"output_index\":0,"
                         "\"sequence_number\":%d,\"delta\":\" \"}\n\n", i + 2);
    int rc = feed_sse(oair_stream_on_sse, st, sb_cstr(&sse), 4096);
    json_t *msg = oair_stream_finish(st, rc, NULL);
    CHECK(str_eq(json_get_str(msg, "stopReason"), "error"));
    CHECK(str_eq(json_get_str(msg, "errorMessage"), "Interrupted OpenAI Codex response after 256 consecutive whitespace-only "
                                                    "tool-call argument delta events (256 chars, sequence 2..257) for item fc_1."));
    CHECK(json_len(json_get(msg, "content")) == 0);
    json_free(msg);
    sb_free(&sse);
    /* omp 06f95fa07c: a streamed usage_limit_reached keeps its future reset deadline; a past one adds nothing */
    long long future = now_ms() / 1000 + 3600;
    char *ev = xasprintf("event: error\ndata: {\"type\":\"error\",\"status\":429,\"error\":{\"type\":\"usage_limit_reached\","
                         "\"message\":\"The usage limit has been reached\",\"resets_at\":%lld}}\n\n", future);
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, ev, 4096);
    msg = oair_stream_finish(st, rc, NULL);
    char *iso = iso8601_from_ms(future * 1000), *want = xasprintf("Error Code unknown: The usage limit has been reached retry-after=%s", iso);
    CHECK_STR(json_get_str(msg, "errorMessage"), want);
    CHECK(ai_extract_retry_hint(NULL, want) > 3500 * 1000LL);
    json_free(msg);
    free(ev);
    free(iso);
    free(want);
    ev = xasprintf("event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"usage_limit_reached\",\"message\":\"m\","
                   "\"resets_at\":%lld}}\n\n", future - 7200);
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, ev, 4096);
    msg = oair_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "errorMessage"), "Error Code unknown: m");
    CHECK(json_get_int(msg, "errorId", 0) == 0);
    json_free(msg);
    free(ev);
    /* omp 21e3e5a033: a gateway's in-band upstream_stream_truncated is a retryable Codex failure code */
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, "event: error\ndata: {\"type\":\"error\",\"error\":{\"code\":\"upstream_stream_truncated\","
                                          "\"message\":\"upstream ended early\"}}\n\n", 4096);
    msg = oair_stream_finish(st, rc, NULL);
    CHECK(json_get_int(msg, "errorId", 0) == (AIE_CLASS | AIE_TRANSIENT));
    json_free(msg);
    json_free(t.raw);
}

static void test_responses_cache_write_ttl(void) {
    CHECK(responses_cache_write("{\"input_tokens\":5000,\"output_tokens\":10,\"input_tokens_details\":{\"cached_tokens\":0},"
                                "\"cache_write_tokens_details\":{\"ttl_30m_tokens\":1000,\"ttl_12h_tokens\":200}}") == 1200);
    CHECK(responses_cache_write("{\"input_tokens\":5000,\"output_tokens\":10,\"input_tokens_details\":{\"cached_tokens\":0,"
                                "\"cache_write_tokens_details\":{\"ttl_30m_tokens\":700}}}") == 700);
    CHECK(responses_cache_write("{\"input_tokens\":5000,\"output_tokens\":10,\"input_tokens_details\":{\"cached_tokens\":0,"
                                "\"cache_write_tokens\":300},\"cache_write_tokens_details\":{\"ttl_30m_tokens\":1000}}") == 300);
    CHECK(responses_cache_write("{\"input_tokens\":5000,\"output_tokens\":10,\"input_tokens_details\":{\"cached_tokens\":0},"
                                "\"cache_write_tokens_details\":{\"ttl_30m_tokens\":\"1000\",\"ttl_12h_tokens\":50}}") == 50);
}

static void test_completions_stream_errors(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"compat\":{}}");
    struct {
        const char *sse;
        const char *stop;
        const char *err_sub;
    } cases[] = {
        {"data: {\"choices\":[{\"delta\":{\"content\":\"x\"},\"finish_reason\":\"content_filter\"}]}\n\ndata: [DONE]\n\n", "error",
         "content_filter"},
        {"data: {\"choices\":[{\"delta\":{\"content\":\"x\"}}]}\n\ndata: {\"error\":{\"message\":\"overloaded\",\"code\":503}}\n\n",
         "error", "503 overloaded"},
        {"data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n", "error", "before a finish_reason"},
        {"data: {\"choices\":[{\"delta\":{\"content\":\"long\"},\"finish_reason\":\"LENGTH\"}]}\n\n", "length", NULL},
        {"data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\ndata: [DONE]\n\n", "stop", NULL},
        {"data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"id\":\"c1\",\"function\":{\"name\":\"f\",\"arguments\":{\"a\":1}}}]},\"finish_reason\":\"stop\"}]}\n\n",
         "toolUse", NULL},
        /* omp c1312b18c5: Mistral's context-limit finish */
        {"data: {\"choices\":[{\"delta\":{\"content\":\"long\"},\"finish_reason\":\"model_length\"}]}\n\n", "length", NULL},
    };
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        evlog_t l = {0};
        oaic_stream_t *st = oaic_stream_new(&t.m, on_ev, &l);
        int rc = feed_sse(oaic_stream_on_sse, st, cases[i].sse, 4096);
        json_t *msg = oaic_stream_finish(st, rc, NULL);
        CHECK_STR(json_get_str(msg, "stopReason"), cases[i].stop);
        if (cases[i].err_sub) {
            const char *em = json_get_str(msg, "errorMessage");
            CHECK(em && strstr(em, cases[i].err_sub));
            CHECK(l.counts[AI_EV_ERROR] == 1);
        }
        if (i == 5) CHECK(json_get_int(json_get(block_of(msg, "toolCall", 0), "arguments"), "a", 0) == 1);
        json_free(msg);
        evlog_free(&l);
    }
    /* omp detectRepetitionStop: a server-declared repetition stop (finish_reason or a stop_reason next to a clean finish,
     * latched) drops the partial output and fails with the ThinkingLoop flag, which the loop guard continues */
    static const char *const reps[][2] = {
        {"data: {\"choices\":[{\"delta\":{\"content\":\"again again\"},\"finish_reason\":\"repetition\"}]}\n\n",
         "Provider reported a repetition stop: finish_reason=repetition"},
        {"data: {\"choices\":[{\"delta\":{\"content\":\"again\"},\"finish_reason\":\"stop\",\"stop_reason\":\"repetition_detected\"}]}\n\n"
         "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n",
         "Provider reported a repetition stop: finish_reason=stop stop_reason=repetition_detected"},
    };
    for (size_t i = 0; i < ARRAY_LEN(reps); i++) {
        evlog_t l = {0};
        oaic_stream_t *rs = oaic_stream_new(&t.m, on_ev, &l);
        int rc = feed_sse(oaic_stream_on_sse, rs, reps[i][0], 4096);
        json_t *rm = oaic_stream_finish(rs, rc, NULL);
        CHECK_STR(json_get_str(rm, "stopReason"), "error");
        CHECK_STR(json_get_str(rm, "errorMessage"), reps[i][1]);
        CHECK(json_len(json_get(rm, "content")) == 0);
        CHECK(json_get_int(rm, "errorId", 0) == (AIE_CLASS | AIE_THINKING_LOOP));
        CHECK(l.counts[AI_EV_ERROR] == 1);
        json_free(rm);
        evlog_free(&l);
    }
    /* transport failure / abort */
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    json_t *msg = oaic_stream_finish(st, -1, "429 rate limited");
    CHECK_STR(json_get_str(msg, "stopReason"), "error");
    CHECK_STR(json_get_str(msg, "errorMessage"), "429 rate limited");
    json_free(msg);
    st = oaic_stream_new(&t.m, NULL, NULL);
    msg = oaic_stream_finish(st, -2, "Request was aborted");
    CHECK_STR(json_get_str(msg, "stopReason"), "aborted");
    json_free(msg);
    json_free(t.raw);
}

/* ====================================================================== */

static const char *RESP_HISTORY =
    "[{\"role\":\"user\",\"content\":\"hi\"},"
    "{\"role\":\"assistant\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"model\":\"gpt-5\",\"stopReason\":\"toolUse\","
    " \"content\":[{\"type\":\"thinking\",\"thinking\":\"sum\",\"thinkingSignature\":\"{\\\"type\\\":\\\"reasoning\\\",\\\"id\\\":\\\"rs_1\\\",\\\"summary\\\":[],\\\"encrypted_content\\\":\\\"ENC\\\"}\"},"
    "  {\"type\":\"text\",\"text\":\"ok\",\"textSignature\":\"{\\\"v\\\":1,\\\"id\\\":\\\"msg_1\\\",\\\"phase\\\":\\\"commentary\\\"}\"},"
    "  {\"type\":\"toolCall\",\"id\":\"call_9|fc_9\",\"name\":\"read\",\"arguments\":{\"path\":\"x\"}}]},"
    "{\"role\":\"toolResult\",\"toolCallId\":\"call_9|fc_9\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"data\"}]},"
    "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"img\"},{\"type\":\"image\",\"data\":\"QQ==\",\"mimeType\":\"image/jpeg\"}]}]";

/* #17847: a call cut by the output limit still replays next to its synthetic result; omc rebuilds every call from the
 * assistant blocks, so no native item can omit it (omp's pickUnrecordedResponsesToolCalls) */
static void test_cut_tool_calls_replay(void) {
    static const char *const apis[] = {"openai-responses", "openai-codex-responses"};
    for (int v = 0; v < 2; v++) {
        tmodel_t t;
        char *mj = xasprintf("{\"id\":\"m1\",\"api\":\"%s\",\"provider\":\"p1\",\"compat\":{\"strictResponsesPairing\":true}}", apis[v]);
        model_init(&t, mj);
        free(mj);
        char *hist = xasprintf(
            "[{\"role\":\"user\",\"content\":\"Write two files\"},"
            "{\"role\":\"assistant\",\"api\":\"%s\",\"provider\":\"p1\",\"model\":\"m1\",\"stopReason\":\"length\",\"content\":["
            "{\"type\":\"text\",\"text\":\"Writing files\"},"
            "{\"type\":\"toolCall\",\"id\":\"call_A|fc_A\",\"name\":\"write\",\"arguments\":{\"path\":\"a\"}},"
            "{\"type\":\"toolCall\",\"id\":\"call_B|fc_B\",\"name\":\"write\",\"arguments\":{\"path\":\"b\"}}]},"
            "{\"role\":\"toolResult\",\"toolCallId\":\"call_A|fc_A\",\"toolName\":\"write\",\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"Stopped at output limit\"}]},"
            "{\"role\":\"toolResult\",\"toolCallId\":\"call_B|fc_B\",\"toolName\":\"write\",\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"Stopped at output limit\"}]}]",
            apis[v]);
        json_t *msgs = J(hist);
        free(hist);
        ai_context_t ctx = {.messages = msgs};
        json_t *in = oair_convert_input(&t.m, &ctx, v == 0 ? 0 : 2);
        sb_t order = SB_INIT;
        json_t *it;
        json_arr_foreach(in, i, it) {
            const char *ty = json_get_str(it, "type");
            if (str_eq(ty, "function_call") || str_eq(ty, "function_call_output")) sb_appendf(&order, "%s:%s ", ty, json_get_str(it, "call_id"));
        }
        CHECK_STR(sb_cstr(&order), "function_call:call_A function_call:call_B function_call_output:call_A function_call_output:call_B ");
        CHECK_STR(json_get_str(json_at(in, json_len(in) - 1), "type"), "function_call_output");
        sb_free(&order);
        json_free(in);
        json_free(msgs);
        json_free(t.raw);
    }
}

/* omp 02eb912b76 (openrouter-llama-split-tool-calls.test.ts): compat splitToolCalls replays each call of a multi-call turn
 * directly before its own output, text on the first call, without the turn's native items (results in any order) */
static void test_split_tool_calls(void) {
    static const char HIST[] =
        "[{\"role\":\"user\",\"content\":\"Compare a.ts and b.ts.\",\"timestamp\":1},"
        "{\"role\":\"assistant\",\"api\":\"openai-responses\",\"provider\":\"openrouter\",\"model\":\"meta-llama/llama-3.1-8b-instruct\","
        "\"stopReason\":\"toolUse\",\"timestamp\":1,\"content\":[{\"type\":\"text\",\"text\":\"Reading both.\"},"
        "{\"type\":\"toolCall\",\"id\":\"call_1\",\"name\":\"read\",\"arguments\":{\"path\":\"a.ts\"}},"
        "{\"type\":\"toolCall\",\"id\":\"call_2\",\"name\":\"read\",\"arguments\":{\"path\":\"b.ts\"}}],"
        "\"providerPayload\":{\"type\":\"openaiResponsesHistory\",\"provider\":\"openrouter\",\"items\":["
        "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":\"Reading both.\"}]},"
        "{\"type\":\"function_call\",\"call_id\":\"call_1\",\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"a.ts\\\"}\"},"
        "{\"type\":\"function_call\",\"call_id\":\"call_2\",\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"b.ts\\\"}\"}]}},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"call_2\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"export const b = 2;\"}],"
        "\"isError\":false,\"timestamp\":2},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"export const a = 1;\"}],"
        "\"isError\":false,\"timestamp\":2},"
        "{\"role\":\"user\",\"content\":\"Which is larger?\",\"timestamp\":3}]";
    for (int split = 0; split < 2; split++) {
        tmodel_t t;
        char *mj = xasprintf("{\"id\":\"meta-llama/llama-3.1-8b-instruct\",\"api\":\"openai-responses\",\"provider\":\"openrouter\","
                             "\"baseUrl\":\"https://openrouter.ai/api/v1\",\"compat\":{\"isOpenRouterHost\":true,\"splitToolCalls\":%s}}",
                             split ? "true" : "false");
        model_init(&t, mj);
        free(mj);
        json_t *msgs = J(HIST);
        ai_context_t ctx = {.messages = msgs};
        json_t *in = oair_convert_input(&t.m, &ctx, 0);
        sb_t order = SB_INIT;
        json_t *it;
        json_arr_foreach(in, i, it) {
            const char *ty = json_get_str(it, "type");
            if (str_eq(ty, "reasoning")) continue;
            if (!ty || str_eq(ty, "message")) sb_appendf(&order, "message:%s ", json_get_str(it, "role"));
            else sb_appendf(&order, "%s:%s ", ty, json_get_str(it, "call_id"));
        }
        CHECK_STR(sb_cstr(&order), split ? "message:user message:assistant function_call:call_1 function_call_output:call_1 "
                                           "function_call:call_2 function_call_output:call_2 message:user "
                                         : "message:user message:assistant function_call:call_1 function_call:call_2 "
                                           "function_call_output:call_2 function_call_output:call_1 message:user ");
        sb_free(&order);
        json_free(in);
        json_free(msgs);
        json_free(t.raw);
    }
    /* chat completions: one tool call per assistant message, the text on the first */
    tmodel_t t;
    model_init(&t, "{\"id\":\"llama3.1-8b\",\"api\":\"openai-completions\",\"provider\":\"cerebras\",\"compat\":{\"splitToolCalls\":true}}");
    json_t *msgs = J(HIST);
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    sb_t order = SB_INIT;
    json_t *m;
    json_arr_foreach(json_get(p, "messages"), i, m) {
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "assistant")) {
            json_t *tcs = json_get(m, "tool_calls");
            sb_appendf(&order, "assistant(%s,%zu:%s) ", json_is_str(json_get(m, "content")) ? json_get_str(m, "content") : "",
                       json_len(tcs), json_get_str(json_at(tcs, 0), "id"));
        } else if (str_eq(role, "tool")) sb_appendf(&order, "tool:%s ", json_get_str(m, "tool_call_id"));
        else sb_appendf(&order, "%s ", role);
    }
    CHECK_STR(sb_cstr(&order), "user assistant(Reading both.,1:call_1) tool:call_1 assistant(,1:call_2) tool:call_2 user ");
    sb_free(&order);
    json_free(p);
    json_free(msgs);
    json_free(t.raw);
}

/* omp 81804260b2: compat wrapToolResultJson (OpenRouter Gemini) sends tool output as `{"output":…}` / `{"error":…}` */
static void test_wrap_tool_result_json(void) {
    static const char HIST[] =
        "[{\"role\":\"user\",\"content\":\"go\",\"timestamp\":1},"
        "{\"role\":\"assistant\",\"api\":\"openai-completions\",\"provider\":\"openrouter\",\"model\":\"google/gemini-3.1-pro\","
        "\"stopReason\":\"toolUse\",\"timestamp\":1,\"content\":["
        "{\"type\":\"toolCall\",\"id\":\"call_1\",\"name\":\"read\",\"arguments\":{\"path\":\"a\"}},"
        "{\"type\":\"toolCall\",\"id\":\"call_2\",\"name\":\"read\",\"arguments\":{\"path\":\"b\"}}]},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"note {x} \\\"q\\\"\"}],"
        "\"isError\":false,\"timestamp\":2},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"call_2\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"ENOENT\"}],"
        "\"isError\":true,\"timestamp\":2}]";
    tmodel_t t;
    model_init(&t, "{\"id\":\"google/gemini-3.1-pro\",\"api\":\"openai-completions\",\"provider\":\"openrouter\","
                   "\"compat\":{\"wrapToolResultJson\":true}}");
    json_t *msgs = J(HIST);
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *p = oaic_build_request(&t.m, &ctx, &o), *m;
    sb_t got = SB_INIT;
    json_arr_foreach(json_get(p, "messages"), i, m) if (str_eq(json_get_str(m, "role"), "tool")) sb_appendf(&got, "%s|", json_get_str(m, "content"));
    CHECK_STR(sb_cstr(&got), "{\"output\":\"note {x} \\\"q\\\"\"}|{\"error\":\"ENOENT\"}|");
    sb_free(&got);
    json_free(p);
    json_free(t.raw);
    model_init(&t, "{\"id\":\"google/gemini-3.1-pro\",\"api\":\"openai-responses\",\"provider\":\"openrouter\","
                   "\"compat\":{\"wrapToolResultJson\":true}}");
    json_t *in = oair_convert_input(&t.m, &ctx, 0), *it;
    json_arr_foreach(in, i, it) if (str_eq(json_get_str(it, "type"), "function_call_output")) sb_appendf(&got, "%s|", json_get_str(it, "output"));
    CHECK_STR(sb_cstr(&got), "{\"output\":\"note {x} \\\"q\\\"\"}|{\"error\":\"ENOENT\"}|");
    sb_free(&got);
    json_free(in);
    json_free(t.raw);
    json_free(msgs);
}

/* compat.toolNamePrefix (Muse Code): declared tools, rebuilt calls and a forced choice use the wire name, a name the
 * prefix would push past the limit stays bare, and returned calls map back to the declared tool */
static void test_tool_name_prefix(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"muse-spark\",\"api\":\"openai-responses\",\"provider\":\"muse-code\",\"toolCallNameMaxLength\":64,"
                   "\"compat\":{\"toolNamePrefix\":\"_\",\"supportsToolChoice\":true,\"supportsNamedToolChoice\":true}}");
    char long_name[65];
    memset(long_name, 'a', 64);
    long_name[64] = 0;
    char *tools_json = xasprintf("[{\"name\":\"bash\",\"description\":\"d\",\"parameters\":{\"type\":\"object\"}},"
                                 "{\"name\":\"%s\",\"description\":\"d\",\"parameters\":{\"type\":\"object\"}}]", long_name);
    json_t *tools = J(tools_json);
    free(tools_json);
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"},"
                     "{\"role\":\"assistant\",\"api\":\"openai-responses\",\"provider\":\"muse-code\",\"model\":\"muse-spark\","
                     "\"stopReason\":\"toolUse\",\"content\":[{\"type\":\"toolCall\",\"id\":\"call_1|fc_1\",\"name\":\"bash\","
                     "\"arguments\":{}}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"call_1|fc_1\",\"toolName\":\"bash\",\"content\":[{\"type\":\"text\",\"text\":\"x\"}]}]");
    ai_context_t ctx = {.messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    json_t *tc = J("{\"type\":\"tool\",\"name\":\"bash\"}");
    o.tool_choice = tc;
    json_t *p = oair_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(json_at(json_get(p, "tools"), 0), "name"), "_bash");
    CHECK_STR(json_get_str(json_at(json_get(p, "tools"), 1), "name"), long_name);
    CHECK_STR(json_get_str(json_get_obj(p, "tool_choice"), "name"), "_bash");
    json_t *it;
    bool saw_call = false;
    json_arr_foreach(json_get(p, "input"), i, it) {
        if (!str_eq(json_get_str(it, "type"), "function_call")) continue;
        saw_call = true;
        CHECK_STR(json_get_str(it, "name"), "_bash");
    }
    CHECK(saw_call);
    json_free(p);

    /* a forced choice of a name that is not declared (only its prefixed form exists) selects nothing */
    json_t *tc2 = J("{\"type\":\"tool\",\"name\":\"_bash\"}");
    o.tool_choice = tc2;
    p = oair_build_request(&t.m, &ctx, &o);
    CHECK(json_get(p, "tool_choice") == NULL);
    json_free(p);

    char *err = NULL;
    json_t *names = oair_tool_names_by_wire(&t.m, tools, &err);
    CHECK(names && !err);
    evlog_t l = {0};
    oair_stream_t *st = oair_stream_new(&t.m, on_ev, &l);
    oair_stream_set_wire_names(st, names);
    int rc = feed_sse(oair_stream_on_sse, st,
                      "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"function_call\",\"id\":\"fc_2\",\"call_id\":\"call_2\",\"name\":\"_bash\",\"arguments\":\"\"}}\n\n"
                      "data: {\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"function_call\",\"id\":\"fc_2\",\"call_id\":\"call_2\",\"name\":\"_bash\",\"arguments\":\"{}\"}}\n\n"
                      "data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\"}}\n\n", 4096);
    json_t *msg = oair_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(block_of(msg, "toolCall", 0), "name"), "bash");
    CHECK_STR(json_get_str(msg, "stopReason"), "toolUse");
    json_free(msg);
    json_free(names);
    evlog_free(&l);

    /* the prefixed form meets a bare 64-character name */
    err = NULL;
    char u63[65] = "_";
    memset(u63 + 1, 'c', 63);
    u63[64] = 0;
    char c63[64];
    memset(c63, 'c', 63);
    c63[63] = 0;
    char *cs = xasprintf("[{\"name\":\"%s\"},{\"name\":\"%s\"}]", c63, u63);
    json_t *clash = J(cs);
    free(cs);
    names = oair_tool_names_by_wire(&t.m, clash, &err);
    CHECK(!names && err && strstr(err, "both encode as"));
    free(err);
    json_free(clash);

    json_free(tc);
    json_free(tc2);
    json_free(tools);
    json_free(msgs);
    json_free(t.raw);
}

/* ThinkingInbandScanner v19.4.0 (omp 8f9046e058, e1a717b935): whole chunk and character stream */
typedef struct {
    sb_t text, thinking;
} th_rec_t;

static void th_cb(void *ud, int kind, const char *s, size_t n) {
    th_rec_t *r = ud;
    if (kind == THINK_HEAL_IMPLIED_END) sb_append(&r->text, "[implied]");
    else sb_appendn(kind == THINK_HEAL_THINKING ? &r->thinking : &r->text, s, n);
}

static void th_check(const char *in, const char *want_text, const char *want_thinking) {
    for (int mode = 0; mode < 2; mode++) {
        think_heal_t h;
        think_heal_init(&h);
        th_rec_t r = {SB_INIT, SB_INIT};
        size_t n = strlen(in);
        if (mode == 0) think_heal_feed(&h, in, n, th_cb, &r);
        else
            for (size_t i = 0; i < n; i++) think_heal_feed(&h, in + i, 1, th_cb, &r);
        think_heal_flush(&h, th_cb, &r);
        if (strcmp(sb_cstr(&r.text), want_text) || strcmp(sb_cstr(&r.thinking), want_thinking)) {
            fprintf(stderr, "think heal (%s) %s:\n  text  %s\n  think %s\n", mode ? "chars" : "whole", in, sb_cstr(&r.text),
                    sb_cstr(&r.thinking));
            CHECK(false);
        }
        think_heal_free(&h);
        sb_free(&r.text);
        sb_free(&r.thinking);
    }
}

static void test_think_heal_code(void) {
    /* an unmatched inline span ends with its paragraph */
    static const char LIST[] =
        "- **Contrastive probes** (`\"The incorrect option is: `\"`, `pos \xe2\x88\x92 neg`): crashed `74.4 \xe2\x86\x92 39.5` (negation).\n"
        "- **Long probes** (`\"After carefully checking\xe2\x80\xa6\"`): `\xe2\x88\x92" "12 pts` vs short probes.\n"
        "- **Verbose `<think>` lecture** (`INTENT_DEEP`): `\xe2\x88\x92" "8.4 pts` vs 1-line cue.";
    th_check(LIST, LIST, "");
    th_check("Quote `a\nb <think>` here.", "Quote `a\nb <think>` here.", "");
    th_check("Run the `grep first.\n\n<think>plan</think>Answer.", "Run the `grep first.\n\nAnswer.", "plan");
    /* reasoning ends only at a close tag outside quoted code */
    th_check("<think>Qwen ends with `</think>` alone.</think>Answer.", "Answer.", "Qwen ends with `</think>` alone.");
    th_check("<think>Template:\n```\n<think>\nr\n</think>\n```\nDone.</think>Answer.", "Answer.",
             "Template:\n```\n<think>\nr\n</think>\n```\nDone.");
    th_check("<think>Use the `grep tool.\n</think> Answer with `x`.", " Answer with `x`.", "Use the `grep tool.\n");
    th_check("<think>Use the `grep tool.</think>\n\nAnswer with `x`.", "\n\nAnswer with `x`.", "Use the `grep tool.");
    th_check("<think>Plan:\n```sh\nls\n</think>Answer.", "Answer.", "Plan:\n```sh\nls\n");
    /* linear scan, answers visible (omp e1a717b935) */
    th_check("Run `a\n| <think> b` now.", "Run `a\n| <think> b` now.", "");
    th_check("Run `a\n2. <think> b` now.", "Run `a\n2. <think> b` now.", "");
    th_check("<think>Explain the escaped backtick \\`.</think>Use `x` here.", "Use `x` here.", "Explain the escaped backtick \\`.");
    th_check("<think>Quote `</think>\\` here.</think>Answer.", "Answer.", "Quote `</think>\\` here.");
    th_check("<think>Thinking:\n```bash\nx\n</think>\n```ts\nanswer\n```\n", "\n```ts\nanswer\n```\n", "Thinking:\n```bash\nx\n");
    th_check("<think>Plan:\n```sh\nls\n</think>```md\nanswer\n```", "```md\nanswer\n```", "Plan:\n```sh\nls\n");
    th_check("<think>Sample:\n````md\n</think>\n```ts\ncode\n```\n````\nDone.</think>Answer.", "Answer.",
             "Sample:\n````md\n</think>\n```ts\ncode\n```\n````\nDone.");
    /* older cases keep their behaviour */
    th_check("use `<think>` literally", "use `<think>` literally", "");
    th_check("```c\n<think>x</think>\n```\n", "```c\n<think>x</think>\n```\n", "");
    th_check("<thi" "nk>abc</think>tail", "tail", "abc");
}

/* resolveReasoningSummaryOption: a host's reasoningSummaryDefault when the caller names no level (omp c3d05ddde8) */
static void test_responses_summary_default(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-6.2-sol\",\"api\":\"openai-responses\",\"provider\":\"github-copilot\",\"reasoning\":true,"
                   "\"maxTokens\":128000,\"compat\":{\"supportsReasoningSummary\":true,\"reasoningSummaryDefault\":\"detailed\"}}");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_HIGH;
    json_t *p = oair_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "summary"), "detailed");
    json_free(p);
    o.hide_thinking_summary = true; /* an explicit omission still wins */
    p = oair_build_request(&t.m, &ctx, &o);
    CHECK(json_get(json_get_obj(p, "reasoning"), "summary") == NULL);
    json_free(p);
    json_free(msgs);
    json_free(t.raw);
}

static void test_responses_request(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-5\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"reasoning\":true,\"image\":true,"
                   "\"maxTokens\":128000,\"compat\":{\"supportsDeveloperRole\":true,\"supportsStrictMode\":true,"
                   "\"supportsReasoningSummary\":true,\"includeEncryptedReasoning\":true,\"officialEndpoint\":true,"
                   "\"supportsSamplingParams\":false}}");
    json_t *msgs = J(RESP_HISTORY), *sys = J("[\"sys prompt\"]"), *tools = J(TOOLS);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_HIGH;
    o.session_id = "sess-123";
    o.text_verbosity = "low";
    o.service_tier = "priority";
    o.temperature = 0.2;
    json_t *tc = J("\"required\"");
    o.tool_choice = tc;
    json_t *p = oair_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(p, "model"), "gpt-5");
    CHECK(json_get(p, "store") && !json_get_bool(p, "store", true));
    CHECK_STR(json_get_str(p, "prompt_cache_key"), "sess-123");
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "effort"), "high");
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "summary"), "auto");
    CHECK_STR(json_sv(json_at(json_get(p, "include"), 0)), "reasoning.encrypted_content");
    CHECK_STR(json_get_str(json_get_obj(p, "text"), "verbosity"), "low");
    CHECK_STR(json_get_str(p, "service_tier"), "priority");
    CHECK(json_get(p, "temperature") == NULL);
    CHECK(json_get_int(p, "max_output_tokens", 0) == 64000);
    CHECK_STR(json_get_str(p, "tool_choice"), "required");
    CHECK(json_get(p, "instructions") == NULL);
    json_t *in = json_get(p, "input");
    CHECK_STR(json_get_str(json_at(in, 0), "role"), "developer");
    CHECK_STR(json_get_str(json_at(in, 0), "content"), "sys prompt");
    CHECK_STR(json_get_str(json_at(in, 1), "role"), "user");
    CHECK_STR(json_get_str(json_at(json_get(json_at(in, 1), "content"), 0), "type"), "input_text");
    json_t *rs = json_at(in, 2);
    CHECK_STR(json_get_str(rs, "type"), "reasoning");
    CHECK_STR(json_get_str(rs, "encrypted_content"), "ENC");
    json_t *mi = json_at(in, 3);
    CHECK_STR(json_get_str(mi, "type"), "message");
    CHECK_STR(json_get_str(mi, "id"), "msg_1");
    CHECK_STR(json_get_str(mi, "phase"), "commentary");
    CHECK_STR(json_get_str(json_at(json_get(mi, "content"), 0), "type"), "output_text");
    json_t *fc = json_at(in, 4);
    CHECK_STR(json_get_str(fc, "type"), "function_call");
    CHECK_STR(json_get_str(fc, "call_id"), "call_9");
    CHECK_STR(json_get_str(fc, "id"), "fc_9");
    CHECK_STR(json_get_str(fc, "arguments"), "{\"path\":\"x\"}");
    json_t *fo = json_at(in, 5);
    CHECK_STR(json_get_str(fo, "type"), "function_call_output");
    CHECK_STR(json_get_str(fo, "call_id"), "call_9");
    CHECK_STR(json_get_str(fo, "output"), "data");
    json_t *ui = json_at(in, 6);
    CHECK_STR(json_get_str(json_at(json_get(ui, "content"), 1), "type"), "input_image");
    CHECK_STR(json_get_str(json_at(json_get(ui, "content"), 1), "image_url"), "data:image/jpeg;base64,QQ==");
    json_t *tool = json_at(json_get(p, "tools"), 0);
    CHECK_STR(json_get_str(tool, "type"), "function");
    CHECK_STR(json_get_str(tool, "name"), "read");
    CHECK(json_get_bool(tool, "strict", false));
    char *url = oair_url(&t.m);
    CHECK_STR(url, "https://api.openai.com/v1/responses");
    free(url);

    /* hidden summary + non-developer endpoint -> instructions, no summary */
    json_set_bool(t.m.compat, "supportsDeveloperRole", false);
    o.hide_thinking_summary = true;
    json_t *p2 = oair_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(p2, "instructions"), "sys prompt");
    CHECK(json_get(json_get_obj(p2, "reasoning"), "summary") == NULL);
    json_free(p2);
    /* uncachedInstructions (GPT-6.2+, omp 4aca48c626 / b91e61527c): a leading developer item even without the role */
    json_set_bool(t.m.compat, "uncachedInstructions", true);
    p2 = oair_build_request(&t.m, &ctx, &o);
    CHECK(json_get(p2, "instructions") == NULL);
    CHECK_STR(json_get_str(json_at(json_get(p2, "input"), 0), "role"), "developer");
    CHECK_STR(json_get_str(json_at(json_get(p2, "input"), 0), "content"), "sys prompt");
    json_free(p2);
    /* omp e68c89a358: GPT-5.6+ (breakpoint-capable) requests send no session prompt_cache_key and mark the static
     * system prompt (before `<project-context>`) as the shared cache head, 12h under long retention */
    json_set_bool(t.m.compat, "supportsPromptCacheBreakpoints", true);
    json_t *sys3 = J("[\"static\",\"tail\",\"<project-context>x</project-context>\"]");
    ai_context_t ctx3 = ctx;
    ctx3.system_prompt = sys3;
    o.cache_retention = "long";
    p2 = oair_build_request(&t.m, &ctx3, &o);
    CHECK(json_get(p2, "prompt_cache_key") == NULL && json_get(p2, "prompt_cache_retention") == NULL);
    json_t *in3 = json_get(p2, "input");
    CHECK_STR(json_get_str(json_at(in3, 0), "content"), "static");
    CHECK_STR(json_sv(json_path(in3, "1.content.0.type")), "input_text");
    CHECK_STR(json_sv(json_path(in3, "1.content.0.text")), "tail");
    CHECK_STR(json_sv(json_path(in3, "1.content.0.prompt_cache_breakpoint.mode")), "explicit");
    CHECK_STR(json_sv(json_path(in3, "1.content.0.prompt_cache_breakpoint.ttl")), "12h");
    CHECK_STR(json_get_str(json_at(in3, 2), "content"), "<project-context>x</project-context>");
    json_free(p2);
    o.cache_retention = "none";
    p2 = oair_build_request(&t.m, &ctx3, &o);
    CHECK_STR(json_sv(json_path(json_get(p2, "input"), "1.content")), "tail");
    json_free(p2);
    o.cache_retention = NULL;
    json_free(sys3);
    json_del(t.m.compat, "supportsPromptCacheBreakpoints");
    json_del(t.m.compat, "uncachedInstructions");

    json_free(p);
    json_free(tc);
    json_free(msgs);
    json_free(sys);
    json_free(tools);
    json_free(t.raw);
}

static void test_codex_azure(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-5.6-luna\",\"api\":\"openai-codex-responses\",\"provider\":\"openai-codex\",\"reasoning\":true,"
                   "\"baseUrl\":\"https://chatgpt.com/backend-api/\",\"maxTokens\":128000,"
                   "\"thinking\":{\"efforts\":[\"low\",\"medium\",\"high\"]},"
                   "\"compat\":{\"supportsReasoningSummary\":true,\"supportsStrictMode\":false}}");
    json_t *msgs = J(RESP_HISTORY), *sys = J("[\"base instructions\",\"extra dev\"]"), *tools = J(TOOLS);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_MEDIUM;
    o.max_tokens = 1000;
    o.temperature = 0.3;
    /* history comes from api openai-responses; re-label so ids would be replayable */
    json_t *p = oair_build_request(&t.m, &ctx, &o);
    /* moveCodexInstructionsToInput: no top-level instructions; the base instructions lead the input (no cache key: no id) */
    CHECK(json_get(p, "instructions") == NULL);
    CHECK(json_get(p, "store") && !json_get_bool(p, "store", true));
    CHECK(json_get(p, "max_output_tokens") == NULL);
    CHECK(json_get(p, "temperature") == NULL);
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "effort"), "medium");
    CHECK_STR(json_get_str(json_get_obj(p, "reasoning"), "summary"), "auto");
    CHECK_STR(json_sv(json_at(json_get(p, "include"), 0)), "reasoning.encrypted_content");
    json_t *in = json_get(p, "input"), *it;
    CHECK_STR(json_get_str(json_at(in, 0), "role"), "developer");
    CHECK_STR(json_get_str(json_at(json_get(json_at(in, 0), "content"), 0), "text"), "base instructions");
    CHECK_STR(json_sv(json_at(json_get(json_get(json_at(in, 0), "internal_chat_message_metadata_passthrough"), "content_item_kinds"), 0)),
              "model.base_instructions");
    CHECK_STR(json_get_str(json_at(in, 1), "role"), "developer");
    CHECK_STR(json_get_str(json_at(json_get(json_at(in, 1), "content"), 0), "text"), "extra dev");
    json_arr_foreach(in, i, it) CHECK(json_get(it, "id") == NULL);
    /* the item id: uuid5(uuid5(NAMESPACE_OID, thread), text), as codex-rs build_responses_request computes it */
    json_t *mv = J("{\"instructions\":\"sys\",\"prompt_cache_key\":\"thread-1\",\"input\":[{\"role\":\"user\"}]}");
    oair_codex_instructions_to_input(mv);
    char *mvs = json_dump(mv, 0);
    CHECK_STR(mvs, "{\"prompt_cache_key\":\"thread-1\",\"input\":[{\"id\":\"msg_6e6ddc8f-32b3-592b-a5b6-b5f2aface174\","
                   "\"type\":\"message\",\"role\":\"developer\",\"content\":[{\"type\":\"input_text\",\"text\":\"sys\"}],"
                   "\"internal_chat_message_metadata_passthrough\":{\"content_item_kinds\":[\"model.base_instructions\"]}},"
                   "{\"role\":\"user\"}]}");
    free(mvs);
    json_free(mv);
    mv = J("{\"instructions\":\"\",\"input\":[]}");
    oair_codex_instructions_to_input(mv);
    mvs = json_dump(mv, 0);
    CHECK_STR(mvs, "{\"input\":[]}");
    free(mvs);
    json_free(mv);
    CHECK(json_get(json_at(json_get(p, "tools"), 0), "strict") == NULL);
    char *url = oair_url(&t.m);
    CHECK_STR(url, "https://chatgpt.com/backend-api/codex/responses");
    free(url);
    /* JWT: header.payload.sig with payload {"https://api.openai.com/auth":{"chatgpt_account_id":"acct_42"}} */
    const char *payload = "{\"https://api.openai.com/auth\":{\"chatgpt_account_id\":\"acct_42\"}}";
    char *b64 = base64url_encode(payload, strlen(payload));
    for (char *c = b64; *c; c++)
        if (*c == '=') *c = 0;
    char *jwt = xasprintf("eyJhbGciOiJub25lIn0.%s.sig", b64);
    char *acc = oair_codex_account_id(jwt);
    CHECK_STR(acc, "acct_42");
    free(acc);
    CHECK(oair_codex_account_id("not-a-jwt") == NULL);
    free(jwt);
    free(b64);
    /* disable reasoning -> lowest effort */
    o.reasoning = EFFORT_OFF;
    o.disable_reasoning = true;
    json_t *p2 = oair_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(json_get_obj(p2, "reasoning"), "effort"), "low");
    CHECK(json_get(json_get_obj(p2, "reasoning"), "summary") == NULL);
    json_free(p2);
    json_free(p);

    /* backend-only metadata on captured output items never reaches the Codex input */
    json_t *meta_msgs = J(
        "[{\"role\":\"user\",\"content\":\"s\",\"providerPayload\":{\"type\":\"openaiResponsesHistory\",\"items\":["
        "{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_1\",\"status\":\"completed\","
        "\"content\":[],\"created_by\":null,\"internal_chat_message_metadata_passthrough\":{\"turn_id\":\"t\"}},"
        "{\"type\":\"shell_call_output\",\"call_id\":\"sh_1\",\"created_by\":\"svc\",\"output\":[{\"stdout\":\"ok\","
        "\"created_by\":\"svc\"}]},{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_image\",\"detail\":\"auto\","
        "\"image_url\":\"blob:sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}]}]}},"
        "{\"role\":\"assistant\",\"api\":\"openai-codex-responses\",\"provider\":\"openai-codex\",\"model\":\"gpt-5.6-luna\","
        "\"stopReason\":\"stop\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"x\",\"thinkingSignature\":"
        "\"{\\\"type\\\":\\\"reasoning\\\",\\\"id\\\":\\\"rs_1\\\",\\\"summary\\\":[],"
        "\\\"internal_chat_message_metadata_passthrough\\\":{\\\"turn_id\\\":\\\"t\\\"}}\"},"
        "{\"type\":\"text\",\"text\":\"done\"}]},"
        "{\"role\":\"user\",\"content\":\"next\"}]");
    ai_context_t meta_ctx = {.system_prompt = sys, .messages = meta_msgs};
    json_t *pm = oair_build_request(&t.m, &meta_ctx, &o);
    char *pms = json_dump(json_get(pm, "input"), 0);
    CHECK(strstr(pms, "turn_id") == NULL); /* only the base-instructions item carries the passthrough key */
    CHECK(strstr(pms, "\"reasoning\"") != NULL);
    /* a replayed native input_image holding an unresolved blob ref becomes the placeholder (omp fb80ddbb5c) */
    CHECK(strstr(pms, "blob:sha256:") == NULL && strstr(pms, "[image omitted: unresolved blob reference]") != NULL);
    /* created_by at any value, also on each shell_call_output entry, never replays (omp ae6ed41573) */
    CHECK(strstr(pms, "created_by") == NULL && strstr(pms, "\"stdout\":\"ok\"") != NULL);
    free(pms);
    json_free(pm);
    json_free(meta_msgs);
    json_free(t.raw);

    tmodel_t az;
    model_init(&az, "{\"id\":\"gpt-4.1\",\"api\":\"azure-openai-responses\",\"provider\":\"azure\",\"reasoning\":false,"
                    "\"baseUrl\":\"https://res.openai.azure.com/openai/v1/\",\"maxTokens\":32768,\"compat\":{}}");
    ai_stream_opts_init(&o);
    p = oair_build_request(&az.m, &ctx, &o);
    CHECK_STR(json_get_str(p, "model"), "gpt-4.1");
    in = json_get(p, "input");
    CHECK_STR(json_get_str(json_at(in, 0), "role"), "system");
    CHECK_STR(json_get_str(json_at(in, 0), "content"), "base instructions");
    CHECK(json_get(json_at(json_get(p, "tools"), 0), "strict") && !json_get_bool(json_at(json_get(p, "tools"), 0), "strict", true));
    CHECK(json_get(p, "reasoning") == NULL);
    url = oair_url(&az.m);
    if (!env_get("AZURE_OPENAI_BASE_URL") && !env_get("AZURE_OPENAI_RESOURCE_NAME") && !env_get("AZURE_OPENAI_API_VERSION"))
        CHECK_STR(url, "https://res.openai.azure.com/openai/v1/responses?api-version=v1");
    free(url);
    json_free(p);
    json_free(az.raw);
    json_free(msgs);
    json_free(sys);
    json_free(tools);
}

static void test_responses_stream(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"gpt-5\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"reasoning\":true,\"compat\":{}}");
    const char *sse =
        "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_1\",\"status\":\"in_progress\"}}\n\n"
        "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[]}}\n\n"
        "data: {\"type\":\"response.reasoning_summary_part.added\",\"item_id\":\"rs_1\",\"output_index\":0,\"summary_index\":0,\"part\":{\"type\":\"summary_text\",\"text\":\"\"}}\n\n"
        "data: {\"type\":\"response.reasoning_summary_text.delta\",\"item_id\":\"rs_1\",\"output_index\":0,\"summary_index\":0,\"delta\":\"Plan\"}\n\n"
        "data: {\"type\":\"response.reasoning_summary_text.delta\",\"item_id\":\"rs_1\",\"output_index\":0,\"summary_index\":0,\"delta\":\"ning\"}\n\n"
        "data: {\"type\":\"response.reasoning_summary_part.done\",\"item_id\":\"rs_1\",\"output_index\":0,\"summary_index\":0}\n\n"
        "data: {\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[{\"type\":\"summary_text\",\"text\":\"Planning\"}],\"encrypted_content\":\"gAAA\"}}\n\n"
        "data: {\"type\":\"response.output_item.added\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_1\",\"role\":\"assistant\",\"content\":[]}}\n\n"
        "data: {\"type\":\"response.output_text.delta\",\"item_id\":\"msg_1\",\"output_index\":1,\"content_index\":0,\"delta\":\"Hi \"}\n\n"
        "data: {\"type\":\"response.output_text.delta\",\"item_id\":\"msg_1\",\"output_index\":1,\"content_index\":0,\"delta\":\"there\"}\n\n"
        "data: {\"type\":\"response.output_text.done\",\"item_id\":\"msg_1\",\"output_index\":1,\"content_index\":0,\"text\":\"Hi there!\"}\n\n"
        "data: {\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_1\",\"phase\":\"final_answer\",\"content\":[{\"type\":\"output_text\",\"text\":\"Hi there!\"}]}}\n\n"
        "data: {\"type\":\"response.output_item.added\",\"output_index\":2,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\",\"name\":\"read\",\"arguments\":\"\"}}\n\n"
        "data: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\",\"output_index\":2,\"delta\":\"{\\\"path\\\":\"}\n\n"
        "data: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\",\"output_index\":2,\"delta\":\"\\\"a.c\\\"}\"}\n\n"
        "data: {\"type\":\"response.function_call_arguments.done\",\"item_id\":\"fc_1\",\"output_index\":2,\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"}\n\n"
        "data: {\"type\":\"response.output_item.done\",\"output_index\":2,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\",\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}\n\n"
        "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_1\",\"status\":\"completed\",\"usage\":{\"input_tokens\":500,"
        "\"input_tokens_details\":{\"cached_tokens\":200},\"output_tokens\":50,\"output_tokens_details\":{\"reasoning_tokens\":30},\"total_tokens\":550},"
        "\"input_transformations\":[{\"type\":\"item_removed\",\"reason\":\"prefix_mismatch\",\"item_id\":\"rs_0\"},7]}}\n\n";
    size_t chunks[] = {3, 4096};
    for (int ci = 0; ci < 2; ci++) {
        evlog_t l = {0};
        oair_stream_t *st = oair_stream_new(&t.m, on_ev, &l);
        int rc = feed_sse(oair_stream_on_sse, st, sse, chunks[ci]);
        CHECK(rc == OAI_STREAM_STOP);
        json_t *msg = oair_stream_finish(st, rc, NULL);
        CHECK_STR(json_get_str(msg, "stopReason"), "toolUse");
        CHECK_STR(json_get_str(msg, "responseId"), "resp_1");
        CHECK(json_len(json_get(msg, "content")) == 3);
        json_t *th = block_of(msg, "thinking", 0);
        CHECK_STR(json_get_str(th, "thinking"), "Planning");
        json_t *sig = json_parse_str(json_get_str(th, "thinkingSignature"));
        CHECK_STR(json_get_str(sig, "encrypted_content"), "gAAA");
        CHECK_STR(json_get_str(sig, "id"), "rs_1");
        json_free(sig);
        json_t *tx = block_of(msg, "text", 0);
        CHECK_STR(json_get_str(tx, "text"), "Hi there!");
        CHECK_STR(json_get_str(tx, "textSignature"), "{\"v\":1,\"id\":\"msg_1\",\"phase\":\"final_answer\"}");
        json_t *tc = block_of(msg, "toolCall", 0);
        CHECK_STR(json_get_str(tc, "id"), "call_1|fc_1");
        CHECK_STR(json_get_str(json_get(tc, "arguments"), "path"), "a.c");
        json_t *u = json_get(msg, "usage");
        CHECK(json_get_int(u, "input", -1) == 300);
        CHECK(json_get_int(u, "cacheRead", -1) == 200);
        CHECK(json_get_int(u, "output", -1) == 50);
        CHECK(json_get_int(u, "reasoningTokens", -1) == 30);
        /* recordResponsesInputTransformations (omp bbed360d38): typed entries only */
        char *itr = json_dump(json_get(msg, "inputTransformations"), 0);
        CHECK_STR(itr, "[{\"type\":\"item_removed\",\"reason\":\"prefix_mismatch\",\"item_id\":\"rs_0\"}]");
        free(itr);
        CHECK(l.counts[AI_EV_THINKING_END] == 1 && l.counts[AI_EV_TEXT_END] == 1 && l.counts[AI_EV_TOOLCALL_END] == 1);
        CHECK(l.counts[AI_EV_DONE] == 1);
        CHECK_STR(sb_cstr(&l.text), "Hi there!");
        CHECK_STR(sb_cstr(&l.thinking), "Planning\n\n");

        /* the produced message replays as Responses input */
        json_t *hist = json_arr();
        json_t *um = J("{\"role\":\"user\",\"content\":\"q\"}");
        json_push(hist, um);
        json_push(hist, msg);
        ai_context_t ctx = {.messages = hist};
        json_t *in = oair_convert_input(&t.m, &ctx, 0);
        CHECK_STR(json_get_str(json_at(in, 1), "type"), "reasoning");
        CHECK_STR(json_get_str(json_at(in, 2), "id"), "msg_1");
        CHECK_STR(json_get_str(json_at(in, 3), "call_id"), "call_1");
        CHECK_STR(json_get_str(json_at(in, 3), "id"), "fc_1");
        json_free(in);
        json_free(hist);
        evlog_free(&l);
    }

    /* encrypted-only reasoning (no deltas), incomplete status, failed + error events */
    const char *sse2 =
        "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_2\"}}\n\n"
        "data: {\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_2\",\"summary\":[],\"encrypted_content\":\"E\"}}\n\n"
        "data: {\"type\":\"response.output_item.added\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_2\"}}\n\n"
        "data: {\"type\":\"response.output_text.delta\",\"item_id\":\"msg_2\",\"delta\":\"cut\"}\n\n"
        "data: {\"type\":\"response.incomplete\",\"response\":{\"status\":\"incomplete\",\"incomplete_details\":{\"reason\":\"max_output_tokens\"},\"usage\":{\"input_tokens\":5,\"output_tokens\":9}}}\n\n";
    oair_stream_t *st = oair_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oair_stream_on_sse, st, sse2, 4096);
    json_t *msg = oair_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "stopReason"), "length");
    CHECK(json_len(json_get(msg, "content")) == 2);
    CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "");
    CHECK(json_get_str(block_of(msg, "thinking", 0), "thinkingSignature") != NULL);
    CHECK_STR(json_get_str(block_of(msg, "text", 0), "text"), "cut");
    {
        /* a refused encrypted reasoning replay (omp 80ad1d6b2e): turns before the floor marker (and every turn of the
         * retrying request) replay no reasoning item; the floor turn and later ones keep theirs */
        json_t *hist = json_arr();
        json_push(hist, J("{\"role\":\"user\",\"content\":\"q1\"}"));
        json_push(hist, json_clone(msg));
        json_push(hist, J("{\"role\":\"user\",\"content\":\"q2\"}"));
        json_t *floor_turn = json_clone(msg);
        json_set_bool(floor_turn, "encryptedReasoningFloor", true);
        json_push(hist, floor_turn);
        json_push(hist, J("{\"role\":\"user\",\"content\":\"q3\"}"));
        ai_context_t ctx = {.messages = hist};
        json_t *in = oair_convert_input(&t.m, &ctx, 0);
        int reasoning_at = -1, n_reasoning = 0;
        json_t *it;
        json_arr_foreach(in, i, it) if (str_eq(json_get_str(it, "type"), "reasoning")) {
            n_reasoning++;
            reasoning_at = (int)i;
        }
        CHECK(n_reasoning == 1 && reasoning_at > 2);
        json_free(in);
        ctx.drop_encrypted_reasoning = true;
        in = oair_convert_input(&t.m, &ctx, 0);
        n_reasoning = 0;
        json_arr_foreach(in, i, it) n_reasoning += str_eq(json_get_str(it, "type"), "reasoning");
        CHECK(n_reasoning == 0);
        json_free(in);
        json_free(hist);
        CHECK(oair_refused_encrypted_reasoning("400 The encrypted content was not issued to this caller (code=invalid_encrypted_content)"));
        CHECK(oair_refused_encrypted_reasoning("reasoning `encrypted_content` has expired"));
        CHECK(oair_refused_encrypted_reasoning("gateway: Encrypted content could not be verified"));
        CHECK(!oair_refused_encrypted_reasoning("encrypted content\nwas not issued to this caller"));
        CHECK(!oair_refused_encrypted_reasoning("400 bad request"));
        CHECK(oair_refused_encrypted_reasoning("400 Encrypted reasoning was created for a different account or provider"));
    }
    json_free(msg);

    const char *sse3 = "data: {\"type\":\"response.failed\",\"response\":{\"status\":\"failed\",\"error\":{\"code\":\"server_error\",\"message\":\"boom\"}}}\n\n";
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, sse3, 4096);
    msg = oair_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "stopReason"), "error");
    CHECK_STR(json_get_str(msg, "errorMessage"), "server_error: boom");
    json_free(msg);

    const char *sse4 = "event: error\ndata: {\"type\":\"error\",\"code\":\"rate_limit_exceeded\",\"message\":\"slow down\"}\n\n";
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, sse4, 4096);
    msg = oair_stream_finish(st, rc, NULL);
    /* a throttle code is an in-band failure (createInBandProviderError): its status leads, the code follows */
    CHECK_STR(json_get_str(msg, "errorMessage"), "429 slow down (rate_limit_exceeded)");
    CHECK(json_get_int(msg, "errorStatus", 0) == 429);
    json_free(msg);

    const char *sse5 = "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"message\",\"id\":\"m\"}}\n\n";
    st = oair_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oair_stream_on_sse, st, sse5, 4096);
    msg = oair_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "stopReason"), "error");
    json_free(msg);
    json_free(t.raw);
}

/* ====================================================================== */

static void test_ollama(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"qwen3:8b\",\"api\":\"ollama-chat\",\"provider\":\"ollama\",\"reasoning\":true,\"image\":true,"
                   "\"baseUrl\":\"http://localhost:11434/api/\",\"maxTokens\":4096,\"compat\":{}}");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"what\"},{\"type\":\"image\",\"data\":\"QUJD\",\"mimeType\":\"image/png\"}]},"
                     "{\"role\":\"assistant\",\"api\":\"ollama-chat\",\"provider\":\"ollama\",\"model\":\"qwen3:8b\",\"stopReason\":\"toolUse\","
                     " \"content\":[{\"type\":\"thinking\",\"thinking\":\"t\"},{\"type\":\"toolCall\",\"id\":\"ollama:1:ls\",\"name\":\"ls\",\"arguments\":{\"d\":\".\"}}]},"
                     "{\"role\":\"toolResult\",\"toolCallId\":\"ollama:1:ls\",\"toolName\":\"ls\",\"content\":[{\"type\":\"text\",\"text\":\"a b\"}]}]");
    json_t *sys = J("[\"sys\"]"), *tools = J(TOOLS);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = EFFORT_XHIGH;
    json_t *p = ollama_build_request(&t.m, &ctx, &o);
    CHECK_STR(json_get_str(p, "think"), "high");
    CHECK(json_get_int(json_get(p, "options"), "num_predict", 0) == 4096);
    json_t *m = json_get(p, "messages");
    CHECK(json_len(m) == 4);
    CHECK_STR(json_get_str(json_at(m, 0), "role"), "system");
    CHECK_STR(json_sv(json_at(json_get(json_at(m, 1), "images"), 0)), "QUJD");
    CHECK(json_get(json_at(m, 2), "thinking") == NULL);
    CHECK_STR(json_get_str(json_get(json_get_obj(json_at(json_get(json_at(m, 2), "tool_calls"), 0), "function"), "arguments"), "d"), ".");
    CHECK_STR(json_get_str(json_at(m, 3), "role"), "tool");
    CHECK_STR(json_get_str(json_at(m, 3), "tool_name"), "ls");
    CHECK(json_len(json_get(p, "tools")) == 1);
    json_free(p);
    o.reasoning = EFFORT_OFF;
    o.disable_reasoning = true;
    p = ollama_build_request(&t.m, &ctx, &o);
    CHECK(json_get(p, "think") && !json_get_bool(p, "think", true));
    json_free(p);

    const char *nd =
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"\",\"thinking\":\"Hm\"},\"done\":false}\n"
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"\",\"thinking\":\"m.\"},\"done\":false}\n"
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"Ok \"},\"done\":false}\r\n"
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"function\":{\"name\":\"read\",\"arguments\":{\"path\":\"z\"}}}]},\"done\":false}\n"
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"\"},\"done\":true,\"done_reason\":\"stop\",\"prompt_eval_count\":30,\"prompt_eval_cached_count\":10,\"eval_count\":12}";
    size_t chunks[] = {1, 13, 100000};
    for (int ci = 0; ci < 3; ci++) {
        evlog_t l = {0};
        ollama_stream_t *st = ollama_stream_new(&t.m, on_ev, &l);
        int rc = 0;
        size_t n = strlen(nd);
        for (size_t off = 0; off < n && !rc; off += chunks[ci]) rc = ollama_stream_on_data(st, nd + off, MIN(chunks[ci], n - off));
        json_t *msg = ollama_stream_finish(st, rc, NULL);
        CHECK_STR(json_get_str(msg, "stopReason"), "toolUse");
        CHECK_STR(json_get_str(block_of(msg, "thinking", 0), "thinking"), "Hmm.");
        CHECK_STR(json_get_str(block_of(msg, "text", 0), "text"), "Ok ");
        json_t *tc = block_of(msg, "toolCall", 0);
        CHECK_STR(json_get_str(tc, "name"), "read");
        CHECK_STR(json_get_str(json_get(tc, "arguments"), "path"), "z");
        json_t *u = json_get(msg, "usage");
        CHECK(json_get_int(u, "input", -1) == 20 && json_get_int(u, "cacheRead", -1) == 10 && json_get_int(u, "output", -1) == 12);
        CHECK(l.counts[AI_EV_DONE] == 1);
        json_free(msg);
        evlog_free(&l);
    }
    ollama_stream_t *st = ollama_stream_new(&t.m, NULL, NULL);
    const char *bad = "{\"error\":\"model not found\"}\n";
    int rc = ollama_stream_on_data(st, bad, strlen(bad));
    json_t *msg = ollama_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "errorMessage"), "Ollama stream error: model not found");
    json_free(msg);
    st = ollama_stream_new(&t.m, NULL, NULL);
    const char *empty_len = "{\"message\":{\"content\":\"\"},\"done\":true,\"done_reason\":\"length\"}\n";
    rc = ollama_stream_on_data(st, empty_len, strlen(empty_len));
    msg = ollama_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "stopReason"), "error");
    json_free(msg);

    json_free(msgs);
    json_free(sys);
    json_free(tools);
    json_free(t.raw);
}


/* ---------- leaked-thinking healing (leaked-thinking-stream.ts, StreamMarkupHealing) ---------- */

/* event trace: "type idx [delta]" lines */
static void trace_ev(void *ud, const ai_event_t *ev) {
    sb_t *b = ud;
    sb_appendf(b, "%s", ai_event_name(ev->type));
    if (ev->content_index >= 0) sb_appendf(b, " %d", ev->content_index);
    if (ev->delta && ev->delta_len) sb_appendf(b, " %.*s", (int)ev->delta_len, ev->delta);
    sb_append(b, "|");
}

typedef enum { SRC_TEXT, SRC_THINK, SRC_SIG, SRC_TOOL, SRC_END } src_kind_t;
typedef struct {
    src_kind_t kind;
    const char *s;
} src_step_t;

/* drive the projector with an ai_builder as the provider; returns the healed message (owned) */
static json_t *project(const ai_model_t *m, const src_step_t *steps, sb_t *trace) {
    leaked_thinking_t *w = leaked_thinking_new(trace_ev, trace);
    ai_builder_t b;
    aib_init(&b, m, leaked_thinking_cb, w);
    aib_start(&b);
    for (const src_step_t *st = steps; st->kind != SRC_END; st++) {
        if (st->kind == SRC_TEXT) aib_text_delta(&b, st->s, strlen(st->s));
        else if (st->kind == SRC_THINK) aib_thinking_delta(&b, st->s, strlen(st->s));
        else if (st->kind == SRC_SIG) aib_set_thinking_signature(&b, st->s);
        else {
            aib_toolcall_start(&b, "call_1", st->s);
            aib_toolcall_delta(&b, "{}", 2);
        }
    }
    json_t *msg = leaked_thinking_finish(w, aib_finish(&b, "stop", NULL));
    leaked_thinking_free(w);
    aib_free(&b);
    return msg;
}

static void check_projection(const ai_model_t *m, const src_step_t *steps, const char *want_trace, const char *want_content) {
    sb_t tr = SB_INIT;
    json_t *msg = project(m, steps, &tr);
    CHECK_STR(sb_cstr(&tr), want_trace);
    char *c = json_dump(json_get(msg, "content"), 0);
    CHECK_STR(c, want_content);
    free(c);
    json_free(msg);
    sb_free(&tr);
}

static void test_leaked_thinking(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"compat\":{}}");
    /* a fence split across chunks becomes a thinking block live */
    check_projection(&t.m, (src_step_t[]){{SRC_TEXT, "<thi"}, {SRC_TEXT, "nk>abc</th"}, {SRC_TEXT, "ink>tail"}, {SRC_END, 0}},
                     "start|thinking_start 0|thinking_delta 0 abc|thinking_end 0|text_start 1|text_delta 1 tail|text_end 1|done|",
                     "[{\"type\":\"thinking\",\"thinking\":\"abc\"},{\"type\":\"text\",\"text\":\"tail\"}]");
    /* prefilled opener: only the close streams; the leading text block is re-projected in place */
    check_projection(&t.m, (src_step_t[]){{SRC_TEXT, "plan it"}, {SRC_TEXT, "</think>"}, {SRC_TEXT, "Answer"}, {SRC_END, 0}},
                     "start|text_start 0|text_delta 0 plan it|text_end 0|thinking_start 0|thinking_delta 0 plan it|thinking_end 0|"
                     "text_start 1|text_delta 1 Answer|text_end 1|done|",
                     "[{\"type\":\"thinking\",\"thinking\":\"plan it\"},{\"type\":\"text\",\"text\":\"Answer\"}]");
    /* a stray close after other content is dropped */
    check_projection(&t.m, (src_step_t[]){{SRC_TEXT, "<thinking>a</thinking>b</think>c"}, {SRC_END, 0}},
                     "start|thinking_start 0|thinking_delta 0 a|thinking_end 0|text_start 1|text_delta 1 b|text_delta 1 c|text_end 1|done|",
                     "[{\"type\":\"thinking\",\"thinking\":\"a\"},{\"type\":\"text\",\"text\":\"bc\"}]");
    /* a literal tag inside a code span stays visible; plain text passes through unchanged */
    check_projection(&t.m, (src_step_t[]){{SRC_TEXT, "use `<think>` ok"}, {SRC_END, 0}},
                     "start|text_start 0|text_delta 0 use |text_delta 0 `|text_delta 0 <think>`|text_delta 0  ok|text_end 0|done|",
                     "[{\"type\":\"text\",\"text\":\"use `<think>` ok\"}]");
    /* native thinking keeps its signature; held text is released before a tool call */
    check_projection(&t.m,
                     (src_step_t[]){{SRC_THINK, "native"}, {SRC_SIG, "sig1"}, {SRC_TEXT, "x <"}, {SRC_TOOL, "read"}, {SRC_END, 0}},
                     "start|thinking_start 0|thinking_delta 0 native|thinking_end 0|text_start 1|text_delta 1 x |text_delta 1 <|"
                     "text_end 1|toolcall_start 2|toolcall_delta 2 {}|toolcall_end 2|done|",
                     "[{\"type\":\"thinking\",\"thinking\":\"native\",\"thinkingSignature\":\"sig1\"},{\"type\":\"text\",\"text\":\"x <\"},"
                     "{\"type\":\"toolCall\",\"id\":\"call_1\",\"name\":\"read\",\"arguments\":{}}]");
    /* an unterminated leak ends as thinking */
    check_projection(&t.m, (src_step_t[]){{SRC_TEXT, "```thinking\nstill going"}, {SRC_END, 0}},
                     "start|thinking_start 0|thinking_delta 0 still going|thinking_end 0|done|",
                     "[{\"type\":\"thinking\",\"thinking\":\"still going\"}]");

    /* an error with empty content is forwarded as is */
    {
        sb_t tr = SB_INIT;
        leaked_thinking_t *w = leaked_thinking_new(trace_ev, &tr);
        ai_builder_t b;
        aib_init(&b, &t.m, leaked_thinking_cb, w);
        aib_start(&b);
        json_t *msg = leaked_thinking_finish(w, aib_finish(&b, "error", "boom"));
        CHECK_STR(sb_cstr(&tr), "start|error|");
        CHECK_STR(json_get_str(msg, "errorMessage"), "boom");
        CHECK(json_len(json_get(msg, "content")) == 0);
        json_free(msg);
        leaked_thinking_free(w);
        aib_free(&b);
        sb_free(&tr);
    }

    /* text_end finalizes its source block (omp 2c539891f8): a suffix and signature that arrive only there are projected,
     * and the block closes before the provider resumes */
    {
        sb_t tr = SB_INIT;
        leaked_thinking_t *w = leaked_thinking_new(trace_ev, &tr);
        json_t *partial = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"7919 is\"}]}");
        ai_event_t ev = {.type = AI_EV_START, .content_index = -1, .partial = partial};
        leaked_thinking_cb(w, &ev);
        ev = (ai_event_t){.type = AI_EV_TEXT_DELTA, .content_index = 0, .delta = "7919 is", .delta_len = 7, .partial = partial};
        leaked_thinking_cb(w, &ev);
        json_t *blk = json_at(json_get(partial, "content"), 0);
        json_set_str(blk, "text", "7919 is prime.");
        json_set_str(blk, "textSignature", "reply-sig");
        ev = (ai_event_t){.type = AI_EV_TEXT_END, .content_index = 0, .block = blk, .partial = partial};
        leaked_thinking_cb(w, &ev);
        CHECK_STR(sb_cstr(&tr), "start|text_start 0|text_delta 0 7919 is|text_delta 0  prime.|text_end 0|");
        json_t *msg = leaked_thinking_finish(w, json_clone(partial));
        char *c = json_dump(json_get(msg, "content"), 0);
        CHECK_STR(c, "[{\"type\":\"text\",\"text\":\"7919 is prime.\",\"textSignature\":\"reply-sig\"}]");
        free(c);
        json_free(msg);
        json_free(partial);
        leaked_thinking_free(w);
        sb_free(&tr);
    }

    /* the gate: official first-party endpoints are not wrapped */
    CHECK(!ai_reaches_official_endpoint(&t.m));
    tmodel_t off;
    model_init(&off, "{\"id\":\"gpt\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"compat\":{\"officialEndpoint\":true}}");
    CHECK(ai_reaches_official_endpoint(&off.m));
    json_free(off.raw);
    model_init(&off, "{\"id\":\"c\",\"api\":\"anthropic-messages\",\"provider\":\"anthropic\",\"compat\":{\"officialEndpoint\":true}}");
    unsetenv("ANTHROPIC_BASE_URL");
    CHECK(ai_reaches_official_endpoint(&off.m));
    setenv("ANTHROPIC_BASE_URL", "https://proxy.example.com/v1", 1); /* rerouted at request time */
    CHECK(!ai_reaches_official_endpoint(&off.m));
    setenv("ANTHROPIC_BASE_URL", "https://api.anthropic.com/v1/", 1);
    CHECK(ai_reaches_official_endpoint(&off.m));
    unsetenv("ANTHROPIC_BASE_URL");
    json_free(off.raw);

    /* StreamMarkupHealing in the chat-completions provider: healed thinking is the model's trace (summary:false),
     * dropped once explicit reasoning streamed */
    json_free(t.raw);
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"compat\":{\"streamMarkupHealingPattern\":\"thinking\"}}");
    const char *sse =
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"<thin\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"king>why</thinking>Hi\"}}]}\n\n"
        "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st, sse, 5);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    char *c = json_dump(json_get(msg, "content"), 0);
    CHECK_STR(c, "[{\"type\":\"thinking\",\"thinking\":\"why\",\"summary\":false},{\"type\":\"text\",\"text\":\"Hi\"}]");
    free(c);
    json_free(msg);
    sse = "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"real\"}}]}\n\n"
          "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"<think>leak</think>Hi\"}}]}\n\n"
          "data: {\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
          "data: [DONE]\n\n";
    st = oaic_stream_new(&t.m, NULL, NULL);
    rc = feed_sse(oaic_stream_on_sse, st, sse, 4096);
    msg = oaic_stream_finish(st, rc, NULL);
    c = json_dump(json_get(msg, "content"), 0);
    CHECK_STR(c, "[{\"type\":\"thinking\",\"thinking\":\"real\",\"thinkingSignature\":\"reasoning_content\",\"summary\":false},"
                 "{\"type\":\"text\",\"text\":\"Hi\"}]");
    free(c);
    json_free(msg);
    json_free(t.raw);
}

static char *q2(const char *s);

/* tryEnforceStrictSchema result as compact JSON plus the strict flag ("S:" strict, "N:" fallback); owned */
static char *strict_of(const char *in) {
    char *qi = q2(in);
    json_t *s = J(qi);
    bool st = false;
    json_t *r = ts_try_enforce_strict(s, &st);
    char *d = json_dump(r, 0), *out = xasprintf("%s%s", st ? "S:" : "N:", d);
    free(d);
    json_free(r);
    json_free(s);
    free(qi);
    return out;
}

static void check_strict(const char *in, const char *want, int line) {
    char *got = strict_of(in), *qw = q2(want);
    g_checks++;
    if (strcmp(got, qw)) {
        g_fail++;
        fprintf(stderr, "%s:%d: strict\n  got  %s\n  want %s\n", __FILE__, line, got, qw);
    }
    free(got);
    free(qw);
}
#define STRICT(in, want) check_strict(in, want, __LINE__)

static void check_ts(json_t *(*fn)(const json_t *), const char *in, const char *want, int line) {
    char *qi = q2(in), *qw = q2(want);
    json_t *s = J(qi), *w = J(qw), *r = fn(s);
    char *got = json_dump(r, 0), *exp = json_dump(w, 0);
    g_checks++;
    if (strcmp(got, exp)) {
        g_fail++;
        fprintf(stderr, "%s:%d: schema\n  got  %s\n  want %s\n", __FILE__, line, got, exp);
    }
    free(got);
    free(exp);
    json_free(r);
    json_free(s);
    json_free(w);
    free(qi);
    free(qw);
}
#define TS(fn, in, want) check_ts(fn, in, want, __LINE__)

/* omp's tool-schema pipeline (toolschema.c): upstream's cases from schema-strict-mode.test.ts, schema-normalization and
 * the draft/dereference/wire tests, with omp's key order (built by hand from omp's spreads and assignments) */
static void test_strict_schema(void) {
    /* draft-07 -> 2020-12 */
    TS(ts_upgrade_2020_12,
       "{'$schema':'http://json-schema.org/draft-07/schema#','type':'object','definitions':{'value':{'type':'string'}},"
       "'properties':{'value':{'$ref':'#%2Fdefinitions%2Fvalue'}},'required':['value']}",
       "{'$schema':'https://json-schema.org/draft/2020-12/schema','type':'object','$defs':{'value':{'type':'string'}},"
       "'properties':{'value':{'$ref':'#/$defs/value'}},'required':['value']}");
    TS(ts_upgrade_2020_12, "{'type':'array','items':[{'type':'string'},{'type':'number'}],'additionalItems':false}",
       "{'type':'array','prefixItems':[{'type':'string'},{'type':'number'}],'items':false}");
    TS(ts_upgrade_2020_12, "{'type':'object','properties':{'a':{'type':'string'}},'dependencies':{'a':['b'],'c':{'required':['d']}}}",
       "{'type':'object','properties':{'a':{'type':'string'}},'dependentRequired':{'a':['b']},'dependentSchemas':{'c':{'required':['d']}}}");
    TS(ts_upgrade_2020_12,
       "{'type':'object','properties':{'n':{'type':'string','nullable':true},'o':{'nullable':true,'properties':{}}}}",
       "{'type':'object','properties':{'n':{'type':['string','null']},'o':{'anyOf':[{'properties':{}},{'type':'null'}]}}}");
    TS(ts_upgrade_2020_12, "{'type':'object','properties':{'a':{'type':'string','enum':['x']}}}",
       "{'type':'object','properties':{'a':{'type':'string','enum':['x']}}}");
    /* local `$ref` pointers: percent-decoding, ~1 / ~0, malformed and external refs */
    strvec_t tok = {0};
    CHECK(ts_ref_tokens("#", &tok) && tok.n == 0);
    CHECK(ts_ref_tokens("#/$defs/a%252Fb%20~1~01%20%E7%A9%BA%0A", &tok) && tok.n == 2 && !strcmp(tok.v[0], "$defs") &&
          !strcmp(tok.v[1], "a%2Fb /~1 \xe7\xa9\xba\n"));
    strvec_free(&tok);
    CHECK(!ts_ref_tokens("#/$defs/%E0%A4%A", &tok) && !ts_ref_tokens("https://example.com/schema#/$defs/value", &tok));
    CHECK(!ts_ref_tokens("#$defs", &tok) && !ts_ref_tokens("#/$defs/%C0%80", &tok));
    strvec_push(&tok, "$defs");
    strvec_push(&tok, "a/b~ c\xe7\xa9\xba");
    char *f = ts_ref_format(&tok);
    CHECK_STR(f, "#/$defs/a~1b~0%20c%E7%A9%BA");
    free(f);
    strvec_free(&tok);
    /* dereferencing inlines local refs (siblings merged over the def) and drops the definition blocks */
    TS(ts_dereference,
       "{'type':'object','$defs':{'a%2Fb /~1 x':{'type':'string'},'':{'type':'integer'}},'properties':{'encoded':{'$ref':"
       "'#/$defs/a%252Fb%20~1~01%20x','description':'encoded'},'empty':{'$ref':'#/$defs/','description':'empty'},"
       "'ext':{'$ref':'https://example.com/s','description':'ext'}},'required':['encoded']}",
       "{'type':'object','properties':{'encoded':{'type':'string','description':'encoded'},'empty':{'type':'integer',"
       "'description':'empty'},'ext':{'$ref':'https://example.com/s','description':'ext'}},'required':['encoded']}");
    TS(ts_dereference, "{'type':'object','$defs':{'N':{'type':'object','properties':{'next':{'$ref':'#/$defs/N'}}}},"
                       "'properties':{'head':{'$ref':'#/$defs/N'}}}",
       "{'type':'object','properties':{'head':{'type':'object','properties':{'next':{}}}}}");
    /* MCP input schemas: $schema and nullable dropped, const and all-const unions as typed enums */
    TS(ts_mcp_normalize,
       "{'$schema':'http://json-schema.org/draft-07/schema#','type':'object','properties':{'mode':{'oneOf':[{'const':'a'},"
       "{'const':'b'}],'description':'m'},'fixed':{'const':5},'opt':{'type':'string','nullable':true},'mixed':{'anyOf':"
       "[{'const':1},{'const':null}]}},'required':['mode']}",
       "{'type':'object','properties':{'mode':{'enum':['a','b'],'type':'string','description':'m'},'fixed':{'enum':[5],"
       "'type':'number'},'opt':{'type':['string','null']},'mixed':{'enum':[1,null],'type':'number'}},'required':['mode']}");
    /* the wire pass: nullable scalar unions as type arrays, described const unions collapsed, bare enums typed, {} -> true */
    TS(ts_wire_schema,
       "{'type':'object','properties':{'g':{'anyOf':[{'type':'string','enum':['x','y'],'description':'guide'},{'type':'null'}],"
       "'default':null,'description':'guide'},'k':{'anyOf':[{'const':'a','description':'kind'},{'const':'b','description':"
       "'kind'}],'description':'kind'},'e':{'enum':[1,2]},'m':{}},'additionalProperties':{}}",
       "{'type':'object','properties':{'g':{'default':null,'description':'guide','enum':['x','y',null],'type':['string','null']},"
       "'k':{'description':'kind','type':'string','enum':['a','b']},'e':{'enum':[1,2],'type':'number'},'m':true},"
       "'additionalProperties':true}");
    /* omp 7a4fdc4204: a property named `properties` keeps its own property map */
    TS(ts_wire_schema,
       "{'type':'object','properties':{'properties':{'type':'object','properties':{},'additionalProperties':false},'$defs':"
       "{'type':'object','properties':{'properties':{}}}}}",
       "{'type':'object','properties':{'properties':{'type':'object','properties':{},'additionalProperties':false},'$defs':"
       "{'type':'object','properties':{'properties':true}}}}");
    TS(ts_wire_schema, "{'type':'object','properties':{'path /** where to look */':{'type':'string'}},'required':['path /** where to look */']}",
       "{'type':'object','properties':{'path':{'type':'string','description':'where to look'}},'required':['path']}");
    /* strict mode: non-structural keywords dropped, defaults folded into descriptions, type last, objects closed */
    STRICT("{'type':'object','properties':{'path':{'type':'string'},'limit':{'type':'integer','minimum':1,'maximum':200}},"
           "'additionalProperties':false}",
           "S:{'properties':{'path':{'anyOf':[{'type':'string'},{'type':'null'}]},'limit':{'anyOf':[{'type':'integer'},"
           "{'type':'null'}]}},'type':'object','additionalProperties':false,'required':['path','limit']}");
    STRICT("{'type':'object','properties':{'retries':{'type':'number','description':'retry count','default':3},'name':{'type':"
           "'string','format':'email','pattern':'^a'}},'required':['name']}",
           "S:{'properties':{'retries':{'anyOf':[{'type':'number'},{'type':'null'}],'description':'retry count (default: 3)'},"
           "'name':{'type':'string'}},'required':['retries','name'],'type':'object','additionalProperties':false}");
    STRICT("{'type':['string','null'],'enum':['javascript','python',null],'description':'guide'}",
           "S:{'anyOf':[{'enum':['javascript','python'],'type':'string'},{'enum':[null],'type':'null'}],'description':'guide'}");
    STRICT("{'type':'object','properties':{'guide':{'default':null,'description':'guide','enum':['javascript','python',null],"
           "'type':['string','null']}},'required':['guide'],'additionalProperties':false}",
           "S:{'properties':{'guide':{'anyOf':[{'enum':['javascript','python'],'type':'string'},{'enum':[null],'type':'null'}],"
           "'description':'guide (default: null)'}},'required':['guide'],'type':'object','additionalProperties':false}");
    /* 35e42d9e8a: an object whose shape comes from allOf or $ref stays strict, the shape inlined */
    STRICT("{'type':'object','properties':{'merged':{'type':'object','allOf':[{'type':'object','properties':{'a':{'type':"
           "'string'}},'required':['a'],'additionalProperties':false}]},'referenced':{'type':'object','$ref':'#/$defs/Shape'}},"
           "'required':['merged','referenced'],'additionalProperties':false,'$defs':{'Shape':{'type':'object','properties':"
           "{'a':{'type':'string'}},'required':['a'],'additionalProperties':false}}}",
           "S:{'properties':{'merged':{'properties':{'a':{'type':'string'}},'required':['a'],'type':'object',"
           "'additionalProperties':false},'referenced':{'properties':{'a':{'type':'string'}},'required':['a'],'type':'object',"
           "'additionalProperties':false}},'required':['merged','referenced'],'$defs':{'Shape':{'properties':{'a':{'type':"
           "'string'}},'required':['a'],'type':'object','additionalProperties':false}},'type':'object','additionalProperties':false}");
    /* a $ref with siblings is unravelled (siblings win); a bare $ref stays */
    STRICT("{'type':'object','$defs':{'Star':{'type':'object','properties':{'name':{'type':'string','description':'The name of the "
           "star.'}},'required':['name']}},'properties':{'largest_star':{'$ref':'#/$defs/Star','description':'The largest star in "
           "the galaxy.'},'foo':{'$ref':'#/$defs/Star'}},'required':['largest_star','foo']}",
           "S:{'$defs':{'Star':{'properties':{'name':{'description':'The name of the star.','type':'string'}},'required':['name'],"
           "'type':'object','additionalProperties':false}},'properties':{'largest_star':{'properties':{'name':{'description':"
           "'The name of the star.','type':'string'}},'required':['name'],'description':'The largest star in the galaxy.',"
           "'type':'object','additionalProperties':false},'foo':{'$ref':'#/$defs/Star'}},'required':['largest_star','foo'],"
           "'type':'object','additionalProperties':false}");
    /* single-entry allOf inlined with its keys winning; oneOf and unresolved refs stay (omp keeps them strict) */
    STRICT("{'type':'string','description':'outer','allOf':[{'description':'inner'}]}", "S:{'description':'inner','type':'string'}");
    STRICT("{'type':'object','properties':{'x':{'oneOf':[{'type':'string'}]}},'required':['x']}",
           "S:{'properties':{'x':{'oneOf':[{'type':'string'}]}},'required':['x'],'type':'object','additionalProperties':false}");
    /* nested pure unions splice into the parent; an optional union gains null at the end */
    STRICT("{'type':'object','properties':{'value':{'anyOf':[{'anyOf':[{'type':'string'},{'type':'number'}],'description':'inner "
           "union'},{'type':'boolean'}]},'opt':{'anyOf':[{'type':'string'},{'type':'number'}]}},'required':['value']}",
           "S:{'properties':{'value':{'anyOf':[{'type':'string'},{'type':'number'},{'type':'boolean'}],'description':'inner union'},"
           "'opt':{'anyOf':[{'type':'string'},{'type':'number'},{'type':'null'}]}},'required':['value','opt'],'type':'object',"
           "'additionalProperties':false}");
    /* enum / const roots get an inferred type; unrepresentable shapes fall back to the (upgraded) input */
    STRICT("{'enum':['draft','published']}", "S:{'enum':['draft','published'],'type':'string'}");
    STRICT("{'const':7}", "S:{'enum':[7],'type':'number'}");
    STRICT("{'enum':[1,'two',null]}", "N:{'enum':[1,'two',null]}");
    STRICT("{'const':{'a':1}}", "N:{'const':{'a':1}}");
    STRICT("{'type':'object'}", "N:{'type':'object'}");
    STRICT("{'type':'object','properties':{'meta':{'type':'object'}}}", "N:{'type':'object','properties':{'meta':{'type':'object'}}}");
    STRICT("{'type':'object','properties':{'xs':{'type':'array','items':true}},'required':['xs']}",
           "N:{'type':'object','properties':{'xs':{'type':'array','items':true}},'required':['xs']}");
    STRICT("{'type':'object','properties':{'a':{'anyOf':[true,{'type':'string'}]}}}",
           "N:{'type':'object','properties':{'a':{'anyOf':[true,{'type':'string'}]}}}");
    STRICT("{'type':'object','properties':{},'patternProperties':{'^x':{'type':'string'}}}",
           "N:{'type':'object','properties':{},'patternProperties':{'^x':{'type':'string'}}}");
    STRICT("{'type':'object','properties':{'empty':{'type':'object','properties':{}},'closed':{'type':'object',"
           "'additionalProperties':false}},'required':['empty','closed'],'additionalProperties':false}",
           "S:{'properties':{'empty':{'properties':{},'type':'object','additionalProperties':false,'required':[]},'closed':"
           "{'type':'object','additionalProperties':false,'properties':{},'required':[]}},'required':['empty','closed'],"
           "'type':'object','additionalProperties':false}");
    /* a recursive def with siblings is cut where it re-enters itself (omp's circular graph): non-strict */
    STRICT("{'type':'object','$defs':{'N':{'type':'object','properties':{'next':{'type':'object','properties':{'child':{'$ref':"
           "'#/$defs/N','description':'c'}}}}}},'properties':{'head':{'$ref':'#/$defs/N'}},'required':['head']}",
           "N:{'type':'object','$defs':{'N':{'type':'object','properties':{'next':{'type':'object','properties':{'child':{'$ref':"
           "'#/$defs/N','description':'c'}}}}}},'properties':{'head':{'$ref':'#/$defs/N'}},'required':['head']}");
    /* adaptSchemaForStrict without strict is the upgraded schema */
    json_t *s = J("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"nullable\":true}}}");
    bool eff = true;
    json_t *r = ts_adapt_for_strict(s, false, &eff);
    char *d = json_dump(r, 0);
    CHECK(!eff);
    CHECK_STR(d, "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":[\"string\",\"null\"]}}}");
    free(d);
    json_free(r);
    json_free(s);
}

/* JSON with single quotes for double quotes (test readability); owned */
static char *q2(const char *s) {
    char *d = xstrdup(s);
    for (char *p = d; *p; p++)
        if (*p == '\'') *p = '"';
    return d;
}

static void check_sanitized(const char *in, bool repair, const char *want, int line) {
    char *qi = q2(in), *qw = q2(want);
    json_t *s = J(qi), *w = J(qw);
    json_t *r = oai_responses_sanitize_schema(s, repair);
    char *got = json_dump(r, 0), *exp = json_dump(w, 0);
    g_checks++;
    if (strcmp(got, exp)) {
        g_fail++;
        fprintf(stderr, "%s:%d: sanitized\n  got  %s\n  want %s\n", __FILE__, line, got, exp);
    }
    free(got);
    free(exp);
    json_free(r);
    json_free(s);
    json_free(w);
    free(qi);
    free(qw);
}
#define SANITIZED(in, repair, want) check_sanitized(in, repair, want, __LINE__)

/* sanitizeSchemaForOpenAIResponses: upstream's cases (schema-normalization.test.ts, openai-codex.test.ts,
 * openai-array-tool-schema.test.ts), with omp's key order; omp e48b03993b, 008e054ba1, 35e42d9e8a */
static void test_responses_sanitizer(void) {
    /* object nodes get `properties`, a bare one says it is open; oneOf becomes anyOf; literals stay */
    SANITIZED("{'type':'object','properties':{'nested':{'type':'object'},'union':{'oneOf':[{'type':'object'}]}},"
              "'oneOf':[{'type':'object'}],'enum':[{'type':'object','oneOf':[{'const':'literal'}]}],"
              "'const':{'type':'object','oneOf':[{'const':'literal'}]},'default':{'type':'object'},'examples':[{'type':'object'}]}",
              false,
              "{'type':'object','properties':{'nested':{'type':'object','properties':{},'additionalProperties':true},"
              "'union':{'anyOf':[{'type':'object','properties':{},'additionalProperties':true}]}},"
              "'enum':[{'type':'object','oneOf':[{'const':'literal'}]}],'const':{'type':'object','oneOf':[{'const':'literal'}]},"
              "'default':{'type':'object'},'examples':[{'type':'object'}],"
              "'anyOf':[{'type':'object','properties':{},'additionalProperties':true}]}");
    SANITIZED("{'type':'object','properties':{'body':{'type':'string','contentSchema':{'type':'object'}}},"
              "'dependencies':{'body':{'type':'object'},'other':['body']}}",
              false,
              "{'type':'object','properties':{'body':{'type':'string','contentSchema':{'type':'object','properties':{},"
              "'additionalProperties':true}}},'dependencies':{'body':{'type':'object','properties':{},'additionalProperties':true},"
              "'other':['body']}}");
    SANITIZED("{'type':['object','null']}", false, "{'type':['object','null'],'properties':{},'additionalProperties':true}");
    /* lookarounds: pattern values dropped, patternProperties keys folded under '.*', property names untouched */
    SANITIZED("{'type':'object','properties':{'fileKey':{'type':'string','pattern':'^(?!undefined$|null$)'},"
              "'ending':{'type':'string','pattern':'(?<=/)node$'},'slug':{'type':'string','pattern':'^[a-z0-9_-]+$'},"
              "'literal':{'type':'string','pattern':'\\\\(?!literal'},'patternOnly':{'pattern':'^(?!bad$)'},"
              "'^(?!property-name)':{'type':'string'}},'patternProperties':{'^(?!secret_)':{'type':'string'},"
              "'(?<=/)node$':{'type':'string'},'^x-':{'type':'object'},'\\\\(?!literal':{'type':'string'}},"
              "'propertyNames':{'pattern':'^(?!invalid$)'}}",
              false,
              "{'type':'object','properties':{'fileKey':{'type':'string'},'ending':{'type':'string'},"
              "'slug':{'type':'string','pattern':'^[a-z0-9_-]+$'},'literal':{'type':'string','pattern':'\\\\(?!literal'},"
              "'patternOnly':true,'^(?!property-name)':{'type':'string'}},'patternProperties':{'.*':{'anyOf':[{'type':'string'},"
              "{'type':'string'}]},'^x-':{'type':'object','properties':{},'additionalProperties':true},"
              "'\\\\(?!literal':{'type':'string'}},'propertyNames':true}");
    /* an unescaped `[` inside a character class (#20137) */
    SANITIZED("{'type':'object','properties':{'nested':{'type':'string','pattern':'^[^[\\\\]]*$'},"
              "'escaped':{'type':'string','pattern':'^[^\\\\[\\\\]]*$'},'outside':{'type':'string','pattern':'^\\\\[[a-z]+\\\\]$'},"
              "'lookaheadLiteral':{'type':'string','pattern':'^[(?=]+$'}},'patternProperties':{'^[[]':{'type':'string'},"
              "'^\\\\[x\\\\]':{'type':'number'}}}",
              false,
              "{'type':'object','properties':{'nested':{'type':'string'},'escaped':{'type':'string','pattern':'^[^\\\\[\\\\]]*$'},"
              "'outside':{'type':'string','pattern':'^\\\\[[a-z]+\\\\]$'},'lookaheadLiteral':{'type':'string','pattern':'^[(?=]+$'}},"
              "'patternProperties':{'.*':{'type':'string'},'^\\\\[x\\\\]':{'type':'number'}}}");
    CHECK(oai_unsupported_regex("^[^[\\]]*$") && oai_unsupported_regex("(?<!a)b") && oai_unsupported_regex("a(?=b)"));
    CHECK(!oai_unsupported_regex("^[^\\[\\]]*$") && !oai_unsupported_regex("\\(?!x") && !oai_unsupported_regex("^[(?=]+$"));
    CHECK(!oai_unsupported_regex("(?:x)") && !oai_unsupported_regex("(?<name>x)") && !oai_unsupported_regex("trailing\\"));
    /* a non-array oneOf is kept verbatim; exclusive-required unions are left to provider handling */
    SANITIZED("{'type':'object','oneOf':{'type':'object'}}", false,
              "{'type':'object','oneOf':{'type':'object'},'properties':{},'additionalProperties':true}");
    SANITIZED("{'type':'object','properties':{'project':{'type':'string'},'paths':{'type':'array','items':{'type':'string'}}},"
              "'required':['project'],'anyOf':[{'required':['paths']},{'required':['scopes']}]}",
              false,
              "{'type':'object','properties':{'project':{'type':'string'},'paths':{'type':'array','items':{'type':'string'}}},"
              "'required':['project'],'anyOf':[{'required':['paths']},{'required':['scopes']}]}");
    /* `{}` is `true`; boolean and non-empty schemas stay */
    SANITIZED("{'type':'object','additionalProperties':{}}", false, "{'type':'object','additionalProperties':true,'properties':{}}");
    SANITIZED("{'type':'array','items':{}}", false, "{'type':'array','items':true}");
    SANITIZED("{'type':'object','properties':{'meta':{}},'required':['meta']}", false,
              "{'type':'object','properties':{'meta':true},'required':['meta']}");
    SANITIZED("{'anyOf':[{},{'type':'string'}]}", false, "{'anyOf':[true,{'type':'string'}]}");
    SANITIZED("{'type':'object','additionalProperties':{'type':'string'},'unevaluatedProperties':false}", false,
              "{'type':'object','additionalProperties':{'type':'string'},'unevaluatedProperties':false,'properties':{}}");
    /* 35e42d9e8a: a $ref or combinator supplies the shape, so the placeholder does not mark the node open */
    SANITIZED("{'type':'object','$ref':'#/$defs/x'}", false, "{'type':'object','$ref':'#/$defs/x','properties':{}}");
    SANITIZED("{'type':'object','allOf':[{'type':'object','properties':{'a':{'type':'string'}}}]}", false,
              "{'type':'object','allOf':[{'type':'object','properties':{'a':{'type':'string'}}}],'properties':{}}");
    /* Codex (openai-codex.test.ts): no-argument objects, lookarounds, patternProperties, nested classes */
    SANITIZED("{'type':'object'}", true, "{'type':'object','properties':{},'additionalProperties':true}");
    SANITIZED("{'type':'object','properties':{'fileKey':{'type':'string','pattern':'^(?!undefined$|null$)'}},"
              "'propertyNames':{'pattern':'^(?!undefined$|null$)'}}",
              true, "{'type':'object','properties':{'fileKey':{'type':'string'}},'propertyNames':true}");
    SANITIZED("{'type':'object','patternProperties':{'^(?!secret_)':{'type':'string'},'^public_':{'type':'string'}},"
              "'additionalProperties':false}",
              true,
              "{'type':'object','patternProperties':{'.*':{'type':'string'},'^public_':{'type':'string'}},"
              "'additionalProperties':false,'properties':{}}");
    /* Codex's open items for itemless arrays (and only for them), off with unevaluatedItems anywhere */
    static const char *const itemless[][2] = {
        {"{'type':'array'}", "{'type':'array','items':true}"},
        {"{'type':['array','null']}", "{'type':['array','null'],'items':true}"},
        {"{'type':'object','properties':{'listeners':{'type':'array'}}}",
         "{'type':'object','properties':{'listeners':{'type':'array','items':true}}}"},
        {"{'anyOf':[{'type':'array'},{'type':'null'}]}", "{'anyOf':[{'type':'array','items':true},{'type':'null'}]}"},
        {"{'type':'array','items':{'type':'array'}}", "{'type':'array','items':{'type':'array','items':true}}"},
        {"{'type':'array','prefixItems':[{'type':'string'}]}", "{'type':'array','prefixItems':[{'type':'string'}],'items':true}"},
        {"{'type':'array','prefixItems':[]}", "{'type':'array','prefixItems':[],'items':true}"},
        {"{'prefixItems':[{'type':'string'}]}", "{'prefixItems':[{'type':'string'}],'items':true}"},
        {"{'prefixItems':[]}", "{'prefixItems':[],'items':true}"},
    };
    for (size_t i = 0; i < ARRAY_LEN(itemless); i++) {
        SANITIZED(itemless[i][0], false, itemless[i][0]);
        SANITIZED(itemless[i][0], true, itemless[i][1]);
        SANITIZED(itemless[i][1], true, itemless[i][1]);
        char *qs = q2(itemless[i][1]);
        json_t *s = J(qs);
        bool st = true;
        json_t *r = ts_try_enforce_strict(s, &st);
        CHECK(!st); /* the open tail is not representable in strict mode */
        json_free(r);
        json_free(s);
        free(qs);
    }
    static const char *const kept[] = {"{'type':'array','items':true}", "{'type':'array','items':false}",
                                       "{'type':'array','prefixItems':[{'type':'string'}],'items':{'type':'number'}}",
                                       "{'type':'array','prefixItems':[],'items':false}",
                                       "{'type':'array','prefixItems':[{'type':'string'}],'unevaluatedItems':false}",
                                       ("{'type':'object','properties':{'closed':{'type':'array','allOf':[{'type':'array',"
                                        "'prefixItems':[{'type':'string'}]}],'unevaluatedItems':false},'open':{'type':'array',"
                                        "'prefixItems':[{'type':'string'}]}}}"),
                                       ("{'type':'string','enum':[{'type':'array'}],'const':{'type':'array'},"
                                        "'default':{'type':'array'},'examples':[{'type':'array'}]}")};
    for (size_t i = 0; i < ARRAY_LEN(kept); i++) SANITIZED(kept[i], true, kept[i]);
    SANITIZED("{'type':'object','$defs':{'unevaluatedItems':{'type':'string'}},'properties':{'unevaluatedItems':{'type':'string'},"
              "'listeners':{'type':'array'}}}",
              true,
              "{'type':'object','$defs':{'unevaluatedItems':{'type':'string'}},'properties':{'unevaluatedItems':{'type':'string'},"
              "'listeners':{'type':'array','items':true}}}");
    SANITIZED("{'type':'object','properties':{'listeners':{'type':'array'}},'const':{'unevaluatedItems':false}}", true,
              "{'type':'object','properties':{'listeners':{'type':'array','items':true}},'const':{'unevaluatedItems':false}}");
}

/* the Responses / Codex / Azure tool converters send sanitized parameters (an MCP lookaround pattern no longer 400s the
 * request); strict adaptation runs on the sanitized schema */
static void test_responses_tool_schemas(void) {
    static const char *const apis[] = {"openai-responses", "openai-codex-responses", "azure-openai-responses"};
    char *qt = q2("[{'name':'mcp__figma_get_design_context','description':'Get Figma design context','parameters':{'type':'object',"
                  "'properties':{'fileKey':{'type':'string','pattern':'^(?!undefined$|null$)'},'meta':{'type':'object'},"
                  "'mode':{'oneOf':[{'const':'a'},{'const':'b'}]}},'required':['fileKey']}}]");
    for (int v = 0; v < 3; v++) {
        tmodel_t t;
        char *mj = xasprintf("{\"id\":\"gpt-5.5\",\"api\":\"%s\",\"provider\":\"p1\",\"baseUrl\":\"https://example.test/v1\","
                             "\"compat\":{\"supportsStrictMode\":true}}",
                             apis[v]);
        model_init(&t, mj);
        free(mj);
        json_t *tools = J(qt), *msgs = J("[{\"role\":\"user\",\"content\":\"hi\",\"timestamp\":1}]");
        ai_context_t ctx = {.messages = msgs, .tools = tools};
        ai_stream_opts_t o;
        ai_stream_opts_init(&o);
        json_t *p = oair_build_request(&t.m, &ctx, &o);
        json_t *tool = json_at(json_get(p, "tools"), 0);
        char *got = json_dump(json_get(tool, "parameters"), 0);
        char *want = q2("{'type':'object','properties':{'fileKey':{'type':'string'},'meta':{'type':'object','properties':{},"
                        "'additionalProperties':true},'mode':{'anyOf':[{'const':'a'},{'const':'b'}]}},'required':['fileKey']}");
        CHECK_STR(got, want);
        /* the open `meta` object keeps the tool non-strict, as in omp */
        CHECK(!json_get_bool(tool, "strict", false));
        free(got);
        free(want);
        json_free(p);
        json_free(tools);
        json_free(msgs);
        json_free(t.raw);
    }
    free(qt);
}

/* a tool's own `strict` across routes on a strict-capable model: `true` and unset go strict where the route allows
 * (Codex only for `true`), `false` never does and is kept on the wire (omp MCPTool / TaskTool / generate_image) */
static void test_tool_strict_flags(void) {
    char *qt = q2("[{'name':'a','description':'','parameters':{'type':'object','properties':{'x':{'type':'string','description':"
                  "'d','default':'v'}},'required':['x']},'strict':true},{'name':'b','description':'','parameters':{'type':"
                  "'object','properties':{'x':{'type':'string','description':'d','default':'v'}},'required':['x']}},{'name':'c',"
                  "'description':'','parameters':{'type':'object','properties':{'x':{'type':'string','description':'d','default':"
                  "'v'}},'required':['x']},'strict':false}]");
    char *strict_form = q2("{'properties':{'x':{'description':'d (default: v)','type':'string'}},'required':['x'],'type':'object',"
                           "'additionalProperties':false}");
    char *plain_form = q2("{'type':'object','properties':{'x':{'type':'string','description':'d','default':'v'}},'required':['x']}");
    /* per api: the flag each of a / b / c gets ("T" true, "F" false, "-" absent); "T" also means the strict form */
    static const struct {
        const char *api, *want;
    } routes[] = {{"openai-completions", "TTF"}, {"openai-responses", "TTF"}, {"openai-codex-responses", "T-F"},
                  {"azure-openai-responses", "FFF"}};
    for (size_t r = 0; r < ARRAY_LEN(routes); r++) {
        tmodel_t t;
        char *mj = xasprintf("{\"id\":\"gpt-5.5\",\"api\":\"%s\",\"provider\":\"p1\",\"reasoning\":false,\"baseUrl\":"
                             "\"https://example.test/v1\",\"compat\":{\"supportsStrictMode\":true}}",
                             routes[r].api);
        model_init(&t, mj);
        free(mj);
        json_t *tools = J(qt), *msgs = J("[{\"role\":\"user\",\"content\":\"hi\",\"timestamp\":1}]");
        ai_context_t ctx = {.messages = msgs, .tools = tools};
        ai_stream_opts_t o;
        ai_stream_opts_init(&o);
        bool cc = !strcmp(routes[r].api, "openai-completions");
        json_t *p = cc ? oaic_build_request(&t.m, &ctx, &o) : oair_build_request(&t.m, &ctx, &o);
        for (size_t i = 0; i < 3; i++) {
            json_t *w = json_at(json_get(p, "tools"), i);
            if (cc) w = json_get_obj(w, "function");
            const json_t *st = json_get(w, "strict");
            char got = !st ? '-' : json_is_bool(st) && st->u.b ? 'T' : 'F';
            char *params = json_dump(json_get(w, "parameters"), 0);
            g_checks++;
            if (got != routes[r].want[i] || strcmp(params, got == 'T' ? strict_form : plain_form)) {
                g_fail++;
                fprintf(stderr, "%s:%d: %s tool %zu: strict %c (want %c), parameters %s\n", __FILE__, __LINE__, routes[r].api, i,
                        got, routes[r].want[i], params);
            }
            free(params);
        }
        json_free(p);
        json_free(tools);
        json_free(msgs);
        json_free(t.raw);
    }
    free(qt);
    free(strict_form);
    free(plain_form);
}

/* ---------- transport retry helpers (fetch-retry.ts, retry-after.ts, retryable.ts) ---------- */

/* omp bd075c82b9 / 85cda980cc: the host's affinity header (any name) mirrors the normalized prompt-cache key, none
 * when retention is off */
static void test_prompt_cache_session_header(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"fal\","
                   "\"compat\":{\"promptCacheSessionHeader\":\"x-session-id\"}}");
    ai_stream_opts_t o = {.session_id = "sess-1"};
    http_headers_t h = {0};
    oai_apply_prompt_cache_session_header(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-session-id"), "sess-1");
    http_headers_free(&h);
    o.prompt_cache_key = "shared-key";
    oai_apply_prompt_cache_session_header(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-session-id"), "shared-key");
    http_headers_free(&h);
    o.prompt_cache_key = NULL;
    o.session_id = "0123456789012345678901234567890123456789012345678901234567890123456789";
    oai_apply_prompt_cache_session_header(&h, &t.m, &o);
    CHECK(str_starts(http_headers_get(&h, "x-session-id"), "pc_"));
    http_headers_free(&h);
    o.cache_retention = "none";
    oai_apply_prompt_cache_session_header(&h, &t.m, &o);
    CHECK(!http_headers_get(&h, "x-session-id"));
    http_headers_free(&h);
    json_free(t.raw);
}

/* omp 246aaec28e: OpenAI-compatible requests omit top_k unless the route advertises it (compat.samplingParameters) */
static void test_sampling_parameters(void) {
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.temperature = 0.5;
    o.top_k = 40;
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"gw\"}");
    json_t *p = oaic_build_request(&t.m, &ctx, &o);
    CHECK(json_get(p, "temperature") && !json_get(p, "top_k"));
    json_free(p);
    json_free(t.raw);
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"gw\","
                   "\"compat\":{\"samplingParameters\":[\"top_k\"]}}");
    p = oaic_build_request(&t.m, &ctx, &o);
    CHECK(!json_get(p, "temperature") && json_get_int(p, "top_k", 0) == 40);
    json_free(p);
    json_free(t.raw);
    json_free(msgs);
}

static void test_retry_hints(void) {
    http_headers_t h = {0};
    CHECK(ai_extract_retry_hint(NULL, NULL) == -1);
    http_headers_set(&h, "retry-after-ms", "0");
    CHECK(ai_extract_retry_hint(&h, NULL) == 0); /* retry now */
    CHECK(ai_retry_after_from_headers(&h) == -1); /* no " retry-after-ms=" suffix for a non-positive hint */
    http_headers_set(&h, "retry-after-ms", "1500");
    CHECK(ai_extract_retry_hint(&h, NULL) == 1500);
    CHECK(ai_retry_after_from_headers(&h) == 1500);
    http_headers_free(&h);
    http_headers_set(&h, "retry-after", "2");
    http_headers_set(&h, "x-ratelimit-reset-ms", "7000");
    CHECK(ai_extract_retry_hint(&h, NULL) == 2000);       /* first header source wins */
    CHECK(ai_retry_after_from_headers(&h) == 7000);       /* longest header timing */
    http_headers_free(&h);
    CHECK(ai_extract_retry_hint(NULL, "Please retry in 250ms") == 250);
    CHECK(ai_extract_retry_hint(NULL, "{\"retryDelay\": \"34.5s\"}") == 34500);
    CHECK(ai_extract_retry_hint(NULL, "Rate limited, try again in ~5 min.") == 300000);
    CHECK(ai_extract_retry_hint(NULL, "Your quota will reset after 1h2m3s") == 3723000);
    CHECK(ai_extract_retry_hint(NULL, "Resets in 2hr 15min") == 8100000);
    /* omp 0a23d7c13d, 06509b9138: every unit of a stated wait adds up; retry advice competes with structured quota timing */
    CHECK(ai_extract_retry_hint(NULL, "Please try again in 6m50.832s.") == 410832);
    CHECK(ai_extract_retry_hint(NULL, "Please retry in 1h28m19s") == 5299000);
    CHECK(ai_extract_retry_hint(NULL, "limit resets in 9d 7h") == 802800000);
    CHECK(ai_extract_retry_hint(NULL, "try again in 1 minute, 30 seconds") == 90000);
    CHECK(ai_extract_retry_hint(NULL, "\"quotaResetDelay\": \"5s\" Resets in 2hr 15min") == 5000);
    CHECK(ai_extract_retry_hint(NULL, "try again in 12s") == 12000);
    /* Cloud Code Assist quota formats (omp e482002caf, 6d091aba7f): "Resets in 71h48m47s", "quotaResetDelay" (with
     * millisecond units), and the absolute "quotaResetTimeStamp" */
    CHECK(ai_extract_retry_hint(NULL, "Individual quota reached. Resets in 71h48m47s.") == 258527000);
    CHECK(ai_extract_retry_hint(NULL, "{\"quotaResetDelay\": \"17h48m25.5s\"}") == 64105500);
    CHECK(ai_extract_retry_hint(NULL, "{\"quotaResetDelay\":\"835ms\"}") == 835);
    CHECK(ai_extract_retry_hint(NULL, "{\"quotaResetDelay\": \"5mx\"}") == -1);
    /* omp 3efa3bab9e: structured Go durations win over earlier display text; fractional ms floor */
    CHECK(ai_extract_retry_hint(NULL, "{\"metadata\":{\"quotaResetDelay\":\"835.150299ms\"}}") == 835);
    {
        static const struct { const char *d; int64_t ms; } gd[] = {{"30m", 1800000}, {"1h", 3600000}, {"1.5h", 5400000}, {"1h30m", 5400000}};
        for (size_t i = 0; i < sizeof gd / sizeof gd[0]; i++) {
            char body[300];
            snprintf(body, sizeof body,
                     "Cloud Code Assist API error (429): {\"error\":{\"status\":\"RESOURCE_EXHAUSTED\",\"message\":\"Resets in "
                     "3h0m0s.\",\"details\":[{\"metadata\":{\"quotaResetDelay\":\"%s\"}}]}}",
                     gd[i].d);
            CHECK(ai_extract_retry_hint(NULL, body) == gd[i].ms);
        }
    }
    {
        time_t future = time(NULL) + 7200;
        char stamp[40], body[120];
        strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", gmtime(&future));
        /* omp 8203466db6 dropped the Cloud Code Assist quotaResetTimeStamp grammar with the transport */
        snprintf(body, sizeof body, "{\"quotaResetTimeStamp\": \"%s\"}", stamp);
        CHECK(ai_extract_retry_hint(NULL, body) == -1);
        /* omp 26d85a648d: "rests until <ISO-8601>" (af2af97a7c: not "resets until" / "resets at") */
        snprintf(body, sizeof body, "429 rests until %s (quota)", stamp);
        int64_t wait_ms = ai_extract_retry_hint(NULL, body);
        CHECK(wait_ms > 7100000 && wait_ms <= 7200000);
        snprintf(body, sizeof body, "429 resets until %s (quota)", stamp);
        CHECK(ai_extract_retry_hint(NULL, body) == -1);
        snprintf(body, sizeof body, "429 resets at %s (quota)", stamp);
        CHECK(ai_extract_retry_hint(NULL, body) == -1);
        time_t past = time(NULL) - 60;
        strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", gmtime(&past));
        snprintf(body, sizeof body, "429 rests until %s (quota)", stamp);
        CHECK(ai_extract_retry_hint(NULL, body) == -1);
    }
    /* omp 6d091aba7f: QUOTA_RESET_PATTERN takes ms as well as s, and covers "resets in" and quotaResetDelay */
    CHECK(ai_extract_retry_hint(NULL, "{\"quotaResetDelay\": \"835ms\"}") == 835);
    CHECK(ai_extract_retry_hint(NULL, "{\"quotaResetDelay\": \"17h48m25.5s\"}") == 64105500);
    CHECK(ai_extract_retry_hint(NULL, "Resets in 71h48m47s") == 258527000);
    CHECK(ai_extract_retry_hint(NULL, "quota will reset after 10ms") == 10);
    CHECK(ai_extract_retry_hint(NULL, "reset after 2m5ms") == 120005);
    CHECK(ai_extract_retry_hint(NULL, "limit will reset in 3 days") == 3 * 86400000LL);
    CHECK(ai_extract_retry_hint(NULL, "429 slow down retry-after-ms=98497") == 98497);
    CHECK(ai_extract_retry_hint(NULL, "try again in 2s, or reset after 10s") == 10000); /* longest wins */
    CHECK(ai_extract_retry_hint(NULL, "retry-after: 0") == 0);
    CHECK(ai_extract_retry_hint(NULL, "try again later") == -1);
    /* omp f6e538d695 / 09916d422f: body retry-after as an HTTP date (IMF, RFC 850, asctime) or ISO stamp, every label
     * considered, delimited values only */
    {
        static const struct {
            const char *body;
            int64_t at;
        } dates[] = {
            {"429 Too Many Requests; Retry-After: Wed, 21 Oct 2099 07:28:00 GMT; request-id=abc", 4096250880000LL},
            {"Retry-After: Sunday, 06-Nov-2099 08:49:37 GMT", 4097638177000LL},
            {"Retry-After: Sun Nov  6 08:49:37 2099", 4097638177000LL},
            {"{\"error\":\"rate_limited\",\"retry-after\":\"Wed, 21 Oct 2099 07:28:00 GMT\"}", 4096250880000LL},
            {"Rate limited (retry-after: 2099-10-21 07:28:00Z)", 4096250880000LL},
        };
        for (size_t i = 0; i < sizeof dates / sizeof dates[0]; i++) {
            int64_t d = ai_extract_retry_hint(NULL, dates[i].body) - (dates[i].at - now_ms());
            CHECK(d > -1000 && d < 1000);
        }
        http_headers_set(&h, "retry-after", "Sun Nov  6 08:49:37 2099");
        int64_t d = ai_extract_retry_hint(&h, NULL) - (4097638177000LL - now_ms());
        CHECK(d > -1000 && d < 1000);
        http_headers_free(&h);
    }
    CHECK(ai_extract_retry_hint(NULL, "429 Too Many Requests. Retry-After: Wed, 21 Oct 2020 07:28:00 GMT") == 0);
    CHECK(ai_extract_retry_hint(NULL, "429 quota exceeded. reset in 5 minutes; Retry-After: Wed, 21 Oct 2020 07:28:00 GMT") == 300000);
    CHECK(ai_extract_retry_hint(NULL, "Rate limited (retry-after=60)") == 60000);
    CHECK(ai_extract_retry_hint(NULL, "{\"error\":\"rate_limited\",\"retry-after\":\"60\"}") == 60000);
    CHECK(ai_extract_retry_hint(NULL, "{\"error\":\"rate_limited\",\"retry-after\":\"\"}") == -1);
    CHECK(ai_extract_retry_hint(NULL, "Retry-After:\n500") == -1);
    CHECK(ai_extract_retry_hint(NULL, "retry-after: 30-60") == -1);
    /* omp 8c4e1d700c / 318a2d2481: hours-and-minutes remainders in words, a whole-hour compound kept */
    CHECK(ai_extract_retry_hint(NULL, "Your limit will reset in 9 hours 45 minutes") == (9 * 60 + 45) * 60000LL);
    CHECK(ai_extract_retry_hint(NULL, "Your limit will reset in 1 hour 1 minute") == 61 * 60000LL);
    CHECK(ai_extract_retry_hint(NULL, "Your limit will reset in 20 hours 0 minutes") == 20 * 3600000LL);
    /* isProviderRetryableError */
    CHECK(ai_provider_retryable_error("503 try again later", 0));
    CHECK(ai_provider_retryable_error("429 Rate limit exceeded for mock-flaky", 0));
    CHECK(ai_provider_retryable_error("connection closed before response", 0));
    CHECK(!ai_provider_retryable_error("400 bad things", 0));
    CHECK(!ai_provider_retryable_error("401 invalid api key", 0));
    CHECK(!ai_provider_retryable_error("429 You exceeded your current quota: insufficient_quota", 0));
    CHECK(!ai_provider_retryable_error("content_filter blocked", 0));
    /* omp 89ed25a16a: a usage-policy verdict on the prompt is never replayed, even under a 5xx */
    CHECK(!ai_provider_retryable_error("500 Invalid prompt: your prompt was flagged as potentially violating our usage policy.", 500));
    CHECK(ai_prompt_policy_refusal("Your prompt was flagged as potentially violating our usage policy"));
    CHECK(!ai_prompt_policy_refusal("your prompt was flagged as potentially violating our usage policyx"));
    /* omp 7f5e4b9229: a relay's upstream HTTP/2 stream failure is a transport drop */
    CHECK(ai_provider_retryable_error("upstream_http2_stream_error: Upstream HTTP/2 stream failed", 0));
}

typedef struct {
    const ai_model_t *m;
    int calls;
    const char *const *script; /* per attempt: NULL = empty stop, "!<msg>" = error, else text */
} fake_attempt_t;

static json_t *fake_attempt(void *self, ai_event_cb cb, void *ud) {
    fake_attempt_t *f = self;
    const char *step = f->script[f->calls++];
    ai_builder_t b;
    aib_init(&b, f->m, cb, ud);
    aib_start(&b);
    json_t *msg;
    /* "!!": an HTTP error the transport already retried (transportExhaustedMessages) */
    if (step && step[0] == '!' && step[1] == '!') {
        ai_mark_transport_exhausted();
        msg = aib_finish(&b, "error", step + 2);
    } else if (step && step[0] == '!') msg = aib_finish(&b, "error", step + 1);
    else {
        if (step) aib_text_delta(&b, step, strlen(step));
        msg = aib_finish(&b, "stop", NULL);
    }
    aib_free(&b);
    return msg;
}

static void test_replay_safe(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m1\",\"api\":\"openai-completions\",\"provider\":\"test\",\"compat\":{}}");
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    /* a retryable provider error before any output is replayed once; the consumer sees one clean attempt */
    const char *s1[] = {"!503 try again later", "hello"};
    fake_attempt_t f = {&t.m, 0, s1};
    evlog_t l = {0};
    int64_t t0 = mono_ms();
    json_t *msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 1);
    CHECK(f.calls == 2 && mono_ms() - t0 >= 450);
    CHECK_STR(json_get_str(msg, "stopReason"), "stop");
    CHECK(l.counts[AI_EV_START] == 1 && l.counts[AI_EV_ERROR] == 0 && l.counts[AI_EV_DONE] == 1);
    CHECK_STR(sb_cstr(&l.text), "hello");
    json_free(msg);
    evlog_free(&l);
    /* the budget is one retry: a second failure surfaces */
    const char *s2[] = {"!503 a", "!503 b"};
    f = (fake_attempt_t){&t.m, 0, s2};
    memset(&l, 0, sizeof l);
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 1);
    CHECK(f.calls == 2 && l.counts[AI_EV_START] == 1 && l.counts[AI_EV_ERROR] == 1);
    CHECK_STR(json_get_str(msg, "errorMessage"), "503 b");
    json_free(msg);
    evlog_free(&l);
    /* an HTTP 503 the transport exhausted is not replayed; an in-band 503 inside a 200 stream is (omp 7c6642a39d) */
    const char *s2b[] = {"!!503 service unavailable", "hello"};
    f = (fake_attempt_t){&t.m, 0, s2b};
    memset(&l, 0, sizeof l);
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 1);
    CHECK(f.calls == 1 && l.counts[AI_EV_ERROR] == 1);
    json_free(msg);
    evlog_free(&l);
    /* terminal 4xx errors are never replayed */
    const char *s3[] = {"!400 bad request"};
    f = (fake_attempt_t){&t.m, 0, s3};
    memset(&l, 0, sizeof l);
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 1);
    CHECK(f.calls == 1 && l.counts[AI_EV_ERROR] == 1);
    json_free(msg);
    evlog_free(&l);
    /* a benign empty completion is retried; acceptEmptyResponse turns that off */
    const char *s4[] = {NULL, "late"};
    f = (fake_attempt_t){&t.m, 0, s4};
    memset(&l, 0, sizeof l);
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 0);
    CHECK(f.calls == 2 && l.counts[AI_EV_START] == 1);
    CHECK_STR(sb_cstr(&l.text), "late");
    json_free(msg);
    evlog_free(&l);
    o.accept_empty_response = true;
    f = (fake_attempt_t){&t.m, 0, s4};
    memset(&l, 0, sizeof l);
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, on_ev, &l, true, 0);
    CHECK(f.calls == 1 && l.counts[AI_EV_DONE] == 1);
    json_free(msg);
    evlog_free(&l);
    /* no event callback (ai_complete without the stream watchdog): held events and the retry are still handled */
    o.accept_empty_response = false;
    f = (fake_attempt_t){&t.m, 0, s1};
    msg = ai_replay_safe_stream(fake_attempt, &f, &o, NULL, NULL, true, 1);
    CHECK(f.calls == 2);
    CHECK_STR(json_get_str(msg, "stopReason"), "stop");
    json_free(msg);
    json_free(t.raw);
}

/* omp f54745ac23: the Codex client version tracks npm through a record in the agent dir, never below the pin */
static void test_codex_client_version(void) {
    setenv("OMC_PROVIDER_URL_REWRITE", "https://registry.npmjs.org=http://127.0.0.1:1", 1); /* never the real registry */
    setenv("PI_AI_CODEX_CLIENT_VERSION", "9.8.7", 1);
    CHECK_STR(ai_codex_client_version(), "9.8.7");
    unsetenv("PI_AI_CODEX_CLIENT_VERSION");
    CHECK(ai_codex_semver_cmp("0.170.0", "0.169.0") > 0);
    CHECK(ai_codex_semver_cmp("0.99.0", "0.169.0") < 0);
    CHECK(!ai_codex_semver_valid("0.170.0-alpha.1"));
    CHECK(!ai_codex_semver_valid("1.2"));
    const char *dir = omc_agent_dir();
    fs_mkdir_p(dir, 0755);
    char *path = omc_agent_path("codex-client-version.json");
    struct {
        const char *version, *want;
    } cases[] = {{"0.200.1", "0.200.1"}, {"0.100.0", CODEX_CLIENT_VERSION_PIN}, {"0.300.0-beta", CODEX_CLIENT_VERSION_PIN}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *rec = xasprintf("{\"version\":\"%s\",\"checkedAt\":%lld}", cases[i].version, (long long)now_ms());
        fs_write(path, rec, strlen(rec));
        free(rec);
        ai_codex_client_version_reset_for_tests();
        CHECK_STR(ai_codex_client_version(), cases[i].want);
    }
    /* fixed for the life of the process */
    static const char NEWER[] = "{\"version\":\"0.400.0\",\"checkedAt\":1}";
    fs_write(path, NEWER, sizeof NEWER - 1);
    CHECK_STR(ai_codex_client_version(), CODEX_CLIENT_VERSION_PIN);
    unlink(path);
    free(path);
    ai_codex_client_version_reset_for_tests();
    setenv("PI_AI_CODEX_CLIENT_VERSION", CODEX_CLIENT_VERSION_PIN, 1);
}

/* omp 6c57f9091e: codex-rs routing fields lead the body, the rest keeps its order */
static void test_codex_routing_order(void) {
    json_t *b = json_parse_str("{\"input\":[1],\"instructions\":\"x\",\"stream\":true,\"tools\":[],\"service_tier\":\"priority\","
                               "\"model\":\"gpt-6-luna\",\"store\":false}");
    oair_codex_routing_fields_first(b);
    char *d = json_dump(b, 0);
    CHECK_STR(d, "{\"model\":\"gpt-6-luna\",\"stream\":true,\"service_tier\":\"priority\",\"input\":[1],\"instructions\":\"x\","
                 "\"tools\":[],\"store\":false}");
    free(d);
    json_free(b);
}

/* applyToolSchemaFlavor (omp b0e156fe54): Copilot Gemini takes Google's dialect, Moonshot/Kimi hosts MFJS */
/* omp e459aa5092, af60ace449: which wire message a gateway's prefix-binding 400 names */
static void test_refused_message_index(void) {
    json_t *m = J("[{\"role\":\"system\",\"content\":\"s\"},{\"role\":\"user\",\"content\":\"a\"},"
                  "{\"role\":\"assistant\",\"reasoning_details\":[{\"signature\":\"s1\"}]},"
                  "{\"role\":\"tool\",\"content\":\"r\"},{\"role\":\"user\",\"content\":\"b\"},"
                  "{\"role\":\"assistant\",\"reasoning_details\":[{\"data\":\"d\"}]},{\"role\":\"assistant\",\"content\":\"x\"}]");
    CHECK(oaic_refused_message_index(m, "messages.1.content.0: Invalid `signature` in `thinking` block") == 2);
    CHECK(oaic_refused_message_index(m, "messages.3.content.0: Invalid") == 5);
    CHECK(oaic_refused_message_index(m, "messages.2.content.0: Invalid") == 0); /* no assistant message */
    CHECK(oaic_refused_message_index(m, "Invalid `signature`") == 0);
    json_free(m);
}

/* a router row records the model that served the turn, a Nexus one under its public name (omp 1ebc5a9505) */
static void test_router_upstream_model(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"auto\",\"api\":\"openai-completions\",\"provider\":\"fireworks-nexus\",\"compat\":{\"modelRouter\":true}}");
    oaic_stream_t *st = oaic_stream_new(&t.m, NULL, NULL);
    int rc = feed_sse(oaic_stream_on_sse, st,
                      "data: {\"id\":\"c\",\"model\":\"accounts/fireworks/models/kimi-k3p1-pro\",\"choices\":[{\"index\":0,\"delta\":"
                      "{\"content\":\"hi\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n", 4096);
    json_t *msg = oaic_stream_finish(st, rc, NULL);
    CHECK_STR(json_get_str(msg, "upstreamModel"), "kimi-k3.1-pro");
    json_free(msg);
    json_free(t.raw);
}

static void test_tool_schema_flavors(void) {
    const char *tool = "[{\"name\":\"t\",\"description\":\"d\",\"parameters\":{\"type\":\"object\",\"properties\":{"
                       "\"v\":{\"type\":[\"string\",\"array\"],\"items\":{\"type\":\"string\"},\"minLength\":2},"
                       "\"k\":{\"oneOf\":[{\"const\":\"a\"},{\"const\":\"b\"}]},"
                       "\"u\":{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"number\"}]},"
                       "\"n\":{\"type\":[\"integer\",\"null\"],\"title\":\"N\",\"default\":3},"
                       "\"x\":{\"enum\":[1,{\"a\":1}]},"
                       "\"c\":{\"const\":7},"
                       "\"no\":{\"not\":{\"enum\":[1,2]}}},\"required\":[\"v\"]}}]";
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"hi\"}]");
    json_t *tools = J(tool);
    ai_context_t ctx = {.messages = msgs, .tools = tools};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);

    tmodel_t g;
    model_init(&g, "{\"id\":\"gemini-3.1-pro-preview\",\"api\":\"openai-completions\",\"provider\":\"github-copilot\","
                   "\"maxTokens\":8192,\"compat\":{\"toolSchemaFlavor\":\"google\",\"supportsStrictMode\":false}}");
    json_t *p = oaic_build_request(&g.m, &ctx, &o);
    json_t *props = json_get_obj(json_get_obj(json_get_obj(json_at(json_get(p, "tools"), 0), "function"), "parameters"),
                                 "properties");
    json_t *v = json_get_obj(props, "v");
    CHECK(json_get(v, "type") == NULL);
    CHECK(json_len(json_get(v, "anyOf")) == 2);
    CHECK_STR(json_get_str(json_at(json_get(v, "anyOf"), 1), "type"), "array");
    CHECK(json_get_bool(json_get_obj(props, "n"), "nullable", false));
    CHECK_STR(json_get_str(json_get_obj(props, "n"), "type"), "integer");
    CHECK(json_get(json_get_obj(props, "no"), "not") == NULL); /* a non-string enum under `not` is unrepresentable */
    CHECK(json_get(json_get_obj(props, "c"), "enum") == NULL);  /* Google enums are strings only */
    json_free(p);
    json_free(g.raw);

    tmodel_t k;
    model_init(&k, "{\"id\":\"kimi-k3\",\"api\":\"openai-completions\",\"provider\":\"moonshot\","
                   "\"maxTokens\":8192,\"compat\":{\"toolSchemaFlavor\":\"moonshot-mfjs\",\"supportsStrictMode\":false}}");
    p = oaic_build_request(&k.m, &ctx, &o);
    json_t *params = json_get_obj(json_get_obj(json_at(json_get(p, "tools"), 0), "function"), "parameters");
    props = json_get_obj(params, "properties");
    CHECK(json_get(params, "propertyOrdering") == NULL);
    v = json_get_obj(props, "v");
    CHECK(json_len(json_get(v, "anyOf")) == 2);
    CHECK(json_get(json_at(json_get(v, "anyOf"), 0), "minLength") == NULL);
    CHECK_STR(json_get_str(json_at(json_get(v, "anyOf"), 0), "description"), "{minLength: 2}");
    json_t *kk = json_get_obj(props, "k");
    CHECK_STR(json_get_str(kk, "type"), "string");
    CHECK(json_len(json_get(kk, "enum")) == 2 && json_get(kk, "oneOf") == NULL);
    json_t *u = json_get_obj(props, "u");
    CHECK(json_get(u, "oneOf") == NULL && json_len(json_get(u, "anyOf")) == 2);
    json_t *n = json_get_obj(props, "n");
    CHECK_STR(json_get_str(n, "type"), "integer");
    CHECK(json_get(n, "nullable") == NULL && json_get(n, "title") == NULL);
    CHECK(json_get_int(n, "default", 0) == 3);
    CHECK(json_get(json_get_obj(props, "x"), "enum") == NULL);
    json_t *c = json_get_obj(props, "c");
    CHECK_STR(json_get_str(c, "type"), "number");
    CHECK(json_len(json_get(c, "enum")) == 1);
    CHECK(json_get(json_get_obj(props, "no"), "not") == NULL);
    json_free(p);
    json_free(k.raw);
    json_free(msgs);
    json_free(tools);
}

/* applyInferenceHeaders (omp 71ac07b36a, 4baa65de2c): `x-session-id` for hosts without their own session header (side
 * requests route by the parent), hyphenated OpenAI ids, OpenCode's session by the parent conversation */
static void test_inference_session_headers(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"bifrost\",\"compat\":{}}");
    ai_stream_opts_t o = {.session_id = "side-1", .parent_session_id = "main-1"};
    http_headers_t h = {0};
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-session-id"), "main-1");
    CHECK(!http_headers_get(&h, "session-id") && !http_headers_get(&h, "x-opencode-session"));
    http_headers_free(&h);
    http_headers_set(&h, "x-session-id", "caller"); /* a caller-set value wins */
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-session-id"), "caller");
    http_headers_free(&h);
    o.cache_retention = "none"; /* caching off: nothing to reuse, the side request keeps its own route (omp d76ce583ec) */
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-session-id"), "side-1");
    http_headers_free(&h);
    o.cache_retention = NULL;
    json_free(t.raw);
    /* an OpenAI Responses side request routes by the parent's session-id, keeping its own thread and request ids */
    model_init(&t, "{\"id\":\"gpt\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"compat\":{}}");
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "session-id"), "main-1");
    CHECK_STR(http_headers_get(&h, "thread-id"), "side-1");
    CHECK_STR(http_headers_get(&h, "x-client-request-id"), "side-1");
    http_headers_free(&h);
    json_free(t.raw);
    /* OpenRouter's sticky-routing session_id follows the parent (omp 0845bba5e9); the cache key stays pinned */
    o.prompt_cache_key = "pinned";
    char *sid = oai_prompt_cache_key(&o, 256, "session_"), *pk = oai_prompt_cache_key(&o, 64, "pc_");
    CHECK_STR(sid, "main-1");
    CHECK_STR(pk, "pinned");
    free(sid);
    free(pk);
    o.prompt_cache_key = NULL;
    /* a host with its own session header gets only that */
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"x\",\"compat\":{\"sessionHeader\":\"x-sess\"}}");
    o.parent_session_id = NULL;
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK(!http_headers_get(&h, "x-session-id"));
    CHECK_STR(http_headers_get(&h, "x-sess"), "side-1");
    http_headers_free(&h);
    json_free(t.raw);
    model_init(&t, "{\"id\":\"gpt\",\"api\":\"openai-responses\",\"provider\":\"openai\",\"compat\":{}}");
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "session-id"), "side-1");
    CHECK_STR(http_headers_get(&h, "thread-id"), "side-1");
    CHECK_STR(http_headers_get(&h, "x-client-request-id"), "side-1");
    CHECK(!http_headers_get(&h, "session_id") && !http_headers_get(&h, "x-session-id"));
    http_headers_free(&h);
    json_free(t.raw);
    model_init(&t, "{\"id\":\"k\",\"api\":\"openai-completions\",\"provider\":\"opencode-go\",\"compat\":{}}");
    o.parent_session_id = "main-1";
    oai_apply_inference_headers(&h, &t.m, &o);
    CHECK_STR(http_headers_get(&h, "x-opencode-session"), "main-1");
    CHECK(!http_headers_get(&h, "x-session-id"));
    http_headers_free(&h);
    json_free(t.raw);
    /* Anthropic protocol: Claude Code's header, plus x-session-id except on first-party Anthropic */
    model_init(&t, "{\"id\":\"c\",\"api\":\"anthropic-messages\",\"provider\":\"proxy\"}");
    ai_apply_inference_headers(&h, &t.m, "s", NULL, AI_PROTO_ANTHROPIC, false);
    CHECK_STR(http_headers_get(&h, "X-Claude-Code-Session-Id"), "s");
    CHECK_STR(http_headers_get(&h, "x-session-id"), "s");
    http_headers_free(&h);
    json_free(t.raw);
    model_init(&t, "{\"id\":\"c\",\"api\":\"anthropic-messages\",\"provider\":\"anthropic\"}");
    ai_apply_inference_headers(&h, &t.m, "s", NULL, AI_PROTO_ANTHROPIC, false);
    CHECK(!http_headers_get(&h, "x-session-id"));
    http_headers_free(&h);
    json_free(t.raw);
}

/* omp 8333b958b9: a replayed reasoning item with OpenRouter's `format` tag keeps its id, format and signature */
static void test_openrouter_reasoning_replay(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"google/gemini-3.1-pro\",\"api\":\"openai-responses\",\"provider\":\"openrouter\","
                   "\"baseUrl\":\"https://openrouter.ai/api/v1\",\"compat\":{\"isOpenRouterHost\":true}}");
    json_t *msgs = J("[{\"role\":\"user\",\"content\":\"s\",\"providerPayload\":{\"type\":\"openaiResponsesHistory\","
                     "\"provider\":\"openrouter\",\"items\":["
                     "{\"type\":\"reasoning\",\"id\":\"call_9\",\"format\":\"google-gemini-v1\",\"signature\":\"sig\","
                     "\"summary\":[],\"encrypted_content\":\"blob\"},"
                     "{\"type\":\"reasoning\",\"id\":\"rs_2\",\"summary\":[]}]}},"
                     "{\"role\":\"user\",\"content\":\"next\"}]");
    ai_context_t ctx = {.messages = msgs};
    json_t *in = oair_convert_input(&t.m, &ctx, 0);
    char *d = json_dump(in, 0);
    CHECK(strstr(d, "{\"type\":\"reasoning\",\"id\":\"call_9\",\"summary\":[],\"encrypted_content\":\"blob\","
                    "\"format\":\"google-gemini-v1\",\"signature\":\"sig\"}") != NULL);
    CHECK(strstr(d, "{\"type\":\"reasoning\",\"summary\":[]}") != NULL); /* no format tag: the id still goes */
    free(d);
    json_free(in);
    json_free(msgs);
    json_free(t.raw);
}

/* omp 483bfd4899: providers.maxInFlightRequests bounds this process; a waiter starts the moment a slot frees */
typedef struct {
    tmodel_t *t;
    json_t *lim;
    volatile sig_atomic_t cancel;
    int64_t started, ended;
    json_t *msg;
} slot_run_t;

static json_t *slow_fn(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud) {
    (void)ctx, (void)o, (void)cb, (void)ud;
    sleep_ms(300);
    return ai_error_message(m, "stop", NULL);
}

static void *slot_thread(void *arg) {
    slot_run_t *r = arg;
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.max_in_flight = r->lim;
    o.cancel = &r->cancel;
    o.first_event_timeout_ms = 0;
    o.idle_timeout_ms = 0;
    ai_context_t ctx = {0};
    r->started = mono_ms();
    r->msg = ai_stream_guarded(slow_fn, &r->t->m, &ctx, &o, NULL, NULL);
    r->ended = mono_ms();
    return NULL;
}

static void test_in_flight_slots(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"x-test\",\"provider\":\"slotted\",\"compat\":{}}");
    json_t *lim = J("{\"slotted\":1}");
    slot_run_t a = {.t = &t, .lim = lim}, b = {.t = &t, .lim = lim}, c = {.t = &t, .lim = lim};
    pthread_t ta, tb, tc;
    int64_t t0 = mono_ms();
    pthread_create(&ta, NULL, slot_thread, &a);
    sleep_ms(50);
    pthread_create(&tb, NULL, slot_thread, &b);
    pthread_create(&tc, NULL, slot_thread, &c);
    sleep_ms(100);
    c.cancel = 1; /* a waiter cancelled before its turn ends aborted, without a slot */
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    pthread_join(tc, NULL);
    CHECK(b.ended - t0 >= 550 && b.ended - a.ended >= 250); /* b ran after a released, not alongside it */
    CHECK(b.ended - a.ended < 600);                         /* and at once, without polling for a slot */
    /* a waiter cancelled before its turn ends aborted, without ever taking a slot: before a released it (ordering,
     * not a wall-clock bound: slow CI runners stretch every sleep) */
    CHECK_STR(json_get_str(c.msg, "stopReason"), "aborted");
    CHECK(c.ended <= a.ended);
    json_free(a.msg);
    json_free(b.msg);
    json_free(c.msg);
    json_free(lim);
    json_free(t.raw);
}

/* omp 65ae39b2d5: the preview of a long call may lag, its end holds every argument, cut or whole */
static void test_long_arguments(void) {
    tmodel_t t;
    model_init(&t, "{\"id\":\"m\",\"api\":\"openai-completions\",\"provider\":\"p\",\"compat\":{}}");
    for (int whole = 0; whole < 2; whole++) {
        ai_builder_t b;
        aib_init(&b, &t.m, NULL, NULL);
        aib_toolcall_start(&b, "c", "write");
        aib_toolcall_delta(&b, "{\"content\":\"", 12);
        for (int i = 0; i < 20001; i++) aib_toolcall_delta(&b, "x", 1);
        if (whole) aib_toolcall_delta(&b, "\"}", 2);
        json_t *msg = aib_finish(&b, "stop", NULL);
        const char *c = json_get_str(json_get(json_at(json_get(msg, "content"), 0), "arguments"), "content");
        CHECK(c && strlen(c) == 20001);
        json_free(msg);
        aib_free(&b);
    }
    json_free(t.raw);
}

int main(void) {
    test_long_arguments();
    test_refused_message_index();
    test_router_upstream_model();
    test_markup_defuse();
    test_in_flight_slots();
    test_openrouter_reasoning_replay();
    test_inference_session_headers();
    test_tool_schema_flavors();
    test_codex_routing_order();
    test_codex_degenerate_tool_input();
    test_codex_client_version();
    test_prompt_cache_session_header();
    test_sampling_parameters();
    test_retry_hints();
    test_replay_safe();
    test_completions_request();
    test_completions_mistral();
    test_completions_deepseek_tokens();
    test_completions_blob_images();
    test_responses_summary_default();
    test_think_heal_code();
    test_completions_dialects();
    test_completions_stream();
    test_reasoning_details();
    test_copilot_aiu_chat();
    test_reasoning_opaque();
    test_encrypted_reasoning_trace();
    test_in_band_errors();
    test_litellm_reported_cost();
    test_gemini_thought_signatures();
    test_split_tool_calls();
    test_wrap_tool_result_json();
    test_completions_stream_errors();
    test_responses_cache_write_ttl();
    test_responses_request();
    test_tool_name_prefix();
    test_cut_tool_calls_replay();
    test_codex_azure();
    test_responses_stream();
    test_ollama();
    test_strict_schema();
    test_tool_strict_flags();
    test_responses_sanitizer();
    test_responses_tool_schemas();
    test_leaked_thinking();
    printf("test_providers_oai: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
