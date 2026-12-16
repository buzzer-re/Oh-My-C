/* read block context: a non-raw numbered page shows the off-window open/close lines of the blocks it cuts, with `…`
 * rows across gaps (omp utils/block-context.ts buildLineEntriesWithBlockContext, lexical bracket fallback); expected
 * texts are omp 19.4.11 captures where the lexical scanner and tree-sitter agree */
#include "agent/agent.h"
#include "config/settings.h"
#include "core/fs.h"
#include "tools/tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...)                                                    \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fprintf(stderr, __VA_ARGS__);                                \
            fputc('\n', stderr);                                         \
            fails++;                                                     \
        }                                                                \
    } while (0)

static agent_t *g_agent;
static tool_env_t *g_env;
static char *g_cwd;

static char *call(const char *tool, const char *key, const char *value, bool *is_error) {
    agent_tool_t *t = agent_find_tool(g_agent, tool);
    json_t *args = json_obj();
    json_set_str(args, key, value);
    tool_ctx_t ctx = {.agent = g_agent};
    tool_result_t out = {0};
    t->execute(t, &ctx, args, &out);
    char *text = tool_result_joined_text(&out);
    if (is_error) *is_error = out.is_error;
    tool_result_free(&out);
    json_free(args);
    return text;
}

static void expect_read(const char *path, const char *want) {
    char *got = call("read", "path", path, NULL);
    CHECK(!strcmp(got, want), "read %s:\n%s\n--- want:\n%s", path, got, want);
    free(got);
}

static void put(const char *name, const char *text) {
    char *p = path_join(g_cwd, name);
    fs_write(p, text, strlen(text));
    free(p);
}

static void register_tools(const char *mode, bool line_numbers) {
    settings_set_runtime("edit.mode", json_str(mode));
    settings_set_runtime("readLineNumbers", json_bool(line_numbers));
    if (g_agent) agent_free(g_agent);
    g_agent = agent_new();
    strvec_t names = {0};
    strvec_push(&names, "read");
    strvec_push(&names, "edit");
    tools_register_builtin(g_agent, g_env, &names);
    strvec_free(&names);
}

static const char C_SRC[] = "#include <stdio.h>\n\nstruct point {\n    int x;\n    int y;\n};\n\n"
                            "static int sum(const int *v, size_t n) {\n    int total = 0;\n"
                            "    for (size_t i = 0; i < n; i++) {\n        if (v[i] > 0) {\n            total += v[i];\n"
                            "        } else {\n            total -= v[i];\n        }\n    }\n    return total;\n}\n\n"
                            "int main(void) {\n    int v[] = {1, -2, 3};\n    printf(\"%d\\n\", sum(v, 3));\n"
                            "    return 0;\n}\n";

int main(void) {
    char tmpl[512];
    const char *tmpd = getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
    snprintf(tmpl, sizeof tmpl, "%s/omc-readctx-XXXXXX", tmpd);
    char *root = mkdtemp(tmpl);
    if (!root) return 1;
    /* a throwaway HOME and agent dir before any config code runs */
    setenv("HOME", root, 1);
    char *agent_dir = path_join(root, "agent");
    fs_mkdir_p(agent_dir, 0700);
    setenv("OMC_CODING_AGENT_DIR", agent_dir, 1);
    g_cwd = path_join(root, "work");
    fs_mkdir_p(g_cwd, 0700);
    settings_init(g_cwd, NULL);
    settings_set_runtime("read.summarize.enabled", json_bool(false));
    g_env = tool_env_new(g_cwd);
    register_tools("hashline", false);

    put("f.c", C_SRC);
    /* a range in the middle of a C function: the hidden closer of the `for` it opens joins the page (the page notice
     * rides in the result's meta) */
    expect_read("f.c:11-12", "[f.c#E62D]\n10:    for (size_t i = 0; i < n; i++) {\n11:        if (v[i] > 0) {\n"
                             "12:            total += v[i];\n13:        } else {\n14:            total -= v[i];\n"
                             "15:        }\n16:    }");
    /* a struct body cut on both sides adds nothing; ranges keep their `…` row */
    expect_read("f.c:22-22,4-5", "[f.c#E62D]\n4:    int x;\n5:    int y;\n…\n22:    printf(\"%d\\n\", sum(v, 3));");
    /* off-window boundaries sit between ranges with `…` across each gap (omp's tree-sitter also adds the `else`
     * closer on line 15; the lexical scanner pairs brackets only) */
    expect_read("f.c:11-11,21-22", "[f.c#E62D]\n11:        if (v[i] > 0) {\n…\n13:        } else {\n…\n"
                                   "21:    int v[] = {1, -2, 3};\n22:    printf(\"%d\\n\", sum(v, 3));");
    /* the default page: closers of the blocks still open past its end follow a `…` row */
    {
        sb_t big = SB_INIT;
        sb_append(&big, "int main(void) {\n    int x = 0;\n");
        for (int i = 0; i < 3500; i++) sb_appendf(&big, "    x += %d;\n", i);
        sb_append(&big, "    return x;\n}");
        put("big.c", sb_cstr(&big));
        sb_free(&big);
        char *got = call("read", "path", "big.c", NULL);
        static const char tail[] = "\n300:    x += 297;\n…\n3504:}";
        CHECK(strlen(got) > strlen(tail) && !strcmp(got + strlen(got) - strlen(tail), tail), "%s",
              got + (strlen(got) > 300 ? strlen(got) - 300 : 0));
        free(got);
    }
    /* Python: a dict cut by the page closes off-window (agrees with tree-sitter) */
    put("g.py", "CONFIG = {\n    \"a\": 1,\n    \"b\": [\n        2,\n        3,\n    ],\n    \"c\": 4,\n}\n\nprint(CONFIG)\n");
    expect_read("g.py:2-2", "[g.py#8744]\n1:CONFIG = {\n2:    \"a\": 1,\n3:    \"b\": [\n4:        2,\n5:        3,\n"
                            "6:    ],\n…\n8:}");
    /* a wide context line is cut like a shown one and named by the column notice */
    {
        sb_t w = SB_INIT;
        sb_append(&w, "void f(void) {\n    if (check(\"");
        for (int i = 0; i < 900; i++) sb_putc(&w, 'w');
        sb_append(&w, "\")) {\n");
        for (int i = 0; i < 8; i++) sb_append(&w, "        y();\n");
        sb_append(&w, "    }\n}\nint z;\n");
        put("wide.c", sb_cstr(&w));
        sb_free(&w);
        char *got = call("read", "path", "wide.c:9-9", NULL);
        sb_t row = SB_INIT; /* `    if (check("` and the w's up to 768 columns, then the cut mark */
        sb_append(&row, "\n2:    if (check(\"");
        for (int i = 0; i < 768 - 15; i++) sb_putc(&row, 'w');
        sb_append(&row, "…\n…\n8:");
        static const char end[] = "\n11:    }\n12:}";
        CHECK(strstr(got, "[wide.c#") == got && strstr(got, "]\n1:void f(void) {") && strstr(got, sb_cstr(&row)) &&
                  strlen(got) > strlen(end) && !strcmp(got + strlen(got) - strlen(end), end),
              "%s", got);
        free(got);
        sb_free(&row);
    }
    /* `:raw` stays exact */
    expect_read("f.c:raw:11-12", "        if (v[i] > 0) {\n            total += v[i];\n");

    /* context rows count as seen: an edit may anchor on them, not on a line the read never showed */
    expect_read("f.c:11-12", "[f.c#E62D]\n10:    for (size_t i = 0; i < n; i++) {\n11:        if (v[i] > 0) {\n"
                             "12:            total += v[i];\n13:        } else {\n14:            total -= v[i];\n"
                             "15:        }\n16:    }");
    {
        bool err = false;
        char *got = call("edit", "input", "[f.c#E62D]\nPUT 20.=20:\n+int main(int argc) {", &err);
        CHECK(err && strstr(got, "never displayed"), "%s", got);
        free(got);
        got = call("edit", "input", "[f.c#E62D]\nPUT 16.=16:\n+    } /* for */", &err);
        CHECK(!err, "%s", got);
        free(got);
    }
    /* a line too wide to reveal in the reply: the guard asks for `path:N:raw`, and that read lets the same edit through */
    {
        sb_t w = SB_INIT;
        for (int l = 1; l <= 40; l++) {
            if (l == 30)
                for (int i = 0; i < 900; i++) sb_putc(&w, 'z');
            else
                sb_appendf(&w, "line %d", l);
            sb_putc(&w, '\n');
        }
        put("long.md", sb_cstr(&w));
        sb_free(&w);
        char *got = call("read", "path", "long.md:1-3", NULL);
        char tag[5] = {0};
        const char *h = strchr(got, '#');
        if (h && strlen(h) > 4) memcpy(tag, h + 1, 4);
        free(got);
        char *edit = xasprintf("[long.md#%s]\nPUT 30.=30:\n+short", tag);
        bool err = false;
        got = call("edit", "input", edit, &err);
        CHECK(err && strstr(got, "not fully displayed") && strstr(got, "`long.md:30:raw`"), "%s", got);
        free(got);
        free(call("read", "path", "long.md:30:raw", NULL));
        got = call("edit", "input", edit, &err);
        CHECK(!err, "%s", got);
        free(got);
        free(edit);
    }

    /* plain line-number rows (readLineNumbers) get block context too */
    put("f.c", C_SRC);
    register_tools("replace", true);
    expect_read("f.c:11-12", "10|    for (size_t i = 0; i < n; i++) {\n11|        if (v[i] > 0) {\n12|            total += v[i];\n"
                             "13|        } else {\n14|            total -= v[i];\n15|        }\n16|    }");
    /* rows without line numbers could not tell a boundary from the selection: none is added */
    register_tools("replace", false);
    expect_read("f.c:11-11,21-22", "        if (v[i] > 0) {\n…\n    int v[] = {1, -2, 3};\n    printf(\"%d\\n\", sum(v, 3));");
    expect_read("f.c:11-12", "    for (size_t i = 0; i < n; i++) {\n        if (v[i] > 0) {\n            total += v[i];\n"
                             "        } else {\n            total -= v[i];\n        }");

    agent_free(g_agent);
    tool_env_free(g_env);
    if (fs_rm_rf(root) != 0) fails++;
    free(agent_dir);
    free(g_cwd);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    else printf("readctx: all passed\n");
    return fails ? 1 : 0;
}
