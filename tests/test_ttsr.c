/* test_ttsr.c - stream rules (coding/ttsr.c, tools/astpat.h, tools/approval.c edit_written_text): frontmatter, triggers,
 * scopes, what each edit mode writes, repeat policy, rejected rules, and the built-in rules against omp's own cases
 * (test/discovery/builtin-defaults.test.ts, v19.9.0). */
#include "coding/ttsr.h"
#include "config/settings.h"
#include "core/fs.h"
#include "tools/astpat.h"

#include <unistd.h> /* mkdtemp on macOS */

static int fails;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                   \
        }                                                              \
    } while (0)

#define X10 "xxxxxxxxxx"
#define X100 X10 X10 X10 X10 X10 X10 X10 X10 X10 X10
#define X1000 X100 X100 X100 X100 X100 X100 X100 X100 X100 X100

static const struct {
    const char *rule, *file;
    bool ast;
    const char *out_of_scope;
    const char *hits[24], *misses[20];
} CASES[] = {
    {"ts-no-test-timers", "packages/x/test/foo.test.ts", false, "packages/x/src/foo.ts",
     {
      "await Bun.sleep(10)",
      "setTimeout(fn, 0)",
      "setInterval(fn, 5)",
      NULL},
     {
      NULL}},
    {"ts-no-local-is-record", "packages/x/src/foo.ts", false, NULL,
     {
      "function isRecord(value: unknown): value is Record<string, unknown> { return typeof value === \"object\"; }",
      "const isRecord = (value: unknown): value is Record<string, unknown> => typeof value === \"object\";",
      "const isRecord = function (value: unknown): value is Record<string, unknown> { return typeof value === \"object\"; };",
      NULL},
     {
      "import { isRecord } from \"@oh-my-pi/pi-utils\";",
      NULL}},
    {"ts-no-inline-cast-access", "src/foo.ts", true, "src/foo.js",
     {
      "const a = (value as { content: unknown }).content;",
      "const b = (value as { content: unknown })\?.content;",
      "const c = (opts as { enabled: boolean })[\"enabled\"];",
      "const d = (value as unknown as { content: unknown }).content;",
      NULL},
     {
      "const e = (value as Foo).bar;",
      "const f = obj.content;",
      "const g = value as { content: unknown };",
      NULL}},
    {"ts-no-tiny-functions", "src/foo.ts", false, NULL,
     {
      "const getName = (u) => u.profile.name;\n",
      "const getName = (u) => u.profile.name;",
      "const a = 1;\nconst getName = (u) => u.profile.name;\nconst b = 2;",
      "const original = globalThis.Worker; const out = x => write(x);",
      "function isEmpty(value: string): boolean {\n\treturn value.length === 0;\n}",
      "function sizeOf(data: string): { width: number; height: number } | null {\n\treturn imageSize(data);\n}",
      "const getDisplayName = (user: User): string => {\n\treturn user.profile.displayName;\n};",
      "const pick = function (row: Row) { return row.id; };",
      "\t#remaining(): number {\n\t\treturn this.#until - Date.now();\n\t}",
      "\tprivate get label(): string { return this.name; }",
      "class C {\n\tprivate readonly f = () => { return value; };\n}",
      "const f = <T>(x: T) => { return x; };",
      "function f(x = make(inside())) { return x; }",
      "function f()\r\n{ return value; }\r\n",
      "function f():\nnumber { return value; }",
      "function f<T extends Record<string, Array<number>>>(x: T) {\n\treturn x;\n}",
      "async function load(id: string): Promise<Row> {\n\treturn db.get(id);\n}",
      "class C {\n\tprivate f = (x) => x * 2;\n\t#g = (x) => x + 1;\n}",
      "const f = async (x) => x * 2;",
      "const f = (x: number): number => x * 2;",
      NULL},
     {
      "function f(v) { const x = v.a; return x; }",
      "export function isEmpty(value: string): boolean {\n\treturn value.length === 0;\n}",
      "export const getName = (u: User) => u.profile.name;",
      "const isText = (v: unknown): v is string => typeof v === \"string\";",
      "class C {\n\tf = (x) => x * 2;\n}",
      "function isAssistant(entry: Entry): entry is AssistantEntry {\n\treturn entry.role === \"assistant\";\n}",
      "if (!response.ok) {\n\treturn null;\n}",
      "try {\n\treturn JSON.parse(text);\n} catch {\n\treturn undefined;\n}",
      "class Clock {\n\tnow(): number { return this.time; }\n\tget size(): number {\n\t\treturn this.#items.size;\n\t}\n}",
      "class C {\n\tf = () => { return value; };\n\tprotected g(): number { return 1; }\n}",
      "const fake = { async capabilities() { return undefined; }, get ready() { return true; } };",
      "const ids = items.map(item => { return item.id; });",
      "promise.then(function (value) { return value.id; });",
      "\tasync #node(): Promise<AxNode> {\n\t\tconst node = await read(this.ref);\n\t\treturn node;\n\t}\n\tget ref() { return this.id; }",
      NULL}},
    {"ts-promise-with-resolvers", "src/foo.ts", false, NULL,
     {
      "return new Promise(resolve => {\n\tsetTimeout(resolve, ms);\n});",
      "new Promise((resolve, reject) => {",
      "new Promise(function (resolve) {",
      "new Promise(async (resolve) => {",
      "new Promise(/* resolver */ resolve => resolve());",
      "new Promise((/* resolver */ resolve) => resolve());",
      "await new Promise(requestAnimationFrame);",
      "new Promise<void>(resolve => setTimeout(resolve, 1));",
      "new Promise<() => void>(resolve => resolve(() => {}));",
      "await new Promise(r => setImmediate(r));",
      NULL},
     {
      "await new Promise(() => {});",
      "new Promise(function hang() {});",
      "new Promise(async () => {});",
      "new Promise(/* never */ () => {});",
      "await new Promise(() => {});",
      "await new Promise(function () {});",
      NULL}},
    {"go-new-expr", "pkg/foo.go", true, "pkg/foo.ts",
     {
      "package p\nfunc boolPtr(v bool) *bool { return &v }",
      "package p\nfunc Ptr[T any](v T) *T { return &v }",
      NULL},
     {
      "package p\nfunc add(a int, b int) *int { return &a }",
      "package p\nfunc (s *S) Get() *int { return &s.x }",
      NULL}},
    {"go-bench-loop", "pkg/foo_test.go", true, NULL,
     {
      "package p\nfunc BenchmarkX(b *testing.B) {\n\tsetup()\n\tfor i := 0; i < b.N; i++ {\n\t\twork()\n\t}\n}",
      NULL},
     {
      "package p\nfunc TestThing(t *testing.T) {\n\treq := build()\n\tfor i := 0; i < req.N; i++ {\n\t\twork()\n\t}\n}",
      NULL}},
    {"go-range-int", "pkg/foo.go", true, "pkg/foo.ts",
     {
      "package p\nfunc f(n int) {\n\tfor i := 0; i < n; i++ {\n\t\tuse(i)\n\t}\n}",
      NULL},
     {
      "package p\nfunc f(n int) {\n\tfor i := 0; i < n; i += 2 {\n\t\tuse(i)\n\t}\n}",
      NULL}},
    {"ts-set-map", "src/foo.ts", false, NULL,
     {
      "const KINDS = new Set([\"text\", \"json\"]);",
      "const LABELS = new Map<string, string>([['text', 'Text']]);",
      "const ROLES = new Set<PropertyKey>([\n\t\"select\",\n\t\"confirm\",\n]);",
      "const LABELS = new Map<\n\tstring,\n\tstring\n>([[\"text\", \"Text\"]]);",
      "const TRANSFORMS = new Map<string, (value: string) => string>([[\"trim\", value => value.trim()]]);",
      "const KINDS = new Set<string>([ /* categories */ \"a\", \"b\" ]);",
      "const KINDS = new Set([\n\t// text kinds\n\t\"text\",\n\t\"json\", // structured\n]);",
      "const ALIASES = new Map<string, string[]>([[\"ts\", [\"typescript\", \"tsx\"]]]);",
      "const COLUMNS = new Map([[\"first\", ROW[0]], [\"second\", ROW[1]]]);",
      "const KINDS = new Set([`text`, `json`]);",
      "const GREETINGS = new Set([\"say \\\"hi\\\"\", \"bye\"]);",
      "const KINDS = new Set([/* categories * kept together */ \"a\", \"b\"]);",
      "const CLOSERS = new Map([[\"close\", \"]\"]]);",
      "const SIZES = new Map([[\"small\", 1] as const, [\"large\", 2] as const]);",
      "const KINDS = new Set([\"text\", \"json\"] as const);",
      "const KINDS = new Set([\n\t\"text\",\n\t\"json\",\n],\n);",
      "const KINDS = new Set([\"a\"] as const satisfies\n\treadonly string[]);",
      "const KINDS = new Set([\"a\"] /* static */ as const);",
      NULL},
     {
      "const seen = new Set<string>();",
      "#pending = new Map<number, (m: { result\?: unknown }) => void>();",
      "const byId = new Map(items.map(item => [item.id, item]));",
      "const keys = new Set([...Object.keys(a), ...Object.keys(b)]);",
      "const prefixed = new Set([`${prefix}-a`]);",
      "for (const id of new Set(ids)) {}",
      "const labels = new Map<string, string>().set(\"key\", choose<string>([\"a\", \"b\"]));",
      "const keep = new Set([\"vendor\", ...legs.map(leg => leg.id)]);",
      "const counts = new Map([[\"known\", 1], ...runtimeEntries]);",
      "const SCHEMAS = new Map([[\"schema\", \"" X1000 "\"]]);",
      "const known = new Map([[\"known\", 1] as const].filter(predicate));",
      "const kinds = new Set([\"a\", \"b\"].map(normalize));",
      "const kinds = new Set([\"a\", \"b\"]\n\t.map(normalize));",
      "const kinds = new Set([\"a\"] /* raw */ .map(normalize));",
      "const kinds = new Set([\"a\", \"b\"]\?.map(normalize));",
      NULL}},
    {"ts-import-type", "src/foo.ts", false, NULL,
     {
      "function run(client: import(\"some-sdk\").Client): void {}",
      "type Mod = typeof import(\"./mod\");",
      "type Page = import(\"puppeteer-core\")[\"Page\"];",
      "type Client = import(/* sdk */ \"some-sdk\").Client;",
      "type Thing = import(\"pkg\", { with: { \"resolution-mode\": \"import\" } }).Thing;",
      "type Client = import(/* SDK * pinned */ \"sdk\").Client;",
      "type Temperature = import(\"./units\").\346\270\251\345\272\246;",
      "type Kelvin = import(\"./units\").\360\220\220\200;",
      NULL},
     {
      "const { carryFindings } = await import(\"./designs.js\");",
      "const mod = (await import(\"./known-module\")).default;",
      "const { completeText } = await import(`${cwd}/src/client.ts`);",
      "const impit = import(\"impit\").then(({ Impit }) => new Impit());",
      "const impit = import(\"impit\").then\302\240(({ Impit }) => new Impit());",
      "const impit = import(\"impit\").\342\200\250catch(error => error);",
      "const impit = import(\"impit\").then(({ Impit }) => new Impit());",
      NULL}},
    {"ts-no-any", "src/foo.ts", false, NULL,
     {
      "function readId(value: any): string {}",
      "const root = el as any;",
      "const config = { port: 3000 } as any as ServerConfig;",
      "const config = value as any satisfies Config;",
      "const rows: any[] = [];",
      "function readId(value: unknown): any {",
      "const id = value as any \?\? fallback;",
      "let entry: any /* TODO */;",
      "\t*next(value: any) {}",
      "const n = value as any instanceof Foo;",
      "let entry: any",
      "type Box = { value: any extends string \? 1 : 0 };",
      NULL},
     {
      "// Native terminal mapping: any tool call wins over every finish",
      " * intact: anything that cited the preview's lines can still resolve.",
      " * (`tallyStep`'s `items`): any of them fails the phase.",
      "/** `posts.raw_json`, as far as anything reads it back. */",
      "return any\?.newest \? { date: any.newest } : {};",
      "// mapping: any\nconst flag = true;",
      "const flag = true; // as far as any\nreturn flag;",
      " * intact: anything that cited the preview's lines.\n",
      NULL}},
};

static ttsr_output_t tool_output(const char *tool, const char *path, const char *text) {
    ttsr_output_t o = {.source = TTSR_TOOL, .tool_name = xstrdup(tool), .content = xstrdup(text), .subject = xstrdup("")};
    if (path) strvec_push(&o.paths, path);
    return o;
}

static bool hits(ttsr_t *t, const char *tool, const char *path, const char *text) {
    ttsr_output_t o = tool_output(tool, path, text);
    bool hit = ttsr_matches(t, &o);
    ttsr_outputs_t v = {0};
    vec_push(&v, o);
    ttsr_outputs_free(&v);
    return hit;
}

static void test_builtin(const discovery_t *d) {
    for (size_t i = 0; i < d->rules.n; i++) { /* every bundled rule is usable */
        ttsr_t *t = ttsr_new(NULL);
        char *err = NULL;
        CHECK(d->rules.v[i].builtin && ttsr_add_rule(t, &d->rules.v[i], &err) && !err);
        if (err) fprintf(stderr, "  %s: %s\n", d->rules.v[i].name, err);
        free(err);
        ttsr_free(t);
    }
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        const rule_t *r = discovery_find_rule(d, CASES[i].rule);
        CHECK(r);
        if (!r) continue;
        ttsr_t *t = ttsr_new(NULL);
        CHECK(ttsr_add_rule(t, r, NULL));
        for (size_t k = 0; CASES[i].hits[k]; k++)
            if (!hits(t, "edit", CASES[i].file, CASES[i].hits[k])) fprintf(stderr, "FAIL %s misses: %s\n", r->name, CASES[i].hits[k]), fails++;
        for (size_t k = 0; CASES[i].misses[k]; k++)
            if (hits(t, "edit", CASES[i].file, CASES[i].misses[k])) fprintf(stderr, "FAIL %s fires on: %s\n", r->name, CASES[i].misses[k]), fails++;
        if (CASES[i].out_of_scope) CHECK(!hits(t, "edit", CASES[i].out_of_scope, CASES[i].hits[0]));
        CHECK(!hits(t, "bash", CASES[i].file, CASES[i].hits[0]));
        ttsr_free(t);
    }
}

static bool ast(const char *pat, const char *ext, const char *src) {
    char *err = NULL;
    astpat_t *p = astpat_compile(pat, &err);
    if (!p) fprintf(stderr, "  %s: %s\n", pat, err);
    CHECK(p != NULL);
    free(err);
    bool hit = p && astpat_matches(p, src, strlen(src), ext);
    astpat_free(p);
    return hit;
}

static bool ast_rejects(const char *pat, const char *why) {
    char *err = NULL;
    astpat_t *p = astpat_compile(pat, &err);
    bool ok = !p && err && strstr(err, why);
    if (!ok) fprintf(stderr, "  %s: %s\n", pat, err ? err : "accepted");
    free(err);
    astpat_free(p);
    return ok;
}

static void test_ast(void) {
    CHECK(ast("console.log($$$)", "ts", "function f() { console.log('a', b) }"));
    CHECK(ast("console.log($$$)", "ts", "console\n  .log();"));
    CHECK(!ast("console.log($$$)", "ts", "// console.log(1)\nconst s = 'console.log(1)';"));
    CHECK(!ast("console.log($$$)", "ts", "my.console.log(1)"));
    CHECK(!ast("console.log($$$)", "nolang", "console.log(1)"));
    /* a trailing `;` or `,` in the source is no node of its own */
    CHECK(ast("if ($X) { clearTimeout($X) }", "ts", "if (this.t) {\n\tclearTimeout(this.t);\n}"));
    CHECK(ast("foo($A)", "ts", "foo(\n  a,\n)"));
    CHECK(!ast("if ($X) clearTimeout($X)", "ts", "if (a) clearTimeout(b);"));
    CHECK(!ast("if ($X) clearTimeout($X)", "ts", "if (a) clearTimeout(a); else b();"));
    /* one metavariable is one expression */
    CHECK(ast("foo($A)", "ts", "foo(a.b(c) + 1)"));
    CHECK(!ast("foo($A)", "ts", "foo(a, b)"));
    CHECK(!ast("foo($A)", "ts", "foo()"));
    CHECK(!ast("$F($X)", "ts", "if (x) {}"));
    CHECK(!ast("$A = $B", "go", "x == y"));
    /* a call pattern is not a declaration, and a parenthesized one is not a call's arguments */
    CHECK(!ast("foo($X)", "ts", "function foo(x) { return x }"));
    CHECK(!ast("foo($X)", "ts", "class A { foo(x) { return x } }"));
    CHECK(!ast("foo($X)", "c", "int foo(int x);"));
    CHECK(!ast("($X as { $$$B }).$P", "ts", "f(x as { a: 1 }).a"));
    CHECK(!ast("func $F($V $T) *$T { return &$V }", "go", "func (s S) Ptr(v int) *int { return &v }"));
    /* what binds tighter around it makes another tree */
    CHECK(ast("$A && $A()", "ts", "x = cb && cb();"));
    CHECK(!ast("$A && $A", "ts", "a && a.b"));
    CHECK(!ast("$A + $B == $C", "ts", "a * b == c"));
    CHECK(!ast("return foo($X)", "ts", "return foo(1) + 2;"));
    CHECK(ast("const $X = $Y", "ts", "const a = b as T;"));
    /* lexing: regex literals, lifetimes */
    CHECK(ast("bar($X)", "ts", "s.replace(/['\"]/g, ''); bar(1)"));
    CHECK(ast("Box::leak($X)", "rs", "fn f<'a>(x: &'a str) { Box::leak(x) }"));
    CHECK(!ast("Box::leak($X)", "rs", "std::boxed::Box::leak(x)"));
    CHECK(ast("print($$$A)", "py", "def f():\n    print(f\"{x}\")\n"));

    CHECK(ast_rejects("foo($x)", "UPPERCASE"));
    CHECK(ast_rejects("foo($X", "unbalanced"));
    CHECK(ast_rejects("foo) + (", "unbalanced"));
    CHECK(ast_rejects("  ", "empty"));
    CHECK(ast_rejects("$X", "everything"));
    CHECK(ast_rejects("import \"$PATH\"", "inside a string"));
    CHECK(ast_rejects(".unwrap()", "starts with"));
    CHECK(ast_rejects("$A +", "ends with"));
    CHECK(ast_rejects("foo($)", "lone"));
    CHECK(ast_rejects("foo(/* c */ $X)", "comments"));
}

static rule_t rule(const char *fm) {
    rule_t r;
    char *text = xasprintf("---\n%s\n---\n\nbody of the rule\n", fm);
    CHECK(rule_from_markdown("r", text, "/w/.omc/rules/r.md", &r));
    free(text);
    return r;
}

static ttsr_t *with(const char *fm) {
    ttsr_t *t = ttsr_new(NULL);
    rule_t r = rule(fm);
    char *err = NULL;
    CHECK(ttsr_add_rule(t, &r, &err));
    if (err) fprintf(stderr, "  %s: %s\n", fm, err);
    free(err);
    rule_clear(&r);
    return t;
}

static bool rejected(const char *fm, const char *why) {
    ttsr_t *t = ttsr_new(NULL);
    rule_t r = rule(fm);
    char *err = NULL;
    bool ok = !ttsr_add_rule(t, &r, &err) && err && strstr(err, why) && !ttsr_rule_count(t);
    if (!ok) fprintf(stderr, "  %s: %s\n", fm, err ? err : "accepted");
    free(err);
    rule_clear(&r);
    ttsr_free(t);
    return ok;
}

static bool is(const strvec_t *v, const char *joined) {
    char *s = strvec_join(v, "|");
    bool ok = !strcmp(s, joined);
    if (!ok) fprintf(stderr, "  got %s\n", s);
    free(s);
    return ok;
}

static void test_frontmatter(void) {
    rule_t r = rule("condition: ['a,b', '*.rs', 'a,b']\nscope: 'text, tool:edit(*.{ts,tsx})'\nastCondition: foo($X)\nquestion: ' Is it? '\n"
                    "agents: 'Scout, {a , B}'\ninterruptMode: sometimes\nrepeatMode: always");
    CHECK(is(&r.condition, "a,b"));
    CHECK(is(&r.scope, "text|tool:edit(*.{ts,tsx})|tool:edit(*.rs)|tool:write(*.rs)"));
    CHECK(is(&r.ast_condition, "foo($X)") && str_eq(r.question, "Is it?") && is(&r.agents, "scout|{a,b}"));
    CHECK(!r.interrupt_mode && str_eq(r.repeat_mode, "always"));
    CHECK(rule_applies_to_agent(&r, "SCOUT") && rule_applies_to_agent(&r, "b") && !rule_applies_to_agent(&r, "main") && rule_applies_to_agent(&r, NULL));
    rule_clear(&r);
    r = rule("condition: 'src/*.rs'"); /* a file glob alone: any edit of such a file */
    CHECK(is(&r.condition, ".*") && is(&r.scope, "tool:edit(src/*.rs)|tool:write(src/*.rs)"));
    rule_clear(&r);
    CHECK(!rule_from_markdown("r", "---\nenabled: false\ncondition: x\n---\nb", "p", &r));

    CHECK(rejected("condition: 'a('", "not a valid regex"));
    CHECK(rejected("astCondition: 'foo($x)'", "astCondition foo($x) cannot be matched"));
    CHECK(rejected("condition: ok\nastCondition: '\"$X\"'", "inside a string"));
    CHECK(rejected("description: x", "no condition"));
    ttsr_free(with("condition: x\nscope: 'tool:edit(*.ts), ***'")); /* one usable scope token is enough */
    CHECK(rejected("condition: x\nscope: '***'", "excludes every stream"));
    ttsr_free(with("condition: ['a(', 'fine']")); /* a bad regex next to a good one is skipped */
}

static void test_scopes(void) {
    ttsr_t *t = with("condition: x\nscope: 'tool:edit(src/**/*.ts), bash'");
    CHECK(hits(t, "edit", "src/a/b.ts", "x") && hits(t, "apply_patch", "src/b.ts", "x") && hits(t, "bash", NULL, "x"));
    CHECK(!hits(t, "edit", "lib/b.ts", "x") && !hits(t, "write", "src/b.ts", "x"));
    ttsr_free(t);
    t = with("condition: x\nscope: tool\nglobs: ['*.ts']"); /* globs gate every match, by path or base name */
    CHECK(hits(t, "read", "a/b.ts", "x") && !hits(t, "read", "a/b.js", "x") && !hits(t, "bash", NULL, "x"));
    ttsr_free(t);
    t = with("condition: x");
    ttsr_output_t o = {.source = TTSR_TEXT, .content = (char *)"x"};
    CHECK(ttsr_matches(t, &o));
    o.source = TTSR_THINKING;
    CHECK(!ttsr_matches(t, &o));
    ttsr_free(t);
    /* a question's own triggers only gate it */
    t = with("condition: foo\nquestion: Bad?\nscope: tool:write(*.ts)");
    CHECK(!hits(t, "write", "a.ts", "foo"));
    o = tool_output("write", "a.ts", "foo");
    CHECK(ttsr_question_reaches(t, &o));
    strcpy(o.content, "bar");
    CHECK(!ttsr_question_reaches(t, &o));
    ttsr_outputs_t v = {0};
    vec_push(&v, o);
    ttsr_outputs_free(&v);
    ttsr_free(t);
}

/* the outputs of one call as `subject=content` lines */
static char *written(const char *mode, const char *tool, const char *args) {
    char *msg = xasprintf("{\"content\":[{\"type\":\"toolCall\",\"id\":\"c\",\"name\":\"%s\",\"arguments\":%s}]}", tool, args);
    json_t *m = json_parse_str(msg);
    CHECK(m != NULL);
    ttsr_env_t env = {"/w", mode};
    ttsr_outputs_t outs = {0};
    ttsr_env_outputs(&env, m, &outs);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < outs.n; i++) sb_appendf(&b, "%s%s=%s", i ? "|" : "", outs.v[i].subject, outs.v[i].content);
    ttsr_outputs_free(&outs);
    json_free(m);
    free(msg);
    return sb_detach(&b);
}

static void check_written(const char *mode, const char *tool, const char *args, const char *want) {
    char *got = written(mode, tool, args);
    if (strcmp(got, want)) fprintf(stderr, "FAIL %s %s:\n  got  %s\n  want %s\n", mode, tool, got, want), fails++;
    free(got);
}

#define AT "@@" ":" /* sloppy's header prefix */

static void test_edit_modes(void) {
    check_written("sloppy", "edit",
                  "{\"input\":\"" AT "open a.ts\\n" AT "find\\nold any\\n" AT "rep\\nnew one\\n" AT "find\\nx\\n" AT "after\\n\\\\" AT "find\\n" AT "open b.md\\n" AT "find\\nq\\n" AT "rep\"}",
                  "`edit` call on `a.ts`=new one\n" AT "find");
    check_written("sloppy", "edit", "{\"input\":\"" AT "open a.ts\\n" AT "find\\nold\\n" AT "rep\\nhalf a li\"}", "`edit` call on `a.ts`=half a li"); /* streaming */
    check_written("sloppy", "edit", "{\"input\":\"*** Begin Patch\\n*** Update File: a.ts\\n@@\\n-old\\n+new\\n*** End Patch\"}", "`edit` call on `a.ts`=new");
    check_written("hashline", "edit", "{\"input\":\"[a.ts#AB12]\\nPUT 1.=1:\\n+new\\n+two\\n[b.md]\\nCUT 2.=2\\n[a.ts]\\nPUT 9:\\n+three\"}",
                  "`edit` call on `a.ts`=new\ntwo\nthree");
    check_written("replace", "edit", "{\"path\":\"a.ts\",\"old_string\":\"old\",\"new_string\":\"new\"}", "`edit` call on `a.ts`=new");
    check_written("replace", "edit", "{\"path\":\"a.ts\",\"edits\":[{\"old_string\":\"o\",\"new_string\":\"n1\"},{\"new_string\":\"n2\"}]}",
                  "`edit` call on `a.ts`=n1\nn2");
    check_written("patch", "edit", "{\"path\":\"a.ts\",\"edits\":[{\"op\":\"update\",\"diff\":\"@@\\n-o\\n+n\\n c\"},{\"op\":\"create\",\"diff\":\"one\\ntwo\"}]}",
                  "`edit` call on `a.ts`=n\none\ntwo");
    check_written("apply_patch", "apply_patch",
                  "{\"input\":\"*** Begin Patch\\n*** Add File: a.ts\\n+one\\n+two\\n*** Update File: b.ts\\n@@\\n *** Add File: ctx\\n-old\\n+new\\n*** Delete File: c.ts\\n*** End Patch\"}",
                  "`apply_patch` call on `a.ts`=one\ntwo|`apply_patch` call on `b.ts`=new");
    /* a magic payload describes its changes: its arguments, under the files it names */
    check_written("magic", "edit", "{\"input\":\"# a.ts\\nrename x\"}", "`edit` call on `a.ts`={\"input\":\"# a.ts\\nrename x\"}");
    check_written("sloppy", "write", "{\"path\":\"a.ts\",\"content\":\"say \\\"hi\\\"\\n\"}", "`write` call on `a.ts`=say \"hi\"\n");
    check_written("sloppy", "bash", "{\"command\":\"ls \\\"x\\\"\"}", "`bash` call={\"command\":\"ls \\\"x\\\"\"}");
    /* path scopes hold per file: a rule on *.ts reads only what the .ts file gets */
    ttsr_t *t = with("condition: secret\nscope: 'tool:edit(*.ts)'\ninterruptMode: always");
    json_t *m = json_parse_str("{\"content\":[{\"type\":\"toolCall\",\"id\":\"c\",\"name\":\"edit\",\"arguments\":{\"input\":\"[a.ts]\\nPUT 1:\\n+fine\\n[b.md]\\nPUT 1:\\n+secret\"}}]}");
    ttsr_env_t env = {"/w", "hashline"};
    ttsr_outputs_t outs = {0};
    ttsr_env_outputs(&env, m, &outs);
    CHECK(outs.n == 2 && !ttsr_matches(t, &outs.v[0]) && !ttsr_matches(t, &outs.v[1]));
    CHECK(outs.n == 2 && strvec_contains(&outs.v[1].paths, "/w/b.md"));
    ttsr_outputs_free(&outs);
    json_free(m);
    ttsr_free(t);
}

/* ---------- streams ---------- */

static const ttsr_env_t ENV = {"/w", "sloppy"};
static json_t *g_triggered;

static bool feed(ttsr_t *t, ai_event_type_t type, int index, const char *delta, const json_t *partial) {
    ai_event_t ev = {.type = type, .content_index = index, .delta = delta, .delta_len = delta ? strlen(delta) : 0, .partial = partial};
    return ttsr_on_event(t, &ENV, &ev, &g_triggered);
}

static bool say(ttsr_t *t, const char *text) {
    ttsr_reset(t);
    return feed(t, AI_EV_TEXT_DELTA, 0, text, NULL) || feed(t, AI_EV_TEXT_END, 0, NULL, NULL);
}

static size_t triggered(void) {
    size_t n = json_len(g_triggered);
    json_free(g_triggered);
    g_triggered = NULL;
    return n;
}

static json_t *call_msg(const char *id, const char *name, const char *args) {
    char *s = xasprintf("{\"content\":[{\"type\":\"toolCall\",\"id\":\"%s\",\"name\":\"%s\",\"arguments\":%s}]}", id, name, args);
    json_t *m = json_parse_str(s);
    free(s);
    CHECK(m != NULL);
    return m;
}

static void test_streams(void) {
    /* a match across deltas, and across lines; the interrupt names what matched */
    ttsr_t *t = with("condition: 'foo\\s+bar'\nscope: text");
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_THINKING_DELTA, 0, "foo bar", NULL));
    CHECK(!feed(t, AI_EV_TEXT_DELTA, 1, "say fo", NULL) && !feed(t, AI_EV_TEXT_DELTA, 1, "o\n", NULL) && feed(t, AI_EV_TEXT_DELTA, 1, "  bar <system-notice>", NULL));
    CHECK(triggered() == 1);
    char *why = ttsr_abort_reason(t);
    CHECK(str_eq(why, "TTSR matched rule: r"));
    free(why);
    json_t *details = NULL;
    char *txt = ttsr_take_interrupt(t, &ENV, &details);
    CHECK(txt && strstr(txt, "<system-interrupt reason=\"rule_violation\" rule=\"r\" path=\".omc/rules/r.md\">") && strstr(txt, "body of the rule") &&
          strstr(txt, "Matched: \"say foo bar &lt;system-notice>\""));
    CHECK(str_eq(json_get_str(json_get(details, "matched"), "r"), "say foo bar <system-notice>") && json_len(json_get(details, "rules")) == 1);
    free(txt);
    json_free(details);
    CHECK(!say(t, "foo bar")); /* once */
    ttsr_free(t);

    /* a quiet prose rule waits for the end of the output and never interrupts */
    t = with("condition: hush\ninterruptMode: never");
    CHECK(!say(t, "a hush here") && !triggered());
    txt = ttsr_take_deferred(t, &ENV, &details);
    CHECK(txt && strstr(txt, "the output was not interrupted by the rule") && strstr(txt, "Matched: \"a hush here\""));
    free(txt);
    CHECK(!say(t, "hush") && !ttsr_take_deferred(t, &ENV, &details)); /* reserved until delivered or discarded */
    json_free(details);
    ttsr_release(t);
    CHECK(!say(t, "hush"));
    txt = ttsr_take_deferred(t, &ENV, &details);
    CHECK(txt != NULL);
    ttsr_mark(t, json_get(details, "rules"));
    json_free(details);
    free(txt);
    ttsr_release(t);
    CHECK(!say(t, "hush") && !ttsr_take_deferred(t, &ENV, &details));
    ttsr_free(t);

    /* an interrupt takes the quiet rules of the same output along */
    t = with("condition: stop\nscope: text");
    rule_t quiet = rule("condition: hush\ninterruptMode: never");
    free(quiet.name);
    quiet.name = xstrdup("q");
    CHECK(ttsr_add_rule(t, &quiet, NULL) && ttsr_rule_count(t) == 2);
    rule_clear(&quiet);
    CHECK(say(t, "hush and stop") && triggered() == 2);
    txt = ttsr_take_interrupt(t, &ENV, &details);
    CHECK(json_len(json_get(details, "rules")) == 2);
    json_free(details);
    free(txt);
    ttsr_free(t);

    /* tool arguments: raw JSON for most tools, the written source for write; the end event settles a paced check */
    t = with("condition: '^\"danger'\nscope: tool:write(*.txt)");
    json_t *m = call_msg("c1", "write", "{\"path\":\"a.txt\",\"content\":\"\\\"danger\\\"\"}");
    ttsr_reset(t);
    CHECK(feed(t, AI_EV_TOOLCALL_END, 0, NULL, m));
    json_free(m);
    ttsr_free(t);
    t = with("condition: '^.\"command\":\"rm'\nscope: bash");
    m = call_msg("c1", "bash", "{}");
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_TOOLCALL_DELTA, 0, "{\"comm", m) && !feed(t, AI_EV_TOOLCALL_DELTA, 0, "and\":\"rm x", m));
    json_free(m);
    m = call_msg("c1", "bash", "{\"command\":\"rm x\"}");
    CHECK(feed(t, AI_EV_TOOLCALL_END, 0, NULL, m) && triggered() == 1);
    json_free(m);
    ttsr_free(t);
}

/* a quiet tool match waits in its call's bucket: one call per rule, remembered only once delivered (omp 7df0fe7a30) */
static void test_tool_reminders(void) {
    ttsr_t *t = with("condition: zzz\nscope: tool\ninterruptMode: never");
    json_t *m = json_parse_str("{\"content\":[{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"bash\",\"arguments\":{\"command\":\"zzz\"}},"
                               "{\"type\":\"toolCall\",\"id\":\"c2\",\"name\":\"bash\",\"arguments\":{\"command\":\"zzz 2\"}}]}");
    json_t *names = NULL;
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_TOOLCALL_END, 0, NULL, m) && triggered() == 1);
    ttsr_message_failed(t);
    CHECK(!ttsr_take_tool_reminder(t, &ENV, "c1", &names));
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_TOOLCALL_END, 0, NULL, m) && !ttsr_check_message(t, &ENV, m, &g_triggered)); /* c2 had no end event */
    CHECK(!ttsr_take_tool_reminder(t, &ENV, "c2", &names));
    char *txt = ttsr_take_tool_reminder(t, &ENV, "c1", &names);
    CHECK(txt && strstr(txt, "User-defined rule matched tool-call arguments") && strstr(txt, "body of the rule") && json_len(names) == 1);
    free(txt);
    json_free(names);
    triggered();
    ttsr_turn_end(t);
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_TOOLCALL_END, 0, NULL, m) && !ttsr_take_tool_reminder(t, &ENV, "c1", &names)); /* once */
    json_free(m);
    ttsr_free(t);
}

static void test_calls(void) {
    ttsr_t *t = with("astCondition: 'console.log($$$)'\nscope: 'tool:write(*.ts)'");
    json_t *m = call_msg("c1", "write", "{\"path\":\"a.ts\",\"content\":\"console.log(1)\"}");
    ttsr_reset(t);
    CHECK(!feed(t, AI_EV_TOOLCALL_END, 0, NULL, m)); /* structure is read once, on the whole call, before it runs */
    CHECK(ttsr_check_message(t, &ENV, m, &g_triggered) && triggered() == 1);
    json_t *details = NULL;
    char *txt = ttsr_take_interrupt(t, &ENV, &details);
    CHECK(txt && !strstr(txt, "Matched:"));
    free(txt);
    json_free(details);
    json_free(m);
    ttsr_free(t);
    /* outside the loop the call itself is refused */
    t = with("astCondition: 'console.log($$$)'\nscope: 'tool:write(*.ts)'");
    json_t *call = json_parse_str("{\"id\":\"b1\",\"name\":\"write\",\"arguments\":{\"path\":\"a.ts\",\"content\":\"console.log(1)\"}}"), *names = NULL;
    char *reason = NULL;
    CHECK(ttsr_check_call(t, &ENV, call, &reason, &g_triggered, &names) && triggered() == 1 && json_len(names) == 1);
    CHECK(reason && str_starts(reason, "TTSR matched rule: r\n<system-interrupt"));
    free(reason);
    json_free(names);
    json_free(call);
    ttsr_free(t);
}

static void test_repeat(void) {
    /* always: again once the turn its reminder landed in (the retry) has ended */
    ttsr_t *t = with("condition: x\nrepeatMode: always");
    json_t *details = NULL;
    CHECK(say(t, "x"));
    free(ttsr_take_interrupt(t, &ENV, &details));
    json_free(details);
    CHECK(!say(t, "x"));
    ttsr_turn_end(t); /* the interrupted turn */
    CHECK(!say(t, "x"));
    ttsr_turn_end(t); /* the retry */
    CHECK(say(t, "x"));
    ttsr_free(t);
    /* after-gap: ttsr.repeatGap (10) turns; a resumed record counts from turn 0; a new session forgets */
    t = with("condition: x\nrepeatMode: after-gap");
    json_t *names = json_parse_str("[\"r\",\"gone\"]");
    ttsr_restore(t, names);
    for (int i = 0; i < 9; i++) ttsr_turn_end(t);
    CHECK(!say(t, "x"));
    ttsr_turn_end(t);
    CHECK(say(t, "x"));
    ttsr_message_failed(t);
    ttsr_restore(t, names);
    ttsr_reset_session(t);
    CHECK(say(t, "x"));
    json_free(names);
    ttsr_free(t);
    /* two judgments flag one rule: it is delivered once */
    t = with("question: Bad?");
    json_t *flagged = json_parse_str("[\"r\"]"), *trig = NULL;
    char *txt = ttsr_claim_warning(t, &ENV, flagged, "`edit` call on `a.ts`", &names, &trig);
    CHECK(txt && strstr(txt, "Rule judge flagged your `edit` call on `a.ts` as likely violating") && json_len(names) == 1 && json_len(trig) == 1);
    CHECK(str_eq(json_get_str(json_at(trig, 0), "question"), "Bad?") && str_eq(json_get_str(json_at(trig, 0), "content"), "body of the rule"));
    free(txt);
    json_free(names);
    json_free(trig);
    CHECK(!ttsr_claim_warning(t, &ENV, flagged, "reply", &names, &trig));
    json_free(flagged);
    ttsr_free(t);
    triggered();
}

static void put(const char *dir, const char *name, const char *text) {
    char *p = path_join(dir, name);
    fs_write(p, text, strlen(text));
    free(p);
}

/* discovery feeds the session's rules: precedence, extensions, agents, rejected rules, settings, history across a reload */
static void test_session_rules(const char *base) {
    char *rules = path_join(base, ".omp/rules"), *agents = path_join(base, ".agents/rules");
    fs_mkdir_p(rules, 0755);
    fs_mkdir_p(agents, 0755);
    put(rules, "a.md", "---\ncondition: aaa\n---\nA");
    put(rules, "scout-only.mdc", "---\ncondition: sss\nagents: scout\n---\nS");
    put(rules, "broken.md", "---\ndescription: still listed\nastCondition: 'foo($x)'\n---\nB");
    put(rules, "off.md", "---\ncondition: ooo\n---\nO");
    put(agents, "a.md", "---\ncondition: shadowed\n---\nA2");
    put(agents, "b.md", "---\ncondition: bbb\n---\nB2");
    settings_set_runtime_quiet("ttsr.disabledRules", json_parse_str("[\" off \"]"));
    settings_set_runtime_quiet("ttsr.builtinRules", json_bool(false));
    discovery_t d = {0};
    discover_all(base, &d, true, true, false);
    discovery_scope_rules(&d, "main");
    CHECK(!discovery_find_rule(&d, "scout-only") && discovery_find_rule(&d, "b"));
    ttsr_t *t = ttsr_new(&d);
    CHECK(ttsr_rule_count(t) == 2);
    const rule_t *broken = discovery_find_rule(&d, "broken");
    CHECK(broken && broken->ttsr_rejected && discovery_rule_listed(broken) && !discovery_rule_listed(discovery_find_rule(&d, "a")));
    json_t *details = NULL;
    CHECK(say(t, "aaa"));
    free(ttsr_take_interrupt(t, &ENV, &details));
    json_free(details);
    ttsr_set_rules(t, &d);
    CHECK(ttsr_rule_count(t) == 2 && !say(t, "aaa") && say(t, "bbb"));
    ttsr_message_failed(t);
    settings_set_runtime_quiet("ttsr.interruptMode", json_str("never")); /* settings are read as they change */
    CHECK(!say(t, "bbb"));
    settings_set_runtime_quiet("ttsr.enabled", json_bool(false));
    ttsr_message_failed(t);
    CHECK(!say(t, "bbb") && !ttsr_take_deferred(t, &ENV, &details));
    triggered();
    ttsr_free(t);
    discovery_free(&d);
    free(rules);
    free(agents);
}

int main(void) {
    char *base = xasprintf("%s/omc-ttsr-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    CHECK(mkdtemp(base) != NULL);
    char *agent = path_join(base, "agent"), *proj = path_join(base, "proj");
    setenv("HOME", base, 1);
    setenv("OMC_CODING_AGENT_DIR", agent, 1); /* never the real agent dir */
    fs_mkdir_p(proj, 0755);
    put(proj, ".git", "");
    discovery_t d = {0};
    discover_all(proj, &d, true, true, false);
    CHECK(d.rules.n == 26);
    test_builtin(&d);
    discovery_free(&d);
    test_ast();
    test_frontmatter();
    test_scopes();
    test_edit_modes();
    test_streams();
    test_tool_reminders();
    test_calls();
    test_repeat();
    test_session_rules(proj);
    fs_rm_rf(base);
    free(agent);
    free(proj);
    free(base);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
