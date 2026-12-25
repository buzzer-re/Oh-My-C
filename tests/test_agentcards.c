/* test_agentcards.c - the nodes the agent tools describe to a Tern terminal (ui/tools/tc_{todo,task,wait,ask,forge,irc,...}.c).
 * What the same nodes look like in cells is test_toolcards.c. */
#include "core/core.h"
#include "core/json.h"
#include "tui/symbols.h"
#include "tui/theme.h"
#include "ui/tools/tc_common.h"

static int failures;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fputc('\n', stderr);                                 \
            failures++;                                          \
        }                                                        \
    } while (0)

static json_t *J(const char *s) {
    json_t *j = s ? json_parse_str(s) : NULL;
    if (s && !j) {
        fprintf(stderr, "bad json in test: %s\n", s);
        exit(1);
    }
    return j;
}

/* a call's node; `result` {content, details}, NULL while it runs. The JSON outlives the node. */
typedef struct {
    json_t *args, *result;
    tc_call_t c;
    tui_node_t *n;
} card_t;

static card_t card(const char *tool, const char *args, const char *result, tc_call_t with) {
    card_t k = {.args = J(args), .result = J(result), .c = with};
    k.c.name = tool;
    k.c.args = k.args;
    k.c.content = json_get_arr(k.result, "content");
    k.c.details = json_get_obj(k.result, "details");
    k.c.has_result = k.result != NULL;
    k.c.spinner = -1;
    if (!k.result) k.c.partial = true;
    k.n = tc_describe(&k.c);
    return k;
}

static void drop(card_t *k) {
    tui_node_unref(k->n);
    json_free(k->args);
    json_free(k->result);
}

static const char *str_of(const tui_node_t *n, const char *prop) { return n && pt_str(n, prop) ? pt_str(n, prop) : ""; }

/* the first node of `role` below `n` */
static tui_node_t *by_role(tui_node_t *n, const char *role) {
    for (size_t i = 0; n && i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (str_eq(tui_node_role(c), role)) return c;
        if ((c = by_role(c, role))) return c;
    }
    return NULL;
}

static tui_node_t *by_key(tui_node_t *n, const char *key) {
    for (size_t i = 0; n && i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (str_eq(tui_node_key(c), key)) return c;
        if ((c = by_key(c, key))) return c;
    }
    return NULL;
}

static bool plain_is(const tui_node_t *n, const char *want) {
    char *t = n ? tc_node_plain(n) : xstrdup("");
    bool ok = str_eq(t, want);
    if (!ok) fprintf(stderr, "  got [%s]\n", t);
    free(t);
    return ok;
}

/* ---------- untrusted text ---------- */

static size_t dirty_json(const json_t *v) {
    size_t bad = 0;
    const char *k;
    json_t *x;
    if (json_is_str(v))
        for (const char *p = json_sv(v); *p; p++) bad += ((unsigned char)*p < 0x20 && *p != '\n' && *p != '\t') || *p == 0x7f;
    json_arr_foreach(v, i, x) bad += dirty_json(x);
    json_obj_foreach(v, i, k, x) if (strcmp(k, "term") != 0) bad += dirty_json(x);
    return bad;
}

/* escape sequences and control characters in what a Tern terminal is sent; only `ansi` text may hold them */
static size_t dirty(const tui_node_t *n) {
    size_t bad = strcmp(tui_node_kind(n), "ansi") ? dirty_json(tui_node_props(n)) : 0;
    if (bad) {
        char *d = json_dump(tui_node_props(n), 0);
        fprintf(stderr, "  %s %s\n", tui_node_kind(n), d);
        free(d);
    }
    for (size_t i = 0; i < tui_node_count(n); i++) bad += dirty(tui_node_at(n, i));
    return bad;
}

#define X "a\\u001b[31mb\\u0007c\\td"
static void untrusted_text(void) {
    static const struct {
        const char *tool, *args, *result;
    } C[] = {
        {"todo", "{\"op\":\"" X "\",\"task\":\"" X "\"}", NULL},
        {"todo", "{}", "{\"content\":[],\"details\":{\"phases\":[{\"name\":\"" X "\",\"tasks\":[{\"content\":\"" X "\",\"status\":\"" X "\"}]}]}}"},
        {"mcp__s_t", "{\"" X "\":\"" X "\"}", "{\"content\":[{\"type\":\"text\",\"text\":\"" X "\"}],\"details\":{\"serverName\":\"" X "\",\"mcpToolName\":\"" X "\"}}"},
        {"goal", "{\"op\":\"" X "\",\"objective\":\"" X "\"}", NULL},
        {"goal", "{}", "{\"content\":[],\"details\":{\"goal\":{\"objective\":\"" X "\",\"status\":\"" X "\"},\"completionBudgetReport\":\"" X "\"}}"},
        {"debug", "{\"action\":\"" X "\",\"program\":\"" X "\"}", "{\"content\":[{\"type\":\"text\",\"text\":\"" X "\"}],\"details\":{\"snapshot\":{\"id\":\"" X "\",\"source\":{\"path\":\"" X "\"}}}}"},
        {"resolve", "{\"action\":\"" X "\",\"reason\":\"" X "\"}", "{\"content\":[],\"details\":{\"label\":\"" X ": " X "\",\"reason\":\"" X "\"}}"},
        {"propose", "{\"title\":\"" X "\"}", "{\"content\":[{\"type\":\"text\",\"text\":\"" X "\"}]}"},
        {"lsp", "{\"action\":\"" X "\",\"file\":\"" X "\",\"symbol\":\"" X "\"}", "{\"content\":[{\"type\":\"text\",\"text\":\"" X ":1:2 [error] " X "\"}]}"},
        {"lsp", "{}", "{\"content\":[{\"type\":\"text\",\"text\":\"Found 1 reference(s):\\n  " X ":1:2\\n    1: " X "\"}]}"},
        {"web_search", "{\"query\":\"" X "\"}", "{\"content\":[],\"details\":{\"response\":{\"provider\":\"" X "\",\"model\":\"" X "\",\"sources\":[{\"title\":\"" X "\",\"url\":\"https://" X "/x\",\"publishedDate\":\"" X "\",\"snippet\":\"" X "\"}]}}}"},
        {"web_search", "{}", "{\"content\":[],\"details\":{\"error\":\"" X "\"}}"},
        {"github", "{\"op\":\"" X "\",\"repo\":\"" X "\"}", "{\"content\":[],\"details\":{\"watch\":{\"mode\":\"run\",\"repo\":\"" X "\",\"run\":{\"id\":\"" X "\",\"workflowName\":\"" X "\",\"jobs\":[{\"id\":1,\"name\":\"" X "\",\"steps\":[{\"number\":1,\"name\":\"" X "\",\"status\":\"" X "\"}]}]},\"failedLogs\":[{\"jobName\":\"" X "\",\"tail\":\"" X "\",\"available\":true}]}}}"},
        {"gitlab", "{\"op\":\"x\"}", "{\"content\":[],\"details\":{\"watch\":{\"repo\":\"" X "\",\"pipelineId\":1,\"ref\":\"" X "\",\"status\":\"" X "\",\"note\":\"" X "\",\"jobs\":[{\"id\":1,\"name\":\"" X "\"}],\"failedLogs\":[{\"jobName\":\"" X "\",\"stage\":\"" X "\",\"unavailableReason\":\"" X "\"}]}}}"},
        {"task", "{\"agent\":\"" X "\",\"context\":\"" X "\",\"tasks\":[{\"name\":\"" X "\",\"agent\":\"" X "\",\"task\":\"" X "\"}]}", NULL},
        {"task", "{}", "{\"content\":[{\"type\":\"text\",\"text\":\"Applied patches: " X "\"}],\"details\":{\"results\":[{\"id\":\"" X "\",\"agent\":\"" X "\",\"task\":\"" X "\",\"output\":\"" X "\",\"error\":\"" X "\",\"resolvedModel\":\"" X "\",\"resolvedModelRoute\":\"" X "\",\"durationMs\":1}],\"progress\":[{\"id\":\"p\",\"status\":\"running\",\"task\":\"" X "\",\"stage\":\"" X "\",\"currentTool\":\"" X "\",\"currentToolArgs\":\"" X "\",\"retryState\":{\"errorMessage\":\"" X "\"}}]}}"},
        {"wait", "{}", "{\"content\":[],\"details\":{\"jobs\":[{\"id\":\"" X "\",\"type\":\"bash\",\"status\":\"failed\",\"label\":\"" X "\",\"stage\":\"" X "\",\"errorText\":\"" X "\"},{\"id\":\"b\",\"type\":\"task\",\"status\":\"running\"}],\"agents\":[{\"id\":\"" X "\",\"activity\":\"" X "\",\"parentId\":\"" X "\"}]}}"},
        {"ask", "{\"html\":\"<p>" X "</p><label>" X "<input name=a placeholder='" X "'></label><pre>" X "</pre>\"}", NULL},
        {"ask", "{}", "{\"content\":[],\"details\":{\"answers\":[{\"name\":\"a\",\"question\":\"" X "\",\"answer\":\"" X "\"}],\"notes\":[{\"name\":\"a\",\"question\":\"" X "\",\"option\":\"" X "\",\"value\":\"v\",\"text\":\"" X "\"}]}}"},
        {"think", "{\"thoughts\":\"" X "\"}", NULL},
    };
    for (size_t i = 0; i < ARRAY_LEN(C); i++) {
        card_t k = card(C[i].tool, C[i].args, C[i].result, (tc_call_t){.label = "Label", .args_complete = true});
        CHECK(k.n && dirty(k.n) == 0, "%s (%zu) sends control characters", C[i].tool, i);
        drop(&k);
    }
}

/* ---------- todo ---------- */

static void todo_list(void) {
    card_t k = card("todo", "{\"op\":\"done\",\"task\":\"b\"}",
                    "{\"content\":[],\"details\":{\"phases\":[{\"name\":\"Empty\",\"tasks\":[]},{\"name\":\"One\",\"tasks\":[{\"content\":\"a\",\"status\":\"completed\"},"
                    "{\"content\":\"b\",\"status\":\"abandoned\"}]},{\"name\":\"Two\",\"tasks\":[{\"content\":\"c\",\"status\":\"in_progress\"}]}]}}",
                    (tc_call_t){0});
    tui_node_t *list = by_key(k.n, "checklist");
    const json_t *phases = list ? pt_prop(list, "phases") : NULL, *one = json_at(phases, 0);
    CHECK(str_eq(str_of(k.n, "target"), "2/3"), "closed of all: %s", str_of(k.n, "target"));
    CHECK(!pt_flag(k.n, "collapsed") && json_is_bool(pt_prop(k.n, "collapsed")), "a list starts open whatever the transcript's state");
    CHECK(json_len(phases) == 2 && json_get_bool(one, "collapsed", false) && !json_get_bool(json_at(phases, 1), "collapsed", true),
          "an empty phase is left out, a finished one folds");
    CHECK(str_eq(json_get_str(json_at(json_get(one, "items"), 1), "status"), "dropped") &&
              str_eq(json_get_str(json_at(json_get(json_at(phases, 1), "items"), 0), "status"), "active"),
          "statuses in the protocol's words");
    drop(&k);
}

/* ---------- task ---------- */

static void task_agents(void) {
    card_t k = card("task", "{\"context\":\"shared  ctx\",\"tasks\":[{\"name\":\"Anna.Bob\",\"task\":\"Complete assignment thoroughly:\\n\\nfix\\nit\"},{\"agent\":\"reviewer\",\"task\":\"t\"}]}",
                    NULL, (tc_call_t){.exec_started = true});
    tui_node_t *anna = by_key(k.n, "Anna.Bob"), *second = by_key(k.n, "#2");
    CHECK(str_eq(str_of(k.n, "target"), "2 agents"), "spawns counted: %s", str_of(k.n, "target"));
    CHECK(str_eq(str_of(anna, "name"), "Anna>Bob") && str_eq(str_of(anna, "task"), "fix it") && str_eq(str_of(anna, "status"), "pending"), "a spawn: %s",
          str_of(anna, "task"));
    CHECK(str_eq(str_of(second, "agent"), "reviewer") && str_eq(str_of(second, "name"), "#2"), "an unnamed spawn");
    drop(&k);

    static const char RUN[] = "{\"content\":[{\"type\":\"text\",\"text\":\"Spawned\"}],\"details\":{\"async\":{\"state\":\"running\"},\"results\":[{\"id\":\"Done\",\"task\":\"x\",\"exitCode\":0,"
                              "\"output\":\"# out\",\"durationMs\":1500,\"requests\":2}],\"totalDurationMs\":1500,\"progress\":[{\"id\":\"Done\",\"status\":\"completed\"},{\"id\":\"Live\",\"status\":\"running\","
                              "\"task\":\"go\",\"stage\":\"step 1\",\"currentTool\":\"bash\",\"currentToolIntent\":\"Tests: run them\",\"currentToolStartMs\":1000,\"toolCount\":3,"
                              "\"contextTokens\":50000,\"contextWindow\":200000,\"durationMs\":9000}]}}";
    k = card("task", "{}", RUN, (tc_call_t){.partial = true, .exec_started = true, .now_ms = 5000});
    tui_node_t *live = by_key(k.n, "Live"), *done = by_key(k.n, "Done");
    const json_t *stats = live ? pt_prop(live, "stats") : NULL, *tool = live ? pt_prop(live, "tool") : NULL;
    CHECK(tui_node_count(k.n) == 2, "a settled spawn is not listed twice: %zu", tui_node_count(k.n));
    CHECK(str_eq(str_of(live, "status"), "running") && json_get_num(stats, "context", 0) == 0.25 && json_get_int(stats, "age", 0) == 9000 && !json_get(stats, "took"),
          "a running agent counts on");
    CHECK(str_eq(json_get_str(tool, "name"), "bash") && str_eq(json_get_str(tool, "intent"), "Tests") && json_get_int(tool, "age", 0) == 4000, "what it does now");
    CHECK(str_eq(str_of(done, "status"), "done") && json_get_int(pt_prop(done, "stats"), "took", 0) == 1500 && by_role(done, "omp.task.output"), "a settled agent has its output");
    drop(&k);

    /* the card left the live region: nothing animates any more */
    k = card("task", "{}", RUN, (tc_call_t){.frozen = true, .now_ms = 5000});
    live = by_key(k.n, "Live");
    CHECK(live && !pt_prop(live, "tool") && !json_get(pt_prop(live, "stats"), "age") && !pt_prop(live, "badges"), "a frozen snapshot stands still");
    drop(&k);
}

/* ---------- wait ---------- */

static const char *click(const tui_node_t *n) { return n ? json_get_str(pt_prop(n, "actions"), "click") : NULL; }

static void wait_tiles(void) {
    static const char JOBS[] = "{\"content\":[],\"details\":{\"jobs\":[{\"id\":\"b1\",\"type\":\"bash\",\"status\":\"completed\",\"label\":\"make\\nall\",\"durationMs\":5,\"resultText\":\"built\"},"
                               "{\"id\":\"b2\",\"type\":\"bash\",\"status\":\"running\",\"label\":\"serve\",\"durationMs\":9},{\"id\":\"Anna\",\"type\":\"task\",\"status\":\"running\",\"durationMs\":9}],"
                               "\"agents\":[{\"id\":\"Bob\",\"live\":true,\"ageMs\":3}]}}";
    card_t k = card("wait", "{}", JOBS, (tc_call_t){0});
    CHECK(str_eq(click(by_key(k.n, "b1")), "job.output=b1"), "a settled job shows its output");
    CHECK(!click(by_key(k.n, "b2")), "a running command has nothing to show: no click is offered");
    CHECK(str_eq(click(by_key(k.n, "Anna")), "fleet.open=Anna") && str_eq(click(by_key(k.n, "agent:Bob")), "fleet.open=Bob"), "agents open their chat");
    CHECK(plain_is(by_role(by_key(k.n, "b1"), "omp.job.tile.title"), "make"), "a job is named by the first line of its label");
    CHECK(!by_key(k.n, "console:b1"), "no output until asked for");
    char *title = tc_plain_text(pt_prop(k.n, "title"));
    CHECK(str_eq(title, "waiting on 2 of 3 jobs 1 done"), "title: %s", title);
    free(title);
    drop(&k);

    k = card("wait", "{}", JOBS, (tc_call_t){.open_job = "b1"});
    tui_node_t *box = by_key(k.n, "console:b1");
    CHECK(box && str_eq(str_of(by_role(box, "omp.wait.output"), "text"), "built") && by_role(box, "omp.run.foot"), "the open job's output under the tiles");
    CHECK(str_eq(str_of(by_key(k.n, "b1"), "mark"), "pick"), "its tile is marked");
    drop(&k);

    /* the only job lends the card its name and its output */
    k = card("wait", "{}", "{\"content\":[],\"details\":{\"jobs\":[{\"id\":\"b1\",\"type\":\"bash\",\"status\":\"failed\",\"label\":\"make\",\"errorText\":\"no rule\"}]}}", (tc_call_t){0});
    CHECK(str_eq(str_of(k.n, "title"), "make") && !by_role(k.n, "omp.job.tile") && by_role(k.n, "omp.wait.output"), "a lone command");
    drop(&k);

    k = card("wait", "{}", "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"expired\":true}}", (tc_call_t){0});
    CHECK(pt_flag(k.n, "expired") && !tui_node_count(k.n), "a wait that ran out says so in its head alone");
    drop(&k);

    /* consecutive waits read as one card: the reported output leads its body */
    json_t *run = J("{\"waits\":3,\"earlierMs\":1,\"reports\":[{\"type\":\"bash\",\"id\":\"b1\",\"lines\":[\"one\",\"two\"],\"omitted\":4}]}");
    k = card("wait", "{}", JOBS, (tc_call_t){.run = run});
    CHECK(str_eq(tui_node_key(tui_node_at(k.n, 0)), "notify:bash:b1") && plain_is(by_role(k.n, "omp.wait.notify"), "Background job output \xc2\xb7 b1 \xc2\xb7 6 lines"), "reports lead");
    drop(&k);
    json_free(run);
}

/* ---------- ask ---------- */

/* the svg a form streams in: each state's text must extend the last, or Tern draws the picture anew every time */
static void ask_svg(void) {
    static const char HTML[] = "<p>Pick</p><svg width='9'><g><rect width='3'/><circle r='2'></circle></g></svg><label>Name<input name='n' required></label>";
    char *last = xstrdup("");
    size_t steps = 0;
    for (size_t n = strlen("<p>Pick</p><svg width='9'>"); n < strlen("<p>Pick</p><svg width='9'><g><rect width='3'/><circle r='2'></circle></g>"); n++) {
        json_t *args = json_obj();
        json_set(args, "html", json_strn(HTML, n));
        tc_call_t c = {.name = "ask", .args = args, .partial = true, .spinner = -1};
        tui_node_t *t = tc_describe(&c), *md = by_role(t, "omp.ask.figure");
        const char *text = str_of(md, "text");
        CHECK(md && pt_flag(md, "stream") && str_starts(text, last), "at %zu: [%s] does not extend [%s]", n, text, last);
        steps += strlen(text) > strlen(last);
        free(last);
        last = xstrdup(text);
        tui_node_unref(t);
        json_free(args);
    }
    CHECK(steps >= 3, "the picture grew %zu times", steps);
    free(last);
    json_t *args = json_obj();
    json_set_str(args, "html", HTML);
    tc_call_t c = {.name = "ask", .args = args, .partial = true, .args_complete = true, .spinner = -1};
    tui_node_t *t = tc_describe(&c), *md = by_role(t, "omp.ask.figure");
    CHECK(md && !pt_flag(md, "stream") && str_ends(str_of(md, "text"), "</svg>\n```"), "whole: %s", str_of(md, "text"));
    CHECK(plain_is(by_role(t, "omp.ask.label"), "Name *") && str_eq(str_of(t, "target"), "Name"), "the first question heads the card");
    tui_node_unref(t);
    json_free(args);
}

static void ask_answers(void) {
    card_t k = card("ask", "{\"html\":\"<input name=pw type=password><input name=t>\"}",
                    "{\"content\":[],\"details\":{\"answers\":[{\"name\":\"pw\",\"question\":\"Pw\",\"answer\":\"hunter2\"},{\"name\":\"t\",\"question\":\"T\",\"answer\":\"\"}],\"timedOut\":true}}",
                    (tc_call_t){0});
    char *all = json_dump(tui_node_props(tui_node_at(by_role(k.n, "omp.tool.answer"), 1)), 0);
    CHECK(!strstr(all, "hunter2") && strstr(all, "\xe2\x80\xa2"), "a password is masked: %s", all);
    free(all);
    CHECK(by_role(k.n, "omp.tool.answer.off") && by_role(k.n, "omp.tool.notice") && str_eq(str_of(k.n, "tone"), "warning"), "an empty answer and the deadline are named");
    drop(&k);
}

/* ---------- the others ---------- */

static void structured_results(void) {
    card_t k = card("mcp__s_t", "{\"q\":1,\"i\":\"Asking: s\"}", "{\"content\":[{\"type\":\"text\",\"text\":\" {\\\"a\\\":[1]}\\n\"}],\"details\":{\"serverName\":\"s\",\"mcpToolName\":\"t\"}}", (tc_call_t){0});
    CHECK(str_eq(str_of(k.n, "title"), "s/t") && str_eq(str_of(k.n, "target"), "q=1") && str_eq(str_of(k.n, "intent"), "Asking"), "an MCP head");
    drop(&k);

    k = card("github", "{\"op\":\"run_watch\"}",
             "{\"content\":[],\"details\":{\"watch\":{\"mode\":\"run\",\"repo\":\"a/b\",\"run\":{\"id\":7,\"workflowName\":\"CI\",\"jobs\":[{\"id\":1,\"name\":\"test\",\"status\":\"in_progress\","
             "\"steps\":[{\"number\":1,\"name\":\"up\",\"status\":\"completed\",\"conclusion\":\"success\"},{\"number\":2,\"name\":\"run\",\"status\":\"in_progress\"}]}]}}}}",
             (tc_call_t){.label = "GitHub", .partial = true, .exec_started = true});
    tui_node_t *job = by_key(k.n, "job:1");
    char *head = job ? tc_plain_text(pt_prop(job, "head")) : xstrdup("");
    CHECK(str_eq(head, "test  2/2 #2 run \xc2\xb7 in progress") && pt_flag(job, "collapsed"), "a folded job names its current step: %s", head);
    CHECK(by_key(k.n, "step:2") && str_eq(str_of(by_key(k.n, "step:2"), "tone"), "warning"), "its steps unfold");
    free(head);
    drop(&k);

    k = card("lsp", "{\"action\":\"references\",\"file\":\"a.c\",\"line\":3}",
             "{\"content\":[{\"type\":\"text\",\"text\":\"Found 3 reference(s):\\n  a.c:4:1\\n    4: x\\n  a.c:9:1\\n    9: y\\n  b.c:2:1\\n    2: z\"}]}", (tc_call_t){0});
    tui_node_t *code = by_key(k.n, "c4");
    CHECK(str_eq(str_of(k.n, "target"), "a.c:3") && code && json_len(pt_prop(code, "nums")) == 2 && str_eq(str_of(code, "text"), "x\ny"), "lines of a file with a gap are numbered one by one");
    CHECK(by_key(k.n, "c2") && json_get_int(tui_node_props(by_key(k.n, "c2")), "start", 0) == 2, "a run of lines by its first");
    drop(&k);

    tui_node_t *irc = tc_irc_card(" main ", "hello", 1000, false, "5s ago", false);
    CHECK(str_eq(str_of(irc, "chatPart"), "note") && str_eq(tui_node_role(irc), "omp.irc.incoming") && pt_flag(irc, "collapsible"), "a message is a note in the chat");
    tui_node_unref(irc);
    irc = tc_irc_card(NULL, " ", 0, false, NULL, false);
    CHECK(!pt_flag(irc, "collapsible") && !tui_node_count(irc), "an empty one is its head");
    tui_node_unref(irc);
}

int main(void) {
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    untrusted_text();
    todo_list();
    task_agents();
    wait_tiles();
    ask_svg();
    ask_answers();
    structured_results();
    if (failures) fprintf(stderr, "%d failures\n", failures);
    return failures != 0;
}
