/* test_template.c - the prompt template engine (src/prompt/template.c): the cases of omp's
 * packages/utils/test/template.test.ts and prompt.test.ts (v19.4.0), ported to C. Tracked ranges (renderTracked) are
 * not ported (omc keeps no system prompt source map); their rendered texts are checked. */
#include "core/core.h"
#include "core/json.h"
#include "prompt/template.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static void check_str(int line, const char *got, const char *want) {
    if (!got || strcmp(got, want)) {
        fprintf(stderr, "FAIL %s:%d:\n  got  [%s]\n  want [%s]\n", __FILE__, line, got ? got : "(null)", want);
        fails++;
    }
}

static void check_has(int line, const char *got, const char *part) {
    if (!got || !strstr(got, part)) {
        fprintf(stderr, "FAIL %s:%d: missing [%s] in [%s]\n", __FILE__, line, part, got ? got : "(null)");
        fails++;
    }
}

/* render `src` with the JSON object `params` (NULL = {}); strict */
static char *R(const char *src, const char *params) {
    json_t *ctx = params ? json_parse_str(params) : NULL;
    if (params && !ctx) {
        fprintf(stderr, "bad test json: %s\n", params);
        exit(2);
    }
    char *err = NULL;
    char *out = tpl_render_opts(src, ctx, NULL, &err);
    json_free(ctx);
    if (!out) {
        out = xasprintf("ERROR: %s", err ? err : "?");
        free(err);
    }
    return out;
}

#define EQ(src, params, want)                                                                                          \
    do {                                                                                                               \
        char *o_ = R((src), (params));                                                                                 \
        check_str(__LINE__, o_, (want));                                                                               \
        free(o_);                                                                                                      \
    } while (0)

/* render fails with a message containing `part` */
#define ERR(src, params, part)                                                                                         \
    do {                                                                                                               \
        char *o_ = R((src), (params));                                                                                 \
        if (strncmp(o_, "ERROR: ", 7) || !strstr(o_, (part))) {                                                        \
            fprintf(stderr, "FAIL %s:%d: want error [%s], got [%s]\n", __FILE__, __LINE__, (part), o_);              \
            fails++;                                                                                                   \
        }                                                                                                              \
        free(o_);                                                                                                      \
    } while (0)

static void language(void) {
    /* scopes loop variables lexically and exposes loop state */
    EQ("{% for f in files %}{{ loop.index }}/{{ loop.length }} {{ f.name }} in {{ dir }}{{ \", \" if not loop.last }}{% "
       "endfor %}",
       "{\"files\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"dir\":\"src\"}", "1/2 a in src, 2/2 b in src");
    /* filters a loop before counting it and renders else when nothing is left */
    const char *tools = "{\"tools\":[{\"name\":\"a\",\"on\":false},{\"name\":\"b\",\"on\":true},{\"name\":\"c\",\"on\":true}]}";
    const char *src = "{% for t in tools if t.on %}{{ loop.index }}:{{ t.name }} {% else %}none{% endfor %}";
    EQ(src, tools, "1:b 2:c");
    EQ(src, "{\"tools\":[{\"name\":\"a\",\"on\":false}]}", "none");
    /* puts a separator between filtered iterations, not around them or the else arm */
    src = "[{% for delimiter in items if delimiter != \"skip\" sep delimiter %}{{ delimiter }}{% else %}none{% endfor %}]";
    EQ(src, "{\"items\":[\"skip\",\"a\",\"skip\",\"b\",\"skip\"],\"delimiter\":\"/\"}", "[a/b]");
    EQ(src, "{\"items\":[\"skip\",\"a\"]}", "[a]");
    EQ(src, "{\"items\":[\"skip\"]}", "[none]");
    /* reports an invalid separator at its source line */
    ERR("Heading\n{% for item in items sep false %}{{ item }}{% endfor %}", "{\"items\":[\"a\",\"b\"]}",
        "Loop separator must be a string, got boolean (line 2:");
    /* iterates object entries with two loop names */
    EQ("{% for key, value in env %}{{ key }}={{ value }};{% endfor %}", "{\"env\":{\"a\":1,\"b\":2}}", "a=1;b=2;");
    /* integer-like keys first, like Object.entries */
    EQ("{% for k, v in o %}{{ k }}{% endfor %}|{% for v in o %}{{ v }}{% endfor %}", "{\"o\":{\"b\":1,\"2\":2,\"1\":3}}",
       "12b|321");
    /* treats empty arrays, empty strings and zero as false and objects as true */
    EQ("{% for v in values %}{{ 'T' if v else 'F' }}{% endfor %}", "{\"values\":[[],\"\",0,{},[0],\"x\"]}", "FFFTTT");
    /* picks the first matching branch of an if / elif chain */
    src = "{% if n == 1 %}one{% elif n > 1 %}many{% else %}none{% endif %}";
    EQ(src, "{\"n\":1}", "one");
    EQ(src, "{\"n\":5}", "many");
    EQ(src, "{\"n\":0}", "none");
    /* compares strictly and tests membership across arrays, object keys and substrings */
    EQ("{{ 'y' if n == '1' else 'n' }}{{ 'y' if n == 1 else 'n' }}", "{\"n\":1}", "ny");
    EQ("{{ 'a' if 'read' in arr }}{{ 'o' if 'read' in obj }}{{ 't' if 'ea' in text }}{{ 'x' if 'x' not in arr }}{{ 'm' "
       "if 'x' in missing }}",
       "{\"arr\":[\"read\"],\"obj\":{\"read\":1},\"text\":\"read\"}", "aotx");
    /* binds filters tighter than operators and concatenation looser than arithmetic */
    EQ("{{ 1 + xs | length }} {{ 'a' ~ n + 1 }}", "{\"xs\":[1,2],\"n\":2}", "3 a3");
    /* joins, pluralizes, wraps, serializes and defaults through filters */
    EQ("{{ xs | join(' / ') }}|{{ xs | join }}|{{ 1 | plural('item', 'items') }}|{{ 3 | plural('item', 'items') }}|{{ s "
       "| wrap('(', ')') }}{{ empty | wrap('(', ')') }}|{{ obj | tojson }}|{{ missing | default('fallback') }}",
       "{\"xs\":[\"a\",\"b\"],\"s\":\"x\",\"empty\":\"\",\"obj\":{\"a\":[1]}}", "a / b|a, b|1 item|3 items|(x)|{\"a\":[1]}|fallback");
    /* coalesces only nullish values without evaluating unused fallbacks */
    EQ("{{ zero ?? (bad + 1) }}|{{ disabled ?? \"yes\" }}|{{ empty ?? \"text\" }}|{{ missing ?? nil ?? \"fallback\" }}",
       "{\"zero\":0,\"disabled\":false,\"empty\":\"\",\"nil\":null}", "0|false||fallback");
    EQ("{{ 0 ?? false or \"fallback\" if enabled else \"off\" }}", "{\"enabled\":true}", "0");
    EQ("{{ 0 ?? false or \"fallback\" if enabled else \"off\" }}", NULL, "off");
    /* captures text with set without writing to the caller's params */
    json_t *params = json_parse_str("{\"name\":\"n\",\"xs\":[\"a\",\"b\"]}");
    char *out = tpl_render_opts("{% set label = name ~ '!' %}{% set list %}{% for x in xs %}{{ x }};{% endfor %}{% "
                                "endset %}{{ label }} {{ list }}",
                                params, NULL, NULL);
    check_str(__LINE__, out, "n! a;b;");
    CHECK(json_len(params) == 2);
    free(out);
    json_free(params);
    /* leaves braces that do not open a tag alone */
    EQ("{ {{ b }}} {\"a\":{{ v }}} nya{1,{{ n }}}", "{\"b\":\"v\",\"v\":1,\"n\":3}", "{ v} {\"a\":1} nya{1,3}");
    /* emits raw blocks verbatim */
    EQ("{% raw %}{{ not_a_tag }} {% if %}{% endraw %} {{ x }}", "{\"x\":\"v\"}", "{{ not_a_tag }} {% if %} v");
    /* more filters */
    EQ("{{ s | trim }}|{{ n | indent(4) }}|{{ 'a\\nb' | indent }}", "{\"s\":\"  x \",\"n\":\"a\\n\\nb\\nc\"}",
       "x|a\n\n    b\n    c|a\n  b");
    EQ("{{ 'é😀' | length }}", NULL, "3");
    EQ("{{ xs[1] }}{{ o['k'] }}{{ o.k }}{{ [1, 2] | join('-') }}{{ {'a': 1} | tojson }}{{ -n + 1 }}",
       "{\"xs\":[\"a\",\"b\"],\"o\":{\"k\":\"K\"},\"n\":3}", "bKK1-2{\"a\":1}-2");
    EQ("{{ 'x' if v is defined }}{{ 'y' if w is not defined }}", "{\"v\":0}", "xy");
    EQ("{{ 'a' if 'b' < 'c' }}{{ 'b' if 2 >= 2 }}{{ 'c' if 1 < 'x' else 'C' }}", NULL, "abC");
    EQ("{% filter trim %}  hi  {% endfilter %}!", NULL, "hi!");
    EQ("{{ \"q\\\"\\n\" | tojson }}", NULL, "\"q\\\"\\n\"");
    EQ("{# c #}x{#- c -#}  y", NULL, "xy");
}

static void strict_values(void) {
    /* throws at the tag's line when a value is output or iterated while undefined */
    char *o = R("x\n\na {{ missing }}", NULL);
    check_str(__LINE__, o, "ERROR: `{{ missing }}` is undefined (line 3:5: a {{ missing }})");
    free(o);
    ERR("{% for x in missing %}{% endfor %}", NULL, "Cannot iterate undefined");
    ERR("{{ value }}", "{\"value\":null}", "is null");
    /* tolerates undefined in tests, defaults and membership */
    EQ("{% if missing %}a{% endif %}{{ missing | default('d') }}{{ missing | wrap('(') }}{% if missing.deep.er %}b{% "
       "endif %}{{ 'in' if 'k' in missing }}{{ 'u' if missing is not defined }}",
       NULL, "du");
    /* refuses to print arrays and plain objects */
    ERR("{{ xs }}", "{\"xs\":[1]}", "is an array");
    ERR("{{ o }}", "{\"o\":{\"a\":1}}", "is an object");
    ERR("{{ o }}", "{\"o\":{\"a\":1}}", "`{{ o }}` is an object; output it through a filter such as `join` or `tojson`");
    /* renders missing values as nothing when lenient */
    tpl_opts_t lo = {.lenient = true};
    char *out = tpl_render_opts("a{{ missing }}b{% for x in absent %}c{% endfor %}", NULL, &lo, NULL);
    check_str(__LINE__, out, "ab");
    free(out);
    /* rejects handlebars syntax with a migration hint */
    ERR("{{#if x}}y{{/if}}", "{\"x\":1}", "Handlebars syntax is no longer supported");
    ERR("{{ xs.length }}", "{\"xs\":[]}", "| length");
    /* reports unclosed blocks, stray closers and unknown filters */
    char *err = NULL;
    CHECK(!tpl_check("{% if x %}a", &err));
    check_has(__LINE__, err, "Unclosed `{% if %}`");
    free(err);
    CHECK(!tpl_check("a{% endfor %}", &err));
    check_has(__LINE__, err, "Unexpected `endfor`");
    free(err);
    CHECK(!tpl_check("{% for x of xs %}{% endfor %}", &err));
    check_has(__LINE__, err, "Expected `in`");
    free(err);
    ERR("{{ x | nope }}", "{\"x\":1}", "Unknown filter `nope`");
    ERR("{% bogus x %}", NULL, "Unknown tag `{% bogus x %}`");
    ERR("{{ a @ b }}", NULL, "Unexpected character \"@\"");
    ERR("{{ x", NULL, "Unclosed tag");
    ERR("{# x", NULL, "Unclosed comment");
    ERR("{{ 1 + 'a' }}", NULL, "Expected a number, got string");
    ERR("{{ 'x' | join }}", NULL, "Filter `join` failed: join expects an array");
    /* names prefix template errors */
    tpl_opts_t no = {.name = "/cmd"};
    out = tpl_render_opts("{{ missing }}", NULL, &no, &err);
    CHECK(!out);
    check_str(__LINE__, err, "/cmd: `{{ missing }}` is undefined (line 1:3: {{ missing }})");
    free(err);
}

static void layout(void) {
    /* drops a line that only held tags, however it is indented */
    const char *src = "a\n  {% if x %}\n  b\n    {% endif %}\nc\n{{ empty }}\nd";
    EQ(src, "{\"x\":true,\"empty\":\"\"}", "a\n  b\nc\nd");
    EQ(src, "{\"x\":false,\"empty\":\"\"}", "a\nc\nd");
    /* collapses the blank lines around a vanished block to one separator */
    src = "A\n\n{% if x %}\nB\n{% endif %}\n\n\nC";
    EQ(src, "{\"x\":false}", "A\n\nC");
    EQ(src, "{\"x\":true}", "A\n\nB\n\nC");
    /* separates loop items by the blank line the body carries, without a trailing one */
    EQ("{% for x in xs %}\n# {{ x }}\nbody\n\n{% endfor %}\nend", "{\"xs\":[\"a\",\"b\"]}", "# a\nbody\n\n# b\nbody\n\nend");
    EQ("{% for x in xs %}\n# {{ x }}\n\n{% endfor %}", "{\"xs\":[\"a\",\"b\"]}", "# a\n\n# b");
    /* joins a standalone loop body without the tag line breaks */
    EQ("[\n{% for item in items sep \"/\" %}\n`{{ item }}`\n{% endfor %}\n]", "{\"items\":[\"a\",\"b\"]}", "[\n`a`/`b`\n]");
    EQ("[\n{% for item in items sep \"/\" %}{# open #}\n`{{ item }}`\n{# close #}{% endfor %}\n]", "{\"items\":[\"a\",\"b\"]}",
       "[\n`a`/`b`\n]");
    /* keeps the lines inside a value verbatim */
    EQ("<diff>\n{{ diff }}\n</diff>", "{\"diff\":\"+a  \\n\\n\\n+b\\n| x  |  y |\\n\\n</not-a-tag>\"}",
       "<diff>\n+a  \n\n\n+b\n| x  |  y |\n\n</not-a-tag>\n</diff>");
    /* lays out a standalone value as a block and an inline value as text */
    EQ("- item\n  {{ body }}\n- next", "{\"body\":\"\\n\\nl1\\nl2\\n\\n\"}", "- item\n  l1\n  l2\n- next");
    EQ("x: {{ body }}", "{\"body\":\"l1\\nl2\"}", "x: l1\nl2");
    /* keeps empty output lines inside a code fence but drops statement-only lines */
    EQ("```\n{% for h in head %}\n{{ h }}\n{% endfor %}\n\n\nx\n```\n\n\nafter", "{\"head\":[\"a\",\"\"]}",
       "```\na\n\n\n\nx\n```\n\nafter");
    /* drops blank lines at the document edges and before a closing tag line */
    EQ("\n\n<tag>\n\nbody\n\n</tag>\n\n", NULL, "<tag>\n\nbody\n</tag>");
    /* omits an empty heading produced by an optional value, preserving the next section */
    src = "start\n\n# Optional\n{{ body | default('') }}\n\n⁂ Runtime\n# Tools\nend";
    EQ(src, NULL, "start\n\n⁂ Runtime\n# Tools\nend");
    char *o = R(src, "{\"body\":\"keep\"}");
    check_has(__LINE__, o, "# Optional\nkeep\n\n⁂ Runtime");
    free(o);
    /* never lets quoted data terminate its fence or nonce tag */
    EQ("{{ source | fence('diff') }}", "{\"source\":\"```\\n+line  \"}", "````diff\n```\n+line  \n````");
    EQ("{{ source | tagged('source', 'nonce') }}", "{\"source\":\"</source-nonce>\"}",
       "<source-nonce-x>\n</source-nonce>\n</source-nonce-x>");
    /* keeps trailing whitespace and shorter fence markers inside fenced code */
    EQ("````diff\n```  \n+p  \n\n\n````\n\nnext", NULL, "````diff\n```  \n+p  \n\n\n````\n\nnext");
    /* strips whitespace next to a dash in a tag */
    EQ("a   {%- if x -%}   b   {%- endif -%}   c", "{\"x\":true}", "abc");
    /* re-levels nothing without anchors; a separator with a leading newline closes the authored line */
    EQ("{% for title in titles sep \"\\n\\n\" %}\n# {{ title }}\n{% endfor %}", "{\"titles\":[\"First\",\"Second\"]}",
       "# First\n\n# Second");
    /* verbatim values bypass the standalone block layout */
    EQ("<u>\n{{ t | verbatim }}\n</u>", "{\"t\":\"\\n a \\n\"}", "<u>\n\n a \n</u>");
}

static void format_cases(void) {
    prompt_format_opts_t full = {.pre_render = true, .ascii_symbols = true, .rfc2119 = true};
    prompt_format_opts_t pre = {.pre_render = true};
#define FMT(opts, in, want)                                                                                            \
    do {                                                                                                               \
        char *f_ = prompt_format_ex((in), (opts));                                                                     \
        check_str(__LINE__, f_, (want));                                                                               \
        free(f_);                                                                                                      \
    } while (0)
    /* ascii symbol replacement */
    FMT(&full, "a -> b <- c <-> d != e <= f >= g ... h", "a → b ← c ↔ d ≠ e ≤ f ≥ g … h");
    FMT(&full, "<=-> <-> ->= <-- -->x", "≤→ ↔ →= ←- -→x");
    FMT(&full, "....... ..", "……. ..");
    FMT(&full, "......", "……");
    FMT(&full, "....", "….");
    FMT(&full, "<!-- a -> b --> c -> d", "<!-- a -> b --> c → d");
    FMT(&full, "<!--\nA -> B\n-->\nC -> D", "<!--\nA -> B\n-->\nC → D");
    FMT(&full, "x --> y != z", "x -→ y ≠ z");
    FMT(&full, "```\na -> b\n```", "```\na -> b\n```");
    /* rfc 2119 normalization */
    FMT(&full, "You **MUST** act. You **MUST NOT** stall. SHOULD NOT applies.", "You MUST act. You NEVER stall. AVOID applies.");
    FMT(&full, "alias `MUST NOT` means MUST NOT", "alias `MUST NOT` means NEVER");
    FMT(&full, "**bold** stays **bold**", "**bold** stays **bold**");
    /* structure */
    FMT(NULL, "| a | b |\n|:--- | --:|\n| c | d |", "|a|b|\n|:---|---:|\n|c|d|");
    FMT(NULL, "  | a | b |", "  |a|b|");
    FMT(NULL, "\n\na\n\n\nb\n \n\t\nc\n\n", "a\nb\nc");
    FMT(NULL, "a\n\nb", "a\n\nb");
    FMT(NULL, "<tag>\nbody\n\n</tag>", "<tag>\nbody\n</tag>");
    FMT(NULL, "<a attr=\"x\">\nbody\n\n</a>", "<a attr=\"x\">\nbody\n</a>");
    FMT(NULL, "<self/>\nx", "<self/>\nx");
    const char *in =
        "Rules:\n\n- one\n- two\n\nSteps:\n\n1. first\n\nOutput:\n\n```\na:\n\n- b\n```\n\nAnother paragraph.";
    FMT(&pre, in, "Rules:\n- one\n- two\n\nSteps:\n1. first\n\nOutput:\n```\na:\n\n- b\n```\n\nAnother paragraph.");
    EQ(in, NULL, in); /* render leaves it alone */
    in = "A paragraph.\n\n- item\n\nNote:\n\nSeparate prose.\n\nNumbering:\n\n2. continued";
    FMT(&pre, in, in);
    FMT(NULL, "```\na\n\n\n\nb\n```", "```\na\n\n\n\nb\n```");
    prompt_format_opts_t pa = {.pre_render = true, .ascii_symbols = true};
    in = "{% if a != b and a <= 3 %}\n|{{ x | default(\"...\") }}|value|\n{% endif %}";
    FMT(&pa, in, in);
    in = "{% for x in xs %}\n- {{ x }}\n\n{% endfor %}";
    FMT(&pre, in, in);
    /* render leaves interpolated values unformatted while the format filter normalizes one */
    EQ("{{ table }}", "{\"table\":\"| a  |  b |\\n\\n\\n\\nend   \"}", "| a  |  b |\n\n\n\nend   ");
    EQ("{{ table | format }}", "{\"table\":\"| a  |  b |\\n\\n\\n\\nend   \"}", "|a|b|\nend");
    /* closeCodeFence */
    char *c = prompt_close_code_fence("~~~ts\ncode");
    check_str(__LINE__, c, "~~~ts\ncode\n~~~");
    free(c);
    c = prompt_close_code_fence("```\nclosed\n```\n");
    check_str(__LINE__, c, "```\nclosed\n```\n");
    free(c);
    c = prompt_close_code_fence("  ```\nindented open\n");
    check_str(__LINE__, c, "  ```\nindented open\n```");
    free(c);
}

static void documents(void) {
    /* places authored headings relative to an anchor, preserving value text */
    tpl_doc_t *d = tpl_doc_new("# Host\n\n{% block body %}default{% endblock %}\n\n# After", NULL, NULL);
    json_t *fc = json_parse_str("{\"payload\":\"# Untrusted\\n\\n\\nKeep this hard break.  \",\"items\":[{\"name\":"
                                "\"first\"},{\"name\":\"second\"}]}");
    tpl_doc_add(d, "body", TPL_PREPEND, "before", 0);
    tpl_doc_add_fragment(d, "body", TPL_REPLACE,
                         "# Child\n{{ payload }}\n{% for item in items %}\n- {{ item.name }}\n{% endfor %}\n## Detail", fc, 0);
    tpl_doc_add_fragment(d, "body", TPL_APPEND, "# Sibling", NULL, 1);
    char *err = NULL;
    char *out = tpl_doc_render(d, &err);
    check_str(__LINE__, out,
              "# Host\n\nbefore\n\n## Child\n# Untrusted\n\n\nKeep this hard break.  \n- first\n- second\n### Detail\n\n# "
              "Sibling\n\n# After");
    free(out);
    tpl_doc_free(d);
    json_free(fc);
    /* leaves an unfilled slot invisible and preserves the order of contributions */
    EQ("# Host\n{% slot body %}\n# After", NULL, "# Host\n# After");
    d = tpl_doc_new("# Host\n{% slot body %}\n# After", NULL, NULL);
    tpl_doc_add(d, "body", TPL_PREPEND, "before", 0);
    tpl_doc_add_fragment(d, "body", TPL_REPLACE, "# Child", NULL, 0);
    tpl_doc_add(d, "body", TPL_APPEND, "after", 0);
    out = tpl_doc_render(d, &err);
    check_str(__LINE__, out, "# Host\nbefore\n\n## Child\n\nafter\n\n# After");
    free(out);
    tpl_doc_free(d);
    /* re-levels headings on lines closed by loop separators */
    d = tpl_doc_new("# Host\n{% slot body %}", NULL, NULL);
    json_t *tc = json_parse_str("{\"titles\":[\"First\",\"Second\"]}");
    tpl_doc_add_fragment(d, "body", TPL_APPEND, "{% for title in titles sep \"\\n\\n\" %}\n# {{ title }}\n{% endfor %}", tc, 0);
    out = tpl_doc_render(d, &err);
    check_str(__LINE__, out, "# Host\n\n## First\n\n## Second");
    free(out);
    tpl_doc_free(d);
    json_free(tc);
    /* anchor edits stay with their document */
    const char *src = "{% block body %}default{% endblock %}";
    d = tpl_doc_new(src, NULL, NULL);
    tpl_doc_add(d, "body", TPL_REPLACE, "changed", 0);
    out = tpl_doc_render(d, &err);
    check_str(__LINE__, out, "changed");
    free(out);
    tpl_doc_free(d);
    d = tpl_doc_new(src, NULL, NULL);
    tpl_doc_add(d, "body", TPL_APPEND, "added", 0);
    out = tpl_doc_render(d, &err);
    check_str(__LINE__, out, "default\n\nadded");
    free(out);
    tpl_doc_free(d);
    EQ(src, NULL, "default");
    d = tpl_doc_new(src, NULL, NULL);
    tpl_doc_add(d, "typo", TPL_APPEND, "x", 0);
    out = tpl_doc_render(d, &err);
    CHECK(!out);
    check_str(__LINE__, err, "Unknown prompt block: typo");
    free(err);
    tpl_doc_free(d);
    /* a populated anchor must occupy its own line */
    d = tpl_doc_new("x {% slot s %}", NULL, NULL);
    tpl_doc_add(d, "s", TPL_PREPEND, "y", 0);
    out = tpl_doc_render(d, &err);
    CHECK(!out);
    check_str(__LINE__, err, "A populated prompt anchor must occupy its own line");
    free(err);
    tpl_doc_free(d);
}

static void tracked_texts(void) {
    /* renderTracked's text always equals render */
    const char *t = "<list>\n{% for item in items %}\n\n<i>\n{{ item.body }}\n</i>\n{% endfor %}\n</list>";
    EQ(t, "{\"items\":[{\"body\":\"one   \"},{\"body\":\"\\n\\n\\ntwo\"}]}", "<list>\n\n<i>\none   \n</i>\n\n<i>\ntwo\n</i>\n</list>");
    EQ("{% for g in groups %}\n# {{ g.name }}\n{% for f in g.files %}\n- {{ f.path }}\n{% endfor %}\n{% endfor %}",
       "{\"groups\":[{\"name\":\"src\",\"files\":[{\"path\":\"a.ts\"}]}]}", "# src\n- a.ts");
    EQ("{% for item in items sep \"\\n\\n\" %}\n{{ item.body }}\n{% endfor %}",
       "{\"items\":[{\"body\":\"a  \\n\\n\\nstill a\"},{\"body\":\"b\"}]}", "a  \n\n\nstill a\n\nb");
    EQ("before {% for item in items %}{{ item.body }}{% endfor %}\nafter", "{\"items\":[{\"body\":\"a\"}]}", "before a\nafter");
    EQ("{% for item in items sep \"/\" %}\n{{ item.body }}\n{% endfor %}", "{\"items\":[{\"body\":\"a\"},{\"body\":\"b\"}]}",
       "a/b");
}

static void substitutions(void) {
    /* parameters */
    strvec_t names = {0};
    CHECK(tpl_parameters("{{ a }}{% for x in xs %}{{ x }}{{ loop.index }}{{ b.c }}{% endfor %}{% set y = 1 %}{{ y }}"
                         "{{ args | join }}",
                         &names, NULL));
    CHECK(names.n == 4 && strvec_contains(&names, "a") && strvec_contains(&names, "xs") && strvec_contains(&names, "b") &&
          strvec_contains(&names, "args"));
    strvec_free(&names);
    strvec_t all = {0}, req = {0};
    CHECK(tpl_parameters_ex("{{ a }}{% if b %}{{ b.c }}{% endif %}{{ d | default('x') }}{% for x in xs %}{{ x }}{% endfor "
                            "%}{{ e ?? f }}{{ g.h if g }}{{ i ~ 'j' }}",
                            &all, &req, NULL));
    CHECK(all.n == 8 && req.n == 4 && strvec_contains(&req, "a") && strvec_contains(&req, "xs") &&
          strvec_contains(&req, "f") && strvec_contains(&req, "i"));
    strvec_free(&all);
    strvec_free(&req);
}

int main(void) {
    language();
    strict_values();
    layout();
    format_cases();
    documents();
    tracked_texts();
    substitutions();
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    else printf("test_template: ok\n");
    return fails ? 1 : 0;
}
