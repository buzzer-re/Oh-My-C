/* test_foreigncfg.c - the one-time offer to keep inherited foreign `~/` config (omp
 * test/modes/foreign-config-migration.test.ts, 55237d7e69). Throwaway HOME and agent dir only. */
#include "coding/foreigncfg.h"
#include "core/fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static char *g_root, *g_home, *g_agent;

static void put(const char *rel, const char *text) {
    char *p = path_join(g_home, rel);
    char *d = path_dirname(p);
    fs_mkdir_p(d, 0755);
    fs_write(p, text, strlen(text));
    free(d);
    free(p);
}

static void fresh(void) {
    /* home_dir() is cached: HOME stays one directory whose contents each case replaces */
    if (!g_root) {
        g_root = fs_mktempdir("omc-foreigncfg");
        g_home = path_join(g_root, "home");
        g_agent = path_join(g_root, "agent");
        setenv("HOME", g_home, 1);
    }
    fs_rm_rf(g_home);
    fs_rm_rf(g_agent);
    fs_mkdir_p(g_home, 0755);
    fs_mkdir_p(g_agent, 0755);
    unsetenv("CLAUDE_CONFIG_DIR");
    unsetenv("COPILOT_HOME");
}

static void pending(const char *layer_json, fc_tools_t *tools) {
    json_t *layer = json_parse_str(layer_json);
    const json_t *layers[] = {layer};
    fc_pending(layers, 1, g_home, g_agent, tools);
    json_free(layer);
}

static void find(const char *layer_json, fc_tools_t *tools, fc_found_list_t *found) {
    pending(layer_json, tools);
    fc_find(tools, g_agent, found);
}

static char *items_of(const fc_found_t *f) {
    static const char *const K[] = {"context", "skill", "command", "prompt", "rule", "mcp"};
    sb_t b = SB_INIT;
    for (size_t i = 0; i < f->items.n; i++) sb_appendf(&b, "%s%s:%s", i ? "," : "", K[f->items.v[i].kind], f->items.v[i].name);
    return sb_detach(&b);
}

static void test_not_offered(void) {
    const char *conds[] = {"not opted in", "disabled", "reviewed"};
    for (size_t c = 0; c < 3; c++) {
        fresh();
        put(".claude/CLAUDE.md", "be terse");
        const char *layer = c == 1 ? "{\"disabledProviders\":[\"claude\"]}" : c == 2 ? "{\"enabledProviders\":[\"*\"]}" : "{}";
        char *ccd = path_join(g_home, ".claude");
        if (c == 1) setenv("CLAUDE_CONFIG_DIR", ccd, 1);
        free(ccd);
        if (c == 2) fc_mark_reviewed(g_agent);
        fc_tools_t t;
        pending(layer, &t);
        if (t.n != 0) fprintf(stderr, "  offered when %s\n", conds[c]);
        CHECK(t.n == 0);
        fc_tools_free(&t);
        unsetenv("CLAUDE_CONFIG_DIR");
    }
}

static void test_legacy_toggle(void) {
    /* a legacy toggle admits only the capability it named */
    fresh();
    put(".codex/skills/lint/SKILL.md", "---\ndescription: lint\n---\n");
    put(".codex/AGENTS.md", "codex rules");
    put(".codex/prompts/fix.md", "fix it");
    fc_tools_t t;
    fc_found_list_t f;
    find("{\"skills\":{\"enableCodexUser\":true}}", &t, &f);
    CHECK(f.n == 1);
    char *s = f.n ? items_of(&f.v[0]) : xstrdup("");
    CHECK(str_eq(s, "skill:lint"));
    free(s);
    fc_found_free(&f);
    fc_tools_free(&t);
}

static void test_every_format(void) {
    /* every kept format of an opted-in tool, formats omp dropped skipped, MCP it cannot copy named */
    fresh();
    put(".claude/CLAUDE.md", "be terse");
    put(".claude/skills/review/SKILL.md", "---\ndescription: review\n---\n");
    put(".claude/commands/git/commit.md", "commit");
    put(".claude/tools/legacy.ts", "export default {}");
    put(".claude/hooks/pre/check.sh", "true");
    put(".claude.json", "{\"mcpServers\":{\"notion\":{\"type\":\"http\",\"url\":\"https://mcp.example\"}}}");
    put(".codex/config.toml", "[mcp_servers.docs]\ncommand = \"docs-mcp\"\n");
    fc_tools_t t;
    fc_found_list_t f;
    find("{\"enabledProviders\":[\"claude\",{\"path\":\"/work\",\"providers\":[\"codex\"]}]}", &t, &f);
    CHECK(f.n == 2);
    if (f.n == 2) {
        char *s = items_of(&f.v[0]);
#ifdef _WIN32 /* a namespaced command is only named there: Windows file names cannot hold ":" */
        CHECK(str_eq(s, "context:CLAUDE.md,skill:review,mcp:notion"));
#else
        CHECK(str_eq(s, "context:CLAUDE.md,skill:review,command:git:commit,mcp:notion"));
#endif
        free(s);
        CHECK(f.v[1].items.n == 0);
        CHECK(f.v[1].notes.n == 1 && strstr(f.v[1].notes.v[0], "docs"));
        CHECK(f.v[1].notes.n == 1 &&
              str_eq(f.v[1].notes.v[0], "MCP servers in ~/.codex/config.toml are not copied: docs. Add them again with /mcp add."));
        char *d = fc_describe(&f.v[0], g_agent);
        CHECK(str_starts(d, "omc no longer reads Claude Code config from ~/.claude.\nYou were inheriting:\n"
                            "\xe2\x80\xa2 Context: CLAUDE.md\n\xe2\x80\xa2 Skills: review\n"
#ifdef _WIN32 /* the namespaced command's note comes between the list and the question */
                            "\xe2\x80\xa2 MCP servers: notion\nNamespaced command "));
#else
                            "\xe2\x80\xa2 Commands: git:commit\n"
                            "\xe2\x80\xa2 MCP servers: notion\nKeep them in "));
#endif
        free(d);
        d = fc_describe(&f.v[1], g_agent);
        CHECK(str_eq(d, "omc no longer reads Codex config from ~/.codex.\n"
                        "MCP servers in ~/.codex/config.toml are not copied: docs. Add them again with /mcp add."));
        free(d);
    }
    fc_found_free(&f);
    fc_tools_free(&t);
    /* Claude Code plugins and OpenCode MCP servers are only named */
    fresh();
    put(".claude/plugins/installed_plugins.json", "{\"version\":2,\"plugins\":{\"lint@market\":[]}}");
    put(".config/opencode/opencode.jsonc", "{\n  // servers\n  \"mcp\": {\"a\": {\"type\": \"local\"}, \"b\": {\"type\": \"remote\"},},\n}\n");
    find("{\"enabledProviders\":[\"all\"]}", &t, &f);
    CHECK(f.n == 2);
    if (f.n == 2) {
        CHECK(f.v[0].notes.n == 1 && str_eq(f.v[0].notes.v[0], "Claude Code plugins are not loaded anymore: lint@market. "
                                                                 "Install them again with /marketplace install."));
        CHECK(f.v[1].notes.n == 1 && strstr(f.v[1].notes.v[0], "are not copied: a, b."));
    }
    fc_found_free(&f);
    fc_tools_free(&t);
    /* more than eight names collapse into a count */
    fresh();
    for (int i = 0; i < 10; i++) {
        char rel[64];
        snprintf(rel, sizeof rel, ".cursor/rules/r%d.mdc", i);
        put(rel, "rule");
    }
    find("{\"enabledProviders\":[\"cursor\"]}", &t, &f);
    if (f.n == 1) {
        char *d = fc_describe(&f.v[0], g_agent);
        CHECK(strstr(d, "\xe2\x80\xa2 Rules: r0.mdc, r1.mdc, r2.mdc, r3.mdc, r4.mdc, r5.mdc, r6.mdc, r7.mdc, \xe2\x80\xa6 and 2 more\n"));
        free(d);
    } else CHECK(f.n == 1);
    fc_found_free(&f);
    fc_tools_free(&t);
}

static void test_keep(void) {
    /* links files, copies MCP servers, and leaves taken targets alone */
    fresh();
    put(".claude/CLAUDE.md", "inherited");
    put(".claude/skills/review/SKILL.md", "---\ndescription: review\n---\n");
    put(".claude.json", "{\"mcpServers\":{\"notion\":{\"type\":\"http\",\"url\":\"https://mcp.example\"}}}");
    char *mine = path_join(g_agent, "AGENTS.md");
    fs_write(mine, "mine", 4);
    char *mcp = path_join(g_agent, "mcp.json");
    fc_tools_t t;
    fc_found_list_t f;
    find("{\"enabledProviders\":[\"claude\"]}", &t, &f);
    CHECK(f.n == 1);
    if (f.n == 1) {
        strvec_t skipped = {0};
        CHECK(fc_keep(&f.v[0], false, mcp, &skipped) == 2);
        CHECK(skipped.n == 1);
        char *text = fs_read(mine, NULL);
        CHECK(str_eq(text, "mine"));
        free(text);
        char *skill = path_join3(g_agent, "skills", "review");
        struct stat st;
        CHECK(lstat(skill, &st) == 0 && S_ISLNK(st.st_mode));
        char *a = path_real(skill), *src = path_join(g_home, ".claude/skills/review"), *b = path_real(src);
        CHECK(a && b && str_eq(a, b));
        free(a);
        free(b);
        free(src);
        free(skill);
        char *m = fs_read(mcp, NULL);
        json_t *mj = m ? json_parse_str(m) : NULL;
        CHECK(str_eq(json_sv(json_path(mj, "mcpServers.notion.url")), "https://mcp.example"));
        json_free(mj);
        free(m);
        strvec_free(&skipped);
        CHECK(fc_keep(&f.v[0], false, mcp, &skipped) == 0);
        CHECK(skipped.n == 3);
        strvec_free(&skipped);
    }
    fc_found_free(&f);
    fc_tools_free(&t);
    free(mine);
    free(mcp);
    /* copies files so they survive the source going away */
    fresh();
    put(".codex/prompts/fix.md", "fix it");
    find("{\"enabledProviders\":[\"codex\"]}", &t, &f);
    CHECK(f.n == 1);
    if (f.n == 1) {
        strvec_t skipped = {0};
        char *m2 = path_join(g_agent, "mcp.json");
        fc_keep(&f.v[0], true, m2, &skipped);
        free(m2);
        strvec_free(&skipped);
        char *codex = path_join(g_home, ".codex");
        fs_rm_rf(codex);
        free(codex);
        char *kept = path_join3(g_agent, "prompts", "fix.md");
        struct stat st;
        CHECK(lstat(kept, &st) == 0 && !S_ISLNK(st.st_mode));
        char *text = fs_read(kept, NULL);
        CHECK(str_eq(text, "fix it"));
        free(text);
        free(kept);
    }
    fc_found_free(&f);
    fc_tools_free(&t);
}

int main(void) {
    test_not_offered();
    test_legacy_toggle();
    test_every_format();
    test_keep();
    if (g_root) fs_rm_rf(g_root);
    free(g_root);
    free(g_home);
    free(g_agent);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    else printf("test_foreigncfg: ok\n");
    return fails ? 1 : 0;
}
