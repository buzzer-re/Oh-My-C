/* test_compaction.c - WP-13: summary transcript dialects (ai/dialect.c, ports of omp's renderTranscript per
 * dialect + serializeConversationForSummary), shake block-region scanning and the read supersede key
 * (coding/compaction.c). Expected strings follow omp's dialect renderers. */
#include "ai/dialect.h"
#include "agent/agent.h"
#include "coding/app.h"
#include "coding/branchsum.h"
#include "coding/cachewarm.h"
#include "coding/compaction.h"
#include "session/shakedelta.h"

#include <stdio.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

#define CHECK_STR(got, want)                                                                                           \
    do {                                                                                                               \
        char *g_ = (got);                                                                                              \
        if (!g_ || strcmp(g_, (want))) {                                                                               \
            fprintf(stderr, "FAIL %s:%d:\n  got:  %s\n  want: %s\n", __FILE__, __LINE__, g_ ? g_ : "(null)", (want)); \
            fails++;                                                                                                   \
        }                                                                                                              \
        free(g_);                                                                                                      \
    } while (0)

/* user "hi", assistant (thinking "plan", text "ok", call read {path:"a.c"}), tool result "body" */
static json_t *conversation(void) {
    return json_parse_str(
        "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]},"
        "{\"role\":\"assistant\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"plan\"},{\"type\":\"text\",\"text\":\"ok\"},"
        "{\"type\":\"toolCall\",\"id\":\"call_1\",\"name\":\"read\",\"arguments\":{\"path\":\"a.c\",\"limit\":5}}]},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"call_1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"body\"}],"
        "\"isError\":false}]");
}

static void test_dialects(void) {
    json_t *c = conversation();
    CHECK_STR(dialect_render_transcript("xml", c),
              "\n\nHuman: hi\n\nAssistant: <thinking>\nplan\n</thinking>ok<invoke name=\"read\"><parameter name=\"path\">\"a.c\"</parameter>"
              "<parameter name=\"limit\">5</parameter></invoke>\n\nHuman: <tool_response>\nbody\n</tool_response>");
    CHECK_STR(dialect_render_transcript("anthropic", c),
              "\n\nHuman: hi\n\nAssistant: <thinking>\nplan\n</thinking>ok<function_calls>\n<invoke name=\"read\"><parameter "
              "name=\"path\">\"a.c\"</parameter><parameter name=\"limit\">5</parameter></invoke>\n</function_calls>\n\nHuman: "
              "<function_results>\n<result>\n<tool_name>read</tool_name>\n<stdout>body</stdout>\n</result>\n</function_results>");
    CHECK_STR(dialect_render_transcript("qwen3", c),
              "<|im_start|>user\nhi<|im_end|>\n<|im_start|>assistant\n<think>\nplan\n</think>ok<tool_call>\n{\"name\":\"read\","
              "\"arguments\":{\"path\":\"a.c\",\"limit\":5}}\n</tool_call><|im_end|>\n<|im_start|>user\n<tool_response>\nbody\n"
              "</tool_response><|im_end|>\n");
    CHECK_STR(dialect_render_transcript("glm", c),
              "[gMASK]<sop><|user|>\nhi<|assistant|>\n\n<think>\nplan\n</think>ok<tool_call>read\n<arg_key>path</arg_key>\n"
              "<arg_value>\"a.c\"</arg_value>\n<arg_key>limit</arg_key>\n<arg_value>5</arg_value>\n</tool_call><|observation|>\n"
              "<tool_response>\nbody\n</tool_response>");
    CHECK_STR(dialect_render_transcript("gemini", c),
              "<bos><start_of_turn>user\nhi<end_of_turn>\n<start_of_turn>model\n```thinking\nplan\n```\nok```tool_code\n"
              "default_api.read(path=\"a.c\", limit=5)\n```<end_of_turn>\n<start_of_turn>user\n```tool_outputs\nbody\n```<end_of_turn>\n");
    CHECK_STR(dialect_render_transcript("gemma", c),
              "<bos><|turn>user\nhi<turn|><|turn>model\n<|channel>thought\nplan<channel|>ok<|tool_call>call:read{path:<|\"|>a.c"
              "<|\"|>,limit:5}<tool_call|><|tool_response>response:read{output:<|\"|>body<|\"|>}<tool_response|><turn|>");
    CHECK_STR(dialect_render_transcript("kimi", c),
              "<|im_user|>user<|im_middle|>hi<|im_end|><|im_assistant|>assistant<|im_middle|><think>\nplan\n</think>ok"
              "<|tool_calls_section_begin|><|tool_call_begin|>functions.read:0<|tool_call_argument_begin|>{\"path\":\"a.c\",\"limit\":5}"
              "<|tool_call_end|><|tool_calls_section_end|><|im_end|><|im_system|>read<|im_middle|>## Return of functions.read:0\nbody"
              "<|im_end|>");
    CHECK_STR(dialect_render_transcript("harmony", c),
              "<|start|>user<|message|>hi<|end|><|start|>assistant<|channel|>analysis<|message|>plan<|end|><|start|>assistant"
              "<|channel|>final<|message|>ok<|end|><|start|>assistant<|channel|>commentary to=functions.read<|message|>"
              "{\"path\":\"a.c\",\"limit\":5}<|call|><|start|>functions.read to=assistant<|channel|>commentary<|message|>body<|end|>");
    CHECK_STR(dialect_render_transcript("minimax", c),
              "\n\nHuman: hi\n\nAssistant: <thinking>\nplan\n</thinking>ok<minimax:tool_call>\n<invoke name=\"read\"><parameter "
              "name=\"path\">\"a.c\"</parameter><parameter name=\"limit\">5</parameter></invoke>\n</minimax:tool_call>\n\nHuman: "
              "<function_results>\n<result>\n<tool_name>read</tool_name>\n<stdout>body</stdout>\n</result>\n</function_results>");
    /* deepseek: fullwidth bars and U+2581 separators */
    char *ds = dialect_render_transcript("deepseek", c);
    CHECK(ds && strstr(ds, "<\xef\xbd\x9c" "User\xef\xbd\x9c>hi"));
    CHECK(ds && strstr(ds, "<\xef\xbd\x9ctool\xe2\x96\x81" "call\xe2\x96\x81" "begin\xef\xbd\x9c>read<\xef\xbd\x9ctool\xe2\x96\x81sep\xef\xbd\x9c>"));
    free(ds);
    /* the summary serializer: thinking dropped for the anthropic dialect, harmony control tokens escaped */
    char *s = dialect_serialize_for_summary(c, "anthropic", true);
    CHECK(s && !strstr(s, "plan") && strstr(s, "Assistant: ok<function_calls>"));
    free(s);
    s = dialect_serialize_for_summary(c, "harmony", false);
    CHECK(s && strstr(s, "<\\|start\\|>user<\\|message\\|>hi"));
    free(s);
    json_free(c);
    /* delimited thinking unwraps an already-wrapped body */
    json_t *w = json_parse_str("[{\"role\":\"assistant\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"<thinking>\\n inner \\n</thinking>\"},"
                               "{\"type\":\"text\",\"text\":\"x\"}]}]");
    CHECK_STR(dialect_render_transcript("xml", w), "\n\nAssistant: <thinking>\ninner\n</thinking>x");
    json_free(w);
    /* boundary tags in content cannot close the envelope; tool results truncate at 2000 units */
    CHECK_STR(dialect_escape_summary_tags("a </conversation> b < previous-summary >"), "a &lt;/conversation> b &lt; previous-summary >");
    char big[2105];
    memset(big, 'x', 2104);
    big[2104] = 0;
    char *t = dialect_truncate_tool_result(big);
    CHECK(t && strlen(t) == 2000 + strlen("\n\n[... 104 more characters truncated]") && strstr(t, "[... 104 more characters truncated]"));
    free(t);
    /* preferredDialect from the id when the catalog has no identity */
    CHECK(!strcmp(dialect_for_model(&(ai_model_t){.id = "claude-sonnet-4-5"}), "anthropic"));
    CHECK(!strcmp(dialect_for_model(&(ai_model_t){.id = "gpt-5.1"}), "harmony"));
    CHECK(!strcmp(dialect_for_model(&(ai_model_t){.id = "qwen3-coder"}), "qwen3"));
    CHECK(!strcmp(dialect_for_model(&(ai_model_t){.id = "z-ai/glm-4.7"}), "glm"));
    CHECK(!strcmp(dialect_for_model(&(ai_model_t){.id = "mock-1"}), "xml"));
}

static void test_block_ranges(void) {
    const char *text = "intro\n```c\nint x;\n```\nmid\n<tool_output>\n<inner>\nz\n</inner>\n</tool_output>\n  <indented>\nno\n</indented>\ntail";
    size_t *r = NULL;
    size_t n = cmp_block_ranges(text, &r);
    CHECK(n == 2);
    if (n == 2) {
        CHECK(!strncmp(text + r[0], "```c\nint x;\n```", r[1] - r[0]) && r[1] - r[0] == strlen("```c\nint x;\n```"));
        CHECK(!strncmp(text + r[2], "<tool_output>", 13) && !strncmp(text + r[3] - 14, "</tool_output>", 14));
    }
    free(r);
    /* an unterminated fence yields nothing */
    n = cmp_block_ranges("```\nopen", &r);
    CHECK(n == 0);
    free(r);
}

static void test_supersede_key(void) {
    json_t *a = json_parse_str("{\"path\":\"src/a.c\"}");
    CHECK_STR(cmp_read_supersede_key("read", a, NULL), "src/a.c");
    json_free(a);
    a = json_parse_str("{\"path\":\"src/a.c:10-20\"}");
    CHECK_STR(cmp_read_supersede_key("read", a, NULL), "src/a.c\x01" "10-20");
    json_free(a);
    /* a tail is a selector, unless the read opened a file really named so */
    a = json_parse_str("{\"path\":\"notes:-60\"}");
    CHECK_STR(cmp_read_supersede_key("read", a, NULL), "notes\x01" "-60");
    json_t *res = json_parse_str("{\"details\":{\"readTarget\":{\"path\":\"notes:-60\"}}}");
    CHECK_STR(cmp_read_supersede_key("read", a, res), "notes:-60");
    json_free(res);
    json_free(a);
    a = json_parse_str("{\"path\":\"nb.ipynb:raw\"}");
    CHECK_STR(cmp_read_supersede_key("read", a, NULL), "nb.ipynb\x02raw");
    json_free(a);
    a = json_parse_str("{\"path\":\"skill://x\"}");
    CHECK(cmp_read_supersede_key("read", a, NULL) == NULL);
    CHECK(cmp_read_supersede_key("write", a, NULL) == NULL);
    json_free(a);
}

/* the files a call touched, as its result recorded them (omp 05834a8f09, b053ca5da3) */
static void test_file_targets(void) {
    json_t *msgs = json_parse_str(
        "[{\"role\":\"assistant\",\"content\":["
        "{\"type\":\"toolCall\",\"id\":\"e1\",\"name\":\"edit\",\"arguments\":{\"input\":\"*** Begin Patch\"}},"
        "{\"type\":\"toolCall\",\"id\":\"r1\",\"name\":\"read\",\"arguments\":{\"path\":\"notes:-60\"}},"
        "{\"type\":\"toolCall\",\"id\":\"r2\",\"name\":\"read\",\"arguments\":{\"path\":\"log.txt:-20\"}},"
        "{\"type\":\"toolCall\",\"id\":\"e2\",\"name\":\"edit\",\"arguments\":{\"path\":\"old.c\"}}]},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"e1\",\"details\":{\"editedPaths\":[\"a.c\",\"b.c\"]}},"
        "{\"role\":\"toolResult\",\"toolCallId\":\"r1\",\"details\":{\"readTarget\":{\"path\":\"notes:-60\"}}}]");
    json_t *ops = json_parse_str("{\"read\":[],\"written\":[],\"edited\":[]}"), *targets = branchsum_file_targets(msgs);
    branchsum_extract_ops(json_at(msgs, 0), targets, ops);
    char *s = json_dump(ops, 0);
    CHECK_STR(s, "{\"read\":[\"notes:-60\",\"log.txt\"],\"written\":[],\"edited\":[\"a.c\",\"b.c\",\"old.c\"]}");
    json_free(targets);
    json_free(ops);
    json_free(msgs);
}

/* SessionHandoff: a document needs a `## Goal` heading line, text before it allowed (omp 421281302f, ad5bcde746) */
static void test_handoff_goal(void) {
    CHECK(cmp_handoff_has_goal("## Goal\nContinue from here"));
    CHECK(cmp_handoff_has_goal("  \n## Goal  \r\nx"));
    CHECK(cmp_handoff_has_goal("# Handoff\n\n## Goal\nContinue from here"));
    CHECK(cmp_handoff_has_goal("intro\n## Goal"));                /* $ at the end of the text */
    CHECK(cmp_handoff_has_goal("intro\r## Goal\t\rnext"));        /* \r is a JS line terminator */
    CHECK(cmp_handoff_has_goal("intro\xe2\x80\xa8## Goal\xe2\x80\xa9")); /* U+2028 / U+2029 too */
    CHECK(!cmp_handoff_has_goal("plain answer"));
    CHECK(!cmp_handoff_has_goal("## Goals\nx"));
    CHECK(!cmp_handoff_has_goal("## Goal: ship\nx"));
    CHECK(!cmp_handoff_has_goal(" ## Goal\nx")); /* the heading starts its line */
    CHECK(!cmp_handoff_has_goal("### Goal\nx"));
    CHECK(!cmp_handoff_has_goal(""));
}

#define CHECK_EQ(got, want) CHECK(str_eq((got), (want)))

/* shake deltas (omp shake-delta.ts projectShakeBranch): ops edit only the entries before them, a changed target is
 * skipped by its digest, splices address UTF-16 offsets, and the delta is consumed */
static void test_shake_delta(void) {
    const char *text = "caf\xc3\xa9 \xf0\x9f\x98\x80 BIG BLOCK end";
    size_t bs = strlen("caf\xc3\xa9 \xf0\x9f\x98\x80 "), be = bs + strlen("BIG BLOCK");
    CHECK(shake_utf16_len(text, bs) == 8); /* "café " is 5 units, the emoji 2, the space 1 */
    char *bd = shake_digest(text + bs, be - bs);
    json_t *path = json_parse_str("["
        "{\"type\":\"message\",\"id\":\"u1\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}},"
        "{\"type\":\"message\",\"id\":\"a1\",\"message\":{\"role\":\"assistant\",\"content\":["
        "{\"type\":\"thinking\",\"thinking\":\"why\"},{\"type\":\"text\",\"text\":\"x\"},"
        "{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"write\",\"arguments\":{\"content\":\"long\"}}]}},"
        "{\"type\":\"message\",\"id\":\"r1\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"toolName\":\"write\","
        "\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}},"
        "{\"type\":\"message\",\"id\":\"u2\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"\"}]}}]");
    json_set_str(json_at(json_get_arr(json_get(json_at(path, 3), "message"), "content"), 0), "text", text);
    json_t *d = json_obj(), *ops = json_arr();
    json_set_int(d, "at", 7);
    json_push(ops, json_parse_str("{\"kind\":\"thinking\",\"entryId\":\"a1\"}"));
    json_t *ex = json_parse_str("{\"entryId\":\"r1\",\"level\":\"collapse\",\"replacement\":\"[shaken ~9 tokens \xe2\x80\x94 recover: local://1.log (region 1)]\","
                                "\"replacementTokens\":9,\"kind\":\"toolExchange\",\"toolCallId\":\"c1\",\"toolName\":\"write\",\"callTokens\":40,\"assistantId\":\"a1\"}");
    json_push(ops, ex);
    json_t *bl = json_parse_str("{\"entryId\":\"u2\",\"level\":\"elide\",\"replacement\":\"[shaken]\",\"replacementTokens\":2,\"kind\":\"block\","
                                "\"blockIndex\":0,\"start\":8,\"end\":17,\"tokens\":3}");
    json_set_str(bl, "digest", bd);
    json_push(ops, bl);
    json_t *stale = json_parse_str("{\"entryId\":\"u1\",\"level\":\"elide\",\"replacement\":\"[gone]\",\"replacementTokens\":2,\"kind\":\"block\","
                                   "\"blockIndex\":0,\"start\":0,\"end\":1,\"tokens\":1,\"digest\":\"0\"}");
    json_push(ops, stale);
    json_set(d, "ops", ops);
    json_t *delta = json_obj();
    json_set_str(delta, "type", "custom");
    json_set_str(delta, "id", "d1");
    json_set_str(delta, "customType", SHAKE_DELTA_TYPE);
    json_set(delta, "data", d);
    json_push(path, delta);
    CHECK(shake_project_branch(path));
    json_t *a1 = json_get(json_at(path, 1), "message"), *r1 = json_get(json_at(path, 2), "message");
    CHECK(json_len(json_get_arr(a1, "content")) == 2);                                     /* thinking gone */
    CHECK(json_len(json_get_obj(json_at(json_get_arr(a1, "content"), 1), "arguments")) == 0); /* call emptied */
    CHECK_EQ(json_get_str(json_at(json_get_arr(r1, "content"), 0), "text"), "[collapsed 1 tool call (write) \xe2\x80\x94 recover: local://1.log]");
    CHECK(json_get_bool(r1, "collapsedStub", false));
    CHECK_EQ(json_get_str(json_at(json_get_arr(json_get(json_at(path, 3), "message"), "content"), 0), "text"),
              "caf\xc3\xa9 \xf0\x9f\x98\x80 [shaken] end");
    CHECK_EQ(json_get_str(json_at(json_get_arr(json_get(json_at(path, 0), "message"), "content"), 0), "text"), "q"); /* stale */
    CHECK_EQ(json_get_str(json_at(path, 4), "customType"), SHAKE_DELTA_TYPE ":applied");
    CHECK(!json_get(json_at(path, 4), "data"));
    /* every message the shake rewrote carries its time, so that replays drop the signed thinking of later turns
     * (omp c3932ec35b); one it did not touch carries none */
    CHECK(json_get_int(a1, "shakeRewriteAt", 0) == 7 && json_get_int(r1, "shakeRewriteAt", 0) == 7);
    CHECK(json_get_int(json_get(json_at(path, 3), "message"), "shakeRewriteAt", 0) == 7);
    CHECK(!json_get(json_get(json_at(path, 0), "message"), "shakeRewriteAt"));
    CHECK(!shake_project_branch(path)); /* projecting the view again is inert */
    free(bd);
    json_free(path);
}

/* omp fc8aecb15e: a row kept out of context (a `!!` run) is in no request, so it counts no tokens however large */
static void test_excluded_tokens(void) {
    json_t *m = json_parse_str("{\"role\":\"bashExecution\",\"command\":\"cat big\",\"output\":\"x\",\"content\":"
                               "[{\"type\":\"text\",\"text\":\"0123456789abcdef0123456789abcdef\"}]}");
    CHECK(cmp_message_tokens(m) == 8);
    json_set_bool(m, "excludeFromContext", true);
    CHECK(cmp_message_tokens(m) == 0);
    json_free(m);
}

/* the summary marks when it rewrote the history; an Anthropic-native one leaves its exact tail's thinking valid */
static void test_rewrite_marker(void) {
    static const char *const PRESERVE[] = {"", ",\"preserveData\":{\"anthropicCompaction\":{\"provider\":\"anthropic\",\"content\":\"x\",\"exactTail\":true}}"};
    for (int k = 0; k < 2; k++) {
        char *txt = xasprintf("[{\"type\":\"message\",\"id\":\"u1\",\"timestamp\":\"2026-01-01T00:00:01.000Z\",\"message\":{\"role\":\"user\",\"content\":\"q\",\"timestamp\":900}},"
                              "{\"type\":\"compaction\",\"id\":\"c1\",\"timestamp\":\"1970-01-01T00:00:05.000Z\",\"summary\":\"s\",\"firstKeptEntryId\":\"u1\"%s}]", PRESERVE[k]);
        json_t *path = json_parse_str(txt);
        free(txt);
        session_context_t sc;
        session_build_context_for(path, &sc);
        CHECK(json_get_int(json_at(sc.messages, 0), "historyRewriteAt", 0) == (k ? 899 : 5000));
        CHECK(json_get_int(json_at(sc.messages, 0), "timestamp", 0) == 5000);
        session_context_free(&sc);
        json_free(path);
    }
}

/* a side turn that read the whole cached conversation restarts its lifetime; a smaller read, or one after a switch, does not
 * (omp 5d62adde3f, 3491d3a37a) */
static void test_side_turn_reads(void) {
    static const struct {
        const char *between;
        int read;
        bool cold;
    } CASES[] = {{"", 1000, false}, {"", 100, true}, {"{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"high\"}", 1000, true}};
    app_t a = {0};
    a.agent = agent_new();
    a.model = catalog_find("anthropic", "claude-opus-4-6");
    CHECK(a.model != NULL);
    if (!a.model) return;
    a.warmer = cachewarm_new(&a, "idle");
    int64_t now = now_ms();
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        a.session = session_in_memory("/tmp");
        char *t = xasprintf("{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"content\":[],\"provider\":\"anthropic\",\"model\":"
                            "\"claude-opus-4-6\",\"stopReason\":\"stop\",\"timestamp\":%lld,\"usage\":{\"input\":0,\"output\":1,"
                            "\"cacheRead\":600,\"cacheWrite\":400}}}", (long long)(now - 600000));
        session_append_entry(a.session, json_parse_str(t));
        free(t);
        if (*CASES[i].between) session_append_entry(a.session, json_parse_str(CASES[i].between));
        t = xasprintf("{\"type\":\"model_usage\",\"purpose\":\"recap\",\"provider\":\"anthropic\",\"model\":\"claude-opus-4-6\",\"usage\":"
                      "{\"cacheRead\":%d,\"cacheWrite\":0},\"conversationReadAt\":%lld}", CASES[i].read, (long long)(now - 60000));
        session_append_entry(a.session, json_parse_str(t));
        free(t);
        cache_status_t st;
        CHECK(cachewarm_status(&a, now, 0, &st));
        CHECK(st.inferred && st.cold == CASES[i].cold);
        cache_status_free(&st);
        session_free(a.session);
    }
    cachewarm_free(a.warmer);
    agent_free(a.agent);
}

int main(void) {
    test_side_turn_reads();
    test_rewrite_marker();
    test_file_targets();
    test_shake_delta();
    test_handoff_goal();
    test_dialects();
    test_block_ranges();
    test_supersede_key();
    test_excluded_tokens();
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
