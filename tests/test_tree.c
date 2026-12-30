/* test_tree.c - WP-8: branch summary (entry collection, summarizer prompt, stored summary) and the /tree
 * session tree selector (rows, gutters, filters, search, labels, selection) on a seeded multi-branch session. */
#include "coding/branchsum.h"
#include "tui/theme.h"
#include "ui/overlays.h"
#include "ui/ui.h"
#include "ui/convtree.h"

#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <stdio.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static json_t *user(const char *t) {
    json_t *m = json_obj(), *c = json_arr(), *b = json_obj();
    json_set_str(m, "role", "user");
    json_set_str(b, "type", "text");
    json_set_str(b, "text", t);
    json_push(c, b);
    json_set(m, "content", c);
    return m;
}

static json_t *assistant(const char *t) {
    json_t *m = json_obj(), *c = json_arr(), *b = json_obj();
    json_set_str(m, "role", "assistant");
    json_set_str(b, "type", "text");
    json_set_str(b, "text", t);
    json_push(c, b);
    json_set(m, "content", c);
    json_set_str(m, "stopReason", "stop");
    return m;
}

static json_t *tool_call(const char *id, const char *name, const char *args_json) {
    json_t *m = json_obj(), *c = json_arr(), *b = json_obj();
    json_set_str(m, "role", "assistant");
    json_set_str(b, "type", "toolCall");
    json_set_str(b, "id", id);
    json_set_str(b, "name", name);
    json_set(b, "arguments", json_parse_str(args_json));
    json_push(c, b);
    json_set(m, "content", c);
    json_set_str(m, "stopReason", "toolUse");
    return m;
}

static json_t *tool_result(const char *id, const char *name, const char *text, bool err) {
    json_t *m = json_obj(), *c = json_arr(), *b = json_obj();
    json_set_str(m, "role", "toolResult");
    json_set_str(m, "toolCallId", id);
    json_set_str(m, "toolName", name);
    json_set_str(b, "type", "text");
    json_set_str(b, "text", text);
    json_push(c, b);
    json_set(m, "content", c);
    json_set_bool(m, "isError", err);
    return m;
}

static const char *add(session_t *s, json_t *m) {
    const char *id = session_append_message(s, m);
    json_free(m);
    return id;
}

/* the tests/tui/specs/tree.json session: a fork after the first exchange */
static session_t *seeded(char ids[16][64]) {
    session_t *s = session_in_memory("/tmp/wp8");
    snprintf(ids[0], 64, "%s", session_append_model_change(s, "mock/mock-1", NULL));
    snprintf(ids[1], 64, "%s", add(s, user("Set up the project skeleton")));
    snprintf(ids[2], 64, "%s", add(s, assistant("I'll start by looking at the layout.")));
    snprintf(ids[3], 64, "%s", add(s, tool_call("call_1", "read", "{\"path\":\"README.md\"}")));
    snprintf(ids[4], 64, "%s", add(s, tool_result("call_1", "read", "# Demo\nA demo project.", false)));
    snprintf(ids[5], 64, "%s", add(s, assistant("The README describes a demo project. I will add a src directory next.")));
    snprintf(ids[6], 64, "%s", add(s, user("Now add a build script")));
    snprintf(ids[7], 64, "%s", add(s, tool_call("call_2", "bash", "{\"command\":\"echo build > build.sh\"}")));
    snprintf(ids[8], 64, "%s", add(s, tool_result("call_2", "bash", "", false)));
    snprintf(ids[9], 64, "%s", add(s, assistant("Added build.sh with a placeholder build step.")));
    session_branch(s, ids[5]);
    snprintf(ids[10], 64, "%s", add(s, user("Actually, write a Makefile instead")));
    snprintf(ids[11], 64, "%s", add(s, assistant("Sure, a Makefile is a better fit for this project.")));
    snprintf(ids[12], 64, "%s", session_append_label(s, ids[11], "makefile-path"));
    snprintf(ids[13], 64, "%s", add(s, user("And add a test target")));
    snprintf(ids[14], 64, "%s", add(s, assistant("Added a test target that runs the unit tests.")));
    return s;
}

/* #resolveCutLeaf (omp cdd6f0de72): a tree move or fork onto a non-user entry lands through the recorded results of
 * the tool-call batch it sits in, stepping over a lone bookkeeping entry between them */
static void test_cut_leaf(void) {
    session_t *s = session_in_memory("/tmp/cutleaf");
    char u1[64], call[64], ra[64], rb[64], done[64];
    snprintf(u1, 64, "%s", add(s, user("Read both files")));
    json_t *m = tool_call("call_a", "read", "{\"path\":\"a\"}");
    json_t *b = json_obj();
    json_set_str(b, "type", "toolCall");
    json_set_str(b, "id", "call_b");
    json_set_str(b, "name", "read");
    json_set(b, "arguments", json_parse_str("{\"path\":\"b\"}"));
    json_push(json_get(m, "content"), b);
    snprintf(call, 64, "%s", add(s, m));
    snprintf(ra, 64, "%s", add(s, tool_result("call_a", "read", "A", false)));
    session_append_custom(s, "bookkeeping", json_obj());
    snprintf(rb, 64, "%s", add(s, tool_result("call_b", "read", "B", false)));
    snprintf(done, 64, "%s", add(s, assistant("Both read.")));
    char *l = app_resolve_cut_leaf(s, call);
    CHECK(str_eq(l, rb));
    free(l);
    l = app_resolve_cut_leaf(s, ra);
    CHECK(str_eq(l, rb));
    free(l);
    l = app_resolve_cut_leaf(s, done);
    CHECK(str_eq(l, done));
    free(l);
    l = app_resolve_cut_leaf(s, u1);
    CHECK(str_eq(l, u1));
    free(l);
    session_free(s);
}

/* userTurnForRewind (omp 304496793d): a rewound prompt takes its preludes (a keyword notice, an attachment notice) along,
 * but not the turn before it or a notice of another prompt; the image goes back with its recorded source path */
static void test_rewind_preludes(void) {
    session_t *s = session_in_memory("/tmp/rewindpre");
    char a1[64], u2[64];
    add(s, user("first"));
    snprintf(a1, 64, "%s", add(s, assistant("answer")));
    json_t *kw = json_parse_str("{\"type\":\"custom_message\",\"customType\":\"ultrathink-notice\",\"content\":\"think\","
                                "\"display\":false,\"attribution\":\"user\",\"promptPrelude\":true}");
    session_append_entry(s, kw);
    json_t *att = json_parse_str("{\"type\":\"custom_message\",\"customType\":\"image-attachment\",\"content\":\"img\","
                                 "\"display\":false,\"attribution\":\"user\",\"promptPrelude\":true,"
                                 "\"details\":{\"index\":1,\"path\":\"/tmp/shot.png\"},\"timestamp\":1700000000000}");
    session_append_entry(s, att);
    json_t *um = json_parse_str("{\"role\":\"user\",\"attribution\":\"user\",\"timestamp\":1700000000000,\"content\":["
                                "{\"type\":\"text\",\"text\":\"look [Image #1]\"},{\"type\":\"image\",\"data\":\"AAAA\",\"mimeType\":\"image/png\"}]}");
    snprintf(u2, 64, "%s", add(s, um));
    const json_t *entry = session_get(s, u2);
    json_t *atts = NULL;
    char *parent = app_rewound_turn_parent(s, entry, json_get(entry, "message"), &atts);
    CHECK(str_eq(parent, a1));
    CHECK(json_len(atts) == 1 && str_eq(json_get_str(json_at(atts, 0), "path"), "/tmp/shot.png"));
    free(parent);
    json_free(atts);
    session_free(s);
}

static void test_branch_summary(void) {
    char ids[16][64];
    session_t *s = seeded(ids);
    char *common = NULL;
    /* leaving the Makefile branch for the build-script branch: old leaf back to the fork point */
    json_t *entries = branchsum_collect(s, s->leaf_id, ids[9], &common);
    CHECK(str_eq(common, ids[5]));
    CHECK(json_len(entries) == 5);
    CHECK(str_eq(json_get_str(json_at(entries, 0), "id"), ids[10]));
    CHECK(str_eq(json_get_str(json_at(entries, 4), "id"), ids[14]));
    json_t *ops = NULL;
    char *prompt = branchsum_prompt(entries, 0, NULL, "xml", &ops);
    /* byte-identical to omp 18.14.2's request for the same navigation (mock model, xml dialect) */
    const char *head = "<conversation>\n\n\nHuman: Actually, write a Makefile instead\n\nAssistant: Sure, a Makefile is a better "
                       "fit for this project.\n\nHuman: And add a test target\n\nAssistant: Added a test target that runs the unit "
                       "tests.\n</conversation>\n\nYou MUST create a structured summary of the conversation branch for context when "
                       "returning.\n\nYou MUST use EXACT format:\n\n## Goal\n\n";
    CHECK(prompt && !strncmp(prompt, head, strlen(head)));
    CHECK(str_ends(prompt, "You MUST preserve exact file paths, function names, error messages."));
    free(prompt);
    prompt = branchsum_prompt(entries, 0, "Focus on the build.", "xml", &(json_t *){NULL});
    CHECK(str_ends(prompt, "</conversation>\n\nFocus on the build."));
    free(prompt);
    json_free(ops);
    json_free(entries);
    free(common);

    /* tool calls / results in both legacy transcript dialects */
    json_t *msgs = json_arr();
    json_push(msgs, user("go"));
    json_push(msgs, tool_call("c1", "read", "{\"path\":\"a.c\",\"limit\":5}"));
    json_push(msgs, tool_result("c1", "read", "int x;", false));
    json_push(msgs, tool_result("c2", "bash", "boom", true));
    char *x = branchsum_serialize(msgs, "xml");
    CHECK(str_eq(x, "\n\nHuman: go\n\nAssistant: <invoke name=\"read\"><parameter name=\"path\">\"a.c\"</parameter><parameter "
                    "name=\"limit\">5</parameter></invoke>\n\nHuman: <tool_response>\nint x;\n</tool_response>\n<tool_response>\nboom\n</tool_response>"));
    free(x);
    x = branchsum_serialize(msgs, "anthropic");
    CHECK(str_eq(x, "\n\nHuman: go\n\nAssistant: <function_calls>\n<invoke name=\"read\"><parameter name=\"path\">\"a.c\"</parameter><parameter "
                    "name=\"limit\">5</parameter></invoke>\n</function_calls>\n\nHuman: <function_results>\n<result>\n<tool_name>read</tool_name>\n"
                    "<stdout>int x;</stdout>\n</result>\n<error>\n<tool_name>bash</tool_name>\n<stderr>boom</stderr>\n</error>\n</function_results>"));
    free(x);
    json_free(msgs);
    CHECK(str_eq(branchsum_dialect(NULL, "claude-sonnet-4-5"), "anthropic"));
    CHECK(str_eq(branchsum_dialect(NULL, "mock-1"), "xml"));

    /* stored summary: preamble + text, then the file list (read / modified, path tree) */
    json_t *fo = json_parse_str("{\"read\":[\"src/a.c\",\"src/b.c\"],\"written\":[\"README.md\"],\"edited\":[\"src/b.c\"]}");
    json_t *rf = NULL, *mf = NULL;
    char *sum = branchsum_finish("## Goal\nship it", fo, &rf, &mf);
    CHECK(str_eq(sum, "User explored another conversation branch, then returned here.\nExploration summary:## Goal\nship it\n\n"
                      "<files>\nREADME.md (Write)\n# src/\na.c (Read)\nb.c (RW)\n</files>"));
    CHECK(json_len(rf) == 1 && str_eq(json_sv(json_at(rf, 0)), "src/a.c"));
    CHECK(json_len(mf) == 2 && str_eq(json_sv(json_at(mf, 0)), "README.md"));
    free(sum);
    json_free(rf), json_free(mf), json_free(fo);
    session_free(s);
}

/* ---------- tree selector ---------- */

static char *last_select;
static bool last_summarize, cancelled;
static char *last_label_id, *last_label;

static void on_select(void *ud, const char *id, bool summarize) {
    UNUSED(ud);
    free(last_select);
    last_select = xstrdup(id);
    last_summarize = summarize;
}
static void on_cancel(void *ud) {
    UNUSED(ud);
    cancelled = true;
}
static void on_label(void *ud, const char *id, const char *label) {
    UNUSED(ud);
    free(last_label_id), free(last_label);
    last_label_id = xstrdup(id);
    last_label = label ? xstrdup(label) : NULL;
}

static void plain(tui_component_t *c, int width, strvec_t *out) {
    strvec_t raw = {0};
    tui_component_render(c, width, &raw);
    for (size_t i = 0; i < raw.n; i++) {
        char *p = tui_strip_ansi(raw.v[i]);
        size_t n = strlen(p);
        while (n && p[n - 1] == ' ') p[--n] = 0;
        strvec_push_own(out, p);
    }
    strvec_free(&raw);
}

static void key(tui_component_t *c, const char *bytes) {
    tui_key_t keys[64];
    size_t n = tui_keys_decode_all(bytes, strlen(bytes), keys, 64);
    for (size_t i = 0; i < n; i++) {
        tui_component_handle_key(c, &keys[i]);
        tui_key_free(&keys[i]);
    }
}

static void test_tree_selector(void) {
    char ids[16][64];
    session_t *s = seeded(ids);
    ui_tree_cb_t cb = {on_select, on_cancel, on_label, NULL, NULL};
    tui_component_t *c = ui_tree_selector_new(s->entries, ids[14], 40, "default", &cb);
    strvec_t out = {0};
    plain(c, 120, &out);
    /* omp 18.14.2 at 120x40 (tests/tui/specs/tree.json); the fork's side branch first, the line on at its depth
     * (omp 19.4.11 8cca4056af, checked side by side); the key help wraps (omp 19.4.10 6fec252ea1) */
    static const char *const WANT[] = {
        "╭─ Session Tree ───────────────────────────────────────────────────────────────────────────────────────────────────────╮",
        "│                                                                                                                      │",
        "│ ⏎: switch. Alt+↑/Alt+↓: previous/next turn. PgUp/PgDn (←/→): page. Home/End: first/last item. ⇧⏎: summarize &        │",
        "│ switch. ⇧L: label. Alt+B: graph/entries. Ctrl+O: filter. Alt+D/Alt+T/Alt+U/Alt+L/Alt+A: filter. Type to search       │",
        "│ Search:                                                                                                              │",
        "├──────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┤",
        "│                                                                                                                      │",
        "│   • user: Set up the project skeleton                                                                                │",
        "│   • assistant: I'll start by looking at the layout.                                                                  │",
        "│   • [read: README.md]                                                                                                │",
        "│   • assistant: The README describes a demo project. I will add a src directory next.                                 │",
        "│   └─ user: Now add a build script                                                                                    │",
        "│      [bash: echo build > build.sh]                                                                                   │",
        "│      assistant: Added build.sh with a placeholder build step.                                                        │",
        "│   • user: Actually, write a Makefile instead                                                                         │",
        "│   • [makefile-path] assistant: Sure, a Makefile is a better fit for this project.                                    │",
        "│   • user: And add a test target                                                                                      │",
        "│ › • assistant: Added a test target that runs the unit tests.                                                         │",
        "│                                                                                                                      │",
        "╰──────────────────────────────────────────────────────────────────────────────────────────────────────────────────────╯",
    };
    CHECK(out.n == ARRAY_LEN(WANT));
    for (size_t i = 0; i < out.n && i < ARRAY_LEN(WANT); i++) {
        if (!str_eq(out.v[i], WANT[i])) fprintf(stderr, "row %zu:\n got  %s\n want %s\n", i, out.v[i], WANT[i]);
        CHECK(str_eq(out.v[i], WANT[i]));
    }
    strvec_free(&out);
    /* user-only filter: the selection walks up to the user request */
    key(c, "\x1b[111;5u"); /* ctrl+o (kitty) -> no-tools */
    key(c, "\x1b[111;5u"); /* -> user-only */
    plain(c, 120, &out);
    CHECK(strstr(out.v[out.n - 3], "[user]"));
    bool sel_user = false;
    for (size_t i = 0; i < out.n; i++) sel_user |= strstr(out.v[i], "› • user: And add a test target") != NULL;
    CHECK(sel_user);
    strvec_free(&out);
    key(c, "\x1b" "d"); /* alt+d -> default */
    /* search narrows; Esc clears the search before closing */
    key(c, "build");
    plain(c, 120, &out);
    CHECK(strstr(out.v[4], "Search: build"));
    size_t rows = 0;
    for (size_t i = 7; i + 2 < out.n; i++) rows += out.v[i][0] && strstr(out.v[i], "build") != NULL;
    CHECK(rows == 2); /* the bash result has no searchable text (its call args are not indexed) */
    if (rows != 2 || getenv("TREE_DEBUG"))
        for (size_t i = 0; i < out.n; i++) fprintf(stderr, "%s\n", out.v[i]);
    strvec_free(&out);
    key(c, "\x1b");
    CHECK(!cancelled);
    plain(c, 120, &out);
    CHECK(str_eq(out.v[4], "│ Search:                                                                                                              │"));
    strvec_free(&out);
    /* Shift+L edits the selected entry's label */
    key(c, "\x1b[H\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B"); /* home, 9 x down: "user: And add a test target" */
    key(c, "L");
    plain(c, 120, &out);
    CHECK(strstr(out.v[7], "Label (empty to remove):"));
    strvec_free(&out);
    key(c, "tests\r");
    CHECK(str_eq(last_label_id, ids[13]) && str_eq(last_label, "tests"));
    plain(c, 120, &out);
    bool labeled = false;
    for (size_t i = 0; i < out.n; i++) labeled |= strstr(out.v[i], "• [tests] user: And add a test target") != NULL;
    CHECK(labeled);
    strvec_free(&out);
    /* Enter switches, Shift+Enter summarizes & switches */
    key(c, "\r");
    CHECK(str_eq(last_select, ids[13]) && !last_summarize);
    key(c, "\x1b[13;2u");
    CHECK(str_eq(last_select, ids[13]) && last_summarize);
    key(c, "\x1b");
    CHECK(cancelled);
    tui_component_destroy(c);

    /* everything hidden by the filter: the empty state explains why */
    c = ui_tree_selector_new(s->entries, ids[14], 40, "labeled-only", &cb);
    tui_component_destroy(c);
    session_t *e = session_in_memory("/tmp/wp8");
    session_append_model_change(e, "mock/mock-1", NULL);
    c = ui_tree_selector_new(e->entries, e->leaf_id, 40, "default", &cb);
    plain(c, 120, &out);
    CHECK(strstr(out.v[7], "1 entries hidden by the current filter [default]"));
    CHECK(strstr(out.v[8], "Press Alt+A to show all, Alt+D for default"));
    CHECK(strstr(out.v[9], "(0/1)"));
    strvec_free(&out);
    tui_component_destroy(c);
    session_free(e);
    session_free(s);
    free(last_select), free(last_label_id), free(last_label);
    last_select = last_label_id = last_label = NULL;
}

/* old-session dates in /resume follow LC_ALL / LC_TIME / LANG (omp 1624f68779) */
static void test_picker_dates(void) {
    struct tm tm = {0};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = 2;
    tm.tm_mday = 5;
    const struct {
        const char *loc, *want;
    } cases[] = {{"", "3/5/2026"},          {"en-US", "3/5/2026"}, {"en-GB", "05/03/2026"}, {"de-DE", "5.3.2026"},
                 {"fr-FR", "05/03/2026"},   {"ja-JP", "2026/3/5"}, {"sv-SE", "2026-03-05"}, {"ko-KR", "2026. 3. 5."},
                 {"xx-YY", "3/5/2026"}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *got = ui_locale_date(&tm, cases[i].loc);
        if (strcmp(got, cases[i].want)) fprintf(stderr, "date %s: %s\n", cases[i].loc, got);
        CHECK(!strcmp(got, cases[i].want));
        free(got);
    }
}

/* the resume picker's first pass: titled sessions from the file heads only */
static void test_picker_first_pass(void) {
    char *dir = xasprintf("%s/omc-picker-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    fs_mkdir_p(dir, 0777);
    char *a = path_join(dir, "a.jsonl"), *b = path_join(dir, "b.jsonl"), *c = path_join(dir, "c.jsonl");
    const char *titled = "{\"type\":\"title\",\"title\":\"Named\"}\n{\"type\":\"session\",\"id\":\"s1\",\"cwd\":\"/w\"}\n"
                         "{\"type\":\"message\",\"message\":{\"role\":\"user\",\"content\":\"hi\"}}\n";
    const char *untitled = "{\"type\":\"session\",\"id\":\"s2\",\"cwd\":\"/w\"}\n";
    fs_write(a, titled, strlen(titled));
    fs_write(b, untitled, strlen(untitled));
    fs_write(c, "not a session\n", 14);
    session_list_t l;
    CHECK(session_list_titled(dir, &l) == 0 && l.n == 1);
    if (l.n == 1) {
        CHECK(str_eq(l.v[0].title, "Named") && str_eq(l.v[0].id, "s1") && !l.v[0].first_message && l.v[0].message_count == 0);
        session_list_remove(&l, 0);
        CHECK(l.n == 0);
    }
    session_list_free(&l);
    CHECK(session_dir_has_sessions(dir));
    session_list(dir, &l);
    CHECK(l.n == 2);
    session_list_free(&l);
    /* a skill-started session previews by its invocation, never the expanded SKILL.md (omp a5875b69f4, 4b0544947a) */
    char *k = path_join(dir, "k.jsonl");
    const char *skilled = "{\"type\":\"session\",\"id\":\"s3\",\"cwd\":\"/w\"}\n"
                          "{\"type\":\"custom_message\",\"customType\":\"skill-prompt\",\"attribution\":\"user\","
                          "\"content\":\"# SKILL BODY\",\"details\":{\"name\":\"review\",\"args\":\" the diff \"}}\n"
                          "{\"type\":\"message\",\"message\":{\"role\":\"user\",\"content\":\"later\"}}\n";
    fs_write(k, skilled, strlen(skilled));
    session_list(dir, &l);
    bool seen = false;
    for (size_t i = 0; i < l.n; i++)
        if (str_eq(l.v[i].id, "s3")) seen = str_eq(l.v[i].first_message, "/skill:review the diff");
    CHECK(seen);
    session_list_free(&l);
    unlink(k);
    free(k);
    unlink(a);
    unlink(b);
    CHECK(!session_dir_has_sessions(dir));
    unlink(c);
    rmdir(dir);
    free(a), free(b), free(c), free(dir);
}

/* The UI thread reads the main session (a transcript rebuild after a compaction, the status line's title, /btw)
 * while the prompt worker appends to it: by_id rehashes, leaf_id is replaced and freed, entries grow. Those reads
 * go through the locked accessors; without the lock this races (TSan) and under ASan the reader walks a freed
 * hash table (the strcmp crash). */
typedef struct {
    session_t *s;
    volatile int done;
} race_t;

static void *race_writer(void *p) {
    race_t *r = p;
    for (int i = 0; i < 4000; i++) {
        json_t *m = user("x");
        session_append_message(r->s, m);
        json_free(m);
        if (i % 500 == 0) {
            char t[32];
            snprintf(t, sizeof t, "title %d", i);
            session_set_title(r->s, t, "auto");
        }
    }
    __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_session_concurrent_reads(void) {
    race_t r = {session_in_memory("/tmp"), 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, race_writer, &r) == 0);
    size_t last = 0;
    bool monotonic = true;
    int reads = 0;
    while (!__atomic_load_n(&r.done, __ATOMIC_ACQUIRE) || reads < 3) {
        json_t *path = session_current_path(r.s);
        char *leaf = session_leaf_dup(r.s), *title = session_title_dup(r.s);
        size_t n = json_len(path);
        if (n < last) monotonic = false;
        last = n;
        if (n && leaf && !str_eq(json_get_str(json_at(path, n - 1), "id"), leaf) && json_len(path) == n) {
            /* the leaf may move between the two calls; it must at least name an entry of the session */
            if (!session_get(r.s, leaf)) monotonic = false;
        }
        free(leaf), free(title);
        json_free(path);
        reads++;
    }
    pthread_join(th, NULL);
    CHECK(monotonic);
    json_t *path = session_current_path(r.s);
    CHECK(json_len(path) == 4000);
    json_free(path);
    char *title = session_title_dup(r.s);
    CHECK(str_eq(title, "title 3500"));
    free(title);
    session_free(r.s);
}

/* a failed append (disk full, read-only file) is reported once and the next entry rewrites the whole file, so the file
 * never ends up with a hole in its parent chain (omp #rewriteRequired / onPersistenceError) */
static void test_session_write_failure(void) {
    if (geteuid() == 0) return; /* root writes through file modes */
#ifdef _WIN32
    return; /* a directory has no write permission bit to take away (chmod 0555) */
#endif
    char tmpl[] = "/tmp/omc-tree-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    session_t *s = session_create("/tmp", dir);
    json_t *u = json_parse_str("{\"role\":\"user\",\"content\":\"one\",\"timestamp\":1}");
    json_t *a = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"two\"}],\"timestamp\":2}");
    session_append_message(s, u);
    session_append_message(s, a); /* materializes the file */
    CHECK(s->on_disk && session_take_persist_error(s) == NULL);
    CHECK(chmod(s->file, 0444) == 0 && chmod(dir, 0555) == 0); /* no append, no rewrite (temp file + rename) */
    session_append_message(s, u); /* EACCES */
    char *e = session_take_persist_error(s);
    CHECK(e && strstr(e, "EACCES: permission denied, open '") == e);
    free(e);
    session_append_message(s, a); /* still failing: logged, not reported again */
    CHECK(session_take_persist_error(s) == NULL);
    char *still = session_persist_retry(s);
    CHECK(still && strstr(still, "EACCES"));
    free(still);
    CHECK(chmod(dir, 0755) == 0);
    session_append_message(s, u); /* the store accepts writes again: the full rewrite restores all five entries */
    CHECK(session_take_persist_error(s) == NULL && !s->rewrite_required);
    CHECK(session_persist_retry(s) == NULL);
    char *err = NULL;
    session_t *r = session_open(s->file, &err);
    CHECK(r && json_len(r->entries) == json_len(s->entries) && json_len(r->entries) == 5);
    json_t *path = r ? session_current_path(r) : NULL;
    CHECK(json_len(path) == 5); /* the parent chain is whole */
    json_free(path);
    session_free(r);
    free(err);
    unlink(s->file);
    rmdir(dir);
    session_free(s);
    json_free(u);
    json_free(a);
}

/* omp 7cd5be0411 / b71cb7f414: a journal deleted while open is republished whole on the next append; a session whose
 * directory was removed stays removed */
static void test_session_file_deleted(void) {
    char tmpl[] = "/tmp/omc-tree-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    char *sub = path_join(dir, "sessions");
    session_t *s = session_create("/tmp", sub);
    json_t *u = json_parse_str("{\"role\":\"user\",\"content\":\"one\",\"timestamp\":1}");
    json_t *a = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"two\"}],\"timestamp\":2}");
    session_append_message(s, u);
    session_append_message(s, a); /* materializes the file */
    CHECK(s->on_disk && unlink(s->file) == 0);
    session_append_message(s, u); /* the entry that finds it missing republishes all three */
    char *err = NULL;
    session_t *r = session_open(s->file, &err);
    /* a turn imported without a model loads with one (omp 31c6ee2019) */
    CHECK(r && str_eq(json_get_str(json_get(json_at(r->entries, 1), "message"), "model"), "unknown"));
    CHECK(r && json_len(r->entries) == 3);
    session_free(r);
    free(err);
    err = NULL;
    CHECK(unlink(s->file) == 0 && rmdir(sub) == 0);
    session_append_message(s, a); /* removed with its directory: nothing comes back */
    CHECK(!fs_exists(s->file) && !fs_exists(sub));
    session_free(s);
    free(sub);
    rmdir(dir);
    json_free(u);
    json_free(a);
}

/* SessionManager.fork's forkBaseline (omp 7ec130f963, test/session/session-manager-fork.test.ts): the spend the copy
 * holds, own calls apart from completed task results; nothing for a free session */
static void test_fork_baseline(void) {
    char tmpl[] = "/tmp/omc-forkb-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    session_t *s = session_create("/tmp", dir);
    json_t *u = json_parse_str("{\"role\":\"user\",\"content\":\"one\",\"timestamp\":1}");
    json_t *a = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"two\"}],"
                               "\"usage\":{\"cost\":{\"total\":0.5}},\"timestamp\":2}");
    json_t *t = json_parse_str("{\"role\":\"toolResult\",\"toolName\":\"task\",\"toolCallId\":\"c1\",\"content\":[],"
                               "\"details\":{\"usage\":{\"cost\":{\"total\":0.25}}},\"timestamp\":3}");
    session_t *free_fork = session_fork(s, NULL, dir, "fork");
    session_set_fork_baseline(free_fork, 0);
    CHECK(!json_get(free_fork->header, "forkBaseline"));
    session_free(free_fork);
    session_append_message(s, u);
    session_append_message(s, a);
    session_append_message(s, t);
    session_t *f = session_fork(s, NULL, dir, "fork");
    session_set_fork_baseline(f, 0.1);
    const json_t *b = json_get_obj(f->header, "forkBaseline");
    CHECK(b && json_get_num(b, "own", -1) == 0.5 && json_get_num(b, "subagents", -1) == 0.25);
    char *err = NULL;
    session_t *r = session_open(f->file, &err);
    CHECK(r && json_get_obj(r->header, "forkBaseline"));
    session_free(r);
    free(err);
    session_set_fork_baseline(f, 0.75); /* the live tree counted more than the task results */
    CHECK(json_get_num(json_get_obj(f->header, "forkBaseline"), "subagents", -1) == 0.75);
    if (f->file) unlink(f->file);
    if (s->file) unlink(s->file);
    session_free(f);
    session_free(s);
    char *cmd = xasprintf("rm -rf '%s'", dir);
    if (system(cmd) != 0) {}
    free(cmd);
    json_free(u);
    json_free(a);
    json_free(t);
}

/* SessionManager.getTreePosition (omp c9f03a4657, test/session-manager/tree-position.test.ts) */
static void test_tree_position(void) {
    session_tree_pos_t tp;
    char t[3][2][64];
    session_t *s = session_in_memory("/tmp/treepos");
    for (int i = 0; i < 3; i++) {
        char p[32], r[32];
        snprintf(p, sizeof p, "prompt %d", i + 1);
        snprintf(r, sizeof r, "reply %d", i + 1);
        snprintf(t[i][0], 64, "%s", add(s, user(p)));
        snprintf(t[i][1], 64, "%s", add(s, assistant(r)));
    }
    session_append_thinking_change(s, "high");
    CHECK(!session_tree_position(s, &tp)); /* the tip of a single line */
    /* a rewind to the reply before the second prompt leaves two turns past the leaf */
    session_branch(s, t[0][1]);
    CHECK(session_tree_position(s, &tp) && tp.branch_count == 0 && tp.ahead == 2);
    /* the prompt asked again forks: second of two, nothing ahead */
    add(s, user("prompt 2, asked again"));
    CHECK(session_tree_position(s, &tp) && tp.branch_index == 2 && tp.branch_count == 2 && tp.ahead == 0);
    session_append_thinking_change(s, "low");
    CHECK(session_tree_position(s, &tp) && tp.branch_index == 2 && tp.branch_count == 2 && tp.ahead == 0);
    /* the older branch's tip: first of two; rewound on it, the fork stays named beside the turns ahead */
    session_branch(s, t[2][1]);
    CHECK(session_tree_position(s, &tp) && tp.branch_index == 1 && tp.branch_count == 2 && tp.ahead == 0);
    session_branch(s, t[1][1]);
    CHECK(session_tree_position(s, &tp) && tp.branch_index == 1 && tp.branch_count == 2 && tp.ahead == 1);
    session_free(s);

    /* a branch without a user turn (a dropped failed reply) is no fork */
    s = session_in_memory("/tmp/treepos");
    char prompt[64];
    snprintf(prompt, sizeof prompt, "%s", add(s, user("prompt")));
    add(s, assistant("failed reply"));
    session_branch(s, prompt);
    CHECK(!session_tree_position(s, &tp));
    add(s, assistant("retried reply"));
    CHECK(!session_tree_position(s, &tp));
    session_free(s);

    /* forks order by timestamp, not by journal order */
    s = session_in_memory("/tmp/treepos");
    char root[64], late[64], early[64];
    snprintf(root, sizeof root, "%s", add(s, user("root")));
    snprintf(late, sizeof late, "%s", add(s, user("asked later")));
    session_branch(s, root);
    snprintf(early, sizeof early, "%s", add(s, user("asked first")));
    json_set_str(session_get(s, late), "timestamp", "2026-11-24T10:00:02.000Z");
    json_set_str(session_get(s, early), "timestamp", "2026-11-24T10:00:01.000Z");
    CHECK(session_tree_position(s, &tp) && tp.branch_index == 1 && tp.branch_count == 2 && tp.ahead == 0);
    session_branch(s, root); /* the newest continuation below the root is the later prompt: one turn ahead */
    CHECK(session_tree_position(s, &tp) && tp.branch_count == 0 && tp.ahead == 1);
    session_free(s);
}

/* getRestorableSessionModels (omp session-context.ts): the last model_change role's model before the default's */
static void test_restorable_models(void) {
    session_context_t sc;
    session_t *s = session_in_memory("/tmp/restore");
    session_append_model_change(s, "mock/a", NULL);
    add(s, user("hi"));
    session_build_context(s, &sc);
    CHECK(sc.restore_models.n == 1 && !strcmp(sc.restore_models.v[0], "mock/a"));
    session_context_free(&sc);
    session_append_model_change(s, "mock/b", "temporary"); /* a /switch pick or the plan model */
    session_build_context(s, &sc);
    CHECK(sc.restore_models.n == 2 && !strcmp(sc.restore_models.v[0], "mock/b") && !strcmp(sc.restore_models.v[1], "mock/a"));
    session_context_free(&sc);
    session_append_model_change(s, "mock/a", "smol"); /* a cycled role on the default model: tried once */
    session_build_context(s, &sc);
    CHECK(sc.restore_models.n == 1 && !strcmp(sc.restore_models.v[0], "mock/a"));
    session_context_free(&sc);
    session_append_model_change(s, "mock/c", "fallback"); /* a retry-fallback hop restores the default */
    session_build_context(s, &sc);
    CHECK(sc.restore_models.n == 1 && !strcmp(sc.restore_models.v[0], "mock/a"));
    session_context_free(&sc);
    session_free(s);

    /* a legacy session without a default model_change: the newest assistant message's model */
    s = session_in_memory("/tmp/restore");
    add(s, user("hi"));
    json_t *m = assistant("hello");
    json_set_str(m, "provider", "mock");
    json_set_str(m, "model", "legacy");
    add(s, m);
    session_build_context(s, &sc);
    CHECK(sc.restore_models.n == 1 && !strcmp(sc.restore_models.v[0], "mock/legacy"));
    session_context_free(&sc);
    session_free(s);
}

/* model_usage on its owner's branch (appendModelUsage), activeLeafId replay, the reminder before the prompt, active
 * usage totals, and the system-prompt digest hash (Bun.hash.wyhash, values from omp 19.2.1 / Zig std.hash.Wyhash) */
static void test_usage_entries(void) {
    char tmpl[] = "/tmp/omc-usage-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    session_t *s = session_create("/tmp", dir);
    const char *u1 = session_append_message(s, json_parse_str("{\"role\":\"user\",\"content\":\"one\",\"timestamp\":1}"));
    char *uid = xstrdup(u1);
    /* the date/cwd placement journaled while the prompt is still in memory reads as written before it */
    json_t *c = json_obj();
    json_set_str(c, "type", "custom");
    json_set_str(c, "customType", "date-cwd-reminder");
    json_set(c, "data", json_obj());
    const char *cid = session_append_before_leaf(s, c);
    CHECK(str_eq(s->leaf_id, uid));
    const json_t *ue = session_get(s, uid);
    CHECK(str_eq(json_get_str(ue, "parentId"), cid));
    CHECK(str_eq(json_get_str(json_at(s->entries, json_len(s->entries) - 1), "id"), uid));
    /* a fork owned by the prompt, settling after the reply moved the leaf: a branch that keeps the leaf */
    const char *a1 = session_append_message(s, json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"two\"}],"
                                                              "\"usage\":{\"input\":100,\"output\":20,\"cacheRead\":0,\"cacheWrite\":0,"
                                                              "\"totalTokens\":120},\"timestamp\":2}"));
    char *aid = xstrdup(a1);
    json_t *mu = json_parse_str("{\"type\":\"model_usage\",\"purpose\":\"title-fork\",\"usage\":{\"input\":100,\"output\":20,"
                                "\"cacheRead\":0,\"cacheWrite\":0,\"totalTokens\":120}}");
    const char *fid = session_append_usage(s, mu, session_id(s), true, uid);
    const json_t *fe = session_get(s, fid);
    CHECK(str_eq(json_get_str(fe, "parentId"), uid) && str_eq(json_get_str(fe, "activeLeafId"), aid));
    CHECK(str_eq(s->leaf_id, aid));
    /* off the branch: not counted; one on the leaf is, and becomes the leaf */
    json_t *active = session_active_usages(s);
    CHECK(json_len(active) == 0);
    json_free(active);
    mu = json_parse_str("{\"type\":\"model_usage\",\"purpose\":\"composer-prediction\",\"usage\":{\"input\":7,\"output\":1,"
                        "\"cacheRead\":0,\"cacheWrite\":0,\"totalTokens\":8}}");
    const char *pid = session_append_usage(s, mu, session_id(s), true, aid);
    CHECK(str_eq(s->leaf_id, pid) && !json_get(session_get(s, pid), "activeLeafId"));
    active = session_active_usages(s);
    CHECK(json_len(active) == 1 && json_get_int(json_at(active, 0), "input", 0) == 7);
    json_free(active);
    /* a stale owner journals nothing */
    CHECK(session_append_usage(s, json_parse_str("{\"type\":\"model_usage\"}"), "other-session", true, aid) == NULL);
    CHECK(session_append_usage(s, json_parse_str("{\"type\":\"model_usage\"}"), session_id(s), true, "nope") == NULL);
    /* resume replays the active leaf an off-branch tail recorded */
    char *pidc = xstrdup(pid);
    mu = json_parse_str("{\"type\":\"model_usage\",\"purpose\":\"late\",\"usage\":{\"input\":1,\"output\":0,\"cacheRead\":0,"
                        "\"cacheWrite\":0,\"totalTokens\":1}}");
    session_append_usage(s, mu, session_id(s), true, uid);
    char *err = NULL;
    session_t *r = session_open(s->file, &err);
    CHECK(r && str_eq(r->leaf_id, pidc));
    session_free(r);
    free(err);
    session_free(s);
    free(uid);
    free(aid);
    free(pidc);
    /* wyhash: Zig std.hash.Wyhash's test vectors (Bun.hash.wyhash; the digest matched omp 19.2.1's recorded one) */
    static const struct {
        uint64_t seed, expected;
        const char *in;
    } V[] = {{0, 0x409638ee2bde459ULL, ""},
             {1, 0xa8412d091b5fe0a9ULL, "a"},
             {2, 0x32dd92e4b2915153ULL, "abc"},
             {3, 0x8619124089a3a16bULL, "message digest"},
             {4, 0x7a43afb61d7f5f40ULL, "abcdefghijklmnopqrstuvwxyz"},
             {5, 0xff42329b90e50d58ULL, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"},
             {6, 0xc39cab13b115aad3ULL, "12345678901234567890123456789012345678901234567890123456789012345678901234567890"}};
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) CHECK(hash_wyhash(V[i].seed, V[i].in, strlen(V[i].in)) == V[i].expected);
}

/* recentTranscriptEntries (omp fcbaeb90e2): the 600-entry tail starts at the first entry that opens a turn */
static void test_recent_entries(void) {
    json_t *all = json_arr();
    for (int i = 0; i < 700; i++) {
        json_t *e = json_obj(), *m = json_obj();
        json_set_str(e, "type", "message");
        json_set_str(m, "role", i == 0 ? "user" : i < 101 ? "toolResult" : i % 2 ? "assistant" : "toolResult");
        json_set(e, "message", m);
        json_push(all, e);
    }
    json_t *tail = ui_tx_recent_entries(all);
    CHECK(json_len(tail) == 599); /* entry 100 is a tool result, 101 an assistant reply */
    json_free(tail);
    /* a window of tool results only reaches back to the call they belong to */
    for (int i = 1; i < 700; i++) json_set_str(json_get(json_at(all, i), "message"), "role", i == 50 ? "assistant" : "toolResult");
    tail = ui_tx_recent_entries(all);
    CHECK(json_len(tail) == 650);
    json_free(tail);
    json_free(all);
}

/* stripWindowsExtendedLengthPrefix (omp f8c3d4a151): a `\\?\`-prefixed cwd shares the plain spelling's bucket */
static void test_extended_length_cwd(void) {
    char *plain = session_dir_for_cwd("/");
    char *pref = session_dir_for_cwd("//?//");
    CHECK(plain && pref && !strcmp(plain, pref) && !strchr(pref, '?'));
    free(plain);
    free(pref);
}

/* the Branches tab (omp b818e438b8, ba90fc9fbe): the split snapped to its turn above the branch ends, each end named
 * by why it split, Enter on a row switching to its entry; Alt+B swaps to the entry list and back */
static void test_tree_branches(void) {
    char ids[16][64];
    session_t *s = seeded(ids);
    ui_tree_cb_t cb = {on_select, on_cancel, on_label, NULL, NULL};
    tui_component_t *c = ui_tree_selector_new(s->entries, ids[14], 40, "branches", &cb);
    strvec_t out = {0};
    plain(c, 120, &out);
    sb_t all = SB_INIT;
    for (size_t i = 0; i < out.n; i++) sb_appendf(&all, "%s\n", out.v[i]);
    const char *txt = sb_cstr(&all);
    CHECK(strstr(txt, "│   \xe2\x97\x8b\xe2\x94\x80\xe2\x95\xae after \xe2\x80\x9cSet up the project skeleton\xe2\x80\x9d   "));
    /* the side branch above, its lane closing before the line goes on at the split's lane (omp 8cca4056af, checked
     * side by side against omp 19.4.11) */
    CHECK(strstr(txt, "│   \xe2\x94\x82 \xe2\x80\xa2 Now add a build script \xc2\xb7 \xe2\x86\x92 Added build.sh with a placeholder build step.   "));
    CHECK(strstr(txt, "│ \xe2\x80\xba \xe2\x80\xa2 Actually, write a Makefile instead \xc2\xb7 And add a test target "
                      "\xe2\x86\x92 Added a test target that runs the unit tests.   "));
    CHECK(strstr(txt, "│ [branches]"));
    key(c, "\x1b[A");  /* up: the other branch's end */
    key(c, "\r");
    CHECK(last_select && str_eq(last_select, ids[9]) && !last_summarize);
    key(c, "\x1b[A"); /* up again: the split */
    key(c, "\r");
    CHECK(last_select && str_eq(last_select, ids[5]));
    key(c, "\x1b" "b"); /* Alt+B: the entry list, the split's entry keeping the selection */
    strvec_free(&out);
    plain(c, 120, &out);
    bool on_split = false;
    for (size_t i = 0; i < out.n; i++) on_split |= strstr(out.v[i], "\xe2\x80\xba ") && strstr(out.v[i], "The README describes");
    CHECK(on_split);
    sb_free(&all);
    strvec_free(&out);
    tui_component_destroy(c);
    session_free(s);
    free(last_select);
    last_select = NULL;
}

/* the display column of `p` in `line`: its code points before it */
static ssize_t cps_before(const char *line, const char *p) {
    ssize_t n = 0;
    for (const char *q = line; q < p; q++) n += ((unsigned char)*q & 0xc0) != 0x80;
    return n;
}

/* a fork whose other branch holds only a bookkeeping entry the default filter hides reads as a linear chain: no
 * connector, no extra indent (omp 2e1752cb6c); the all filter shows the fork again */
static void test_tree_hidden_fork(void) {
    session_t *s = session_in_memory("/tmp/wp8");
    add(s, user("original"));
    char a1[64];
    snprintf(a1, sizeof a1, "%s", add(s, assistant("resp")));
    session_append_model_change(s, "mock/mock-1", NULL);
    session_branch(s, a1);
    add(s, user("hi again"));
    add(s, assistant("still here"));
    add(s, user("more"));
    ui_tree_cb_t cb = {on_select, on_cancel, on_label, NULL, NULL};
    tui_component_t *c = ui_tree_selector_new(s->entries, s->leaf_id, 40, "default", &cb);
    strvec_t out = {0};
    plain(c, 120, &out);
    ssize_t col = -1;
    size_t seen = 0;
    for (size_t i = 0; i < out.n; i++) {
        const char *p = strstr(out.v[i], "user: original");
        if (p) col = cps_before(out.v[i], p);
    }
    static const char *const NEEDLES[] = {"user: hi again", "assistant: still here", "user: more"};
    for (size_t i = 0; i < out.n; i++)
        for (size_t k = 0; k < ARRAY_LEN(NEEDLES); k++) {
            const char *p = strstr(out.v[i], NEEDLES[k]);
            if (!p) continue;
            seen++;
            CHECK(cps_before(out.v[i], p) == col);
            CHECK(!strstr(out.v[i], "\xe2\x94\x9c") && !strstr(out.v[i], "\xe2\x94\x94"));
        }
    CHECK(col >= 0 && seen == 3);
    key(c, "\x1b" "a"); /* Alt+A: all entries, the model change's branch shows */
    strvec_free(&out);
    plain(c, 120, &out);
    bool fork = false;
    /* the model change's branch closes (`└─`) before the line goes on at the fork's depth */
    for (size_t i = 0; i < out.n; i++) fork |= strstr(out.v[i], "\xe2\x94\x94\xe2\x94\x80") != NULL;
    for (size_t i = 0; i < out.n; i++)
        if (strstr(out.v[i], "user: hi again")) CHECK(!strstr(out.v[i], "\xe2\x94\x9c") && !strstr(out.v[i], "\xe2\x94\x94"));
    CHECK(fork);
    strvec_free(&out);
    tui_component_destroy(c);
    session_free(s);
}

/* layoutForkTree (omp 8cca4056af): a fork's later branches come first and close their lanes before the first goes on
 * at the fork's lane and depth; wide graphs show the lanes around the focus behind `…` columns */
static size_t fan_kids(void *ud, size_t node, const size_t **kids) {
    static const size_t ROOT[] = {1, 2, 3}, MAIN[] = {4};
    UNUSED(ud);
    *kids = node == 0 ? ROOT : MAIN;
    return node == 0 ? 3 : node == 1 ? 1 : 0;
}

static void test_fork_layout(void) {
    ct_shape_t shapes[5];
    ct_order_t order = {0};
    ct_layout(5, 0, fan_kids, NULL, &order, shapes);
    CHECK(order.n == 5 && order.v[0] == 0 && order.v[1] == 2 && order.v[2] == 3 && order.v[3] == 1 && order.v[4] == 4);
    CHECK(shapes[1].depth == 0 && shapes[4].depth == 0 && shapes[2].depth == 1 && shapes[3].depth == 1);
    CHECK(shapes[4].ncells == 1 && shapes[4].cells[0] == CT_NODE); /* the line went on in lane 0, the side lanes closed */
    for (int i = 0; i < 5; i++) ct_shape_free(&shapes[i]);
    vec_free(&order);

    ct_window_t w = ct_lane_window(10, 9, 4);
    CHECK(w.start == 6 && w.end == 10);
    w = ct_lane_window(10, 0, 4);
    CHECK(w.start == 0 && w.end == 4);
    w = ct_lane_window(10, 5, 4);
    CHECK(w.start == 4 && w.end == 8);
    w = ct_term_lane_window(3, 0, 6);
    CHECK(w.start == 0 && w.end == 3);
    w = ct_term_lane_window(5, 2, 8); /* (8 - 4) / 2 = 2 lanes beside the `…` columns */
    CHECK(w.start == 2 && w.end == 4);
    const ct_cell_t cells[] = {CT_RAIL, CT_BLANK, CT_NODE, CT_BLANK, CT_RAIL};
    char *row = ct_graph_row(cells, 5, false, false, &w), *p = tui_strip_ansi(row);
    CHECK(str_eq(p, "\xe2\x80\xa6 \xe2\x80\xa2   \xe2\x80\xa6 ")); /* lanes 0-1 behind `…`, 2-3 drawn, 4 behind `…` */
    free(row), free(p);
    const ct_cell_t idle[] = {CT_BLANK, CT_BLANK, CT_NODE};
    w = (ct_window_t){2, 3, 3};
    row = ct_graph_row(idle, 3, false, false, &w), p = tui_strip_ansi(row);
    CHECK(str_eq(p, "  \xe2\x80\xa2 ")); /* nothing drawn off the left: no `…` */
    free(row), free(p);
}

int main(void) {
    test_fork_layout();
    test_extended_length_cwd();
    test_cut_leaf();
    test_recent_entries();
    test_restorable_models();
    test_fork_baseline();
    test_tree_position();
    test_session_write_failure();
    test_session_file_deleted();
    test_session_concurrent_reads();
    test_usage_entries();
    test_picker_first_pass();
    test_picker_dates();
    char *err = NULL;
    tui_theme_t *th = tui_theme_load("titanium", TUI_COLOR_TRUECOLOR, &err);
    if (th) tui_theme_set(th);
    free(err);
    test_rewind_preludes();
    test_branch_summary();
    test_tree_selector();
    test_tree_branches();
    test_tree_hidden_fork();
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
