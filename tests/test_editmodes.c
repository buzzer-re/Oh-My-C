/* edit-mode engine tests: replays omp's pi-edit fixture suites (tests/fixtures/pi-edit, copied verbatim from
 * upstream) against pe_run for replace / patch / apply_patch / sloppy, the 21 portable Codex apply_patch
 * scenarios, and direct checks of the diff renderers and parser error messages. */
#include "core/core.h"
#include "core/fs.h"
#include "core/json.h"
#include "text/regex.h"
#include "tools/diff.h"
#include "tools/fuzzy.h"
#include "tools/patch.h"
#include "tools/sloppy_int.h"
#include "tools/tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails = 0, passed = 0, skipped = 0;
static bool verbose = false;

#define FX "tests/fixtures/pi-edit"

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fprintf(stderr, "\n");                                                                                     \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static bool expect_matches(const char *actual, const char *pattern) {
    if (pattern[0] != '^') return strstr(actual, pattern) != NULL;
    char *err = NULL;
    rx_t *rx = rx_compile(pattern, 0, &err);
    if (!rx) {
        free(err);
        return false;
    }
    bool ok = rx_is_match(rx, actual, strlen(actual), 0);
    rx_free(rx);
    return ok;
}

static void write_file(const char *root, const char *rel, const char *content) {
    char *p = path_join(root, rel);
    char *d = path_dirname(p);
    fs_mkdir_p(d, 0755);
    fs_write(p, content, strlen(content));
    free(d);
    free(p);
}

static char *read_rel(const char *root, const char *rel) {
    char *p = path_join(root, rel);
    size_t len;
    char *s = fs_read(p, &len);
    free(p);
    return s;
}

static pe_opts_t opts_for(const char *cwd, const json_t *policy) {
    pe_opts_t o;
    memset(&o, 0, sizeof(o));
    o.cwd = cwd;
    o.allow_fuzzy = json_get_bool(policy, "allowFuzzy", true);
    o.fuzzy_threshold = json_get_num(policy, "fuzzyThreshold", 0.95);
    return o;
}

static void run_case(const json_t *c, const char *default_mode, const char *file) {
    const char *name = json_get_str(c, "name");
    if (!name) name = "<unnamed>";
    const char *mode_name = json_get_str(c, "mode");
    if (!mode_name) mode_name = default_mode;
    int mode = pe_mode_parse(mode_name);
    if (mode < 0) {
        skipped++;
        return;
    }
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    json_t *files = json_get_obj(c, "files");
    if (files)
        for (size_t i = 0; i < files->u.obj.n; i++)
            write_file(cwd, files->u.obj.keys[i], json_sv(files->u.obj.vals[i]) ? json_sv(files->u.obj.vals[i]) : "");
    json_t *args = json_get(c, "args");
    json_t *owned = NULL;
    if (!args) {
        owned = json_obj();
        json_set_str(owned, "input", json_get_str(c, "input"));
        args = owned;
    }
    pe_opts_t o = opts_for(cwd, json_get(c, "policy"));
    pe_result_t r;
    pe_run((pe_mode_t)mode, args, &o, &r);
    json_t *ex = json_get(c, "expect");
    sb_t prob = SB_INIT;
    const char *want_err = json_get_str(ex, "error");
    if (r.is_error && !want_err) sb_appendf(&prob, "unexpected error: %s\n", r.text);
    else if (!r.is_error && want_err) sb_appendf(&prob, "expected error %s but apply succeeded\n", want_err);
    else if (r.is_error && !expect_matches(r.text, want_err))
        sb_appendf(&prob, "error mismatch\n  expected: %s\n  actual:   %s\n", want_err, r.text);
    if (!r.is_error) {
        const char *t = json_get_str(ex, "text");
        if (t && strcmp(t, r.text) != 0) sb_appendf(&prob, "text mismatch\n  expected: %s\n  actual:   %s\n", t, r.text);
        json_t *tc = json_get_arr(ex, "textContains");
        for (size_t i = 0; tc && i < json_len(tc); i++) {
            const char *part = json_sv(json_at(tc, i));
            if (part && !expect_matches(r.text, part)) sb_appendf(&prob, "text missing %s\n  actual: %s\n", part, r.text);
        }
    }
    json_t *ef = json_get_obj(ex, "files");
    for (size_t i = 0; ef && i < ef->u.obj.n; i++) {
        const char *rel = ef->u.obj.keys[i], *want = json_sv(ef->u.obj.vals[i]);
        char *got = read_rel(cwd, rel);
        if (!got) sb_appendf(&prob, "file %s missing after apply\n", rel);
        else if (want && strcmp(got, want) != 0)
            sb_appendf(&prob, "file %s mismatch\n  expected: %s\n  actual:   %s\n", rel, want, got);
        free(got);
    }
    json_t *del = json_get_arr(ex, "deleted");
    for (size_t i = 0; del && i < json_len(del); i++) {
        char *p = path_join(cwd, json_sv(json_at(del, i)));
        if (fs_exists(p)) sb_appendf(&prob, "file %s should have been deleted\n", json_sv(json_at(del, i)));
        free(p);
    }
    json_t *w = json_get(ex, "writes");
    if (w && json_is_num(w) && (int)w->u.num.d != r.writes)
        sb_appendf(&prob, "expected %d writes, got %d\n", (int)w->u.num.d, r.writes);
    if (prob.len) {
        fprintf(stderr, "FAIL [%s] %s:\n%s\n", file, name, sb_cstr(&prob));
        fails++;
    } else {
        passed++;
        if (verbose) fprintf(stderr, "ok   [%s] %s\n", file, name);
    }
    sb_free(&prob);
    pe_result_free(&r);
    json_free(owned);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
}

static void run_fixture(const char *mode, const char *file) {
    char *p = xasprintf(FX "/%s/%s", mode, file);
    size_t len;
    char *s = fs_read(p, &len);
    CHECK(s, "cannot read %s", p);
    json_t *root = s ? json_parse_str(s) : NULL;
    json_t *cases = json_get_arr(root, "cases");
    for (size_t i = 0; cases && i < json_len(cases); i++) run_case(json_at(cases, i), mode, file);
    json_free(root);
    free(s);
    free(p);
}

static void run_fixture_dir(const char *mode) {
    char *d = xasprintf(FX "/%s", mode);
    dirlist_t l = {0};
    fs_list_dir(d, &l);
    for (size_t i = 0; i < l.n; i++)
        if (!l.v[i].is_dir && str_ends(l.v[i].name, ".json")) run_fixture(mode, l.v[i].name);
    dirlist_free(&l);
    free(d);
}

/* ---- apply_patch portable scenarios ---- */

static void collect_tree(const char *root, const char *rel, strvec_t *out) {
    char *d = rel[0] ? path_join(root, rel) : xstrdup(root);
    dirlist_t l = {0};
    fs_list_dir(d, &l);
    for (size_t i = 0; i < l.n; i++) {
        char *r = rel[0] ? path_join(rel, l.v[i].name) : xstrdup(l.v[i].name);
        if (l.v[i].is_dir) collect_tree(root, r, out);
        else {
            char *c = read_rel(root, r);
            strvec_push_own(out, xasprintf("%s\n%s", r, c ? c : ""));
            free(c);
        }
        free(r);
    }
    dirlist_free(&l);
    free(d);
}

static void copy_tree(const char *from, const char *to) {
    strvec_t files = {0};
    collect_tree(from, "", &files);
    for (size_t i = 0; i < files.n; i++) {
        char *nl = strchr(files.v[i], '\n');
        *nl = 0;
        write_file(to, files.v[i], nl + 1);
    }
    strvec_free(&files);
}

static void run_scenarios(void) {
    const char *base = FX "/apply_patch/scenarios";
    dirlist_t l = {0};
    fs_list_dir(base, &l);
    int count = 0;
    for (size_t i = 0; i < l.n; i++) {
        if (!l.v[i].is_dir) continue;
        count++;
        const char *name = l.v[i].name;
        char *sd = path_join(base, name);
        char *dir = fs_mktempdir("omc-ap");
        char *cwd = path_real(dir);
        char *in = path_join(sd, "input"), *exp = path_join(sd, "expected"), *pp = path_join(sd, "patch.txt");
        if (fs_is_dir(in)) copy_tree(in, cwd);
        size_t len;
        char *patch = fs_read(pp, &len);
        json_t *args = json_obj();
        json_set_str(args, "input", patch ? patch : "");
        pe_opts_t o = opts_for(cwd, NULL);
        pe_result_t r;
        pe_run(PE_APPLY_PATCH, args, &o, &r);
        bool want_err = false;
        for (int k = 5; k <= 13; k++) {
            char pre[8];
            snprintf(pre, sizeof(pre), "%03d_", k);
            if (str_starts(name, pre)) want_err = true;
        }
        CHECK(r.is_error == want_err, "scenario %s: is_error=%d (%s)", name, r.is_error, r.text);
        strvec_t got = {0}, want = {0};
        collect_tree(cwd, "", &got);
        if (fs_is_dir(exp)) collect_tree(exp, "", &want);
        bool same = got.n == want.n;
        for (size_t k = 0; same && k < got.n; k++) same = !strcmp(got.v[k], want.v[k]);
        CHECK(same, "scenario %s final tree differs", name);
        if (same && r.is_error == want_err) passed++;
        strvec_free(&got);
        strvec_free(&want);
        pe_result_free(&r);
        json_free(args);
        free(patch);
        free(in);
        free(exp);
        free(pp);
        fs_rm_rf(cwd);
        free(cwd);
        free(dir);
        free(sd);
    }
    CHECK(count == 21, "portable scenario count changed: %d", count);
    dirlist_free(&l);
}

/* ---- direct checks ---- */

static void test_diff_renderers(void) {
    sb_t a = SB_INIT, b = SB_INIT;
    for (int i = 1; i <= 20; i++) {
        sb_appendf(&a, "%sline %d", i > 1 ? "\n" : "", i);
        if (i == 2) sb_append(&b, "\nline 2 changed");
        else if (i == 18) sb_append(&b, "\nline 18 changed");
        else sb_appendf(&b, "%sline %d", i > 1 ? "\n" : "", i);
    }
    int64_t first = 0;
    char *d = diff_numbered(sb_cstr(&a), sb_cstr(&b), 2, &first);
    CHECK(strstr(d, "-2|line 2\n+2|line 2 changed") && strstr(d, "-18|line 18\n+18|line 18 changed"), "numbered: %s", d);
    CHECK(strstr(d, " 4|line 4\n 16|line 16") && !strstr(d, " 8|line 8"), "numbered collapse: %s", d);
    CHECK(first == 2, "first changed %lld", (long long)first);
    free(d);
    sb_free(&a);
    sb_free(&b);
    /* matching bracket line beyond context */
    const char *old = "function outer() {\n  const value = 1;\n  const two = 2;\n  const three = 3;\n  const four = "
                      "4;\n  return value + two + three + four;\n}";
    const char *nw = "function renamed() {\n  const value = 1;\n  const two = 2;\n  const three = 3;\n  const four = "
                     "4;\n  return value + two + three + four;\n}";
    d = diff_numbered(old, nw, 1, NULL);
    CHECK(strstr(d, "-1|function outer() {") && strstr(d, "+1|function renamed() {") && strstr(d, "\n\n 7|}"),
          "bracket context: %s", d);
    free(d);
    d = diff_numbered_unified("a\nb\nc\n", "a\nB\nc\n", -1, &first);
    CHECK(!strcmp(d, "@@ -1,3 +1,3 @@\n 1|a\n-2|b\n+2|B\n 3|c"), "unified: %s", d);
    free(d);
    size_t ad, rm;
    char *p = diff_compact_preview(" 1|a\n-2|b\n+2|x\n+3|y\n+4|z\n+5|w\n+6|v\n+7|u\n 3|c", &ad, &rm);
    CHECK(!strcmp(p, "1:a\n2:x\n3:y\n…\n6:v\n7:u\n8:c") && ad == 6 && rm == 1, "compact: %s", p);
    free(p);
}

static void expect_error(pe_mode_t mode, const char *input, const char *want) {
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(cwd, NULL);
    pe_result_t r;
    pe_run(mode, args, &o, &r);
    CHECK(r.is_error && !strcmp(r.text, want), "expected error %s, got %s", want, r.text);
    pe_result_free(&r);
    json_free(args);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
}

/* omp pi-edit tests/sloppy.rs end_sentinels_close_put_bodies_but_stay_literal_in_find */
static void sloppy_sentinel_case(const char *before, const char *input, const char *expected) {
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    write_file(cwd, "a.txt", before);
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(cwd, NULL);
    pe_result_t r;
    pe_run(PE_SLOPPY, args, &o, &r);
    CHECK(!r.is_error, "sentinel-closed payload: %s", r.text);
    char *p = path_join(cwd, "a.txt");
    size_t n = 0;
    char *got = fs_read(p, &n);
    CHECK(got && !strcmp(got, expected), "sentinel-closed payload wrote: %s", got ? got : "(null)");
    free(got);
    free(p);
    pe_result_free(&r);
    json_free(args);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
}

static void test_sloppy_sentinels(void) {
    sloppy_sentinel_case("one\ntwo\nthree\nfour\n",
                         "*** Edit File: a.txt\n*** Find\none\n*** Replace\nONE\n*** End Patch\n*** Find\ntwo\n*** Replace\nTWO\n"
                         "*** End\n*** Find\nthree\n*** Insert After\n3.5\n*** End\n*** Find\nfour\n*** Replace\nFOUR\n*** End\n",
                         "ONE\nTWO\nthree\n3.5\nFOUR\n");
    /* a Find body is matched as written, so a literal sentinel line can be removed */
    sloppy_sentinel_case("a\n*** End\nb\n", "*** Edit File: a.txt\n*** Find\na\n*** End\n*** Replace\na\n", "a\nb\n");
}

/* omp pi-edit tests/sloppy_update_patch.rs + sloppy_parse.rs (f53e423de9): update-only patches are placed exactly, file
 * header aliases recover only as an explicit tool payload with a sloppy selector */
static char *sloppy_run2(const char *a, const char *b, const char *input, char **got_a, char **got_b) {
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    if (a) write_file(cwd, "a.txt", a);
    if (b) write_file(cwd, "b.txt", b);
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(cwd, NULL);
    pe_result_t r;
    pe_run(PE_SLOPPY, args, &o, &r);
    char *err = r.is_error ? xstrdup(r.text ? r.text : "error") : NULL;
    char *pa = path_join(cwd, "a.txt"), *pb = path_join(cwd, "b.txt");
    *got_a = fs_read(pa, NULL);
    *got_b = fs_read(pb, NULL);
    free(pa);
    free(pb);
    pe_result_free(&r);
    json_free(args);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
    return err;
}

static void test_sloppy_recovery(void) {
    const char *begins[] = {"*** Begin Patch\n", ""};
    for (size_t i = 0; i < 2; i++) {
        char *in = xasprintf("%s*** Update File: a.txt\n@@\n *** Update File: literal\n-same\n+*** Find\n++++ addition  \n"
                             "*** Update File: b.txt\n@@\n-first\n@@\n last\n+new\n*** End Patch",
                             begins[i]);
        char *ga, *gb, *err = sloppy_run2("same\n*** Update File: literal\nsame\n", "first\nkeep\nlast", in, &ga, &gb);
        CHECK(!err && ga && !strcmp(ga, "same\n*** Update File: literal\n*** Find\n+++ addition  \n") && gb &&
                  !strcmp(gb, "keep\nlast\nnew"),
              "update patch: %s / [%s] / [%s]", err ? err : "", ga ? ga : "", gb ? gb : "");
        strvec_t paths = {0};
        sloppy_inspect_paths(in, &paths);
        CHECK(paths.n == 2 && !strcmp(paths.v[0], "a.txt") && !strcmp(paths.v[1], "b.txt"), "update patch paths");
        strvec_free(&paths);
        free(err), free(ga), free(gb), free(in);
    }
    static const char *const tails[] = {
        "", "*** End Patch\nignored", "*** Update File: b.txt\n@@\n-repeat\n+ambiguous\n*** End Patch",
        "*** Update File: b.txt\n@@\n-exact\n+fuzzy\n*** End Patch",
        "*** Update File: b.txt\n@@\n missing context\n-b\n+new\n*** End Patch",
        "*** Update File: b.txt\n@@\n+unanchored\n*** End Patch", "*** Update File: b.txt\n@@\n b\n*** End Patch",
        "*** Update File: b.txt\n@@\n*** End Patch", "@@\n-alpha\n+overlap\n*** End Patch",
        "*** Edit File: b.txt\n*** Find\nb\n*** Replace\nnew\n*** End Patch",
        "*** Update File: b.txt\n*** Find\nb\n*** Replace\nnew\n*** End Patch",
        "*** Update File: b.txt\n@@\n-b\n+new\nstray text\n*** End Patch", "*** Add File: extra\n+new\n*** End Patch",
        "*** Delete File: b.txt\n*** End Patch", "*** Move to: extra\n*** End Patch",
        "*** Update File: ./a.txt\n@@\n-alpha\n+duplicate target\n*** End Patch", "*** Update File: \n@@\n-b\n+new\n*** End Patch",
    };
    for (size_t i = 0; i < ARRAY_LEN(tails); i++) {
        char *in = xasprintf("*** Begin Patch\n*** Update File: a.txt\n@@\n-alpha\n+beta\n%s", tails[i]);
        char *ga, *gb, *err = sloppy_run2("alpha\n", "b\nrepeat\nrepeat\n  exact\n", in, &ga, &gb);
        CHECK(err && ga && !strcmp(ga, "alpha\n") && gb && !strcmp(gb, "b\nrepeat\nrepeat\n  exact\n"), "unsafe tail applied: %s",
              tails[i]);
        free(err), free(ga), free(gb), free(in);
    }
    {
        char *ga, *gb, *err = sloppy_run2(NULL, NULL, "*** Update File: a.txt\n@@\n-old\n+new\n*** End Patch", &ga, &gb);
        CHECK(err && strstr(err, "File not found: a.txt"), "missing target: %s", err ? err : "");
        free(err), free(ga), free(gb);
    }
    /* explicit tool headers recover with a sloppy selector */
    static const char *const heads[][2] = {
        {"*** Begin Patch\n*** Update File:", "\n*** End Patch"}, {"*** Update File:", "\n*** End"}, {"*** Begin Edit File:", ""},
        {"*** Begin File:", ""}, {"*** Input - File:", ""}, {"*** Patch File:", ""}, {"*** Begin\n*** Edit File:", ""},
        {"*** Input\n*** Edit File:", ""}, {"*** Start Patch\n*** Edit File:", ""},
    };
    for (size_t i = 0; i < ARRAY_LEN(heads); i++) {
        char *in = xasprintf("%s a.txt\n*** Find\nold\n*** Replace\nnew%s", heads[i][0], heads[i][1]);
        char *ga, *gb, *err = sloppy_run2("old\n", NULL, in, &ga, &gb);
        CHECK(!err && ga && !strcmp(ga, "new\n"), "recovered header %s: %s / %s", heads[i][0], err ? err : "", ga ? ga : "");
        free(err), free(ga), free(gb), free(in);
    }
    {
        char *ga, *gb,
            *err = sloppy_run2("one\ntwo\n", NULL,
                               "*** Update File: a.txt\n*** Find\none\n*** Replace\nONE\n*** End Patch\n*** Find\ntwo\n*** Insert "
                               "After\nthree\n*** End Patch",
                               &ga, &gb);
        CHECK(!err && ga && !strcmp(ga, "ONE\ntwo\nthree\n"), "per-replacement end markers: %s / %s", err ? err : "", ga ? ga : "");
        free(err), free(ga), free(gb);
    }
    /* a canonical payload keeps literal file-header spellings in its bodies */
    {
        char *ga, *gb,
            *err = sloppy_run2("*** Update File: example\n*** Begin File: example\n", NULL,
                               "*** Edit File: a.txt\n*** Find\n*** Update File: example\n*** Begin File: example\n*** Replace\n"
                               "*** Patch File: example\n*** Begin",
                               &ga, &gb);
        CHECK(!err && ga && !strcmp(ga, "*** Patch File: example\n*** Begin\n"), "literal headers: %s / %s", err ? err : "",
              ga ? ga : "");
        free(err), free(ga), free(gb);
    }
    static const char *const bad[] = {
        "*** Begin\n*** Find\na\n*** Replace\nb", "*** Patch File:\n*** Find\na\n*** Replace\nb", "*** Update File: a\n@@\n-old\n+new",
        "*** Update File: a\n*** Find\none\n*** Replace\ntwo\n@@\n-three\n+four",
        "*** Edit File: a\n*** Find\none\n*** Replace\ntwo\n*** Update File: b\n\n@@\n-x\n+y",
        "*** Update File: a\n*** Find\none\n*** Replace\ntwo\n*** Add File: b\n+new",
        "*** Begin File: a\n*** Find\nold\n*** Replace\nnew\n*** End\ntrailing body",
        "*** Update File: a\n*** Find\nold\n*** Replace\nnew\n*** Edit File: b",
        "*** Update File: a\n*** Find\nold\n*** Replace\nnew\n*** Edit File:\n*** Find\nx\n*** Replace\ny",
        "*** Patch File: a\n*** Find\nold\n*** Replace\nnew\n*** Insert After\nagain", "*** Input - File: a\n*** Find\n*** Replace\nnew",
    };
    for (size_t i = 0; i < ARRAY_LEN(bad); i++) {
        sloppy_sections_t secs = {0};
        char *err = NULL;
        CHECK(!sloppy_split_sections(bad[i], &secs, &err), "recovered payload must fail: %s", bad[i]);
        free(err);
        sloppy_sections_free(&secs);
    }
    sloppy_sections_t secs = {0};
    char *err = NULL;
    CHECK(sloppy_split_sections("Here is a patch:\n*** Update File: a\n*** Find\none\n*** Replace\ntwo", &secs, &err) && !secs.n,
          "prose stays prose");
    free(err);
    sloppy_sections_free(&secs);
}

/* ---- omp crates/edit/tests/sloppy_parse.rs, sloppy.rs, sloppy_range_safety.rs (v19.4.8) ---- */

/* parse_operations: one section's operations, strict (the first rejected operation fails it) */
static bool sl_ops(const char *input, const char *content, const char *path, sops_t *ops, char **err) {
    psection_t ps;
    serr_t e = {0};
    *err = NULL;
    memset(ops, 0, sizeof *ops);
    if (!sl_parse_section(input, content, path, false, &ps, &e)) {
        *err = e.msg;
        return false;
    }
    bool ok = !ps.rejected.n;
    if (ok) {
        *ops = ps.ops;
        memset(&ps.ops, 0, sizeof ps.ops);
    } else {
        *err = ps.rejected.v[0].err.msg;
        ps.rejected.v[0].err.msg = NULL;
    }
    sl_psection_free(&ps);
    return ok;
}

static char *sl_message(const char *input, const char *content) {
    sops_t ops;
    char *err;
    if (sl_ops(input, content, "a.ts", &ops, &err)) {
        sl_ops_free(&ops);
        return xstrdup("");
    }
    return err;
}

/* run a payload through pe_run against files a (a.ts) and b (b.ts) */
typedef struct {
    bool is_error;
    char *text, *a, *b;
    const char *kind;
} srun_t;

static srun_t sl_run(const char *path_a, const char *a, const char *path_b, const char *b, const char *input) {
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    if (a) write_file(cwd, path_a, a);
    if (b) write_file(cwd, path_b, b);
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(cwd, NULL);
    pe_result_t r;
    pe_run(PE_SLOPPY, args, &o, &r);
    srun_t out = {r.is_error, xstrdup(r.text ? r.text : ""), read_rel(cwd, path_a), path_b ? read_rel(cwd, path_b) : NULL,
                  r.error_kind};
    pe_result_free(&r);
    json_free(args);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
    return out;
}

static void srun_free(srun_t *r) {
    free(r->text);
    free(r->a);
    free(r->b);
}

/* sloppy_range_safety.rs apply(): a.txt before -> after, or a failure containing `reason` that leaves it unchanged */
static void range_case(const char *before, const char *body, const char *after, const char *reason) {
    char *in = xasprintf("*** Edit File: a.txt\n%s", body);
    srun_t r = sl_run("a.txt", before, NULL, NULL, in);
    if (reason) CHECK(r.is_error && strstr(r.text, reason) && str_eq(r.a, before), "%s: %s / %s", body, r.text, r.a);
    else CHECK(!r.is_error && str_eq(r.a, after), "%s: %s / [%s]", body, r.text, r.a ? r.a : "");
    srun_free(&r);
    free(in);
    passed++;
}

static bool explicit_text_is(const sop_t *o, const char *text) { return o->rw.kind == RW_EXPLICIT && str_eq(o->rw.text, text); }

static bool inline_is(const sop_t *o, const char *one) {
    return o->rw.kind == RW_INLINE && o->rw.repl.n == 1 && str_eq(o->rw.repl.v[0], one);
}

static void test_sloppy_upstream(void) {
    sops_t ops;
    char *err;
    /* parses_delimited_multi_file_bare_and_all_sections */
    {
        sloppy_sections_t secs;
        CHECK(sloppy_split_sections("*** edit file: src/config.ts\n*** find\nconst timeout = 1000;\n*** replace\nconst timeout "
                                    "= 5000;\n*** Edit File:\n*** Find\nconst retries = 3;\n*** Replace\nconst retries = 5;\n"
                                    "*** Edit File: src/catalog.ts all\n*** Find\nlogger.debug(\n*** Replace\nlogger.trace(",
                                    &secs, &err) &&
                  secs.n == 2 && str_eq(secs.v[0].path, "src/config.ts") && str_eq(secs.v[1].path, "src/catalog.ts"),
              "multi-file sections");
        if (secs.n == 2) {
            CHECK(sl_ops(secs.v[0].body, "const timeout = 1000;\nconst retries = 3;\n", "src/config.ts", &ops, &err) &&
                      ops.n == 2 && !ops.v[0].all && !ops.v[1].all,
                  "config ops: %s", err ? err : "");
            sl_ops_free(&ops);
            free(err);
            CHECK(sl_ops(secs.v[1].body, "logger.debug(a);\nlogger.debug(b);\n", "src/catalog.ts", &ops, &err) &&
                      ops.n == 1 && ops.v[0].all,
                  "catalog ops: %s", err ? err : "");
            sl_ops_free(&ops);
            free(err);
        }
        sloppy_sections_free(&secs);
    }
    /* accepts_begin_patch_and_trims_or_quotes_ambiguous_paths */
    {
        sloppy_sections_t secs;
        CHECK(sloppy_split_sections("*** Begin Patch\n*** Edit File: \" all \" all\n*** Find\nold\n*** Replace\nnew\n*** End Patch",
                                    &secs, &err) &&
                  secs.n == 1 && str_eq(secs.v[0].path, " all "),
              "quoted path");
        if (secs.n == 1) {
            CHECK(sl_ops(secs.v[0].body, "old\n", " all ", &ops, &err) && ops.n && ops.v[0].all, "quoted path all");
            sl_ops_free(&ops);
            free(err);
        }
        sloppy_sections_free(&secs);
    }
    /* headers_are_boundaries_only_when_the_whole_trimmed_line_is_recognized, old_xml_looking_lines_are_literal */
    CHECK(sl_ops("*** Edit File: src/a.ts\n*** Find\nold\n*** Replace trailing text\n<Replace>\nliteral\n*** Replace\nnew\n",
                 "old\n*** Replace trailing text\n<Replace>\nliteral\n", "src/a.ts", &ops, &err) &&
              str_eq(ops.v[0].pattern_text, "old\n*** Replace trailing text\n<Replace>\nliteral") &&
              explicit_text_is(&ops.v[0], "new"),
          "header boundaries: %s", err ? err : "");
    sl_ops_free(&ops);
    free(err);
    /* empty_put_deletes_before_next_find_edit_and_eof */
    static const char *const empty_puts[] = {
        "*** Edit File: a.ts\n*** Find\nold\n*** Replace\n*** Find\nkeep\n*** Replace\nkept",
        "*** Edit File: a.ts\n*** Find\nold\n*** Replace\n*** Edit File: b.ts\n*** Find\nother\n*** Replace\nnext",
        "*** Edit File: a.ts\n*** Find\nold\n*** Replace",
    };
    for (size_t i = 0; i < ARRAY_LEN(empty_puts); i++) {
        sloppy_sections_t secs;
        sloppy_split_sections(empty_puts[i], &secs, &err);
        CHECK(secs.n && sl_ops(secs.v[0].body, "old\nkeep\n", "a.ts", &ops, &err) && str_eq(ops.v[0].pattern_text, "old") &&
                  explicit_text_is(&ops.v[0], ""),
              "empty put %zu", i);
        sl_ops_free(&ops);
        free(err);
        sloppy_sections_free(&secs);
    }
    /* after_preserves_authored_blank_lines_without_a_terminal_phantom */
    CHECK(sl_ops("*** Edit File: a.ts\n*** Find\nanchor\n*** Insert After\n\ninserted\n\n*** Find\nnext\n*** Replace\nchanged",
                 "anchor\nnext\n", "a.ts", &ops, &err) &&
              ops.v[0].rw.kind == RW_INSERT && str_eq(ops.v[0].rw.text, "\ninserted\n\n") && ops.v[0].rw.at == AT_AFTER,
          "insert blank lines");
    sl_ops_free(&ops);
    free(err);
    /* returns_empty_without_a_pathful_leading_edit_header */
    {
        sloppy_sections_t secs;
        CHECK(sloppy_split_sections("*** Find\nold\n*** Replace\nnew", &secs, &err) && !secs.n, "no target");
        sloppy_sections_free(&secs);
        CHECK(sloppy_split_sections("*** Edit File:\n*** Find\nold", &secs, &err) && !secs.n, "no path");
        sloppy_sections_free(&secs);
    }
    /* a_second_operator_on_one_find_is_rejected_instead_of_discarding_the_staged_body */
    {
        sloppy_sections_t secs;
        CHECK(!sloppy_split_sections("*** Edit File: src/a.ts\n*** Find\nold\n*** Replace\nnew\n*** Insert After\nstaged\n", &secs,
                                     &err) &&
                  strstr(err, "*** Replace") && strstr(err, "*** Insert After"),
              "second operator: %s", err ? err : "");
        free(err);
    }
    /* a_plain_find_without_an_action_rejects_the_whole_call_before_writes */
    static const char *const finds[][2] = {
        {"*** Edit File: a.ts\n*** Find\nconst result = computeValue();\nreport(result);", "1 of 1"},
        {"*** Edit File: a.ts\n*** Find all\nconst result = computeValues();", "1 of 1"},
        {"*** Edit File: a.ts\n*** Find\nreport(result);\nreport(other);", "1 of 1"},
        {"*** Edit File: b.ts\n*** Find\none();\n*** Replace\ntwo();\n*** Edit File: a.ts\n*** Find\nconst result = computeValue();",
         "2 of 2"},
        {"*** Edit File: a.ts\n*** Find\nreport(result);\n*** Edit File: b.ts\n*** Find\none();\n*** Replace\ntwo();", "1 of 2"},
        {"*** Edit File: b.ts\n*** Find\none();\n*** Replace\ntwo();\n*** Edit File: a.ts\n*** Find\nreport(result);\n*** End Patch",
         "2 of 2"},
        {"*** Edit File: a.ts\n*** Find\nreport(result);\n*** End Patch\n*** Replace\nlog(result);\n*** End Patch", "1 of 1"},
    };
    const char *content = "const result = computeValue();\nreport(result);\n";
    for (size_t i = 0; i < ARRAY_LEN(finds); i++) {
        srun_t r = sl_run("a.ts", content, "b.ts", "one();\n", finds[i][0]);
        char *want = xasprintf("*** Find %s in this edit", finds[i][1]);
        CHECK(r.is_error && strstr(r.text, "Send one complete pair") && strstr(r.text, want) &&
                  !strstr(r.text, "computeValue") && !strstr(r.text, "report(") && str_eq(r.a, content) && str_eq(r.b, "one();\n"),
              "find without action %zu: %s", i, r.text);
        free(want);
        srun_free(&r);
    }
    /* a_stray_find_closed_by_end_patch_is_ignored_with_a_warning */
    static const char *const heads[] = {"*** Edit File: a.ts", "*** Begin Patch\n*** Update File: a.ts"};
    for (size_t i = 0; i < ARRAY_LEN(heads); i++) {
        char *in = xasprintf("%s\n*** Find\nreport(result);\n*** Replace\nlog(result);\n*** Find\nreport(other);\n*** End Patch",
                             heads[i]);
        srun_t r = sl_run("a.ts", content, NULL, NULL, in);
        CHECK(!r.is_error && str_eq(r.a, "const result = computeValue();\nlog(result);\n") &&
                  strstr(r.text, "Warnings:\nIgnored the last *** Find"),
              "stray closed find: %s", r.text);
        srun_free(&r);
        free(in);
    }
    /* a_find_without_an_action_is_dropped_alone_when_its_file_has_other_operations */
    static const char *const dropped[][2] = {
        {"*** Edit File: a.ts\n*** Find\nreport(other);\n*** Find\nreport(result);\n*** Replace\nlog(result);", "1 of 2"},
        {"*** Edit File: a.ts\n*** Find\n*** Find\nreport(result);\n*** Replace\nlog(result);", "1 of 2"},
        {"*** Edit File: a.ts\n*** Find\nreport(result);\n*** Replace\nlog(result);\n*** Find\nreport(other);", "2 of 2"},
    };
    for (size_t i = 0; i < ARRAY_LEN(dropped); i++) {
        srun_t r = sl_run("a.ts", content, NULL, NULL, dropped[i][0]);
        char *want = xasprintf("Ignored *** Find %s: it has no *** Replace", dropped[i][1]);
        CHECK(!r.is_error && str_eq(r.a, "const result = computeValue();\nlog(result);\n") && strstr(r.text, want),
              "dropped find %zu: %s", i, r.text);
        free(want);
        srun_free(&r);
    }
    /* an_incomplete_find_is_dropped_by_normalization_and_kept_by_inline_extraction */
    {
        const char *in = "*** Edit File: a.ts\n*** Find\nold\n*** Replace\nnew\n*** Find\ncontext";
        sloppy_sections_t secs;
        CHECK(sloppy_split_sections(in, &secs, &err) && secs.n && secs.v[0].warnings.n &&
                  str_starts(secs.v[0].warnings.v[0], "Ignored *** Find 2 of 2"),
              "incomplete find warning");
        sloppy_sections_free(&secs);
        sloppy_regions_t regs;
        sloppy_inline_regions(in, &regs);
        CHECK(regs.n == 1 && str_eq(regs.v[0].payload, in), "incomplete find region");
        sloppy_regions_free(&regs);
    }
    /* an_embedded_edit_stays_one_operation_across_both_normalization_passes */
    {
        sloppy_sections_t secs;
        sloppy_split_sections("*** Edit File: a.ts\n*** Find all\nbefore\n«\nvalue = ⟪1│2⟫", &secs, &err);
        CHECK(secs.n && sl_ops(secs.v[0].body, "before\n«\nvalue = 1\n", "a.ts", &ops, &err) && ops.n == 1 && ops.v[0].all &&
                  str_eq(ops.v[0].pattern_text, "before\n«\nvalue = ⟪1⟫") && inline_is(&ops.v[0], "2"),
              "embedded edit");
        sl_ops_free(&ops);
        free(err);
        sloppy_sections_free(&secs);
    }
    /* block_selectors_and_replacements_round_trip_as_literal_data */
    {
        const char *selector = "  fn open(arg: \"»1 …\"): {  ", *replacement = "«\n»9\n＋literal\n…\n";
        char *in = xasprintf("*** Edit File: a.ts\n*** Replace Block: %s\n%s\n", selector, replacement);
        sloppy_sections_t secs;
        sloppy_split_sections(in, &secs, &err);
        CHECK(secs.n && sl_ops(secs.v[0].body, "", "a.ts", &ops, &err) && ops.n == 1 && ops.v[0].block && !ops.v[0].all &&
                  str_eq(ops.v[0].pattern_text, selector) && explicit_text_is(&ops.v[0], replacement),
              "block round trip: %s", err ? err : "");
        if (ops.n == 1) {
            char *payload = sl_operation_payload(&ops.v[0], "a.ts", true, "ignore fuzzy suggestions");
            sops_t again;
            CHECK(sl_ops(payload, "", "a.ts", &again, &err) && again.n == 1 && str_eq(again.v[0].pattern_text, selector) &&
                      explicit_text_is(&again.v[0], replacement) && again.v[0].block,
                  "block payload round trip: %s", payload);
            sl_ops_free(&again);
            free(payload);
        }
        sl_ops_free(&ops);
        free(err);
        sloppy_sections_free(&secs);
        free(in);
    }
    /* block_moves_link_to_the_cut_operation_without_copying_its_selector */
    static const char *const pastes[] = {"Paste Before", "Paste After"};
    for (size_t i = 0; i < 2; i++) {
        char *in = xasprintf("*** Edit File: a.ts\n*** Find all\nold\n*** Replace\nnew\n*** Cut Block: function first\n*** %s "
                             "Block: function last\n*** Delete Block: function unused\n",
                             pastes[i]);
        CHECK(sl_ops(in, "old\n", "a.ts", &ops, &err) && ops.n == 4 && ops.v[0].all && !ops.v[0].block &&
                  ops.v[1].block && ops.v[1].rw.kind == RW_CUT && ops.v[2].rw.kind == RW_PASTE && ops.v[2].rw.cut == 2 &&
                  ops.v[2].rw.at == (i ? AT_AFTER : AT_BEFORE) && explicit_text_is(&ops.v[3], ""),
              "block move ops: %s", err ? err : "");
        if (ops.n == 4) {
            char *p3 = sl_operation_payload(&ops.v[3], "a.ts", false, NULL);
            CHECK(str_eq(p3, "*** Edit File: a.ts\n*** Delete Block: function unused\n"), "delete payload: %s", p3);
            free(p3);
        }
        sl_ops_free(&ops);
        free(err);
        free(in);
    }
    /* a_rejected_cut_does_not_leave_an_earlier_cut_available_to_paste (omp bcbdf90c9f) */
    static const char *const rejected_cuts[] = {
        "*** Cut Block: function second()\nnot a selector continuation",
        "*** Find\n*** Cut",
        "*** Find all\nfunction second() {}\n*** Cut",
    };
    for (size_t i = 0; i < ARRAY_LEN(rejected_cuts); i++) {
        char *in = xasprintf("*** Edit File: a.ts\n*** Cut Block: function first()\n*** Find\nconst mark = 1;\n*** "
                             "Replace\nconst mark = 2;\n%s\n*** Paste After Block: function last()\n",
                             rejected_cuts[i]);
        srun_t r = sl_run("a.ts", "function first() {}\nfunction second() {}\nfunction last() {}\nconst mark = 1;\n", NULL,
                          NULL, in);
        CHECK(!r.is_error &&
                  str_eq(r.a, "function first() {}\nfunction second() {}\nfunction last() {}\nconst mark = 2;\n") &&
                  strstr(r.text, "nothing is cut"),
              "%s: %s / %s", rejected_cuts[i], r.text, r.a);
        srun_free(&r);
        free(in);
    }
    /* block_insertions_and_continued_selectors_render_copy_ready_payloads (omp 2fac175c4d) */
    {
        const char *docs = "/**\n * Keep.\n */\nfunction keep() {}\n/**\n * Drop.\n */\nfunction drop() {}\n";
        CHECK(sl_ops("*** Edit File: a.ts\n*** Insert After Block: function keep() {}\nnext();\n*** Delete Block: /**\n * "
                     "Drop.\n",
                     docs, "a.ts", &ops, &err) &&
                  ops.n == 2 && ops.v[0].block && ops.v[0].rw.kind == RW_INSERT && str_eq(ops.v[0].rw.text, "next();\n") &&
                  ops.v[0].rw.at == AT_AFTER && ops.v[1].block && str_eq(ops.v[1].pattern_text, "/**\n * Drop.") &&
                  explicit_text_is(&ops.v[1], ""),
              "insert block ops: %s", err ? err : "");
        if (ops.n == 2) {
            sb_t rendered = SB_INIT;
            for (size_t i = 0; i < ops.n; i++) {
                char *p = sl_operation_payload(&ops.v[i], "a.ts", false, NULL);
                sb_append(&rendered, p);
                free(p);
            }
            sops_t again;
            char *e2 = NULL;
            CHECK(sl_ops(sb_cstr(&rendered), docs, "a.ts", &again, &e2) && again.n == 2 && again.v[0].block &&
                      again.v[0].rw.kind == RW_INSERT && str_eq(again.v[0].rw.text, "next();\n") &&
                      again.v[0].rw.at == AT_AFTER && str_eq(again.v[1].pattern_text, "/**\n * Drop.") &&
                      explicit_text_is(&again.v[1], ""),
                  "insert block payloads: %s / %s", sb_cstr(&rendered), e2 ? e2 : "");
            sl_ops_free(&again);
            free(e2);
            sb_free(&rendered);
        }
        sl_ops_free(&ops);
        free(err);
    }
    /* a_structural_header_requires_a_supported_action_and_one_literal_selector */
    static const char *const structural[][2] = {
        {"*** Block\nfunction first", "standalone *** Block"},
        {"*** Block\nfirst\n*** Replace\nnew", "standalone *** Block"},
        {"*** Delete Block:  \t", "nonblank opening-line prefix"},
        {"*** Replace Block first\nnew", "colon"},
        {"*** Insert Block: first\nnew", "for insertion use *** Find"},
        {"*** Replace Block: first\nnew\n*** Insert After\nnew", "already names its action"},
        {"*** Replace Block: first\n*** Replace\nnew\n*** Replace\nnewer", "already names its action"},
    };
    for (size_t i = 0; i < ARRAY_LEN(structural); i++) {
        char *in = xasprintf("*** Edit File: a.ts\n%s", structural[i][0]);
        char *m = sl_message(in, "");
        CHECK(strstr(m, structural[i][1]), "structural %s: %s", structural[i][0], m);
        free(m);
        free(in);
    }
    static const char *const actions[] = {"Cut", "Paste Before", "Paste After", "Delete", "Replace"};
    for (size_t i = 0; i < ARRAY_LEN(actions); i++) {
        char *in = xasprintf("*** Edit File: a.ts all\n*** %s Block: function first", actions[i]);
        char *m = sl_message(in, "");
        CHECK(strstr(m, "drop all"), "%s with all: %s", actions[i], m);
        free(m);
        free(in);
        if (i == 4) continue;
        in = xasprintf("*** Edit File: a.ts\n*** %s Block: function first\nstray", actions[i]);
        m = sl_message(in, "");
        char *want = xasprintf("Invalid block edit: *** %s Block takes no body. Start the next operation with a new header.",
                               actions[i]);
        CHECK(str_eq(m, want), "%s body: %s", actions[i], m);
        char *text = xasprintf("Before.\n%s\n*** End Patch\nAfter.", in);
        sloppy_regions_t regs;
        sloppy_inline_regions(text, &regs);
        CHECK(regs.n == 1 && str_eq(regs.v[0].payload, in), "%s body region", actions[i]);
        sloppy_regions_free(&regs);
        free(text);
        free(want);
        free(m);
        free(in);
    }
    /* incomplete_block_replacement_never_becomes_a_deletion */
    {
        const char *before = "alpha\nfunction keep() {\n  beta();\n}\n";
        const char *in = "*** Edit File: a.ts\n*** Find\nalpha\n*** Replace\nALPHA\n*** Replace Block: function keep";
        srun_t r = sl_run("a.ts", before, NULL, NULL, in);
        CHECK(r.is_error && strstr(r.text, "*** Replace Block needs a nonempty replacement body") && str_eq(r.a, before),
              "incomplete block replacement: %s", r.text);
        srun_free(&r);
        sloppy_regions_t regs;
        sloppy_inline_regions(in, &regs);
        CHECK(regs.n == 1 && str_eq(regs.v[0].payload, in), "incomplete block region");
        sloppy_regions_free(&regs);
    }
    /* truncated_register_rewrite_returns_a_parseable_all_match_skeleton */
    {
        char *m = sl_message("«*\nenwlineIndex\n»1", "const first = enwlineIndex;\n");
        const char *start = strstr(m, "*** Edit File:");
        CHECK(start, "skeleton: %s", m);
        if (start) {
            char *completed = str_replace(start, "{final text}", "newlineIndex");
            sloppy_sections_t secs;
            sloppy_split_sections(completed, &secs, &err);
            CHECK(secs.n && sl_ops(secs.v[0].body, "const first = enwlineIndex;\n", "a.ts", &ops, &err) && ops.n == 1 &&
                      ops.v[0].all && str_eq(ops.v[0].pattern_text, "enwlineIndex"),
                  "skeleton parses: %s", completed);
            sl_ops_free(&ops);
            free(err);
            sloppy_sections_free(&secs);
            free(completed);
        }
        free(m);
    }
    /* rejects_a_numbered_internal_opener, rejects_malformed_markers_and_register_references */
    static const char *const malformed[] = {
        "«2\nreturn value;\n»\nreturn nextValue;", "«\nconst ⟪value│next\n»\nnext", "«\nconst ⟪value│next⟫⟫\n»\nnext",
        "«\nconst value = oldValue;\n»2 extra", "«\nconst first = oldFirst;\n»\n»1",
        "«\nconst first = oldFirst;\n»\n»2\n«\nconst second = oldSecond;\n»", "«\n»1\n»\nnext",
    };
    for (size_t i = 0; i < ARRAY_LEN(malformed); i++) {
        bool ok = sl_ops(malformed[i], "const value = oldValue;\nconst first = oldFirst;\nconst second = oldSecond;\n", "a.ts",
                         &ops, &err);
        CHECK(!ok, "malformed must fail: %s", malformed[i]);
        sl_ops_free(&ops);
        free(err);
    }
    /* parses_marker_add_runs_as_inline_insertions_without_consuming_the_next_anchor_twice */
    CHECK(sl_ops("«\nfirst();\n＋added();\nlast();", "first();\nlast();\n", "a.ts", &ops, &err) && ops.n == 1 &&
              inline_is(&ops.v[0], "added();\n") && str_eq(ops.v[0].pattern_text, "first();\n⟪⟫last();"),
          "marker add run");
    sl_ops_free(&ops);
    free(err);
    /* recovers_a_rewrite_written_as_a_selection_directive_list */
    CHECK(sl_ops("«\nconst value = oldValue;\n»\n⟪oldValue│newValue⟫", "const value = oldValue;\n", "a.ts", &ops, &err) &&
              ops.n == 1 && inline_is(&ops.v[0], "newValue"),
          "directive list");
    sl_ops_free(&ops);
    free(err);
    /* recovers_a_stray_close_typed_as_an_inline_divider */
    CHECK(sl_ops("«\nconst ⟪old⟫new⟫;", "const old;\n", "a.ts", &ops, &err) && str_eq(ops.v[0].pattern_text, "const ⟪old⟫;") &&
              inline_is(&ops.v[0], "new"),
          "stray close divider");
    sl_ops_free(&ops);
    free(err);
    /* auto_splits_a_uniquely_matching_match_prefix_from_an_omitted_separator */
    CHECK(sl_ops("«\nconst value = oldValue;\nconst value = newValue;", "const value = oldValue;\nreport(value);\n", "a.ts", &ops,
                 &err) &&
              str_eq(ops.v[0].pattern_text, "const value = oldValue;") && explicit_text_is(&ops.v[0], "const value = newValue;"),
          "missing separator");
    sl_ops_free(&ops);
    free(err);
    /* recovers_guillemets_used_as_brackets_around_old_and_new_blocks */
    CHECK(sl_ops("«\nconst first = old;\n»\n«\nconst first = new;\n»", "const first = old;\n", "a.ts", &ops, &err) && ops.n == 1 &&
              str_eq(ops.v[0].pattern_text, "const first = old;") && explicit_text_is(&ops.v[0], "const first = new;"),
          "bracket pairs");
    sl_ops_free(&ops);
    free(err);
    /* drops_a_copied_more_lines_notice_like_the_other_read_notices */
    static const char *const notices[] = {
        "[Showing lines 1-2 of 8. Use :3 to continue]",
        "[6 more lines in file. Use :3 to continue]",
        "[6 more lines in notebook. Use :3 to continue]",
        "[6 more lines in archive entry. Use :3 to continue]",
        "[6 more lines in artifact. Use https://omp.sh/a:3 to continue]",
        "[More lines in artifact (1.2 MB total; not scanned to EOF). Use https://omp.sh/a:3 to continue]",
        "[…6ln elided; re-read needed ranges with a.txt:3-8]",
    };
    for (size_t i = 0; i < ARRAY_LEN(notices); i++) {
        char *in = xasprintf("*** Edit File: a.txt\n*** Find\nkeep a\nkeep b\n%s\n*** Replace\nkeep a\nchanged b\n%s", notices[i],
                             notices[i]);
        CHECK(sl_ops(in, "keep a\nkeep b\n", "a.ts", &ops, &err) && str_eq(ops.v[0].pattern_text, "keep a\nkeep b") &&
                  explicit_text_is(&ops.v[0], "keep a\nchanged b"),
              "notice dropped: %s (%s)", notices[i], err ? err : "");
        sl_ops_free(&ops);
        free(err);
        free(in);
    }
    /* keeps_content_that_only_resembles_a_more_lines_notice */
    static const char *const lookalikes[] = {"[3 more lines in the appendix]", "[More lines in artifact]"};
    for (size_t i = 0; i < ARRAY_LEN(lookalikes); i++) {
        char *in = xasprintf("*** Edit File: a.txt\n*** Find\nkeep a\n%s\n*** Replace\nkeep b\n%s", lookalikes[i], lookalikes[i]);
        char *c = xasprintf("keep a\n%s\n", lookalikes[i]);
        char *wp = xasprintf("keep a\n%s", lookalikes[i]), *wr = xasprintf("keep b\n%s", lookalikes[i]);
        CHECK(sl_ops(in, c, "a.ts", &ops, &err) && str_eq(ops.v[0].pattern_text, wp) && explicit_text_is(&ops.v[0], wr),
              "lookalike kept: %s", lookalikes[i]);
        sl_ops_free(&ops);
        free(err);
        free(in);
        free(c);
        free(wp);
        free(wr);
    }
    /* sloppy.rs: insertion placement, line endings, literal bodies, ambiguity */
    static const char *const eol[][2] = {
        {"anchor\nnext\n", "anchor\nadded\nnext\n"}, {"anchor\n", "anchor\nadded\n"}, {"anchor", "anchor\nadded"}};
    for (size_t i = 0; i < ARRAY_LEN(eol); i++) {
        srun_t r = sl_run("a.txt", eol[i][0], NULL, NULL, "*** Edit File: a.txt\n*** Find\nanchor\n*** Insert After\nadded\n");
        CHECK(!r.is_error && str_eq(r.a, eol[i][1]), "after eol %zu: %s / %s", i, r.text, r.a);
        srun_free(&r);
    }
    {
        srun_t r = sl_run("a.txt", "function run() {\n\tfirst(😀);  \n\tsecond();\t\n}\nnext();\n", NULL, NULL,
                          "*** Edit File: a.txt\n*** Find\nfunction run() {\n…\n    second();\n*** Insert After\n\tthird();\n");
        CHECK(!r.is_error && str_eq(r.a, "function run() {\n\tfirst(😀);  \n\tsecond();\t\n\tthird();\n}\nnext();\n"),
              "after lenient gap: %s / %s", r.text, r.a);
        srun_free(&r);
        const char *ins = "\n\t+literal <a> & \"b\"\n…\n»1\n*** End Patch\n＋kept\n\n";
        char *in = xasprintf("*** Edit File: a.txt\n*** Find\nanchor\n*** Insert After\n%s", ins);
        r = sl_run("a.txt", "anchor\n\nnext\n", NULL, NULL, in);
        char *want = xasprintf("anchor\n%s\nnext\n", ins);
        CHECK(!r.is_error && str_eq(r.a, want), "literal insertion: %s / %s", r.text, r.a);
        srun_free(&r);
        free(want);
        free(in);
        r = sl_run("a.txt", "item\nitem\n", NULL, NULL, "*** Edit File: a.txt\n*** Find\nitem\n*** Insert After\nitem\n");
        CHECK(r.is_error && strstr(r.text, "ambiguous") && str_eq(r.a, "item\nitem\n"), "ambiguous insert: %s", r.text);
        srun_free(&r);
        r = sl_run("a.txt", "item\nitem\n", NULL, NULL, "*** Edit File: a.txt\n*** Find all\nitem\n*** Insert After\nitem\n");
        CHECK(!r.is_error && str_eq(r.a, "item\nitem\nitem\nitem\n"), "all insert: %s", r.text);
        srun_free(&r);
    }
    static const char *const closers[] = {"*** End Patch", "*** End Patch\n```\n", "*** End Patch\n\n"};
    for (size_t i = 0; i < ARRAY_LEN(closers); i++) {
        char *in = xasprintf("*** Begin Patch\n*** Edit File: a.txt\n*** Find\n  case 'b':\n*** Insert Before\n    break;\n%s",
                             closers[i]);
        srun_t r = sl_run("a.txt", "  case 'a':\n  case 'b':\n", NULL, NULL, in);
        CHECK(!r.is_error && str_eq(r.a, "  case 'a':\n    break;\n  case 'b':\n"), "wrapped insert %zu: %s", i, r.text);
        srun_free(&r);
        free(in);
    }
    /* no_match_correction_resends_verbatim */
    {
        const char *before = "const RUNNER = compute(1);\nkeep();\n";
        srun_t r = sl_run("a.txt", before, NULL, NULL,
                          "*** Edit File: a.txt\n*** Find\nconst RUNNER = computeValue(1);\n*** Replace\nconst RUNNER = compute(2);\n");
        const char *copy = r.is_error ? strstr(r.text, "*** Edit File: a.txt") : NULL;
        CHECK(copy, "correction offered: %s", r.text);
        if (copy) {
            srun_t r2 = sl_run("a.txt", before, NULL, NULL, copy);
            CHECK(!r2.is_error && str_eq(r2.a, "const RUNNER = compute(2);\nkeep();\n"), "correction applies: %s", r2.text);
            srun_free(&r2);
        }
        srun_free(&r);
    }
    /* no_op_recovery_respects_utf8_boundaries_in_source_and_replacement */
    static const char *const noops[][2] = {{"abcdefgh\n══════\n", "abcdefgh"},
                                           {"══════\nabcdefgh\n", "abcdefgh"},
                                           {"0123456789\nabcdefgh😀\n", "abcdefgh😀"},
                                           {"😀abcdefgh\n0123456789\n", "😀abcdefgh"}};
    for (size_t i = 0; i < ARRAY_LEN(noops); i++) {
        char *in = xasprintf("*** Edit File: a.txt\n*** Find\n%s\n*** Replace\n%s\n", noops[i][1], noops[i][1]);
        srun_t r = sl_run("a.txt", noops[i][0], NULL, NULL, in);
        CHECK(r.is_error && str_eq(r.kind, "no_change") && str_eq(r.a, noops[i][0]), "no-op %zu: %s (%s)", i, r.text,
              r.kind ? r.kind : "");
        srun_free(&r);
        free(in);
    }
    {
        srun_t r = sl_run("a.txt", "abcabcabc\n", NULL, NULL, "*** Edit File: a.txt\nabcabc");
        CHECK(r.is_error && strstr(r.text, "ambiguous") && str_eq(r.a, "abcabcabc\n"), "overlapping desired: %s", r.text);
        srun_free(&r);
        r = sl_run("a.txt", "ab戸cd\n", NULL, NULL, "*** Edit File: a.txt\n*** Find\nwxyz\n*** Replace\nnew();\n");
        CHECK(r.is_error && strstr(r.text, "did not match"), "cjk miss: %s", r.text);
        srun_free(&r);
        r = sl_run("a.txt", "d", NULL, NULL, "*** Edit File: a.txt\n*** Find\n⟫⟪⟫d⟪\n*** Replace\n戸");
        CHECK(r.is_error && str_eq(r.a, "d"), "overlapping spans: %s", r.text);
        srun_free(&r);
    }
    /* escalates_the_third_identical_no_op_with_stop_guidance (the session store counts per payload) */
    {
        const char *noop_content = "const a = current;\nconst b = current;\n";
        const char *noop_input = "«\nconst a = current;\n»\nconst a = current;\n«\nconst b = current;\n»\nconst b = current;";
        edit_store_t store_v;
        edit_store_init(&store_v);
        edit_store_t *store = &store_v;
        for (int attempt = 1; attempt <= 3; attempt++) {
            strvec_t notes = {0};
            char *out = NULL, *e = NULL;
            const char *kind = NULL;
            sloppy_outcome_t oc = sloppy_apply(noop_content, noop_input, "noop.ts", store, "/tmp/noop.ts", false, &notes, &out, &e, &kind);
            CHECK(oc == SLOPPY_UNCHANGED, "no-op must change nothing");
            if (attempt < 3)
                CHECK(e && strstr(e, "Operation 1 makes no change to noop.ts.") && strstr(e, "Operation 2 makes no change to noop.ts."),
                      "attempt %d: %s", attempt, e ? e : "");
            else CHECK(e && strstr(e, "STOP: identical no-op repeated 3 times for noop.ts."), "attempt 3: %s", e ? e : "");
            free(e);
            free(out);
            strvec_free(&notes);
        }
        edit_store_free(store);
    }
    /* sloppy_range_safety.rs */
    {
        const char *body = "*** Find\n * Explain the lookup.\n*** Replace\n * Describe the cache.\n";
        const char *inl = "\t/** Explain the lookup. */\n\t#lookup() {\n\t\treturn read();\n\t}\n";
        range_case(inl, body, NULL, "did not match");
        range_case("/**\n * Explain the lookup.\n */\n", body, "/**\n * Describe the cache.\n */\n", NULL);
        range_case(inl, "*** Find\n/** Explain the lookup. */\n*** Replace\n/** Describe the cache. */\n",
                   "\t/** Describe the cache. */\n\t#lookup() {\n\t\treturn read();\n\t}\n", NULL);
        srun_t r = sl_run("a.ts",
                          "class Table {\n\t/** Reads an entry. */\n\t#lookup(\n\t\tkey: string,\n\t) {\n\t\treturn "
                          "this.old[key];\n\t}\n}\n",
                          NULL, NULL,
                          "*** Edit File: a.ts\n*** Replace Block: #lookup(\n\t#lookup(\n\t\tkey: string,\n\t) {\n\t\treturn "
                          "this.entries[key];\n\t}\n");
        CHECK(!r.is_error && str_eq(r.a, "class Table {\n\t/** Reads an entry. */\n\t#lookup(\n\t\tkey: string,\n\t) {\n\t\treturn "
                                         "this.entries[key];\n\t}\n}\n"),
              "private method block: %s / %s", r.text, r.a);
        srun_free(&r);
        const char *sb = "*** Find\nif (ready) {\n…\n}\n*** Replace\nchanged\n";
        range_case("if (ready) {\n  work();\n} else {\n", sb, NULL, "did not match");
        range_case("if (ready) {\n  nested {\n  }\n", sb, NULL, "did not match");
        range_case("if (ready) {\n…\n} else {\n", sb, NULL, "did not match");
        range_case("head\n  label café😀\n    body\n  stop\ntail\n", "*** Find\nlabel café😀\n…\nstop\n*** Replace\ndone\n",
                   "head\n  done\ntail\n", NULL);
        const char *db = "*** Find\nblock {\n…\n}\n*** Replace\n";
        range_case("block {\n  a\n}\nblock {\n  a\n}\n", db, "block {\n  a\n}\n", NULL);
        range_case("block {\n  a\n}\nblock {\n a\n}\n", db, NULL, "ambiguous");
        range_case("head\n\nblock {\n a\n}\n\nblock {\n a\n}\ntail\n", db, NULL, "ambiguous");
        range_case("_id idx $id\n", "*** Find all\nid\n*** Replace\nkey\n", NULL, "found 0 matches");
        range_case("_id idx $id id\n", "*** Find all\nid\n*** Replace\nkey\n", "_id idx $id key\n", NULL);
        range_case("idx\n", "*** Find\nid\n*** Replace\nkey\n", "keyx\n", NULL);
        range_case("xa.b a.bc\n", "*** Find all\na.b\n*** Replace\ny\n", "xy yc\n", NULL);
    }
    /* Block selectors in indentation and Markdown files (results checked against omp 19.4.0) */
    {
        srun_t r = sl_run("g6.py", "import os\n\ndef f(x):\n    if x:\n        return 1\n    return 2\n\ndef g():\n    pass\n", NULL,
                          NULL, "*** Edit File: g6.py\n*** Delete Block: def f(\n");
        CHECK(!r.is_error && str_eq(r.a, "import os\n\ndef g():\n    pass\n"), "python block: %s / %s", r.text, r.a);
        srun_free(&r);
        r = sl_run("g17.md", "# Title\n\nintro\n\n## Section\n\nbody text\n\n## Other\n\nmore\n", NULL, NULL,
                   "*** Edit File: g17.md\n*** Delete Block: ## Section\n");
        CHECK(!r.is_error && str_eq(r.a, "# Title\n\nintro\n\n## Other\n\nmore\n"), "markdown block: %s / %s", r.text, r.a);
        srun_free(&r);
        r = sl_run("a.txt", "if (a) {\n  b();\n}\n", NULL, NULL, "*** Edit File: a.txt\n*** Delete Block: if (a)\n");
        CHECK(r.is_error && strstr(r.text, "block operations need a syntax grammar, and a.txt has none"), "no language: %s",
              r.text);
        srun_free(&r);
    }
    /* normalize_text maps spans across astral characters */
    {
        ntext_t n;
        const char *src = "😀 const oldValue = 1;";
        sl_ntext(&n, src);
        const char *f = strstr(n.text, "oldValue");
        size_t at = f ? (size_t)(f - n.text) : 0;
        CHECK(f && n.ends[at + 7] - n.starts[at] == 8 && !strncmp(src + n.starts[at], "oldValue", 8), "astral spans");
        sl_ntext_free(&n);
    }
    passed++;
}

static void test_parser_errors(void) {
    expect_error(PE_APPLY_PATCH, "bad", "The first line of the patch must be '*** Begin Patch'");
    expect_error(PE_APPLY_PATCH, "*** Begin Patch\nbad", "The last line of the patch must be '*** End Patch'");
    expect_error(PE_APPLY_PATCH, "*** Begin Patch\n*** Update File: test.py\n*** End Patch",
                 "Line 3: Update file hunk for path 'test.py' is empty");
    expect_error(PE_APPLY_PATCH, "*** Begin Patch\n*** End Patch", "No files were modified.");
    expect_error(PE_APPLY_PATCH, "*** Begin Patch\n*** Frobnicate File: x\n*** End Patch",
                 "Line 2: '*** Frobnicate File: x' is not a valid hunk header. Valid hunk headers: '*** Add File: {path}', "
                 "'*** Delete File: {path}', '*** Update File: {path}'");
    expect_error(PE_SLOPPY, "just text", "Missing file target: start the payload with *** Edit File: relative/path.ts.");
}

/* omp pi-edit path_policy.rs tests: generated names and leading comments only */
static void expect_marker(const char *display, const char *head, const char *marker) {
    char *m = pe_auto_generated_message(display, head, strlen(head));
    if (!marker) {
        CHECK(!m, "%s: unexpected refusal: %s", display, m);
    } else {
        char *want = xasprintf("detected marker: \"%s\"", marker);
        CHECK(m && strstr(m, want), "%s: expected %s, got %s", display, want, m ? m : "(none)");
        CHECK(m && str_starts(m, "Cannot modify auto-generated file: ") && strstr(m, display), "%s: bad message head", display);
        free(want);
    }
    free(m);
    passed++;
}

static void test_auto_generated(void) {
    expect_marker("foo.pb.go", "", "foo.pb.go");
    expect_marker("a/b/zz_generated.deepcopy.go", "package v1\n", "zz_generated.deepcopy.go");
    expect_marker("a\\b\\m_pb2_grpc.py", "", "m_pb2_grpc.py");
    expect_marker("x.mocks.ts", "", "x.mocks.ts");
    expect_marker("foo.go", "// Code generated by protoc. DO NOT EDIT.\npackage foo", "Code generated by protoc.");
    expect_marker("foo.go", "package foo\n// @generated", NULL);
    expect_marker("guard.txt", "// @generated", NULL);
    expect_marker("generated.ts", "", NULL);
    expect_marker("internal/generated.go", "package organizations\n\nfunc Build() {}\n", NULL);
    expect_marker("generated.go", "// Code generated from schema.graphql; DO NOT EDIT.\n\npackage api\n",
                  "Code generated from schema.graphql; DO NOT EDIT");
    expect_marker("api.openapi.json", "{\"openapi\":\"3.1.0\"}", NULL);
    /* comment styles, shebang, BOM, block comments, and the case-insensitive extension */
    expect_marker("run.sh", "#!/bin/sh\n# @generated\necho\n", "@generated");
    expect_marker("run.sh", "#!/bin/sh\necho\n# @generated\n", NULL);
    expect_marker("q.sql", "-- generated by sqlc\nselect 1;\n", "generated by sqlc");
    expect_marker("p.html", "<!--\n this file was automatically generated\n-->\n", "this file was automatically generated");
    expect_marker("b.c", "/*\n * @generated\n */\nint a;\n", "@generated");
    expect_marker("b.C", "// @generated\n", "@generated");
    expect_marker("b.c", "\xEF\xBB\xBF// @generated\n", "@generated");
    expect_marker("Makefile", "# @generated\n", "@generated");
    expect_marker(".env", "# @generated\n", NULL);
    expect_marker("b.c", "// generated by hand\n", NULL);
    /* only the first 1024 bytes count */
    sb_t big = SB_INIT;
    for (int i = 0; i < 200; i++) sb_append(&big, "// padding....\n");
    sb_append(&big, "// @generated\n");
    expect_marker("b.c", sb_cstr(&big), NULL);
    sb_free(&big);
    /* the file variant: unreadable targets and directories are editable */
    char *m = pe_auto_generated_file_message("/nonexistent/foo.pb.go", "foo.pb.go");
    CHECK(!m, "missing file must not be refused");
    free(m);
    m = pe_auto_generated_file_message("/", "foo.pb.go");
    CHECK(!m, "directory must not be refused");
    free(m);
}

/* omp pi-edit tests/sloppy_parse.rs */
static void expect_region(const char *text, size_t n, const char *payload, size_t start, size_t end) {
    sloppy_regions_t r;
    sloppy_inline_regions(text, &r);
    CHECK(r.n == n, "regions: %zu, expected %zu for: %s", r.n, n, text);
    if (n && r.n) {
        CHECK(str_eq(r.v[0].payload, payload), "payload: %s", r.v[0].payload);
        CHECK(r.v[0].start == start && r.v[0].end == end, "span %zu..%zu, expected %zu..%zu", r.v[0].start, r.v[0].end, start, end);
    }
    sloppy_regions_free(&r);
    passed++;
}

#define SLOPPY_PAYLOAD "*** Edit File: src/a.ts\n*** Find\nold();\n*** Replace\nnew();"

static void test_inline_regions(void) {
    /* *** End Patch is an explicit prose boundary and stays in the text */
    expect_region("Before.\n" SLOPPY_PAYLOAD "\n*** End Patch\nAfter.", 1, SLOPPY_PAYLOAD, 8, 8 + strlen(SLOPPY_PAYLOAD) + 1);
    /* no boundary: runs to EOF */
    expect_region("Before.\n" SLOPPY_PAYLOAD, 1, SLOPPY_PAYLOAD, 8, 8 + strlen(SLOPPY_PAYLOAD));
    /* quoted in a markdown fence */
    expect_region("```text\n*** Edit File: src/a.ts\n*** Find\nold\n*** Replace\nnew\n```", 0, "", 0, 0);
    /* a header without a path, and prose that only mentions the syntax */
    expect_region("*** Edit File:\n*** Find\nold\n*** Replace\nnew", 0, "", 0, 0);
    expect_region("Use *** Edit File: a.ts to edit.", 0, "", 0, 0);
    /* an opener followed by prose carries no sections */
    expect_region("*** Edit File: a.ts\nThen prose.", 0, "", 0, 0);
    /* conflicting operators are the pipeline's to report */
    const char *conflict = "*** Edit File: src/a.ts\n*** Find\nold\n*** Insert Before\nstaged\n*** Replace\nnew";
    char *t = xasprintf("Before.\n%s\n*** End Patch\nAfter.", conflict);
    expect_region(t, 1, conflict, 8, 8 + strlen(conflict) + 1);
    free(t);
    /* two regions */
    sloppy_regions_t r;
    sloppy_inline_regions("A\n*** Edit File: a.ts\n*** Find\none();\n*** Replace\ntwo();\n*** End Patch\nB\n"
                          "*** Edit File: b.ts\n*** Find\nred();\n*** Replace\nblue();",
                          &r);
    CHECK(r.n == 2 && str_eq(r.v[1].payload, "*** Edit File: b.ts\n*** Find\nred();\n*** Replace\nblue();"), "two regions: %zu", r.n);
    sloppy_regions_free(&r);
}

/* omp coding-agent test/session/inline-edit-recovery.test.ts */
static json_t *assistant_text(const char *text, const char *stop) {
    json_t *m = json_obj();
    json_t *content = json_arr();
    json_t *b = json_obj();
    json_set_str(b, "type", "text");
    json_set_str(b, "text", text);
    json_push(content, b);
    json_set(m, "content", content);
    json_set_str(m, "stopReason", stop);
    return m;
}

static void test_recover_inline(void) {
    json_t *m = assistant_text("Fixing the constant.\n\n" SLOPPY_PAYLOAD "\n*** End Patch\n\nDone.", "stop");
    CHECK(sloppy_recover_inline(m) == 1, "lift: not recovered");
    json_t *c = json_get_arr(m, "content");
    CHECK(json_len(c) == 2, "lift: %zu blocks", json_len(c));
    CHECK(str_eq(json_get_str(json_at(c, 0), "text"), "Fixing the constant.\n\n*** End Patch\n\nDone."), "lift: remaining text");
    json_t *call = json_at(c, 1);
    CHECK(str_eq(json_get_str(call, "type"), "toolCall") && str_eq(json_get_str(call, "name"), "edit"), "lift: call");
    CHECK(str_eq(json_get_str(json_get_obj(call, "arguments"), "input"), SLOPPY_PAYLOAD), "lift: input");
    CHECK(str_eq(json_get_str(call, "rawBlock"), SLOPPY_PAYLOAD), "lift: rawBlock");
    CHECK(str_starts(json_get_str(call, "id"), "ptc_"), "lift: id");
    json_free(m);

    m = assistant_text(SLOPPY_PAYLOAD, "stop");
    CHECK(sloppy_recover_inline(m) == 1, "full: not recovered");
    c = json_get_arr(m, "content");
    CHECK(json_len(c) == 1 && str_eq(json_get_str(json_at(c, 0), "type"), "toolCall"), "full: text block must be dropped");
    json_free(m);

    m = assistant_text(SLOPPY_PAYLOAD, "length");
    CHECK(sloppy_recover_inline(m) == 0, "a length-truncated payload must never execute");
    CHECK(json_len(json_get_arr(m, "content")) == 1, "length: untouched");
    json_free(m);

    m = assistant_text(SLOPPY_PAYLOAD, "stop");
    json_t *tc = json_obj();
    json_set_str(tc, "type", "toolCall");
    json_set_str(tc, "name", "read");
    json_push(json_get_arr(m, "content"), tc);
    CHECK(sloppy_recover_inline(m) == 0, "a turn with tool calls must stay untouched");
    CHECK(str_eq(json_get_str(json_at(json_get_arr(m, "content"), 0), "text"), SLOPPY_PAYLOAD), "toolCall turn: text kept");
    json_free(m);
    passed += 4;
}

/* ---------- post-write disk verification (omp edit-patch-unchanged-error.test.ts, edit-acp-bridge.test.ts) ---------- */

static const char *g_drop_suffix; /* writes to paths ending in this never land (NULL: none) */

static int dropping_write(const char *path, const char *data, size_t len, mode_t mode) {
    if (g_drop_suffix && str_ends(path, g_drop_suffix)) return 0;
    return fs_write_atomic(path, data, len, mode);
}

static int editor_buffer_only(void *ud, const char *abs, const char *content, char **err) {
    UNUSED(ud), UNUSED(abs), UNUSED(content), UNUSED(err);
    return 0; /* acknowledged, never persisted */
}

static int editor_persists(void *ud, const char *abs, const char *content, char **err) {
    UNUSED(err);
    const char *text = ud ? ud : content; /* ud: the client's format-on-save result */
    return fs_write(abs, text, strlen(text)) == 0 ? 0 : -1;
}

/* the edit tool's bridge callback with the verification (edit.c pe_bridge_write) over a buffer-only client */
static int bridge_buffer_only(void *ud, const char *abs, const char *display, const char *data, size_t len, char **err) {
    UNUSED(ud), UNUSED(len);
    return pe_bridge_write_verified(abs, display, data, editor_buffer_only, NULL, NULL, err);
}

static void test_post_write_verification(void) {
    char *dir = fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    /* a reported write that leaves the disk unchanged names the caller-facing path, not the absolute one */
    write_file(cwd, "deep/nested/foo.txt", "a\n");
    pe_set_write_hook(dropping_write);
    g_drop_suffix = "foo.txt";
    json_t *args = json_parse_str("{\"path\":\"deep/nested/foo.txt\",\"edits\":[{\"op\":\"update\",\"diff\":\"@@\\n-a\\n+b\"}]}");
    pe_opts_t o = opts_for(cwd, NULL);
    pe_result_t r;
    pe_run(PE_PATCH, args, &o, &r);
    CHECK(r.is_error && str_eq(r.text, "edit appeared successful but file content did not change on disk: deep/nested/foo.txt") &&
              str_eq(r.error_kind, "write_failed") && !strstr(r.text, cwd),
          "unchanged write: %s", r.text);
    char *now = read_rel(cwd, "deep/nested/foo.txt");
    CHECK(str_eq(now, "a\n"), "unchanged file: %s", now);
    free(now);
    pe_result_free(&r);
    json_free(args);
    /* in a multi-file change the lost write fails while the other file lands */
    write_file(cwd, "first.ts", "export const a = 1;\n");
    write_file(cwd, "second.ts", "export const b = 1;\n");
    g_drop_suffix = "second.ts";
    args = json_obj();
    json_set_str(args, "input", "*** Begin Patch\n*** Update File: first.ts\n@@\n-export const a = 1;\n+export const a = 2;\n"
                                "*** Update File: second.ts\n@@\n-export const b = 1;\n+export const b = 2;\n*** End Patch");
    pe_run(PE_APPLY_PATCH, args, &o, &r);
    CHECK(r.is_error && str_eq(r.text, "edit appeared successful but file content did not change on disk: second.ts"), "batch: %s",
          r.text);
    now = read_rel(cwd, "first.ts");
    CHECK(str_eq(now, "export const a = 2;\n"), "first file: %s", now);
    free(now);
    now = read_rel(cwd, "second.ts");
    CHECK(str_eq(now, "export const b = 1;\n"), "second file: %s", now);
    free(now);
    pe_result_free(&r);
    json_free(args);
    /* a new file has no pre-image: nothing to check */
    g_drop_suffix = "new.txt";
    args = json_parse_str("{\"input\":\"*** Begin Patch\\n*** Add File: new.txt\\n+x\\n*** End Patch\"}");
    pe_run(PE_APPLY_PATCH, args, &o, &r);
    CHECK(!r.is_error, "create: %s", r.text);
    pe_result_free(&r);
    json_free(args);
    /* writes that land pass */
    g_drop_suffix = NULL;
    args = json_parse_str("{\"path\":\"deep/nested/foo.txt\",\"old_string\":\"a\",\"new_string\":\"c\"}");
    pe_run(PE_REPLACE, args, &o, &r);
    CHECK(!r.is_error, "landed write: %s", r.text);
    pe_result_free(&r);
    json_free(args);
    pe_set_write_hook(NULL);

    /* the ACP bridge: a client that acknowledges a write it never persisted */
    write_file(cwd, "buffer-only.txt", "old content\n");
    o.bridge_write = bridge_buffer_only;
    args = json_parse_str("{\"path\":\"buffer-only.txt\",\"old_string\":\"old content\",\"new_string\":\"new content\"}");
    pe_run(PE_REPLACE, args, &o, &r);
    CHECK(r.is_error && str_eq(r.text, "write through the editor appeared successful but file content did not change on disk: "
                                       "buffer-only.txt"),
          "bridge: %s", r.text);
    now = read_rel(cwd, "buffer-only.txt");
    CHECK(str_eq(now, "old content\n"), "bridged file: %s", now);
    free(now);
    pe_result_free(&r);
    json_free(args);
    o.bridge_write = NULL;
    char *abs = path_join(cwd, "buffer-only.txt"), *actual = NULL, *err = NULL;
    /* a persisted write, and a client-side reformat, hand back what is on disk */
    CHECK(pe_bridge_write_verified(abs, "buffer-only.txt", "new content\n", editor_persists, NULL, &actual, &err) == 0 &&
              str_eq(actual, "new content\n"),
          "persisted: %s", err ? err : actual);
    free(actual);
    actual = NULL;
    CHECK(pe_bridge_write_verified(abs, "buffer-only.txt", "x  =  1\n", editor_persists, "x = 1\n", &actual, &err) == 0 &&
              str_eq(actual, "x = 1\n"),
          "reformatted: %s", err ? err : actual);
    free(actual);
    actual = NULL;
    /* a reformat back to the pre-image is not refused when the content asked for it */
    CHECK(pe_bridge_write_verified(abs, "buffer-only.txt", "x = 1\n", editor_buffer_only, NULL, &actual, &err) == 0, "same text: %s",
          err ? err : "");
    free(actual);
    free(abs);
    actual = NULL;
    /* a file the editor creates in its buffer only had no pre-image */
    abs = path_join(cwd, "fresh.txt");
    CHECK(pe_bridge_write_verified(abs, "fresh.txt", "x\n", editor_buffer_only, NULL, &actual, &err) == 0 && !actual, "fresh: %s",
          err ? err : "");
    free(abs);
    fs_rm_rf(cwd);
    free(cwd);
    free(dir);
    passed++;
}

/* fuzzy replace-all over an empty window replaces each window once and ends (omp 85d0163ce5, db11883840) */
static void test_fuzzy_replace_all_blank(void) {
    const char *cases[][2] = {{"", "x"}, {"a\n", "a\nx"}, {"\n\xf0\x9f\xa6\x80", "x\xf0\x9f\xa6\x80"}};
    for (size_t i = 0; i < 3; i++) {
        char *out = NULL, *err = NULL;
        size_t count = 0;
        fz_outcome_t miss;
        memset(&miss, 0, sizeof miss);
        bool ok = fz_replace_text(cases[i][0], "\t", "x", true, true, 0.95, &out, &count, &miss, &err);
        CHECK(ok && out && !strcmp(out, cases[i][1]) && count == 1, "fuzzy replace-all blank %zu: %s (%zu)", i, out ? out : "(miss)", count);
        if (!ok) fz_outcome_free(&miss);
        free(out);
        free(err);
    }
}

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_post_write_verification();
    test_fuzzy_replace_all_blank();
    test_diff_renderers();
    test_parser_errors();
    test_sloppy_sentinels();
    test_sloppy_recovery();
    test_sloppy_upstream();
    test_auto_generated();
    test_inline_regions();
    test_recover_inline();
    run_fixture_dir("replace");
    run_fixture_dir("patch");
    run_fixture_dir("apply_patch");
    run_scenarios();
    run_fixture_dir("sloppy");
    fprintf(stderr, "editmodes: %d passed, %d skipped, %d failed\n", passed, skipped, fails);
    return fails ? 1 : 0;
}
