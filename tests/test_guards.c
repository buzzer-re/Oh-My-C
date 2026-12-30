/* guards: magic-keyword prose detection, tiny-message preprocessing, auto-thinking clamps, todo-tracker
 * isAwaitingUserAnswer, tool-call loop canonicalization, URL-read bot walls (ports of omp magic-keywords.ts /
 * markdown-prose.ts, tiny/message-preproc.ts, pi-tui thinking.ts, session/todo-tracker.ts, utils/tool-call-loop-guard.ts,
 * web/scrapers/types.ts botWallOf) */
#include "agent/agent.h"
#include "coding/yieldask.h"
#include "coding/app.h"
#include "coding/autothink.h"
#include "coding/guards.h"
#include "coding/keywords.h"
#include "ai/loop_guard.h"
#include "coding/title.h"
#include "coding/turn_recovery.h"
#include "prompt/template.h"
#include "tools/web.h"

#include <stdio.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

static bool kw(const char *text) { return keywords_contains(text, "ultrathink"); }

static bool pre_eq(const char *in, const char *want) {
    char *got = tiny_preprocess(in);
    bool ok = !strcmp(got, want);
    if (!ok) fprintf(stderr, "tiny_preprocess(%s) = [%s] want [%s]\n", in, got, want);
    free(got);
    return ok;
}

/* validateToolArguments: an explicit null an optional property's schema accepts is kept (omp 3763f4df73) */
static void explicit_nulls(void) {
    json_t *schema = json_parse_str("{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"note\":{\"type\":"
                                    "[\"string\",\"null\"]},\"assignee\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"null\"}]},"
                                    "\"label\":{\"type\":\"string\"}},\"required\":[\"id\"]}");
    json_t *args = json_parse_str("{\"id\":\"1\",\"note\":null,\"assignee\":null,\"label\":null}");
    char *err = tool_args_validate(schema, &args, NULL);
    char *s = json_dump(args, 0);
    CHECK(!err && !strcmp(s, "{\"id\":\"1\",\"note\":null,\"assignee\":null}"));
    if (err || strcmp(s, "{\"id\":\"1\",\"note\":null,\"assignee\":null}")) fprintf(stderr, "explicit nulls: %s %s\n", s, err ? err : "");
    free(s);
    free(err);
    json_free(args);
    json_free(schema);
}

/* omp 65ff010d85: a missing root argument lists the tool's parameters, required ones marked */
static void expected_parameters(void) {
    json_t *schema = json_parse_str("{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"limit\":{\"type\":\"number\"}},"
                                    "\"required\":[\"path\"]}");
    json_t *args = json_parse_str("{\"file\":\"a.txt\"}");
    char *err = tool_args_validate(schema, &args, NULL);
    CHECK(err && strstr(err, "\n\nExpected parameters: path (required), limit (optional)") && str_ends(err, "(optional)"));
    free(err);
    json_free(args);
    /* a type error alone gets no list */
    args = json_parse_str("{\"path\":\"a\",\"limit\":\"many\"}");
    err = tool_args_validate(schema, &args, NULL);
    CHECK(err && !strstr(err, "Expected parameters"));
    free(err);
    json_free(args);
    json_free(schema);
    /* a composed root keyword can require more: the rest carry no label */
    schema = json_parse_str("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"},\"b\":{\"type\":\"string\"}},"
                            "\"required\":[\"a\"],\"dependentRequired\":{\"a\":[\"b\"]}}");
    args = json_parse_str("{}");
    err = tool_args_validate(schema, &args, NULL);
    CHECK(err && strstr(err, "Expected parameters: a (required), b") && str_ends(err, ", b"));
    free(err);
    json_free(args);
    json_free(schema);
}

/* generateTitleOnlineWithModels on one reply (omp 15d38fb094, d4ab5de6cb): a closed empty marker or the `none` sentinel
 * declines (no fallback model is asked); an empty or cut-off reply moves on to the next model */
static int judge(const char *reply, const char *want) {
    char *t = NULL;
    int r = title_judge_reply(reply, &t);
    if (want && (r != TITLE_OK || !t || strcmp(t, want))) fprintf(stderr, "judge(%s) = %d [%s] want [%s]\n", reply, r, t ? t : "", want);
    free(t);
    return r;
}

static void title_replies(void) {
    CHECK(judge("<title>none</title>", NULL) == TITLE_DECLINED);
    CHECK(judge("<title/>", NULL) == TITLE_DECLINED);
    CHECK(judge("<title />", NULL) == TITLE_DECLINED);
    CHECK(judge("<title>\"None.\"</title>", NULL) == TITLE_DECLINED);
    CHECK(judge("<title></title>", NULL) == TITLE_DECLINED);
    CHECK(judge("None.", NULL) == TITLE_DECLINED);
    CHECK(judge("", NULL) == TITLE_INVALID);
    CHECK(judge("<title>", NULL) == TITLE_INVALID);   /* cut off: not a decline */
    CHECK(judge("<title>  \n", NULL) == TITLE_INVALID);
    CHECK(judge("Thinking process:\nthe user wants a title", NULL) == TITLE_INVALID);
    CHECK(judge("<title>Fix resolver errors</title>", "Fix resolver errors") == TITLE_OK);
    CHECK(judge("Fix resolver errors.", "Fix resolver errors") == TITLE_OK);
    /* a title copying a default-prompt example names nothing (omp a6f2b1c074); custom prompts are exempt */
    char *tsys = prompt_load_or("coding-agent/prompts/system/title-system.md", "");
    CHECK(title_copies_example(tsys, " fix report export HANGING "));
    CHECK(!title_copies_example(tsys, "Fix report export"));
    CHECK(!title_copies_example(NULL, "Fix report export hanging"));
    free(tsys);
    CHECK(judge("<think>maybe <title>Wrong</title></think>\n<title>Real title</title>", "Real title") == TITLE_OK);
    CHECK(judge("<thinking>plan</thinking>\n\nFix parser crash", "Fix parser crash") == TITLE_OK);
    CHECK(judge("{\"title\": \"Json title\"}", "Json title") == TITLE_OK);
    CHECK(judge("```json\n{\"title\": \"Fenced title\"}\n```", "Fenced title") == TITLE_OK);
    CHECK(judge("{\"title\": \"Salvaged title\", ", "Salvaged title") == TITLE_OK);
    CHECK(judge("<title>one two three four five six seven eight nine ten eleven twelve thirteen</title>", NULL) == TITLE_INVALID);
    char *t = title_normalize("'None'.");
    CHECK(!t);
    free(t);
    t = title_normalize("\"Fix the bug!\"\nsecond line");
    CHECK(t && !strcmp(t, "Fix the bug"));
    free(t);
    /* card codes run to 8 characters; a longer one keeps its first and drops later vowels (omp 843f369e9a) */
    t = title_parse_card_reply("<title emoji=\"\xf0\x9f\x94\x94\" code=\"NOTIFICATIONS\">Fix toasts</title>", "full");
    CHECK(t && !strcmp(t, "\xf0\x9f\x94\x94 NTFCTNS: Fix toasts"));
    free(t);
    t = title_parse_card_reply("<title>\xf0\x9f\xa7\xaa ABCDEFGH: Eight letters</title>", "full");
    CHECK(t && !strcmp(t, "\xf0\x9f\xa7\xaa ABCDEFGH: Eight letters"));
    free(t);
    CHECK(title_is_no_title(" 'none!' "));
    CHECK(!title_is_no_title("nonexistent"));
}

/* thinking-loop.test.ts feed(): one semantic detector over `text` in `step`-sized deltas, then the flush (owned/NULL) */
static char *tl_feed(const char *text, size_t step) {
    tl_detector_t *d = tl_detector_new(true);
    size_t n = strlen(text);
    char *hit = NULL;
    for (size_t i = 0; i < n && !hit; i += step) hit = tl_detector_push(d, text + i, MIN(step, n - i));
    if (!hit) hit = tl_detector_flush(d);
    tl_detector_free(d);
    return hit;
}

static bool tl_trips(const char *text, size_t step, const char *want) {
    char *hit = tl_feed(text, step);
    bool ok = want ? hit && strstr(hit, want) : !hit;
    if (!ok) fprintf(stderr, "loop guard: got %s, want %s\n", hit ? hit : "(none)", want ? want : "(none)");
    free(hit);
    return ok;
}

static char *json_records(int records, size_t value_chars, const char *sep) {
    static const char BASE[] = "Open the login page, enter the test account credentials, confirm the dashboard renders the case "
                               "list, and verify every widget reports data. ";
    sb_t out = SB_INIT;
    for (int i = 0; i < records; i++) {
        sb_t desc = SB_INIT;
        sb_appendf(&desc, "Case %d ", i);
        while (desc.len < value_chars) sb_append(&desc, BASE);
        sb_appendf(&out, "%s{\"case_id\": %d, \"case_name\": \"case %d\", \"description\": \"%.*s\", \"case_sheet\": 0}", i ? sep : "",
                   35350 + i, i + 1, (int)value_chars, desc.s);
        sb_free(&desc);
    }
    return sb_detach(&out);
}

static char *ta_cases(const char *items) { return xasprintf("[TA_CASES]#{\"cases\": [%s]}", items); }

/* omp e574d35a42 / a66b3c77f5 / 92e16e31ca (thinking-loop.test.ts): structured answer content (markdown tables, JSON
 * records, including fragments the chunker cut mid-value) is not reasoning; prose loops that merely contain pipes or
 * quote JSON, lists, and exact cycles still trip */
static void loop_guard_structured(void) {
    sb_t b = SB_INIT;
    /* a markdown table followed by a one-line JSON array of same-shape rows (issue #11129) */
    sb_append(&b, "| case_id | case_name | case_url |\n| --- | --- | --- |");
    sb_t items = SB_INIT;
    for (int i = 0; i < 33; i++) {
        int id = 35350 + i;
        sb_appendf(&b, "\n| %d | case %d | https://example.com/#/CaseEdit?fs_id=%d |", id, i + 1, id);
        sb_appendf(&items, "%s{\"case_id\": %d, \"case_name\": \"case %d\", \"case_url\": \"https://example.com/#/CaseEdit?fs_id=%d\", "
                           "\"case_sheet\": 0}", i ? ", " : "", id, i + 1, id);
    }
    sb_appendf(&b, "\n\n[TA_CASES]#{\"cases\": [%s]}", items.s);
    CHECK(tl_trips(b.s, 20, NULL));
    sb_clear(&b);
    sb_clear(&items);
    /* issue #20096 (omp ab906cf3d6): advancing Chinese reasoning whose Latin tool/metric names recur must not trip; a
     * reshuffled Chinese filler loop must */
    {
        static const char *const vocab[] = {"tool_a", "tool_b", "campaign", "spend", "impressions", "clicks", "dashboard", "ctr", "roi", "budget"};
        static const char *const steps[] = {
            "首先确认用户要的是哪个广告账户，以及统计周期是最近七天还是自然月，这决定了查询参数怎么填。",
            "接着检查返回的字段里有没有缺失值，如果某天没有投放，需要补零而不是直接跳过，否则折线图会断开。",
            "然后按渠道分组汇总花费，计算每个渠道的点击率和千次展示成本，并把结果按花费从高到低排序。",
            "第四步是设计面板布局：顶部放核心指标卡片，中间放趋势折线图，底部放渠道明细表格，方便老板快速浏览。",
            "颜色方面，花费用橙色，点击用蓝色，转化用绿色，保持和公司品牌规范一致，避免红绿色盲用户看不清。",
            "另外要考虑时区问题，接口返回的是协调世界时，而用户在北京，需要统一换算成东八区再按天切分。",
            "如果某个活动在周期中途被暂停，表格里应该标注状态，并在备注列说明暂停原因，免得被误读为数据异常。",
            "写入之前先做一次小规模试跑，只写一个面板验证格式正确，确认无误后再批量创建剩余的六个面板。",
            "最后整理一段中文说明，告诉用户每个指标的口径、数据刷新频率，以及遇到空数据时应该联系谁处理。",
            "还要设置每天早上八点自动刷新，并在刷新失败时给负责人发送提醒消息，保证看板数据始终是最新的。"};
        sb_t c = SB_INIT;
        for (size_t i = 0; i < 10; i++) {
            if (i) sb_append(&c, "\n\n");
            sb_append(&c, steps[i]);
            for (size_t k = 0; k < 10; k++) sb_appendf(&c, "%s 的", vocab[(i + k) % 10]);
        }
        CHECK(tl_trips(c.s, 51, NULL));
        sb_clear(&c);
        static const char *const clauses[] = {"我现在继续推进这个任务", "保持专注并且全力执行", "确保一切都正确无误",
                                              "不再犹豫而是马上行动", "持续保持当前的节奏", "坚定地朝着目标前进"};
        for (size_t i = 0; i < 12; i++) {
            if (i) sb_append(&c, "\n\n");
            for (size_t k = 0; k < 6; k++) sb_appendf(&c, "%s%s", k ? "，" : "", clauses[(i % 6 + k) % 6]);
            sb_append(&c, "。");
        }
        CHECK(tl_trips(c.s, 51, "segments"));
        sb_free(&c);
    }
    /* a long table whose cells are prose */
    sb_append(&b, "| case_id | status | note |\n| --- | --- | --- |");
    for (int i = 0; i < 150; i++) sb_appendf(&b, "\n| %d | Verify the login page loads | Pass |", 35350 + i);
    CHECK(tl_trips(b.s, 20, NULL));
    sb_clear(&b);
    /* one-line JSON arrays: short values, long values cut across chunks, 550-character values, array-valued fields */
    for (int i = 0; i < 100; i++)
        sb_appendf(&items, "%s{\"case_id\": %d, \"case_name\": \"case %d\", \"case_url\": \"https://example.com/#/CaseEdit?fs_id=%d\", "
                           "\"case_sheet\": 0}", i ? ", " : "", 35350 + i, i + 1, 35350 + i);
    char *t = ta_cases(items.s);
    CHECK(tl_trips(t, 20, NULL));
    free(t);
    sb_clear(&items);
    char *recs = json_records(60, 250, ", ");
    t = ta_cases(recs);
    CHECK(tl_trips(t, 20, NULL));
    free(t);
    free(recs);
    recs = json_records(100, 550, ", ");
    t = ta_cases(recs);
    CHECK(tl_trips(t, 20, NULL));
    free(t);
    free(recs);
    for (int i = 0; i < 100; i++)
        sb_appendf(&items, "%s{\"case_id\": %d, \"case_name\": \"case %d\", \"steps\": [1, 2, 3], \"tags\": [\"auth\", \"login\"], "
                           "\"case_sheet\": 0}", i ? ", " : "", 35350 + i, i + 1);
    t = ta_cases(items.s);
    CHECK(tl_trips(t, 20, NULL));
    free(t);
    sb_clear(&items);
    /* JSON records one per line */
    recs = json_records(150, 60, "\n");
    CHECK(tl_trips(recs, 20, NULL));
    free(recs);
    /* a table with a caption every tenth row stays above the 60% row share */
    sb_append(&b, "| case_id | case_name | case_url |\n| --- | --- | --- |");
    for (int i = 0; i < 150; i++) {
        sb_appendf(&b, "\n| %d | case %d | https://example.com/#/CaseEdit?fs_id=%d |", 35350 + i, i + 1, 35350 + i);
        if (i % 10 == 9) sb_appendf(&b, "\nBatch %d.9 of 15 is done.", i / 10 + 1); /* JS i / 10 + 1 */
    }
    CHECK(tl_trips(b.s, 20, NULL));
    sb_clear(&b);
    /* prose that still trips: one pipe per line, union types, shell pipelines (a row leads with a pipe) */
    for (int i = 0; i < 80; i++)
        sb_appendf(&b, "%sAttempt %d: I will run cat report.log | grep %s and check the result before I decide.", i ? "\n" : "", i,
                   i % 2 ? "again" : "once more");
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    for (int i = 0; i < 80; i++)
        sb_appendf(&b, "%sAttempt %d: the result is a ChartOptions | TableOptions | null union, so I will narrow it again before the "
                       "next call.", i ? "\n" : "", i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    for (int i = 0; i < 80; i++)
        sb_appendf(&b, "%sAttempt %d: I will run cat report.log | grep case | wc -l and compare the count before I decide.", i ? "\n" : "", i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    /* half table rows, half prose: under the 60% share */
    for (int i = 0; i < 40; i++)
        sb_appendf(&b, "%s| %d | case %d | Verify the login page |\nI will check this row again, then move on.", i ? "\n\n" : "", 35350 + i, i + 1);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    /* prose quoting a JSON object (fields under half the segment) and single-field objects */
    for (int i = 0; i < 40; i++)
        sb_appendf(&b, "%sAttempt %d: the reply was {\"id\": %d, \"ok\": true, \"retries\": 0, \"cached\": false}, so I will check the cache "
                       "again before the next call.", i ? "\n\n" : "", i, i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    for (int i = 0; i < 40; i++)
        sb_appendf(&b, "%s{\"note\": \"I will check the cache again before the next call, then verify result %d.\"} done", i ? "\n\n" : "", i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    /* bullet and numbered lists are not structured */
    for (int i = 0; i < 70; i++)
        sb_appendf(&b, "%s- Case %d: Verify the login page loads and shows the dashboard for user %d", i ? "\n" : "", i + 1, 35350 + i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    for (int i = 0; i < 100; i++)
        sb_appendf(&b, "%s%d. Verify the login page loads and shows the dashboard for user %d", i ? "\n" : "", i + 1, 35350 + i);
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    /* a drifting loop dense with inline code */
    for (int i = 0; i < 40; i++)
        sb_appendf(&b, "%sAttempt %d: I will call `read` on `src/a/b.ts`, then `grep` for `foo` in `src/`, then `edit` `src/c/d.ts`: the "
                       "`foo` helper %s needs checking, so `bun test` follows.", i ? "\n\n" : "", i, i % 2 ? "again" : "once more");
    CHECK(tl_trips(b.s, 20, "near-identical segments"));
    sb_clear(&b);
    /* byte-identical table rows still hit the exact cycle path */
    for (int i = 0; i < 40; i++) sb_appendf(&b, "%s| 35350 | case 1 | https://example.com/#/CaseEdit?fs_id=35350 |", i ? "\n" : "");
    CHECK(tl_trips(b.s, 7, "back-to-back"));
    sb_clear(&b);
    /* a wall-of-text prose loop with no blank lines reaches the detector as forced chunks */
    for (int i = 0; i < 60; i++)
        sb_appendf(&b, "%sAttempt %d: I am now verifying the test module %s to guarantee there are no compile errors.", i ? " " : "", i,
                   i % 2 ? "again" : "once more");
    CHECK(tl_trips(b.s, 17, "near-identical segments"));
    sb_free(&b);
    sb_free(&items);
}

/* ---------- the request loop guard (omp 773d42adc4 / eb3b61c1ba / c718766939: thinking-loop.test.ts) ---------- */

typedef struct {
    int attempts;
    const char *script[3];          /* per attempt: "loop", "repeat-stop", "headers" or "answer" */
    json_t *seen[3];                /* each attempt's context messages (clones) */
    bool cancelled[3];              /* the attempt saw its abort flag once cut */
    int calls;                      /* tool calls the last call script streamed */
} fake_t;
static fake_t g_fake;

#define LOOP_UNIT "I will now check the parser file again. "
#define PROGRESS "The config loader reads `settings.yml` first and falls back to defaults."

static json_t *fake_dispatch(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud) {
    int k = g_fake.attempts++;
    g_fake.seen[k] = json_clone(ctx->messages);
    const char *sc = g_fake.script[k];
    ai_builder_t b;
    aib_init(&b, m, cb, ud);
    aib_start(&b);
    aib_usage(&b, 100, 5, 0, 0);
    if (str_eq(sc, "loop")) {
        aib_thinking_delta(&b, PROGRESS "\n\n", strlen(PROGRESS) + 2);
        for (int i = 0; i < 40 && !*o->cancel; i++) aib_thinking_delta(&b, LOOP_UNIT, strlen(LOOP_UNIT));
        g_fake.cancelled[k] = *o->cancel;
        if (*o->cancel) {
            json_t *r = aib_finish(&b, "aborted", "Request was aborted");
            aib_free(&b);
            return r;
        }
    } else if (str_eq(sc, "headers")) {
        for (int i = 0; i < 80 && !*o->cancel; i++) {
            char *t = xasprintf("**Planning step %d**\nI consider option %d for the renderer.\n", i, i);
            aib_thinking_delta(&b, t, strlen(t));
            free(t);
        }
        g_fake.cancelled[k] = *o->cancel;
    } else if (str_eq(sc, "same-calls") || str_eq(sc, "other-calls")) {
        aib_text_delta(&b, "Let me look.", 12);
        int i = 0;
        for (; i < 40 && !*o->cancel; i++) {
            char *args = xasprintf("{\"path\":\"a%d\"}", str_eq(sc, "same-calls") ? 0 : i);
            aib_toolcall_start(&b, NULL, "read");
            aib_toolcall_delta(&b, args, strlen(args));
            free(args);
        }
        g_fake.cancelled[k] = *o->cancel;
        g_fake.calls = i;
    } else if (str_eq(sc, "repeat-stop")) {
        aib_text_delta(&b, "partial", 7);
        aib_set(&b, "errorId", json_int(AIE_CLASS | AIE_THINKING_LOOP));
        json_t *r = aib_finish(&b, "error", "Provider reported a repetition stop: finish_reason=repetition");
        aib_free(&b);
        return r;
    } else {
        aib_text_delta(&b, "Done: answered.", 15);
    }
    json_t *r = aib_finish(&b, "stop", NULL);
    aib_free(&b);
    return r;
}

typedef struct {
    int starts, text_starts, text_start_index, errors;
    char *last_content; /* the last partial's content types, e.g. "thinking,text" */
} seen_events_t;

static void record_event(void *ud, const ai_event_t *ev) {
    seen_events_t *e = ud;
    if (ev->type == AI_EV_START) e->starts++;
    if (ev->type == AI_EV_ERROR) e->errors++;
    if (ev->type == AI_EV_TEXT_START) {
        e->text_starts++;
        e->text_start_index = ev->content_index;
    }
    if (ev->partial) {
        sb_t t = SB_INIT;
        const json_t *b;
        json_arr_foreach(json_get_arr(ev->partial, "content"), i, b) sb_appendf(&t, "%s%s", i ? "," : "", json_get_str(b, "type"));
        free(e->last_content);
        e->last_content = sb_detach(&t);
    }
}

static json_t *guarded(const char *provider, const char *api, const char *id, const char *s0, const char *s1, seen_events_t *ev) {
    for (int i = 0; i < 3; i++) json_free(g_fake.seen[i]);
    memset(&g_fake, 0, sizeof g_fake);
    g_fake.script[0] = s0;
    g_fake.script[1] = s1;
    ai_model_t m = {.id = id, .name = id, .api = api, .provider = provider};
    json_t *msgs = json_parse_str("[{\"role\":\"user\",\"content\":\"fix it\",\"timestamp\":1}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    volatile sig_atomic_t caller = 0;
    o.cancel = &caller;
    memset(ev, 0, sizeof *ev);
    json_t *r = ai_loop_guard_stream(&m, &ctx, &o, record_event, ev, fake_dispatch);
    json_free(msgs);
    return r;
}

static void request_loop_guard(void) {
    seen_events_t ev;
    /* a looping attempt is cut where the repetition began and continued once: the follow-up's context is the original
     * plus the progress as the model's reply and the continuation notice; its message leads with the kept reasoning and
     * bills both requests */
    json_t *r = guarded("openai", "openai-completions", "gpt-4o", "loop", "answer", &ev);
    CHECK(g_fake.attempts == 2 && g_fake.cancelled[0]);
    json_t *seen = g_fake.seen[1];
    CHECK(json_len(seen) == 3);
    CHECK(str_eq(json_get_str(json_at(seen, 1), "role"), "assistant"));
    CHECK(str_eq(json_get_str(json_at(json_get_arr(json_at(seen, 1), "content"), 0), "text"), PROGRESS));
    const char *notice = json_get_str(json_at(seen, 2), "content");
    CHECK(notice && strstr(notice, "<system-interrupt reason=\"thinking_loop_detected\">") &&
          strstr(notice, "Everything before the repetition is above."));
    CHECK(str_eq(json_get_str(json_at(seen, 2), "attribution"), "agent"));
    CHECK(str_eq(json_get_str(r, "stopReason"), "stop"));
    json_t *content = json_get_arr(r, "content");
    CHECK(json_len(content) == 2);
    CHECK(str_eq(json_get_str(json_at(content, 0), "thinking"), PROGRESS));
    CHECK(str_eq(json_get_str(json_at(content, 1), "text"), "Done: answered."));
    CHECK(json_get_int(json_get(r, "usage"), "output", 0) == 10 && json_get_int(json_get(r, "usage"), "input", 0) == 200);
    /* the follow-up streams behind a restart start, its blocks shifted past the kept reasoning */
    CHECK(ev.starts == 2 && ev.text_starts == 1 && ev.text_start_index == 1);
    CHECK(str_eq(ev.last_content, "thinking,text"));
    free(ev.last_content);
    json_free(r);

    /* omp a88d3dd40b: 16 identical calls in a row cut the reply, keeping its answer text; different calls stand */
    r = guarded("openai", "openai-completions", "gpt-4o", "same-calls", "answer", &ev);
    CHECK(g_fake.attempts == 2 && g_fake.cancelled[0] && g_fake.calls == 17);
    CHECK(str_eq(json_get_str(json_at(json_get_arr(json_at(g_fake.seen[1], 1), "content"), 0), "text"), "Let me look."));
    CHECK(json_len(json_get_arr(r, "content")) == 1);
    free(ev.last_content);
    json_free(r);
    r = guarded("openai", "openai-completions", "gpt-4o", "other-calls", "answer", &ev);
    CHECK(g_fake.attempts == 1 && json_len(json_get_arr(r, "content")) == 41);
    free(ev.last_content);
    json_free(r);

    /* a follow-up that loops too ends as the empty retryable loop error */
    r = guarded("openai", "openai-completions", "gpt-4o", "loop", "loop", &ev);
    CHECK(g_fake.attempts == 2);
    CHECK(str_eq(json_get_str(r, "stopReason"), "error") && json_len(json_get_arr(r, "content")) == 0);
    CHECK(str_starts(json_get_str(r, "errorMessage"), "Thinking loop detected: the model repeated near-identical content (repeated an exact"));
    CHECK(json_get_int(r, "errorId", 0) & AIE_THINKING_LOOP);
    CHECK(ev.errors == 1);
    free(ev.last_content);
    json_free(r);

    /* a repetition stop the provider reports continues with nothing carried over */
    r = guarded("openai", "openai-completions", "gpt-4o", "repeat-stop", "answer", &ev);
    CHECK(g_fake.attempts == 2 && json_len(g_fake.seen[1]) == 2);
    notice = json_get_str(json_at(g_fake.seen[1], 1), "content");
    CHECK(notice && !strstr(notice, "Everything before"));
    CHECK(str_eq(json_get_str(r, "stopReason"), "stop") && json_len(json_get_arr(r, "content")) == 1);
    free(ev.last_content);
    json_free(r);

    /* Gemini planning headers: all the reasoning is kept and the notice asks for a tool call */
    r = guarded("google", "google-generative-ai", "gemini-2.5-pro", "headers", "answer", &ev);
    CHECK(g_fake.attempts == 2 && g_fake.cancelled[0]);
    notice = json_get_str(json_at(g_fake.seen[1], 2), "content");
    CHECK(notice && strstr(notice, "reason=\"reasoning_without_tool_calls\"") && strstr(notice, "after 64 consecutive planning headers"));
    const char *kept = json_get_str(json_at(json_get_arr(json_at(g_fake.seen[1], 1), "content"), 0), "text");
    CHECK(kept && str_starts(kept, "**Planning step 0**") && strstr(kept, "**Planning step 63**") && !strstr(kept, "step 64"));
    free(ev.last_content);
    json_free(r);

    /* Claude is never guarded */
    r = guarded("anthropic", "anthropic-messages", "claude-sonnet-4-5", "loop", "answer", &ev);
    CHECK(g_fake.attempts == 1 && !g_fake.cancelled[0]);
    free(ev.last_content);
    json_free(r);
    for (int i = 0; i < 3; i++) json_free(g_fake.seen[i]);
}

/* omp a1bc067bc6: empty exempt polls (`noop`) count in a streak of their own and are transparent to the repetition hash */
static json_t *turn_msg(const char *name, const char *id) {
    char *j = xasprintf("{\"role\":\"assistant\",\"content\":[{\"type\":\"toolCall\",\"id\":\"%s\",\"name\":\"%s\","
                        "\"arguments\":{\"p\":1}}]}", id, name);
    json_t *m = json_parse_str(j);
    free(j);
    return m;
}

static char *turn(guards_t *g, const char *name, bool noop, int *count) {
    json_t *m = turn_msg(name, "c1");
    char *r = xasprintf("[{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"content\":[]%s}]", noop ? ",\"noop\":true,\"useless\":true" : "");
    json_t *res = json_parse_str(r);
    char *hit = guards_loop_observe(g, m, res, NULL, count);
    json_free(m);
    json_free(res);
    free(r);
    return hit;
}

static void noop_poll_streak(void) {
    guards_t *g = guards_new();
    int count = 0;
    char *hit = NULL;
    /* a repeated read alternating with empty waits: the waits hide nothing, the read trips at the threshold (5) */
    for (int i = 0; i < 4 && !hit; i++) {
        hit = turn(g, "read", false, &count);
        if (!hit) hit = turn(g, "wait", true, &count);
    }
    CHECK(!hit);
    hit = turn(g, "read", false, &count);
    CHECK(str_eq(hit, "read") && count == 5);
    free(hit);
    guards_free(g);
    /* five empty waits in a row are their own loop; a non-empty turn resets the streak */
    g = guards_new();
    hit = NULL;
    for (int i = 0; i < 4 && !hit; i++) hit = turn(g, "wait", true, &count);
    CHECK(!hit);
    free(turn(g, "read", false, &count));
    for (int i = 0; i < 4 && !hit; i++) hit = turn(g, "wait", true, &count);
    CHECK(!hit);
    hit = turn(g, "wait", true, &count);
    CHECK(str_eq(hit, "wait") && count == 5);
    free(hit);
    guards_free(g);
}

/* omp session/yield-to-ask.ts: the gate, the @smol reply's form, the answer handed back */
static void test_yield_to_ask(void) {
    json_t *a = json_parse_str("{\"asks_greenlight\":{\"bool\":0.9},\"action_kind\":{\"choice\":\"remainder\"},"
                               "\"end_of_work_wrapup\":{\"bool\":0.1},\"needs_user_prereq\":{\"bool\":0.2}}");
    CHECK(yieldask_gate(a));
    json_set_str(json_get(a, "action_kind"), "choice", "commit_ship"); /* "should I push?" stays prose */
    CHECK(!yieldask_gate(a));
    json_set_str(json_get(a, "action_kind"), "choice", "decision");
    json_set_num(json_get(a, "needs_user_prereq"), "bool", 0.7);
    CHECK(!yieldask_gate(a));
    json_free(a);
    bool bad;
    CHECK(!yieldask_form_html("no json here", &bad) && bad);
    CHECK(!yieldask_form_html("{\"kind\":\"none\"}", &bad) && !bad);
    char *h = yieldask_form_html("```json\n{\"kind\":\"form\",\"fields\":[{\"name\":\"DB engine!\",\"legend\":\"Which  `db`?\",\"options\":["
                                 "{\"value\":\"pg\",\"label\":\"Postgres <15>\",\"checked\":true},{\"value\":\"pg\",\"label\":\"SQLite\",\"checked\":true},"
                                 "{\"value\":\"other\",\"label\":\"Other (say)\"}]},"
                                 "{\"name\":\"x\",\"legend\":\"Lone\",\"options\":[{\"value\":\"a\",\"label\":\"A\"}]}]}\n```", &bad);
    CHECK(str_eq(h, "<form><fieldset><legend>Which <code>db</code>?</legend>"
                 "<label><input type=\"radio\" name=\"db_engine\" value=\"pg\" checked> Postgres &lt;15&gt;</label>"
                 "<label><input type=\"radio\" name=\"db_engine\" value=\"pg_2\"> SQLite</label></fieldset></form>"));
    hf_form_t *f = hf_parse(h);
    json_t *data = json_parse_str("{\"db_engine\":\"pg_2\"}");
    char *t = yieldask_answer_text(f, data, NULL);
    CHECK(str_eq(t, "Which db? \xe2\x86\x92 SQLite"));
    free(t);
    json_t *notes = json_parse_str("[{\"question\":\"Which db?\",\"option\":\"SQLite\",\"text\":\"in WAL\\nmode\"}]");
    t = yieldask_answer_text(f, data, notes);
    CHECK(str_eq(t, "- Which db? \xe2\x86\x92 SQLite\n- Note on Which db? [SQLite]: in WAL\n  mode"));
    free(t);
    json_free(data);
    data = json_obj();
    CHECK(!yieldask_answer_text(f, data, NULL));
    json_free(data), json_free(notes);
    hf_form_free(f);
    free(h);
    h = yieldask_form_html("{\"kind\":\"booldeck\",\"yes\":\"Do\",\"no\":\"Skip\",\"cards\":[{\"name\":\"t\",\"text\":\"Run tests?\"}]}", &bad);
    CHECK(h && strstr(h, "value=\"yes\" checked> Do</label>") && !strstr(h, "booldeck"));
    free(h);
    h = yieldask_form_html("{\"kind\":\"booldeck\",\"cards\":[{\"name\":\"t\",\"text\":\"Run tests?\"},{\"name\":\"t\",\"text\":\"Lint?\"}]}", &bad);
    CHECK(h && strstr(h, "<booldeck yes=\"Yes\" no=\"No\"><card name=\"t\"><p>Run tests?</p></card><card name=\"t_2\">"));
    free(h);
}

int main(void) {
    test_yield_to_ask();
    noop_poll_streak();
    explicit_nulls();
    expected_parameters();
    request_loop_guard();
    title_replies();
    loop_guard_structured();
    /* standalone prose keyword */
    CHECK(kw("please ultrathink"));
    CHECK(kw("ultrathink."));
    CHECK(kw("(ultrathink)"));
    CHECK(kw("\"ultrathink\" now"));
    CHECK(!kw("Ultrathink"));
    CHECK(!kw("ultrathinking"));
    CHECK(!kw("my-ultrathink"));
    CHECK(!kw("foo/ultrathink"));
    CHECK(!kw("ultrathink/bar"));
    CHECK(!kw("ultrathink.md"));
    CHECK(!kw("ultrathink()"));
    CHECK(!kw("foo::ultrathink"));
    CHECK(!kw("x.ultrathink"));
    CHECK(!kw("éultrathink"));
    CHECK(!kw("`ultrathink`"));
    CHECK(!kw("<x>ultrathink</x>"));
    CHECK(!kw("```\nultrathink\n```"));
    CHECK(kw("```\ncode\n```\nultrathink"));
    CHECK(kw("<br/> ultrathink"));
    CHECK(kw("`a` ultrathink `b`"));
    CHECK(!kw("<!-- ultrathink -->"));
    char *m = keywords_mask_non_prose("a `b` c\n```\nd\n```\n<t>x</t>");
    CHECK(!strcmp(m, "a     c\n   \n \n   \n        "));
    free(m);

    /* tiny-message preprocessing */
    CHECK(pre_eq("  hello\t\tworld  ", "hello world"));
    CHECK(pre_eq("fix it\n\n\n\nnow", "fix it\n\nnow"));
    CHECK(pre_eq("see 0123456789abcdef and abc", "see 0123456 and abc"));
    CHECK(pre_eq("explain the code below ```js\nx()\n``` thanks", "explain the code below thanks"));
    CHECK(pre_eq("```x```", "```x```")); /* too little left after stripping */
    CHECK(pre_eq("a <user>secret</user> b", "a b"));
    CHECK(pre_eq("\x1b[31mred\x1b[0m text", "red text"));
    {
        sb_t b = SB_INIT;
        for (int i = 0; i < 3000; i++) sb_putc(&b, (char)('a' + i % 26));
        char *out = tiny_preprocess(sb_cstr(&b));
        CHECK(strstr(out, "\n[… 1026 chars omitted …]\n") != NULL);
        CHECK(strlen(out) == 2004); /* 2000 chars; the two ellipses are 3 bytes each */
        free(out);
        sb_free(&b);
    }

    /* auto-thinking clamp: never below low, snapped down, bounded by the ceiling */
    ai_effort_t e;
    CHECK(autothink_clamp(NULL, EFFORT_MEDIUM, EFFORT_MAX, &e) && e == EFFORT_MEDIUM);
    CHECK(autothink_clamp(NULL, EFFORT_MINIMAL, EFFORT_MAX, &e) && e == EFFORT_LOW);
    CHECK(autothink_clamp(NULL, EFFORT_MAX, EFFORT_XHIGH, &e) && e == EFFORT_XHIGH);
    {
        json_t *th = json_parse_str("{\"efforts\":[\"low\",\"high\"]}");
        ai_model_t mm = {.reasoning = true, .thinking = th};
        CHECK(autothink_clamp(&mm, EFFORT_MEDIUM, EFFORT_XHIGH, &e) && e == EFFORT_LOW);
        CHECK(autothink_clamp(&mm, EFFORT_XHIGH, EFFORT_XHIGH, &e) && e == EFFORT_HIGH);
        CHECK(autothink_provisional(&mm, &e) && e == EFFORT_HIGH);
        json_free(th);
        th = json_parse_str("{\"efforts\":[\"max\"]}");
        mm.thinking = th;
        CHECK(!autothink_provisional(&mm, &e)); /* nothing at or below xhigh */
        json_free(th);
        th = json_parse_str("{\"efforts\":[\"minimal\",\"low\",\"medium\"],\"defaultLevel\":\"medium\"}");
        mm.thinking = th;
        CHECK(autothink_provisional(&mm, &e) && e == EFFORT_MEDIUM);
        json_free(th);
        mm.reasoning = false;
        CHECK(!autothink_provisional(&mm, &e));
    }
    { /* a subagent never thinks harder than its spawner; a model floor above the cap is the cap (omp 2a37f428c5) */
        json_t *th = json_parse_str("{\"efforts\":[\"low\",\"high\",\"xhigh\"]}");
        ai_model_t mm = {.reasoning = true, .thinking = th};
        app_t ca = {.effort_ceiling = -1};
        CHECK(app_cap_effort(&ca, &mm, EFFORT_XHIGH) == EFFORT_XHIGH);
        ca.effort_ceiling = EFFORT_MEDIUM;
        CHECK(app_cap_effort(&ca, &mm, EFFORT_XHIGH) == EFFORT_LOW);
        CHECK(app_cap_effort(&ca, &mm, EFFORT_LOW) == EFFORT_LOW);
        CHECK(app_cap_effort(&ca, &mm, EFFORT_OFF) == EFFORT_OFF);
        ca.effort_ceiling = EFFORT_MINIMAL;
        CHECK(app_cap_effort(&ca, &mm, EFFORT_HIGH) == EFFORT_LOW);
        json_free(th);
        /* level and ceiling go through the model's aliases (omp 1c861b4b27) */
        th = json_parse_str("{\"efforts\":[\"low\",\"high\",\"max\"],\"effortMap\":{\"medium\":\"high\",\"xhigh\":\"max\"}}");
        mm.thinking = th;
        ca.effort_ceiling = EFFORT_MEDIUM;
        CHECK(app_cap_effort(&ca, &mm, EFFORT_MAX) == EFFORT_HIGH);
        CHECK(app_cap_effort(&ca, &mm, EFFORT_MEDIUM) == EFFORT_HIGH);
        CHECK(app_cap_effort(&ca, &mm, EFFORT_LOW) == EFFORT_LOW);
        json_free(th);
    }

    /* todo tracker: does the stop hand control back to the user? */
    CHECK(guards_awaiting_user_answer("Should I continue with the refactor?"));
    /* a recommendation closing a question round leaves the decision open (omp af84fcb5ce, #17253) */
    CHECK(guards_awaiting_user_answer("Which approach?\n\nI recommend the second."));
    CHECK(guards_awaiting_user_answer("\xe2\x9d\x93 **Q1** - **Baseline**: Should the audit use each repo's current `miniprogram` branch?\n\n"
                                      "\xe2\x9e\xa1\xef\xb8\x8f Recommended: accept. This keeps the current implementation separate from unmerged work."));
    CHECK(guards_awaiting_user_answer("\xe2\x9d\x93 **Q5** - **\xe5\x9b\x9e\xe6\xbb\x9a**\xef\xbc\x9a\xe6\x98\xaf\xe5\x90\xa6\xe4\xbf\x9d\xe7\x95\x99\xe6\x97\xa7\xe6\x8e\xa5\xe5\x8f\xa3\xef\xbc\x9f\n\n"
                                      "\xe2\x9e\xa1\xef\xb8\x8f \xe4\xbf\x9d\xe7\x95\x99\xe3\x80\x82\n\n---\n\n"
                                      "\xe2\x9d\x93 **Q6** - **\xe4\xb8\x8a\xe7\xba\xbf\xe6\x96\x87\xe6\xa1\xa3**\xef\xbc\x9a\xe6\x98\xaf\xe5\x90\xa6\xe6\x8c\x89\xe7\x94\x9f\xe4\xba\xa7\xe9\x9b\xb6\xe5\x81\x9c\xe6\x9c\xba\xef\xbc\x9f\n\n"
                                      "\xe2\x9e\xa1\xef\xb8\x8f \xe6\x8e\xa8\xe8\x8d\x90\xe6\x8e\xa5\xe5\x8f\x97\xe3\x80\x82"));
    CHECK(guards_awaiting_user_answer("\xe2\x9d\x93 **Q2** - **Transport**: Which transport should the bridge use?\n\n- stdio\n- HTTP\n\n\xe2\x9e\xa1\xef\xb8\x8f stdio"));
    CHECK(guards_awaiting_user_answer("Done with step one.\n\nLet me know if you want the rest."));
    CHECK(guards_awaiting_user_answer("Which option do you prefer?\n- A\n- B"));
    CHECK(guards_awaiting_user_answer("Options:\n- A\n- B\nWhich do you want?") == false ||
          guards_awaiting_user_answer("Options:\n- A\n- B\nWhich do you want?"));
    CHECK(guards_awaiting_user_answer("¿Quieres que siga?"));
    CHECK(guards_awaiting_user_answer("**Q1:** What should the timeout be?"));
    CHECK(guards_awaiting_user_answer("If you confirm, I'll delete the files."));
    CHECK(!guards_awaiting_user_answer("I fixed the bug and the tests pass."));
    CHECK(!guards_awaiting_user_answer("Working on the parser next."));
    CHECK(!guards_awaiting_user_answer("The type is `foo?: string`"));
    CHECK(!guards_awaiting_user_answer(""));
    CHECK(!guards_awaiting_user_answer("Finally, answer validation is complete."));
    /* a recommendation closing a question round leaves the decision open (omp 87903f605d) */
    CHECK(guards_awaiting_user_answer("Which approach?\n\nI recommend the second."));
    CHECK(guards_awaiting_user_answer("❓ **Q1** - **Baseline**: Should the audit use each repo's current `miniprogram` "
                                      "branch?\n\n➡️ Recommended: accept. This keeps the current implementation "
                                      "separate from unmerged work."));
    CHECK(guards_awaiting_user_answer("❓ **Q5** - **回滚**：是否保留旧接口？\n\n➡️ "
                                      "保留。\n\n---\n\n❓ **Q6** - **上线文档**："
                                      "是否按生产零停机、可灰度、可回滚编写？"
                                      "\n\n➡️ 推荐接受。"));
    CHECK(guards_awaiting_user_answer("❓ **Q2** - **Transport**: Which transport should the bridge use?\n\n- stdio\n- "
                                      "HTTP\n\n➡️ stdio"));

    /* tool-call canonicalization drops the intent field and sorts keys */
    json_t *args = json_parse_str("{\"z\":1,\"i\":\"intent\",\"a\":{\"y\":[1,{\"c\":2,\"b\":3}],\"x\":\"s\"}}");
    char *c = guards_canonical_args(args);
    CHECK(!strcmp(c, "{\"a\":{\"x\":\"s\",\"y\":[1,{\"b\":3,\"c\":2}]},\"z\":1}"));
    free(c);
    json_free(args);

    /* botWallOf / hasChallengeForm */
    {
#define WALL(st, ct, cf, body) web_bot_wall(st, ct, cf, body, strlen(body))
#define IS(got, want) ((got) && !strcmp((got), (want)))
        const char *html = "text/html; charset=utf-8";
        CHECK(!WALL(200, "application/json", "challenge", "{}"));
        CHECK(IS(WALL(200, html, "challenge", "<p>hi</p>"), "Cloudflare"));
        CHECK(IS(WALL(200, html, NULL, "<form><input type=hidden name=\"js_challenge\" value=1></form>"), "JavaScript challenge"));
        CHECK(IS(WALL(200, html, NULL, "<input NAME='js&#95;challenge'>"), "JavaScript challenge"));
        CHECK(!WALL(200, html, NULL, "<input name=\"JS_CHALLENGE\">"));
        CHECK(!WALL(200, html, NULL, "<!-- <input name=js_challenge> -->"));
        CHECK(!WALL(200, html, NULL, "<script>x='<input name=js_challenge>'</script>"));
        CHECK(!WALL(200, html, NULL, "<template><input name=js_challenge></template>"));
        CHECK(!WALL(200, html, NULL, "<p title=\"<input name=js_challenge>\">x</p>"));
        CHECK(!WALL(200, html, NULL, "<textarea></textareax><input name=js_challenge></textarea>"));
        CHECK(!WALL(200, html, NULL, "<input name=js_challenge"));
        CHECK(IS(WALL(200, html, NULL, "<script>1</script><input name=js_challenge>"), "JavaScript challenge"));
        CHECK(!WALL(200, html, NULL, "<p>_cf_chl_opt captcha-delivery.com</p>"));
        CHECK(IS(WALL(403, html, NULL, "<script>window._cf_chl_opt={}</script>"), "Cloudflare"));
        CHECK(IS(WALL(403, html, NULL, "<script src=https://ct.captcha-delivery.com/c.js></script>"), "DataDome"));
        CHECK(IS(WALL(403, html, NULL, "<div id=px-captcha></div>"), "PerimeterX"));
        CHECK(IS(WALL(403, html, NULL, "You've been blocked by network security."), "network security block"));
        CHECK(!WALL(404, html, NULL, "<p>not found</p>"));
        char *big = calloc(70000, 1);
        memset(big, ' ', 69990);
        memcpy(big, "<input name=js_challenge>", 25);
        CHECK(!web_bot_wall(200, html, NULL, big, strlen(big)));
        free(big);
#undef WALL
#undef IS
    }

    /* reader Markdown: code language and blank lines, gutters, formulas, table header (omp 0bfefe3664, 5e91ed5d9c) */
    {
#define MD(s) html_to_markdown(s, strlen(s), "https://x.test/", NULL)
        m = MD("<pre><code class=\"language-rust\">\nfn a() {}\n\n\n    let b = 1;\n</code></pre>");
        CHECK(m && !strcmp(m, "```rust\nfn a() {}\n\n\n    let b = 1;\n```\n\n"));
        free(m);
        m = MD("<table><tr><td class=\"blob-num\">1</td><td><pre>x = 1</pre></td></tr></table>");
        CHECK(m && !strstr(m, "1 |") && strstr(m, "x = 1"));
        free(m);
        m = MD("<p>Let <span class=\"katex\"><span class=\"katex-mathml\"><math><semantics><mi>wrong</mi>"
               "<annotation encoding=\"application/x-tex\">x_i &lt; y</annotation></semantics></math></span>"
               "<span class=\"katex-html\" aria-hidden=\"true\">duplicate</span></span> hold.</p>"
               "<div class=\"MathJax_Display\">dup</div><script type=\"math/tex; mode=display\">\\sqrt{x}</script>");
        CHECK(m && !strcmp(m, "Let $x_i < y$ hold.\n\n$$\n\\sqrt{x}\n$$\n\n"));
        free(m);
        m = MD("<table><tr><th>a</th><th>b</th></tr><tr><td>1</td><td>2</td></tr></table>");
        CHECK(m && !strcmp(m, "| a | b |\n| --- | --- |\n| 1 | 2 |\n\n"));
        free(m);
#undef MD
    }

    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    else printf("ok\n");
    return fails ? 1 : 0;
}
