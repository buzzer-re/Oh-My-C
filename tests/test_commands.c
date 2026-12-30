/* test_commands.c - non-builtin slash commands (omp extensibility/slash-commands.ts, utils/command-args.ts,
 * config/prompt-templates.ts, extensibility/skills.ts): argument parsing and substitution, template
 * rendering, file-command discovery and precedence, prompt templates, /skill: parsing and the
 * user-invocation message. */
#include "tools/gh.h"
#include "coding/commands.h"
#include "coding/discovery.h"
#include "config/settings.h"
#include "core/fs.h"
#include "tools/artifacts.h"
#include "tools/websearch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static void put(const char *root, const char *rel, const char *text) {
    char *p = path_join(root, rel);
    char *d = path_dirname(p);
    fs_mkdir_p(d, 0755);
    fs_write(p, text, strlen(text));
    free(d);
    free(p);
}

static void test_args(void) {
    /* omp prompt-templates.test.ts: prose apostrophes stay literal, quoted option values stay whole */
    {
        static const struct { const char *in; const char *want[5]; } C[] = {
            {"fix the user's login bug", {"fix", "the", "user's", "login", "bug"}},
            {"don't stop", {"don't", "stop"}},
            {"rename \"foo bar\" now", {"rename", "foo bar", "now"}},
            {"'unterminated value", {"'unterminated", "value"}},
            {"--model=\"model selector\" x", {"--model=model selector", "x"}},
            {"--name='a b'", {"--name=a b"}},
            {"it's \"the user's\" 'best one'", {"it's", "the user's", "best one"}},
        };
        for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
            strvec_t v = commands_parse_args(C[i].in);
            size_t n = 0;
            while (n < 5 && C[i].want[n]) n++;
            CHECK(v.n == n);
            for (size_t k = 0; k < n && k < v.n; k++) CHECK(str_eq(v.v[k], C[i].want[k]));
            strvec_free(&v);
        }
    }
    strvec_t a = commands_parse_args("Bob \"good day\"  'x y' z");
    CHECK(a.n == 4 && str_eq(a.v[0], "Bob") && str_eq(a.v[1], "good day") && str_eq(a.v[2], "x y") && str_eq(a.v[3], "z"));
    char *s = commands_substitute_args("$1|$2|$9|$@|$ARGUMENTS|$@[2]|$@[2:1]|$@[0]|$x", &a);
    CHECK(str_eq(s, "Bob|good day||Bob good day x y z|Bob good day x y z|good day x y z|good day||$x"));
    free(s);
    strvec_free(&a);
    /* inline placeholders suppress the appended args; otherwise they follow a blank line */
    char *r = commands_render("Greet $1.", "Ann extra");
    CHECK(str_eq(r, "Greet Ann."));
    free(r);
    r = commands_render("Plain body", "a b");
    CHECK(str_eq(r, "Plain body\n\na b"));
    free(r);
    r = commands_render("Body {{arguments}}", "q r");
    CHECK(str_eq(r, "Body q r"));
    free(r);
    r = commands_render("Body", "");
    CHECK(str_eq(r, "Body"));
    free(r);
    /* renderArgTemplate (omp v19.4): argument text is a value, never template syntax; a missing value renders as
     * nothing; Handlebars blocks are a TemplateError naming the command */
    r = commands_render("Run $1 then {{ args | join(\"+\") }}{{ missing }}", "{{x}} y");
    CHECK(str_eq(r, "Run {{x}} then {{x}}+y"));
    free(r);
    r = commands_render("{% for a in args %}- {{ a }}\n{% endfor %}", "p q");
    CHECK(str_eq(r, "- p\n- q"));
    free(r);
    char *err = NULL;
    r = commands_render_named("{{#if x}}y{{/if}}", "", "/cmd", &err);
    CHECK(!r && err && str_starts(err, "/cmd: Handlebars syntax is no longer supported"));
    free(err);
    char *n, *g;
    CHECK(commands_parse_invocation("/ns:cmd  a b", &n, &g) && str_eq(n, "ns:cmd") && str_eq(g, " a b"));
    free(n);
    free(g);
    CHECK(!commands_parse_invocation("hello", &n, &g));
}

static void test_skill_parse(void) {
    skill_invocation_t inv;
    CHECK(skill_parse_invocation("  /skill:demo fix it  ", &inv));
    CHECK(str_eq(inv.name, "demo") && str_eq(inv.args, "fix it") && str_eq(inv.prompt, "/skill:demo fix it"));
    skill_invocation_free(&inv);
    CHECK(skill_parse_invocation("please /skill:code-review the diff", &inv));
    CHECK(str_eq(inv.name, "code-review") && str_eq(inv.args, "please the diff"));
    skill_invocation_free(&inv);
    CHECK(skill_parse_invocation("use /skill:ns/name", &inv) && str_eq(inv.name, "ns/name") && str_eq(inv.args, "use"));
    skill_invocation_free(&inv);
    CHECK(!skill_parse_invocation("/skill:", &inv));
    CHECK(!skill_parse_invocation("/plan do /skill:x", &inv)); /* another slash command owns the text */
    CHECK(!skill_parse_invocation("!ls /skill:x", &inv));      /* local execution */
    CHECK(!skill_parse_invocation("see a/skill:x", &inv));     /* not delimited */
    CHECK(!skill_parse_invocation("try /skill:a/b/c", &inv));  /* one namespace level only */
    CHECK(skill_tokens_allowed("$HOME /skill:x") && !skill_tokens_allowed("$ echo") && !skill_tokens_allowed("$$ x"));
}

static void test_discovery(const char *root) {
    char *home = path_join(root, "home"), *proj = path_join(root, "home/proj");
    char *agent = path_join(root, "home/.omc/agent");
    fs_mkdir_p(proj, 0755);
    fs_mkdir_p(agent, 0755);
    put(proj, ".omp/commands/hello.md", "---\ndescription: Say hello\nargument-hint: <name>\nside: true\n---\nHi $1\n");
    put(proj, ".omp/commands/plain.md", "A first line that is definitely longer than sixty characters in total, yes\nmore\n");
    put(proj, ".claude/commands/hello.md", "Claude hello (shadowed)\n");
    put(proj, ".claude/commands/deep/nest.md", "Nested\n");
    put(proj, ".opencode/commands/oc.md", "---\nname: renamed\ndescription: OC desc\nargument-hint: <x>\n---\nOC body $ARGUMENTS\n");
    put(proj, ".agents/commands/ag.md", "Agents dir command\n");
    put(agent, "commands/user.md", "User command\n");
    put(agent, "prompts/tpl.md", "---\ndescription: Tpl\n---\nTemplate $1\n");
    put(agent, "prompts/sub/deep.md", "Deep template\n");
    put(proj, ".omp/prompts/ptpl.md", "Project template\n");
    file_cmds_t c;
    commands_load(proj, &c);
    const file_cmd_t *h = commands_find(&c, "hello");
    CHECK(h && str_eq(h->description, "Say hello") && str_eq(h->argument_hint, "<name>") && h->side);
    CHECK(h && str_eq(h->content, "Hi $1") && str_eq(h->source, "via OMP Project"));
    const file_cmd_t *p = commands_find(&c, "plain");
    CHECK(p && str_eq(p->description, "A first line that is definitely longer than sixty characters..."));
    CHECK(commands_find(&c, "nest") && commands_find(&c, "deep:nest"));
    const file_cmd_t *oc = commands_find(&c, "renamed"); /* frontmatter name; description from the body */
    CHECK(oc && str_eq(oc->description, "OC body $ARGUMENTS") && str_eq(oc->argument_hint, "<x>"));
    CHECK(commands_find(&c, "ag") && commands_find(&c, "user"));
    const file_cmd_t *init = commands_find(&c, "init");
    CHECK(init && str_eq(init->description, "Generate AGENTS.md for current codebase") && !init->path);
    CHECK(str_eq(c.v[0].name, "hello") && str_eq(c.v[c.n - 1].name, "init")); /* native first, bundled last */
    char *x = commands_expand(&c, "/hello Bob", NULL);
    CHECK(str_eq(x, "Hi Bob"));
    free(x);
    CHECK(!commands_expand(&c, "/nope", NULL));
    commands_free(&c);
    prompt_tpls_t t;
    prompt_templates_load(proj, &t);
    CHECK(t.n == 3 && str_eq(t.v[0].name, "tpl") && str_eq(t.v[0].description, "Tpl (user)"));
    CHECK(str_eq(t.v[1].name, "deep") && str_eq(t.v[1].description, "Deep template (user:sub)"));
    CHECK(str_eq(t.v[2].description, "Project template (project)"));
    x = prompt_templates_expand(&t, "/tpl one two", NULL);
    CHECK(str_eq(x, "Template one"));
    free(x);
    prompt_templates_free(&t);
    /* agents.ts walk: up to the repo root, else home (skipped), else /. `make test` runs under a TMPDIR that is a
     * repo root (so no walk reaches the real home), so the no-repo expectations apply only without one */
    char *enclosing = find_repo_root(proj);
    strvec_t w = discovery_project_ancestors(proj);
    if (!enclosing) CHECK(w.n == 1 && str_eq(w.v[0], proj)); /* stops at home (skipped) */
    else CHECK(w.n >= 1 && str_eq(w.v[0], proj) && str_eq(w.v[w.n - 1], enclosing));
    strvec_free(&w);
    char *outside = path_join(root, "outside/x");
    fs_mkdir_p(outside, 0755);
    w = discovery_project_ancestors(outside);
    if (!enclosing) CHECK(w.n >= 3 && str_eq(w.v[0], outside) && str_eq(w.v[w.n - 1], "/"));
    else CHECK(w.n >= 2 && str_eq(w.v[0], outside) && str_eq(w.v[w.n - 1], enclosing));
    strvec_free(&w);
    free(enclosing);
    /* a repo root bounds the walk, home or not */
    char *repo = path_join(root, "repo"), *gitd = path_join(root, "repo/.git"), *deep = path_join(root, "repo/a/b");
    fs_mkdir_p(gitd, 0755);
    fs_mkdir_p(deep, 0755);
    w = discovery_project_ancestors(deep);
    CHECK(w.n == 3 && str_eq(w.v[0], deep) && str_eq(w.v[2], repo));
    strvec_free(&w);
    free(repo), free(gitd), free(deep);
    free(outside);
    free(home);
    free(proj);
    free(agent);
}

/* disabledExtensions appends across layers, enabledExtensions (also appended) re-enables ids, and an empty project list
 * replaces the global one (omp 0cd1160e2e, e4173acf22) */
static void test_extension_lists(const char *root) {
    char *proj = path_join(root, "extproj"), *agent = path_join(root, "home/.omc/agent");
    put(agent, "config.yml", "disabledExtensions:\n  - slash-command:one\n  - slash-command:two\n  - skill:demo\n");
    put(proj, ".omc/config.yml", "disabledExtensions:\n  - slash-command:three\nenabledExtensions:\n  - slash-command:two\n");
    put(proj, ".omc/commands/one.md", "One\n");
    put(proj, ".omc/commands/two.md", "Two\n");
    put(proj, ".omc/commands/three.md", "Three\n");
    settings_init(proj, NULL);
    CHECK(json_len(settings_get("disabledExtensions")) == 4);
    CHECK(str_eq(json_sv(json_at(settings_get("disabledExtensions"), 3)), "slash-command:three")); /* appended */
    CHECK(settings_extension_disabled("slash-command:one") && settings_extension_disabled("slash-command:three"));
    CHECK(!settings_extension_disabled("slash-command:two") && settings_extension_disabled("skill:demo"));
    file_cmds_t c;
    commands_load(proj, &c);
    CHECK(!commands_find(&c, "one") && commands_find(&c, "two") && !commands_find(&c, "three"));
    commands_free(&c);
    /* an empty project list replaces the global one */
    put(proj, ".omc/config.yml", "disabledExtensions: []\n");
    settings_init(proj, NULL);
    CHECK(json_len(settings_get("disabledExtensions")) == 0 && !settings_extension_disabled("slash-command:one"));
    commands_load(proj, &c);
    CHECK(commands_find(&c, "one") && commands_find(&c, "three"));
    commands_free(&c);
    char *gcfg = path_join(agent, "config.yml");
    unlink(gcfg);
    free(gcfg);
    settings_init(root, NULL);
    free(proj);
    free(agent);
}

static void test_skill_message(const char *root) {
    char *dir = path_join(root, "skills/demo");
    put(dir, "SKILL.md", "---\nname: demo\ndescription: d\n---\n\n# Demo\n\nRun it.\n\n");
    char *sf = path_join(dir, "SKILL.md");
    skill_t s = {"demo", "d", sf, dir, false, false, NULL};
    skill_invocation_t inv = {"demo", "fix it", "/skill:demo fix it"};
    char *msg;
    json_t *det;
    CHECK(skill_build_user_prompt(&s, &inv, &msg, &det, NULL) == 0);
    char *want = xasprintf("[IMPORTANT: User invoked the \"demo\" skill; follow its instructions. Full skill below.]\n\n# Demo\n\nRun it.\n\n"
                           "---\n\n[Skill directory: %s]\nResolve relative paths in this skill (e.g. `scripts/foo.js`, "
                           "`templates/config.yaml`) against this absolute directory; read referenced assets and templates; run "
                           "scripts with the terminal tool when skill instructions call for it.\nUser: fix it",
                           dir);
    CHECK(str_eq(msg, want));
    if (!str_eq(msg, want)) fprintf(stderr, "got:\n%s\n", msg);
    CHECK(str_eq(json_get_str(det, "args"), "fix it") && json_get_int(det, "lineCount", 0) == 3 &&
          str_eq(json_get_str(det, "prompt"), "/skill:demo fix it") && str_eq(json_get_str(det, "path"), sf));
    free(want);
    free(msg);
    json_free(det);
    inv.args = "";
    CHECK(skill_build_user_prompt(&s, &inv, &msg, &det, NULL) == 0);
    CHECK(!strstr(msg, "User:") && !json_get(det, "args"));
    free(msg);
    json_free(det);
    free(sf);
    free(dir);
}

static bool walk_is(const strvec_t *w, const char *const *want, size_t n) {
    if (w->n != n) return false;
    for (size_t i = 0; i < n; i++)
        if (!str_eq(w->v[i], want[i])) return false;
    return true;
}

/* the three project walks (builtin.ts getProjectAncestorDirs, agents.ts/claude.ts walk-up, helpers.ts
 * loadStandaloneContextFiles): each with omp's own bound */
static void test_discovery_walks(const char *root) {
    char *home = path_join(root, "home");
    /* outside home, no repo: up to / (standalone context files stop below it). The path need not exist */
    char *nx = xasprintf("/omc-test-walk-%d", (int)getpid()), *a = path_join(nx, "a"), *b = path_join(nx, "a/b");
    if (!fs_exists("/.git")) {
        const char *want[] = {b, a, nx, "/"};
        strvec_t w = discovery_project_ancestors(b);
        CHECK(walk_is(&w, want, 4));
        strvec_free(&w);
        w = discovery_native_ancestors(b);
        CHECK(walk_is(&w, want, 4));
        strvec_free(&w);
        w = discovery_standalone_dirs(b);
        CHECK(walk_is(&w, want, 3));
        strvec_free(&w);
    }
    /* the native walk never reaches a temporary root (os.tmpdir(), /tmp, /var/tmp) or home */
    const char *old_tmp = getenv("TMPDIR");
    char *saved_tmp = old_tmp ? xstrdup(old_tmp) : NULL;
    char *ceil = path_join(root, "ceil"), *q = path_join(root, "ceil/p/q"), *p = path_join(root, "ceil/p");
    fs_mkdir_p(q, 0755);
    setenv("TMPDIR", ceil, 1);
    strvec_t w = discovery_native_ancestors(q);
    const char *want_ceil[] = {q, p};
    CHECK(walk_is(&w, want_ceil, 2));
    strvec_free(&w);
    w = discovery_native_ancestors(ceil);
    CHECK(w.n == 0);
    strvec_free(&w);
    if (saved_tmp) setenv("TMPDIR", saved_tmp, 1);
    else unsetenv("TMPDIR");
    free(saved_tmp);
    char *tq = xasprintf("/tmp/omc-test-walk-%d/x", (int)getpid()), *tp = path_dirname(tq);
    if (!fs_exists("/tmp/.git")) {
        w = discovery_native_ancestors(tq);
        const char *want_t[] = {tq, tp};
        CHECK(walk_is(&w, want_t, 2));
        strvec_free(&w);
    }
    char *hp = path_join(home, "wsp");
    fs_mkdir_p(hp, 0755);
    w = discovery_native_ancestors(hp);
    const char *want_h[] = {hp};
    CHECK(walk_is(&w, want_h, 1));
    strvec_free(&w);
    /* a repo nested below home: standalone files continue past the repo root up to (not including) home */
    char *ws = path_join(home, "ws"), *repo = path_join(home, "ws/r"), *gitd = path_join(home, "ws/r/.git");
    char *sub = path_join(home, "ws/r/sub");
    fs_mkdir_p(gitd, 0755);
    fs_mkdir_p(sub, 0755);
    w = discovery_standalone_dirs(sub);
    const char *want_ws[] = {sub, repo, ws};
    CHECK(walk_is(&w, want_ws, 3));
    strvec_free(&w);
    w = discovery_project_ancestors(sub);
    const char *want_r[] = {sub, repo};
    CHECK(walk_is(&w, want_r, 2));
    strvec_free(&w);
    /* dot-named directories never hold standalone context files */
    char *hid = path_join(home, ".hidden/x"), *hidd = path_join(home, ".hidden");
    fs_mkdir_p(hid, 0755);
    w = discovery_standalone_dirs(hid);
    CHECK(w.n >= 1 && str_eq(w.v[0], hid) && !strvec_contains(&w, hidd));
    strvec_free(&w);
    /* .claude/skills: every ancestor up to the repo root, else to / outside home (omc stopped at the cwd there) */
    char *out = path_join(root, "walk-out"), *cwd = path_join(root, "walk-out/x/y");
    fs_mkdir_p(cwd, 0755);
    put(out, ".claude/skills/far/SKILL.md", "---\nname: far\ndescription: Ancestor skill\n---\nBody\n");
    put(home, ".claude/skills/homeskill/SKILL.md", "---\nname: homeskill\ndescription: User-level\n---\nBody\n");
    discovery_t d;
    discover_all(cwd, &d, true, false, true);
    CHECK(discovery_find_skill(&d, "far") != NULL);
    CHECK(discovery_find_skill(&d, "homeskill") == NULL); /* $HOME/.claude is the (opt-in) user source */
    discovery_free(&d);
    free(out), free(cwd), free(hid), free(hidd), free(ws), free(repo), free(gitd), free(sub), free(hp);
    free(tq), free(tp), free(ceil), free(q), free(p), free(nx), free(a), free(b), free(home);
}

/* omp e808a907df: each range of a shortened search excerpt reads back exactly what the provider returned */
static void test_search_excerpts(void) {
    char *base = xasprintf("%s/excerpts.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp"), *dir = mkdtemp(base);
    artifact_store_t *store = artifacts_new(dir);
    artifacts_set_root(store, dir);
    char *l1 = xmalloc(301), *l2 = xmalloc(251);
    memset(l1, 'a', 300), l1[300] = 0;
    memset(l2, 'b', 250), l2[250] = 0;
    json_t *d = json_parse_str("{\"response\":{\"sources\":[{\"title\":\"One\\nline\",\"url\":\"https://a\"},"
                               "{\"title\":\"T\",\"url\":\"https://b\",\"snippet\":\"short\"},{\"title\":\"U\",\"url\":\"https://c\"}]}}");
    json_t *srcs = json_get_arr(json_get_obj(d, "response"), "sources");
    char *s1 = xasprintf("%s\n\ntail", l1);
    json_set_str(json_at(srcs, 0), "snippet", s1);
    json_set_str(json_at(srcs, 2), "snippet", l2);
    char *t = ws_link_full_excerpts(xstrdup("found"), d, store);
    const char *id = strstr(t, "local://");
    CHECK(id && str_starts(t, "found\n\nFull excerpts, no fetch needed:\n[1] local://"));
    char *path = artifacts_find(store, "0");
    if (!path) path = artifacts_find(store, "1");
    size_t n = 0;
    char *body = path ? fs_read(path, &n) : NULL;
    char *want = xasprintf("[1] One line https://a\n%s\n\n[3] U https://c\n%s\n", s1, l2);
    CHECK(str_eq(body, want));
    CHECK(strstr(t, ".log:2-4:raw\n[3] ") && str_ends(t, ".log:7-7:raw"));
    free(t);
    json_del(json_at(srcs, 0), "snippet");
    json_del(json_at(srcs, 2), "snippet");
    t = ws_link_full_excerpts(xstrdup("found"), d, store);
    CHECK(str_eq(t, "found"));
    free(t), free(want), free(body), free(path), free(s1), free(l1), free(l2), free(base);
    json_free(d);
    artifacts_unref(store);
}

/* only a connection that dropped or never opened is worth a second read (omp afe52e5a63, c82b54175c) */
static void test_gh_dropped(void) {
    CHECK(gh_dropped_connection("error connecting to api.github.com: unexpected EOF\n"));
    CHECK(gh_dropped_connection("Get \"https://api.github.com/graphql\": EOF"));
    CHECK(gh_dropped_connection("read tcp: wsarecv: An existing connection was forcibly closed by the remote host."));
    CHECK(!gh_dropped_connection("HTTP 404: Not Found"));
    CHECK(!gh_dropped_connection("connection reset by peer (while writing)"));
}

int main(void) {
    test_gh_dropped();
    const char *tmp = getenv("TMPDIR");
    char *root = xasprintf("%s/omc-test-commands-%d", tmp && *tmp ? tmp : "/tmp", (int)getpid());
    fs_rm_rf(root);
    char *home = path_join(root, "home");
    fs_mkdir_p(home, 0755);
    setenv("HOME", home, 1);
    char *agent = path_join(home, ".omc/agent");
    setenv("OMC_CODING_AGENT_DIR", agent, 1);
    settings_init(root, NULL);
    test_search_excerpts();
    test_args();
    test_skill_parse();
    test_discovery(root);
    test_discovery_walks(root);
    test_skill_message(root);
    test_extension_lists(root);
    fs_rm_rf(root);
    free(agent);
    free(home);
    free(root);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
