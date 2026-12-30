/* test_extracmds.c - WP-28 commands: /changelog views over the embedded CHANGELOG (utils/changelog.ts
 * parseChangelogView / selectChangelogEntries / renderChangelogEntries, handleChangelogCommand titles) and the
 * registry entries of /changelog, /setup, /force, /skillful; WP-28b: /pause (the agent pause gate and
 * pause-screen.ts renderPauseScreen layouts), /debug (system info, terminal state, the tar.gz report bundle,
 * env sanitizing, the artifact cache), the startup release notes (resolveStartupChangelogForDisplay,
 * formatStartupChangelogSummary), /record + `omc play` (row normalization, redaction, the paint encoder,
 * recording parse), TTSR rule frontmatter as /omfg writes it (condition and scope lists, question rules). */
#include "coding/changelog.h"
#include "coding/debugtools.h"
#include "coding/record.h"
#include "coding/discovery.h"
#include "coding/ttsr.h"
#include "core/fs.h"
#include "coding/slashcmd.h"
#include "coding/schedule.h"
#include "tui/ansi.h"
#include "ui/ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>
#include <unistd.h> /* mkdtemp: <unistd.h> on macOS, <stdlib.h> on glibc */

char *ui_debug_terminal_state(int cols, int rows, bool sync_output); /* modes/debugctl.c */

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static bool view(const char *args, changelog_kind_t kind, int count) {
    changelog_view_t v;
    char *err = NULL;
    bool ok = changelog_parse_view(args, &v, &err) && v.kind == kind && (kind == CHANGELOG_FULL || v.count == count);
    free(err);
    return ok;
}

static bool view_err(const char *args, const char *want) {
    changelog_view_t v;
    char *err = NULL;
    bool ok = !changelog_parse_view(args, &v, &err) && str_eq(err, want);
    free(err);
    return ok;
}

static void test_views(void) {
    CHECK(view("", CHANGELOG_RECENT, 3));
    CHECK(view("  FULL ", CHANGELOG_FULL, 0));
    CHECK(view("last", CHANGELOG_LAST, 1));
    CHECK(view("Last  4", CHANGELOG_LAST, 4));
    CHECK(view_err("foo", "Usage: /changelog [full|last [N]]"));
    CHECK(view_err("last x", "Usage: /changelog [full|last [N]]"));
    CHECK(view_err("lastly", "Usage: /changelog [full|last [N]]"));
    CHECK(view_err("last 0", "Usage: /changelog [full|last [N]] (N must be a positive integer)"));
}

static void test_entries(void) {
    size_t n = changelog_entry_count();
    CHECK(n >= 15); /* upstream archives older entries (24 releases at v18.18.7, 18 at v19.4.8, 15 at v19.4.10, 16 at v19.4.11 and v19.7.0, 23 at v19.8.6, 27 at v19.9.0) */
    changelog_view_t v = {CHANGELOG_LAST, 1};
    size_t shown = 0;
    char *md = changelog_markdown(&v, &shown);
    CHECK(md && shown == 1 && !strncmp(md, "## [19.9.0]", 10)); /* [Unreleased] has no version: skipped */
    CHECK(md && !strstr(md, "## [19.8.16]"));
    free(md);
    v = (changelog_view_t){CHANGELOG_LAST, 2};
    md = changelog_markdown(&v, &shown);
    CHECK(shown == 2 && md && !strncmp(md, "## [19.9.0]", 10)); /* newest first (omp 38523878d4) */
    CHECK(md && strstr(md, "\n\n## [19.8.16]") != NULL);
    free(md);
    v = (changelog_view_t){CHANGELOG_FULL, 0};
    md = changelog_markdown(&v, &shown);
    CHECK(shown == n && md);
    free(md);
    char buf[32];
    CHECK(str_eq(changelog_title(&(changelog_view_t){CHANGELOG_RECENT, 3}, 3, buf, sizeof buf), "Recent Changes"));
    CHECK(str_eq(changelog_title(&(changelog_view_t){CHANGELOG_FULL, 0}, n, buf, sizeof buf), "Full Changelog"));
    CHECK(str_eq(changelog_title(&(changelog_view_t){CHANGELOG_LAST, 1}, 1, buf, sizeof buf), "Last Release"));
    CHECK(str_eq(changelog_title(&(changelog_view_t){CHANGELOG_LAST, 5}, 5, buf, sizeof buf), "Last 5 Releases"));
}

static void test_registry(void) {
    const slash_cmd_t *c = slash_lookup("changelog");
    CHECK(c && c->handle && c->tui && c->allow_args && c->nsubs == 2);
    CHECK(c && str_eq(c->acp_input_hint, "[full|last [N]]"));
    c = slash_lookup("setup");
    CHECK(c && c->tui && !c->handle && slash_lookup("providers") == c); /* TUI only (provider wizard) */
    c = slash_lookup("force");
    CHECK(c && c->handle && c->allow_args && str_eq(c->inline_hint, "<tool-name> [prompt]"));
    c = slash_lookup("skillful");
    CHECK(c && c->handle && c->nsubs == 3 && str_eq(c->acp_input_hint, "[on|off|status]"));
    slash_parsed_t p;
    CHECK(slash_match("/force:read look", &p) == slash_lookup("force"));
    CHECK(str_eq(p.args, "read look"));
    slash_parsed_free(&p);
}

/* row `i` of a rendered pause screen without ANSI, trailing blanks trimmed (owned) */
static char *prow(const strvec_t *v, size_t i) {
    char *t = tui_strip_ansi(v->v[i]);
    char *r = str_trim(t);
    free(t);
    return r;
}

static bool prow_is(const strvec_t *v, size_t i, const char *want) {
    char *r = prow(v, i);
    bool ok = str_eq(r, want);
    if (!ok) fprintf(stderr, "  row %zu: [%s] want [%s]\n", i, r, want);
    free(r);
    return ok;
}

static void test_pause(void) {
    const slash_cmd_t *c = slash_lookup("pause");
    CHECK(c && c->tui && !c->handle && !c->allow_args && str_eq(c->icon, "pause"));
    CHECK(c && str_eq(c->description, "Freeze all agents (main, subagents, advisor) until resumed"));
    /* the gate: engage once, the second engage is a no-op; resume reports the hold */
    CHECK(!agent_pause_gate_paused() && agent_pause_gate_paused_at() == 0);
    CHECK(agent_pause_gate_pause());
    CHECK(!agent_pause_gate_pause());
    CHECK(agent_pause_gate_paused() && agent_pause_gate_paused_at() > 0);
    CHECK(agent_pause_gate_resume() >= 0);
    CHECK(agent_pause_gate_resume() == -1);
    CHECK(agent_unsettled_loops() == 0);
    /* full scene, 100x30, no outstanding work: 16 content rows centered (7 above) */
    strvec_t v = {0};
    ui_pause_render(100, 30, 7000, NULL, 0, 0, &v);
    CHECK(v.n == 30);
    CHECK(prow_is(&v, 6, "") && prow_is(&v, 7, "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88    \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88"));
    CHECK(prow_is(&v, 15, "P A U S E D"));
    CHECK(prow_is(&v, 19, "Paused \xe2\x80\x94 ready to suspend"));
    CHECK(prow_is(&v, 20, "paused for 0:07"));
    strvec_free(&v);
    /* outstanding work + a session name; clock past an hour */
    ui_pause_render(100, 30, 3723000, "my\n  session", 2, 1, &v);
    CHECK(prow_is(&v, 5, "my session") && prow_is(&v, 15, "P A U S E D"));
    CHECK(prow_is(&v, 19, "Pausing \xe2\x80\x94 waiting for work to settle"));
    CHECK(prow_is(&v, 20, "Unsettled turns: 2") && prow_is(&v, 21, "Unfinished jobs: 1"));
    CHECK(prow_is(&v, 22, "paused for 1:02:03"));
    strvec_free(&v);
    /* compact card below 64 columns */
    ui_pause_render(40, 12, 0, NULL, 0, 0, &v);
    CHECK(v.n == 12 && prow_is(&v, 3, "\xe2\x96\x8c\xe2\x96\x8c P A U S E D") && prow_is(&v, 6, "Paused \xe2\x80\x94 ready to suspend"));
    strvec_free(&v);
    /* one row: the live state and the way out */
    ui_pause_render(40, 1, 0, NULL, 1, 0, &v);
    CHECK(v.n == 1 && prow_is(&v, 0, "T:1 J:0 \xc2\xb7 \xe2\x8e\x8b to resume"));
    strvec_free(&v);
    ui_pause_render(40, 2, 0, NULL, 1, 3, &v);
    CHECK(prow_is(&v, 0, "Pausing \xc2\xb7 T:1 J:3") && prow_is(&v, 1, "\xe2\x8e\x8b to resume"));
    strvec_free(&v);
    char *d = ui_coarse_duration(52400);
    CHECK(str_eq(d, "52s"));
    free(d);
    d = ui_coarse_duration(90000);
    CHECK(str_eq(d, "2m"));
    free(d);
}

/* renderSkillDescriptions (omp 5ad9e0ab89): the authored description, whitespace (JS \s) collapsed, never cut */
static void test_skill_description(void) {
    char *v = discovery_skill_description("  Deploy\tthe service\n\nto staging\xc2\xa0or production, including canary checks, rollback "
                                          "steps and the on-call notification flow. Use when asked to ship.  ");
    CHECK(str_eq(v, "Deploy the service to staging or production, including canary checks, rollback steps and the on-call "
                    "notification flow. Use when asked to ship."));
    free(v);
    v = discovery_skill_description(" \n ");
    CHECK(str_eq(v, ""));
    free(v);
}

/* tar header field helpers over a decompressed archive */
static unsigned tar_sum(const unsigned char *h) {
    unsigned s = 0;
    for (int i = 0; i < 512; i++) s += (i >= 148 && i < 156) ? ' ' : h[i];
    return s;
}

static void test_debug(void) {
    const slash_cmd_t *c = slash_lookup("debug");
    CHECK(c && c->tui && !c->handle && c->allow_args && str_eq(c->icon, "bug") && str_eq(c->description, "Open debug tools selector"));
    /* `/debug <tool>`: the subcommands are the menu's tools (DEBUG_TOOLS) */
    CHECK(c && c->nsubs == DEBUG_TOOLS_N && str_eq(c->subs[0].name, "open-artifacts") &&
          str_eq(c->subs[0].description, "Open session artifacts in file manager"));
    CHECK(debug_is_tool("clear-cache") && !debug_is_tool("bogus"));
    /* system info: omp's rows minus the Bun/Node versions */
    json_t *info = debug_system_info("/work");
    char *t = debug_format_system_info(info);
    CHECK(!strncmp(t, "System Information\n\xe2\x94\x81", 22));
    CHECK(strstr(t, "\nApp:     omc ") && strstr(t, "\nCWD:     /work\n") && !strstr(t, "Bun:") && !strstr(t, "Node:"));
    CHECK(str_eq(json_get_str(info, "cwd"), "/work") && json_get_num(json_get(info, "memory"), "total", 0) > 0);
    free(t);
    json_free(info);
    /* sanitizeEnv */
    setenv("WP28B_API_THING", "v1", 1);
    setenv("WP28B_PLAIN", "v2", 1);
    json_t *env = debug_sanitized_env();
    CHECK(str_eq(json_get_str(env, "WP28B_API_THING"), "[REDACTED]") && str_eq(json_get_str(env, "WP28B_PLAIN"), "v2"));
    json_free(env);
    json_t *mem = debug_memory_stats();
    CHECK(json_get_num(json_get(mem, "process"), "rss", 0) > 0);
    json_free(mem);
    /* terminal state rows */
    setenv("TERM", "xterm-256color", 1);
    unsetenv("TMUX");
    char *ts = ui_debug_terminal_state(120, 40, true);
    CHECK(!strncmp(ts, "Terminal State\n", 15) && strstr(ts, "\nGeometry:     120x40 cells \xc2\xb7 cell 9x18px\n"));
    CHECK(strstr(ts, "  Sync output:  yes (DEC 2026)\n") && strstr(ts, "  TERM:                 xterm-256color\n"));
    free(ts);
    /* tar.gz: parent directories once, 0644/0755, mtime 0, a PAX record for a path no ustar split fits */
    char dir[] = "/tmp/omc-wp28b-XXXXXX";
    const char *tmp = getenv("TMPDIR");
    char *base = tmp ? xasprintf("%s/omc-wp28b-XXXXXX", tmp) : xstrdup(dir);
    CHECK(mkdtemp(base) != NULL);
    char *out = path_join(base, "r.tar.gz");
    sb_t longname = SB_INIT;
    for (int i = 0; i < 120; i++) sb_putc(&longname, 'x');
    const char *names[] = {"a.json", "art/sub/f.txt", sb_cstr(&longname)};
    const char *data[] = {"{}", "hello", "z"};
    size_t lens[] = {2, 5, 1};
    char *err = NULL;
    CHECK(debug_write_tar_gz(out, names, data, lens, 3, &err) == 0);
    gzFile gz = gzopen(out, "rb");
    unsigned char buf[16384];
    int n = gz ? gzread(gz, buf, sizeof buf) : 0;
    if (gz) gzclose(gz);
    /* a.json, art/, art/sub/, art/sub/f.txt, PaxHeaders + PaxFile, 2 end blocks */
    CHECK(n == 512 * (2 + 1 + 1 + 2 + 2 + 2 + 2) );
    if (n >= 512 * 6) {
        CHECK(!strcmp((char *)buf, "a.json") && buf[156] == '0' && !memcmp(buf + 100, "0000644", 7) && !memcmp(buf + 136, "00000000000", 11));
        CHECK(!strcmp((char *)buf + 1024, "art/") && buf[1024 + 156] == '5' && !memcmp(buf + 1024 + 100, "0000755", 7));
        CHECK(!strcmp((char *)buf + 1536, "art/sub/") && !strcmp((char *)buf + 2048, "art/sub/f.txt"));
        CHECK(!memcmp(buf + 257, "ustar\0" "00", 8) && strtoul((char *)buf + 148, NULL, 8) == tar_sum(buf));
        CHECK(!strcmp((char *)buf + 3072, "PaxHeaders/00000004") && buf[3072 + 156] == 'x');
        CHECK(!strncmp((char *)buf + 3584, "130 path=xxx", 12)); /* "<len> path=<120 x>\n": len counts itself */
        CHECK(!strcmp((char *)buf + 4096, "PaxFile/00000004"));
    }
    sb_free(&longname);
    /* report bundle: members in omp's order, the session's artifact subtree under artifacts/ */
    char *sess = path_join(base, "s.jsonl"), *adir = path_join(base, "s"), *af = path_join(adir, "1.md");
    fs_write(sess, "{}\n", 3);
    fs_mkdir_p(adir, 0755);
    fs_write(af, "x", 1);
    json_t *cfg = json_obj();
    json_set_str(cfg, "model", "m");
    strvec_t files = {0};
    char *rep = debug_report_bundle(base, sess, "/w", cfg, NULL, &files, &err);
    CHECK(rep && files.n == 5 && str_eq(files.v[0], "system.json") && str_eq(files.v[1], "env.json") &&
          str_eq(files.v[2], "config.json") && str_eq(files.v[3], "session.jsonl") && str_eq(files.v[4], "artifacts/1.md"));
    CHECK(rep && strstr(rep, "/omp-report-") && strstr(rep, "Z.tar.gz"));
    /* the artifact cache (omp c2233ca156 .. d9979eb2f1): only saved tool outputs in session folders are counted and
     * removed; transcripts, other files, advisor folders and folders beside no transcript stay */
    char *sd = path_join(base, "sessions"), *proj = path_join(sd, "--w--"), *sf = path_join(proj, "2026_x");
    static const char *const files_in[] = {"local/1.log", "local/2.log.tmp-0123abcd-0123-4567-89ab-0123456789ab",
                                           "local/notes.txt", "3.bash.log", "sub.jsonl", "sub/4.read.log",
                                           "sub/local/5.log", "__advisor.jsonl", "__advisor/7.x.log", "other/8.x.log"};
    for (size_t i = 0; i < ARRAY_LEN(files_in); i++) {
        char *p = path_join(sf, files_in[i]), *d = path_dirname(p);
        fs_mkdir_p(d, 0755);
        fs_write(p, "x", 1);
        free(p), free(d);
    }
    char *transcript = xasprintf("%s.jsonl", sf);
    fs_write(transcript, "{}\n", 3);
    debug_cache_stats_t st;
    debug_artifact_cache_stats(sd, &st);
    CHECK(st.count == 5 && st.total_size == 5 && st.oldest_ms > 0);
    CHECK(debug_clear_artifact_cache(sd, 30) == 0); /* fresh: nothing unused for 30 days */
    CHECK(debug_clear_artifact_cache(sd, -1) == 5);
    char *kept[] = {path_join(sf, "local/notes.txt"), path_join(sf, "sub.jsonl"), path_join(sf, "__advisor/7.x.log"),
                    path_join(sf, "other/8.x.log"), xstrdup(transcript)};
    for (size_t i = 0; i < ARRAY_LEN(kept); i++) {
        CHECK(fs_exists(kept[i]));
        free(kept[i]);
    }
    char *gone = path_join(sf, "sub"); /* emptied directories are pruned up to the session folder */
    CHECK(!fs_exists(gone) && fs_exists(sf));
    free(gone), free(transcript), free(sf), free(proj), free(sd);
    free(rep), free(sess), free(adir), free(af), free(out), free(err);
    strvec_free(&files);
    json_free(cfg);
    fs_rm_rf(base);
    free(base);
}

static char *marker_read(const char *p) {
    size_t n = 0;
    return fs_read(p, &n);
}

static void test_startup_changelog(void) {
    CHECK(str_eq(changelog_current_version(), "19.9.0"));
    const char *tmp = getenv("TMPDIR");
    char *base = xasprintf("%s/omc-wp28b-cl-XXXXXX", tmp ? tmp : "/tmp");
    CHECK(mkdtemp(base) != NULL);
    char *marker = path_join(base, "last-changelog-version");
    changelog_startup_t s;
    /* no marker: record the current version, show nothing */
    CHECK(!changelog_startup_resolve("summary", marker, &s));
    char *m = marker_read(marker);
    CHECK(str_eq(m, "19.9.0"));
    free(m);
    /* steady state */
    CHECK(!changelog_startup_resolve("summary", marker, &s));
    /* three newest of the unseen releases; the marker advances */
    fs_write(marker, "18.13.0\n", 8);
    CHECK(changelog_startup_resolve("summary", marker, &s));
    CHECK(s.selected == 3 && s.total_unseen == 30 && str_eq(s.latest, "19.9.0") && s.change_count == 119);
    CHECK(s.markdown && !strncmp(s.markdown, "## [19.9.0]", 10) && !s.truncated);
    char *sum = changelog_startup_summary(&s);
    CHECK(str_eq(sum, "Updated to v19.9.0 \xc2\xb7 119 changes across 3 releases\n3 breaking changes \xc2\xb7 16 added \xc2\xb7 20 changed \xc2\xb7 80 fixed \xc2\xb7 "
                      "+27 earlier releases \xc2\xb7 Use /changelog full for history."));
    free(sum);
    size_t *order = changelog_startup_order(&s);
    CHECK(s.categories.n == 4 && s.items.n == 4 && str_eq(s.categories.v[order[0]], "Breaking Changes") && str_eq(s.categories.v[order[3]], "Fixed"));
    for (size_t i = 0; i < s.items.n; i++) { /* as many items as counted, and nothing of another section */
        int marks = 0;
        for (const char *q = s.items.v[i]; q; q = strstr(q, "\n- ") ? strstr(q, "\n- ") + 1 : NULL) marks++;
        CHECK(marks == s.counts.v[i] && !strncmp(s.items.v[i], "- ", 2) && !strstr(s.items.v[i], "\n#"));
    }
    free(order);
    changelog_startup_free(&s);
    m = marker_read(marker);
    CHECK(str_eq(m, "19.9.0"));
    free(m);
    /* one release: "in 1 release", details hint */
    fs_write(marker, "19.8.16", 7);
    CHECK(changelog_startup_resolve("expanded", marker, &s) && s.selected == 1 && s.total_unseen == 1);
    sum = changelog_startup_summary(&s);
    CHECK(strstr(sum, " in 1 release\n") && strstr(sum, "\xc2\xb7 Use /changelog for details."));
    free(sum);
    changelog_startup_free(&s);
    /* hidden: an upgrade advances the marker, a downgrade keeps it */
    fs_write(marker, "18.0.0", 6);
    CHECK(!changelog_startup_resolve("hidden", marker, &s));
    m = marker_read(marker);
    CHECK(str_eq(m, "19.9.0"));
    free(m);
    fs_write(marker, "99.0.0", 6);
    CHECK(!changelog_startup_resolve("hidden", marker, &s));
    m = marker_read(marker);
    CHECK(str_eq(m, "99.0.0"));
    free(m);
    /* an unparsable marker is replaced */
    fs_write(marker, "v18", 3);
    CHECK(!changelog_startup_resolve("summary", marker, &s));
    m = marker_read(marker);
    CHECK(str_eq(m, "19.9.0"));
    free(m);
    changelog_startup_t empty = {0};
    sum = changelog_startup_summary(&empty);
    CHECK(str_eq(sum, "Updated omp. Use /changelog for recent changes."));
    free(sum);
    fs_rm_rf(base);
    free(marker);
    free(base);
}

static bool norm_is(const char *row, const char *want) {
    char *n = record_normalize_row(row);
    bool ok = str_eq(n, want);
    if (!ok) fprintf(stderr, "  normalize: [%s]\n", n);
    free(n);
    return ok;
}

static void test_record(void) {
    const slash_cmd_t *c = slash_lookup("record");
    CHECK(c && c->tui && !c->handle && str_eq(c->description, "Start or stop recording this screen to a replayable file (omc play)"));
    /* normalizeStreamRow: SGR + OSC 8 survive; other CSI, controls, cursor moves drop; images become [image] */
    CHECK(norm_is("\x1b[1mhi\x1b[0m\x1b[2K\x07x", "\x1b[1mhi\x1b[0mx"));
    CHECK(norm_is("\x1b]8;;http://a\x07link\x1b]8;;\x07", "\x1b]8;;http://a\x07link\x1b]8;;\x07"));
    CHECK(norm_is("a\x1b]66;s=2;BIG\x07" "b", "aBIGb"));
    CHECK(norm_is("x\x1b_Ga=T,f=100;AAAA\x1b\\y", "[image]"));
    CHECK(norm_is("\x1bPq#0;2;0;0;0\x1b\\", "[image]"));
    CHECK(norm_is("pre \xf4\x8e\xbb\xae post", "[image]"));
    CHECK(norm_is("tab\there\xc2\x85!\x1b(0", "tab\there!"));
    /* redaction: builtin shapes, prefixes, assignments, connection URLs, plain secrets; styling drops */
    const char *plain[] = {"hunter2hunter2"};
    record_redactor_t *r = record_redactor_new(plain, 1);
    char *x = record_redact_row(r, "\x1b[1mok\x1b[0m");
    CHECK(str_eq(x, "\x1b[1mok\x1b[0m"));
    free(x);
    x = record_redact_row(r, "\x1b[1mkey sk-ant-abcdef1234\x1b[0m end");
    CHECK(str_eq(x, "key \xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2 end"));
    free(x);
    x = record_redact_row(r, "export API_TOKEN=\"abcd1234\" and pw hunter2hunter2!");
    CHECK(x && strstr(x, "API_TOKEN=\"\xe2\x80\xa2") && !strstr(x, "abcd1234") && !strstr(x, "hunter2hunter2"));
    free(x);
    x = record_redact_row(r, "db postgres://bob:s3cretpw@host/db Bearer abc.def");
    CHECK(x && !strstr(x, "s3cretpw") && !strstr(x, "abc.def") && strstr(x, "postgres://bob:"));
    free(x);
    /* encoder: a first full viewport, then a patch of the changed row, history + a resize */
    record_encoder_t *e = record_encoder_new(80, 3, r);
    const char *v1[] = {"a", "b", "c"}, *v2[] = {"a", "B", "c"}, *hist[] = {"old"};
    record_paint_t p1 = {NULL, 0, v1, 3, false, false, 80, 3};
    record_encoder_push(e, &p1);
    json_t *f = record_encoder_drain(e);
    char *s = json_dump(f, 0);
    CHECK(str_eq(s, "[{\"t\":\"viewport\",\"rows\":[\"a\",\"b\",\"c\"]}]"));
    free(s), json_free(f);
    record_paint_t p2 = {hist, 1, v2, 3, false, false, 80, 3};
    record_encoder_push(e, &p2);
    f = record_encoder_drain(e);
    s = json_dump(f, 0);
    CHECK(str_eq(s, "[{\"t\":\"history\",\"rows\":[\"old\"]},{\"t\":\"patch\",\"ops\":[[1,\"B\"]],\"rows\":3}]"));
    free(s), json_free(f);
    record_paint_t p3 = {NULL, 0, v2, 3, true, false, 90, 3};
    record_encoder_push(e, &p3);
    f = record_encoder_drain(e);
    s = json_dump(f, 0);
    CHECK(str_eq(s, "[{\"t\":\"reset\"},{\"t\":\"resize\",\"cols\":90,\"rows\":3},{\"t\":\"viewport\",\"rows\":[\"a\",\"B\",\"c\"]}]"));
    free(s), json_free(f);
    f = record_encoder_drain(e); /* nothing pending */
    CHECK(json_len(f) == 0);
    json_free(f);
    record_encoder_free(e);
    record_redactor_free(r);
    /* parseRecording */
    const char *ok = "{\"ompcast\":1,\"cols\":80,\"rows\":24,\"title\":\"t\",\"createdAt\":\"x\"}\n"
                     "[0,{\"t\":\"viewport\",\"rows\":[\"a\"]}]\n[5,{\"t\":\"patch\",\"ops\":[[0,\"b\"]],\"rows\":1}]\n[9,{\"t\":\"vie";
    char *err = NULL;
    json_t *rec = record_parse(ok, strlen(ok), &err);
    CHECK(rec && json_len(json_get(rec, "events")) == 2 && !err); /* the torn last line is ignored */
    json_free(rec);
    const char *bad = "{\"ompcast\":1,\"cols\":80,\"rows\":24,\"title\":\"t\",\"createdAt\":\"x\"}\n[0,{\"t\":\"hello\"}]\n";
    rec = record_parse(bad, strlen(bad), &err);
    CHECK(!rec && str_eq(err, "malformed recording event on line 2"));
    free(err);
    rec = record_parse("{}\n", 3, &err);
    CHECK(!rec && str_eq(err, "not an omp recording (missing ompcast header)"));
    free(err);
    const char *v2h = "{\"ompcast\":2,\"cols\":80,\"rows\":24,\"title\":\"t\",\"createdAt\":\"x\"}\n";
    rec = record_parse(v2h, strlen(v2h), &err);
    CHECK(!rec && str_eq(err, "unsupported recording version 2"));
    free(err);
    char *path = record_new_path("0123456789abcdef");
    CHECK(path && strstr(path, "/omp-recordings/") && str_ends(path, "-01234567.ompcast"));
    free(path);
}

static bool ttsr_text(ttsr_t *t, const char *text) {
    ttsr_reset(t);
    ai_event_t ev = {.type = AI_EV_TEXT_DELTA, .content_index = 0, .delta = text, .delta_len = strlen(text)};
    return ttsr_on_event(t, &ev);
}

static void test_ttsr_frontmatter(void) {
    const char *tmp = getenv("TMPDIR");
    char *base = xasprintf("%s/omc-wp28b-ttsr-XXXXXX", tmp ? tmp : "/tmp");
    CHECK(mkdtemp(base) != NULL);
    char *rules = path_join(base, ".omp/rules");
    fs_mkdir_p(rules, 0755);
    char *a = path_join(rules, "list-cond.md"), *b = path_join(rules, "judged.md"), *c = path_join(rules, "tool-only.md");
    const char *ra = "---\nname: list-cond\ndescription: \"x\"\ncondition: [\"foo\\\\d\", \"barbaz\"]\nscope: [\"text\"]\n---\n\nbody\n";
    const char *rb = "---\nname: judged\ndescription: \"x\"\ncondition: \"qqq\"\nquestion: \"Is it bad?\"\nscope: \"text\"\n---\n\nbody\n";
    const char *rc = "---\nname: tool-only\ndescription: \"x\"\ncondition: \"zzz\"\nscope: [\"tool:edit(*.rs)\", \"tool:write(*.rs)\"]\n---\n\nbody\n";
    fs_write(a, ra, strlen(ra));
    fs_write(b, rb, strlen(rb));
    fs_write(c, rc, strlen(rc));
    discovery_t d;
    memset(&d, 0, sizeof d);
    discover_all(base, &d, true, true, false);
    const rule_t *la = discovery_find_rule(&d, "list-cond"), *lc = discovery_find_rule(&d, "tool-only");
    CHECK(la && str_eq(la->ttsr, "(?:foo\\d)|(?:barbaz)") && str_eq(la->scope, "text"));
    CHECK(lc && str_eq(lc->scope, "tool:edit(*.rs),tool:write(*.rs)"));
    ttsr_t *t = ttsr_new(&d);
    CHECK(ttsr_rule_count(t) >= 2); /* list-cond and tool-only (plus omc's builtin rules); never the judged one */
    CHECK(ttsr_text(t, "say foo7 now"));
    json_t *names = NULL;
    free(ttsr_take_interrupt(t, &names));
    json_free(names);
    CHECK(!ttsr_text(t, "qqq")); /* a question rule's condition is only a prefilter */
    CHECK(!ttsr_text(t, "zzz in prose")); /* scope list: tool calls on .rs files only */
    ttsr_free(t);
    /* a non-interrupting prose rule reports the match as a notice that claims no interruption (omp 3e3ca57a34) */
    char *nf = path_join(rules, "quiet.md");
    const char *rq = "---\nname: quiet\ndescription: \"x\"\ncondition: \"hushword\"\ninterruptMode: never\n---\n\nquiet body\n";
    fs_write(nf, rq, strlen(rq));
    discovery_free(&d);
    memset(&d, 0, sizeof d);
    discover_all(base, &d, true, true, false);
    t = ttsr_new(&d);
    CHECK(!ttsr_text(t, "a hushword here"));
    char *notice = ttsr_take_deferred(t);
    CHECK(notice && strstr(notice, "<system-reminder reason=\"rule_violation\" rule=\"quiet\"") &&
          strstr(notice, "the output was not interrupted by the rule") && strstr(notice, "quiet body") &&
          !strstr(notice, "Output interrupted"));
    free(notice);
    free(nf);
    ttsr_free(t);
    /* a non-interrupting tool match is bucketed on its call and remembered only once delivered: a response that ends
     * aborted drops the bucket and the retry can still deliver it, once (omp 7df0fe7a30) */
    char *tf = path_join(rules, "toolquiet.md");
    const char *rt = "---\nname: toolquiet\ndescription: \"x\"\ncondition: \"zzz\"\nscope: \"tool\"\ninterruptMode: never\n---\n\ntool body\n";
    fs_write(tf, rt, strlen(rt));
    discovery_free(&d);
    memset(&d, 0, sizeof d);
    discover_all(base, &d, true, true, false);
    t = ttsr_new(&d);
    json_t *partial = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"bash\"}]}");
    const char *args = "{\"command\":\"echo zzz\"}";
    ai_event_t tev = {.type = AI_EV_TOOLCALL_DELTA, .content_index = 0, .delta = args, .delta_len = strlen(args), .partial = partial};
    ttsr_reset(t);
    CHECK(!ttsr_on_event(t, &tev));
    ttsr_drop_tool_buckets(t); /* the response ended aborted */
    CHECK(!ttsr_take_tool_reminder(t, "c1"));
    ttsr_reset(t);
    CHECK(!ttsr_on_event(t, &tev));
    char *tr = ttsr_take_tool_reminder(t, "c1");
    CHECK(tr && strstr(tr, "tool body"));
    free(tr);
    ttsr_turn_end(t);
    ttsr_reset(t);
    CHECK(!ttsr_on_event(t, &tev));
    CHECK(!ttsr_take_tool_reminder(t, "c1")); /* delivered once */
    json_free(partial);
    ttsr_free(t);
    free(tf);
    discovery_free(&d);
    fs_rm_rf(base);
    free(a), free(b), free(c), free(rules), free(base);
}

/* /schedule (omp f35dec6ead): command parsing, `when` resolution, list and cancel replies */
static void test_schedule(void) {
    char *when, *rest;
    CHECK(sched_parse("", &when, &rest) == 0 && !when && !rest);
    CHECK(sched_parse("List", &when, &rest) == 0);
    CHECK(sched_parse("cancel #2", &when, &rest) == 1 && str_eq(rest, "#2"));
    free(rest);
    CHECK(sched_parse("2h30m  fix\nthe build", &when, &rest) == 2 && str_eq(when, "2h30m") && str_eq(rest, "fix\nthe build"));
    free(when), free(rest);
    int64_t due = 0, now = 1700000000000LL;
    char *err = NULL;
    CHECK(sched_resolve_when("2h30m", now, 0, &due, &err) == 0 && due == now + 9000000);
    CHECK(sched_resolve_when("45s", now, 0, &due, &err) == 0 && due == now + 45000);
    CHECK(sched_resolve_when("0m", now, 0, &due, &err) != 0 && str_eq(err, "A duration must be longer than zero."));
    free(err);
    CHECK(sched_resolve_when("5", now, 0, &due, &err) != 0 && str_starts(err, "Unknown time \"5\"."));
    free(err);
    CHECK(sched_resolve_when("13pm", now, 0, &due, &err) != 0 && str_eq(err, "\"13pm\" is not a valid clock time."));
    free(err);
    CHECK(sched_resolve_when("14:05", now, 0, &due, &err) == 0 && due > now && due - now <= 86400000LL + 3600000);
    CHECK(sched_resolve_when("reset", now, 0, &due, &err) != 0 && strstr(err, "rate limit resets"));
    free(err);
    CHECK(sched_resolve_when("limit", now, now + 60000, &due, &err) == 0 && due == now + 90000);
    sched_t s = {.next_id = 1};
    char *l = sched_format_list(&s, now);
    CHECK(str_eq(l, "No scheduled prompts. Schedule one with /schedule <2h30m|14:05|reset> <prompt>."));
    free(l);
    const sched_prompt_t *p = sched_add(&s, NULL, "first\nline", now + 120000);
    CHECK(p && p->id == 1);
    sched_add(&s, NULL, "second", now + 60000);
    CHECK(s.prompts.n == 2 && s.prompts.v[0].id == 2);
    l = sched_format_list(&s, now);
    CHECK(strstr(l, "#2  ") && strstr(l, "(in 1m)  second\n#1  ") && strstr(l, "first line\n\nCancel one with"));
    free(l);
    char *r = sched_cancel_reply(&s, NULL, "#9");
    CHECK(str_eq(r, "No scheduled prompt #9; /schedule lists them."));
    free(r);
    r = sched_cancel_reply(&s, NULL, "x");
    CHECK(str_eq(r, "Usage: /schedule cancel <id>|all"));
    free(r);
    r = sched_cancel_reply(&s, NULL, "all");
    CHECK(str_eq(r, "Cancelled 2 scheduled prompts."));
    free(r);
    sched_free(&s);
}

int main(void) {
    test_skill_description();
    test_schedule();
    setenv("OMC_CODING_AGENT_DIR", "/nonexistent-omc-wp28b-agent", 1); /* discovery never reads the real agent dir */
    test_views();
    test_ttsr_frontmatter();
    test_record();
    test_startup_changelog();
    test_pause();
    test_debug();
    test_entries();
    test_registry();
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
