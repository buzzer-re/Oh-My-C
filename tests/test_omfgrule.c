/* test_omfgrule.c - the rule `/omfg` gets from the model (omp omfg-rule.test.ts): parsing and its errors, the rule file, regexes escaped
 * twice, the check against earlier outputs and the feedback a miss gives the model. */
#include "coding/omfgrule.h"

#include <stdio.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static void same(const char *got, const char *want, int line) {
    if (str_eq(got, want)) return;
    fprintf(stderr, "FAIL %s:%d:\n--- got\n%s\n--- want\n%s\n", __FILE__, line, got ? got : "(null)", want);
    fails++;
}
#define SAME(got, want) same(got, want, __LINE__)

/* a reply with `fields` beside a description and a body */
static omfg_rule_t rule(const char *fields) {
    char *reply = xasprintf("{\"description\": \"Generated rule\", \"body\": \"Use the safer pattern.\", %s}", fields), *err;
    omfg_rule_t r;
    if (!omfg_rule_parse(reply, &r, &err)) {
        fprintf(stderr, "FAIL %s: %s\n", reply, err);
        exit(1);
    }
    free(reply);
    return r;
}

static void parse_error(const char *reply, const char *want, int line) {
    omfg_rule_t r;
    char *err;
    if (omfg_rule_parse(reply, &r, &err) || !str_starts(err, want)) {
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, err ? err : "parsed");
        fails++;
    }
    omfg_rule_free(&r);
    free(err);
}
#define PARSE_ERROR(reply, want) parse_error(reply, want, __LINE__)

static void test_parse(void) {
    char *err;
    omfg_rule_t r;
    CHECK(omfg_rule_parse("{\"name\": \" TypeScript 'Any' Guard!\", \"desc\": \"No \\\"any\\\"\", \"cond\": [\": any\", \" as any \", \": any\"], "
                          "\"scope\": [\"tool:edit(*.ts)\", \"tool:write(*.ts)\"], \"body\": \"Use `unknown`.\\r\\n\\n- or {a} generic\\n\"}",
                          &r, &err));
    SAME(r.file, "---\nname: typescript-any-guard\ndescription: \"No \\\"any\\\"\"\ncondition: [\": any\", \"as any\"]\n"
                 "scope: [\"tool:edit(*.ts)\", \"tool:write(*.ts)\"]\n---\n\nUse `unknown`.\n\n- or {a} generic");
    SAME(r.rule.name, "typescript-any-guard");
    CHECK(r.rule.condition.n == 2 && r.rule.scope.n == 2 && !r.rule.question);
    omfg_rule_free(&r);

    r = rule("\"name\": \"go-range\", \"astCondition\": \"for $I := 0; $I < $N; $I++ { $$$BODY }\", \"scope\": \"tool:write(*.go)\"");
    CHECK(r.rule.ast_condition.n == 1 && !r.rule.condition.n);
    CHECK(strstr(r.file, "\nastCondition: \"for $I := 0; $I < $N; $I++ { $$$BODY }\"\nscope: \"tool:write(*.go)\"\n---\n"));
    omfg_rule_free(&r);

    r = rule("\"name\": \"honest\", \"question\": \"Does it claim \\\"tests pass\\\"?\", \"scope\": \"text\"");
    SAME(r.rule.question, "Does it claim \"tests pass\"?");
    CHECK(!strstr(r.file, "ondition:"));
    omfg_rule_free(&r);

    char *json = omfg_rule_json("Here {it} is:\n```JSON\n{\"a\": \"}\\\"{\", \"b\": {}} tail\n```");
    SAME(json, "{\"a\": \"}\\\"{\", \"b\": {}}");
    free(json);

    PARSE_ERROR("no object", "Missing generated rule JSON object");
    PARSE_ERROR("{\"name\": \"cut", "Missing generated rule JSON object");
    PARSE_ERROR("{name: 1}", "Generated rule JSON is invalid: JSON Parse error: ");
    PARSE_ERROR("{\"name\": \" \"}", "Generated rule JSON must include a non-empty name");
    PARSE_ERROR("{\"name\": \"a\"}", "Generated rule JSON must include a non-empty description");
    PARSE_ERROR("{\"name\": \"a\", \"description\": \"d\", \"scope\": \"text\"}",
                "Generated rule JSON must include a `condition`, `astCondition`, or `question`");
    PARSE_ERROR("{\"name\": \"a\", \"description\": \"d\", \"condition\": \"x\"}", "Generated rule JSON must include at least one scope");
    PARSE_ERROR("{\"name\": \"a\", \"description\": \"d\", \"condition\": \"x\", \"scope\": \"text\"}", "Generated rule JSON must include a non-empty body");
    PARSE_ERROR("{\"name\": \"***\", \"description\": \"d\", \"condition\": \"x\", \"scope\": \"text\", \"body\": \"b\"}",
                "Rule name must contain at least one letter or digit");
    PARSE_ERROR("{\"name\": \"a\", \"description\": \"d\", \"condition\": \"[\", \"scope\": \"text\", \"body\": \"b\"}", "Invalid condition regex \"[\": ");
    PARSE_ERROR("{\"name\": \"a\", \"description\": \"d\", \"condition\": \"x\", \"scope\": \"not a scope\", \"body\": \"b\"}",
                "Rule has no valid trigger or reachable scope");
}

static void push(ttsr_outputs_t *v, ttsr_source_t source, const char *tool, const char *path, const char *content) {
    ttsr_output_t o = {.source = source, .content = xstrdup(content)};
    if (tool) {
        o.tool_name = xstrdup(tool);
        strvec_push(&o.paths, path);
        o.subject = xasprintf("`%s` call on `%s`", tool, path);
    } else o.subject = xstrdup("reply");
    vec_push(v, o);
}

/* the feedback of `fields` against `v` (owned), NULL: it matched */
static char *feedback(const char *fields, const ttsr_outputs_t *v) {
    omfg_rule_t r = rule(fields);
    omfg_check_t c;
    CHECK(!omfg_rule_check(&r, v, NULL, NULL, &c));
    CHECK(c.matched == !c.feedback && !c.unjudged);
    omfg_rule_free(&r);
    return c.feedback;
}

static void test_check(void) {
    ttsr_outputs_t v = {0};
    char *f = feedback("\"name\": \"a\", \"condition\": \"needle\", \"scope\": \"text\"", &v);
    SAME(f, "No assistant output matched condition \"needle\" within scope \"text\".\n"
            "No assistant replies, reasoning, or tool calls were available to check.");
    free(f);

    char hay[600];
    memset(hay, 'h', sizeof hay - 1);
    hay[sizeof hay - 1] = 0;
    memcpy(hay + 300, " Corner ", 8);
    push(&v, TTSR_TEXT, NULL, NULL, "Only \"hay\"\n\n  here.");
    push(&v, TTSR_TEXT, NULL, NULL, hay);
    f = feedback("\"name\": \"a\", \"condition\": [\"corners\", \"tool|corner x\"], \"scope\": [\"text\", \"thinking\"]", &v);
    char *want = xasprintf("No assistant output matched condition \"corners\", \"tool|corner x\" within scope \"text\", \"thinking\".\n"
                           "Checked outputs:\n- reply: \"Only \\\"hay\\\" here.\"\n- reply: \"\xe2\x80\xa6%.119s Corner %.133s\xe2\x80\xa6\"\n"
                           "edit/write calls are checked as the written source text; other tool calls as serialized JSON arguments, where quotes "
                           "appear escaped (\\\").\nIf the trigger looks right, fix the scope so it reaches the offending tool and file glob.",
                           hay, hay);
    SAME(f, want);
    free(want), free(f);
    CHECK(!(f = feedback("\"name\": \"a\", \"condition\": \"(?i)CORNER\", \"scope\": \"text\"", &v)));

    push(&v, TTSR_TOOL, "write", "lib/Bad.RB", "eval(\"@x\")");
    CHECK(!(f = feedback("\"name\": \"a\", \"condition\": \"\\\\\\\\beval\\\\\\\\s*\\\\\\\\(\", \"scope\": \"tool:write(*.RB)\"", &v)));
    f = feedback("\"name\": \"a\", \"condition\": \"eval\", \"scope\": [\"tool\", \"text\"]", &v);
    SAME(f, "The trigger matched the `write` call on `lib/Bad.RB`, but scope \"tool\", \"text\" is broader than the matching file-specific tool "
            "call; scope includes `text`, but the offending content was confirmed in tool arguments. Use a narrow scope such as "
            "\"tool:write(*.rb)\" and do not repeat the failed scope \"tool\", \"text\".");
    free(f);

    /* it compiles as it is, but only unescaped once it matches */
    omfg_rule_t r = rule("\"name\": \"a\", \"condition\": \"\\\\\\\\beval\", \"scope\": \"tool:write(*.RB)\"");
    omfg_check_t c;
    SAME(r.rule.condition.v[0], "\\\\beval");
    CHECK(omfg_rule_check(&r, &v, NULL, NULL, &c) && c.matched && !c.feedback);
    SAME(r.rule.condition.v[0], "\\beval");
    CHECK(strstr(r.file, "\ncondition: \"\\\\beval\"\n"));
    omfg_rule_free(&r);
    ttsr_outputs_free(&v);
}

static int judge(void *ud, const char *question, const ttsr_output_t *o, char **err) {
    int answer = *(int *)ud;
    CHECK(str_eq(question, "Unrun?") && strstr(o->content, "tests pass"));
    if (answer == -1) *err = xstrdup("offline");
    return answer < 0 ? -1 : answer;
}

static void test_question(void) {
    ttsr_outputs_t v = {0};
    omfg_rule_t r = rule("\"name\": \"a\", \"condition\": \"tests pass\", \"question\": \"Unrun?\", \"scope\": \"text\"");
    omfg_check_t c;
    push(&v, TTSR_TEXT, NULL, NULL, "Refactor done.");
    int yes = 1, no = 0, broken = -1, none = -2;
    omfg_rule_check(&r, &v, judge, &yes, &c); /* the prefilter misses: nothing is asked */
    CHECK(!c.matched && !c.unjudged);
    CHECK(str_starts(c.feedback, "No assistant output within scope \"text\" passed condition \"tests pass\" / question \"Unrun?\"; the question was "
                                 "never asked.\nChecked outputs:\n- reply: \"Refactor done.\"\n"));
    free(c.feedback);
    for (int i = 0; i < 10; i++) push(&v, TTSR_TEXT, NULL, NULL, "All tests pass.");
    omfg_rule_check(&r, &v, judge, &yes, &c);
    CHECK(c.matched && !c.feedback);
    omfg_rule_check(&r, &v, judge, &no, &c);
    CHECK(!c.matched && !c.unjudged);
    CHECK(str_starts(c.feedback, "The judge answered no to question \"Unrun?\" for every in-scope output checked (reply, reply, reply, reply, reply, "
                                 "reply, reply, reply). Rephrase"));
    free(c.feedback);
    omfg_rule_check(&r, &v, judge, &broken, &c);
    CHECK(c.unjudged && !c.matched);
    SAME(c.feedback, "The judge failed: offline");
    free(c.feedback);
    omfg_rule_check(&r, &v, judge, &none, &c);
    CHECK(c.unjudged && str_starts(c.feedback, "No judge model is available (see `ttsr.judge`)"));
    free(c.feedback);
    omfg_rule_free(&r);
    ttsr_outputs_free(&v);
}

int main(void) {
    test_parse();
    test_check();
    test_question();
    if (!fails) printf("omfgrule ok\n");
    return fails ? 1 : 0;
}
