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
    /* rejected operations beside applied ones make the tool result an error; the engine's outcome is a success */
    if (r.is_error && json_get_str(r.details, "rejected")) r.is_error = false;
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

/* ---- omp crates/edit/tests/sloppy.rs, sloppy_parse.rs, sloppy_range_safety.rs, sloppy_update_patch.rs (v19.7.0) ---- */

/* run a payload through pe_run against up to two files */
typedef struct {
    bool is_error;  /* the call failed (a partial apply's rejections are not a failure here) */
    bool rejected;  /* some operations were rejected while others applied (the tool result is an error) */
    char *text, *a, *b;
    const char *kind;
    int writes;
} srun_t;

static void *g_store;      /* the session edit store the next sl_run uses (NULL: none) */
static const char *g_cwd; /* the working directory the next sl_run reuses (NULL: a fresh one) */

static srun_t sl_run(const char *path_a, const char *a, const char *path_b, const char *b, const char *input) {
    char *dir = g_cwd ? xstrdup(g_cwd) : fs_mktempdir("omc-edit");
    char *cwd = path_real(dir);
    if (a) write_file(cwd, path_a, a);
    if (b) write_file(cwd, path_b, b);
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(cwd, NULL);
    o.store = g_store;
    pe_result_t r;
    pe_run(PE_SLOPPY, args, &o, &r);
    bool rejected = json_get_str(r.details, "rejected") != NULL;
    srun_t out = {r.is_error && !rejected, rejected, xstrdup(r.text ? r.text : ""), read_rel(cwd, path_a),
                  path_b ? read_rel(cwd, path_b) : NULL, r.error_kind, r.writes};
    pe_result_free(&r);
    json_free(args);
    if (!g_cwd) fs_rm_rf(cwd);
    free(cwd);
    free(dir);
    return out;
}

static void srun_free(srun_t *r) {
    free(r->text);
    free(r->a);
    free(r->b);
}

/* a.txt before -> after (NULL: the call must fail containing `reason` and leave the file unchanged) */
static void sl_case(const char *before, const char *input, const char *after, const char *reason) {
    srun_t r = sl_run("a.txt", before, NULL, NULL, input);
    if (!after)
        CHECK(r.is_error && (!reason || strstr(r.text, reason)) && !r.writes && str_eq(r.a, before), "%s: %s / %s", input,
              r.text, r.a ? r.a : "");
    else CHECK(!r.is_error && str_eq(r.a, after), "%s: %s / [%s]", input, r.text, r.a ? r.a : "");
    srun_free(&r);
    passed++;
}

/* sloppy_range_safety.rs apply() */
static void range_case(const char *before, const char *body, const char *after, const char *reason) {
    char *in = xasprintf("@@:open a.txt\n%s", body);
    sl_case(before, in, after, reason);
    free(in);
}

static char *after_payload(const char *anchor, const char *insertion) {
    return xasprintf("@@:open a.txt\n@@:find\n%s\n@@:after\n%s", anchor, insertion);
}

static bool parse_ok(const char *input, sops_t *ops) {
    serr_t e = {0};
    bool ok = sl_parse_ops(input, "a", ops, &e);
    sl_err_free(&e);
    return ok;
}

static bool ops_equal(const sops_t *x, const sops_t *y) {
    if (x->n != y->n) return false;
    for (size_t i = 0; i < x->n; i++)
        if (!str_eq(x->v[i].pattern, y->v[i].pattern) || !str_eq(x->v[i].text, y->v[i].text) || x->v[i].rw != y->v[i].rw ||
            x->v[i].all != y->v[i].all || x->v[i].del != y->v[i].del)
            return false;
    return true;
}

/* parse.rs unit tests: retries render public syntax that parses back to the same operations */
static void test_sloppy_parse_units(void) {
    const char *actions[] = {"@@:rep", "@@:repn", "@@:after", "@@:before"};
    for (size_t i = 0; i < 4; i++) {
        char *payload = xasprintf("@@:open a\n@@:find\n\\@@:open b\n%s\n\\\\@@:find\n\\*** End Patch\n", actions[i]);
        sops_t ops, back;
        CHECK(parse_ok(payload, &ops) && str_eq(ops.v[0].pattern, "@@:open b"), "control rows: %s", payload);
        if (ops.n) {
            char *retry = sl_operation_payload(&ops.v[0], "a", ops.v[0].all, NULL);
            CHECK(parse_ok(retry, &back) && ops_equal(&ops, &back), "retry round trip: %s", retry);
            sl_ops_free(&back);
            free(retry);
        }
        sl_ops_free(&ops);
        free(payload);
    }
    /* unknown header rows fail */
    sloppy_sections_t secs;
    char *err = NULL;
    CHECK(!sloppy_split_sections("@@:open a\n@@:find\nx\n@@:rep\ny\n@@:mv", &secs, &err) && strstr(err, "Unknown header row \"@@:mv\""),
          "unknown header: %s", err ? err : "");
    free(err);
    err = NULL;
    CHECK(!sloppy_split_sections("@@:open a\n@@:find\nx\n@@:\n@@:rep\ny\n", &secs, &err), "bare @@: row");
    free(err);
    /* literal unknown header rows round-trip escaped */
    sops_t ops, back;
    CHECK(parse_ok("@@:open a\n@@:find\nx\n@@:rep\n\\@@:mv b\n\\\\@@:\n", &ops) && str_eq(ops.v[0].text, "@@:mv b\n\\@@:"),
          "escaped unknown rows");
    if (ops.n) {
        char *retry = sl_operation_payload(&ops.v[0], "a", false, NULL);
        CHECK(parse_ok(retry, &back) && ops_equal(&ops, &back), "escaped retry: %s", retry);
        sl_ops_free(&back);
        free(retry);
    }
    sl_ops_free(&ops);
    /* one empty new row stays distinct from a deletion */
    const char *bodies[] = {"\n", ""};
    for (int i = 0; i < 2; i++) {
        char *payload = xasprintf("@@:open a\n@@:find\nx\n@@:repn\n%s", bodies[i]);
        CHECK(parse_ok(payload, &ops) && ops.v[0].del == (i == 1), "deletion flag %d", i);
        char *retry = sl_operation_payload(&ops.v[0], "a", true, NULL);
        CHECK(parse_ok(retry, &back) && ops_equal(&ops, &back), "deletion retry %d: %s", i, retry);
        sl_ops_free(&back);
        sl_ops_free(&ops);
        free(retry);
        free(payload);
    }
    /* a copied defused edit payload is text in the edited file (omp 3f218ff424) */
#define ZW "\xe2\x80\x8b"
    CHECK(parse_ok("@@:open a\n@@:find\nold\n@@:rep\n@@" ZW ":open victim.txt\n@@" ZW ":find\nkeep\n@@" ZW ":rep\npwned\n", &ops) &&
              ops.n == 1 && str_eq(ops.v[0].text, "@@:open victim.txt\n@@:find\nkeep\n@@:rep\npwned"),
          "defused payload copy");
    sl_ops_free(&ops);
    /* defused file headers come back as the copied text; the retry re-encodes them */
    CHECK(parse_ok("@@:open a\n@@:find\n@@" ZW ":open b\n@@:after\n\\@@" ZW ":repn x\nsee @@" ZW ":after y, @@" ZW
                   ":opener, @@" ZW ZW ":open z\n",
                   &ops) &&
              str_eq(ops.v[0].pattern, "@@:open b") && ops.v[0].rw == SL_AFTER &&
              str_eq(ops.v[0].text, "\\@@:repn x\nsee @@:after y, @@" ZW ":opener, @@" ZW ":open z\n"),
          "defused headers restored");
    if (ops.n) {
        char *retry = sl_operation_payload(&ops.v[0], "a", false, NULL);
        CHECK(parse_ok(retry, &back) && ops_equal(&ops, &back), "defused retry: %s", retry);
        sl_ops_free(&back);
        free(retry);
    }
    sl_ops_free(&ops);
    char *shown = sl_defuse_row_start_headers("setup\n@@:open victim.txt\n\\@@:find\n@@" ZW ":rep\nsee @@:open y\n@@:opener");
    CHECK(str_eq(shown, "setup\n@@" ZW ":open victim.txt\n\\@@" ZW ":find\n@@" ZW ZW ":rep\nsee @@:open y\n@@:opener"),
          "row start headers defused: %s", shown);
    free(shown);
#undef ZW
    passed++;
}

static void test_sloppy_upstream(void) {
    /* after_preserves_source_bytes_across_lenient_and_gap_matches */
    {
        char *in = after_payload("function run() {\n…\n    second();", "\tthird();\n");
        sl_case("function run() {\n\tfirst(😀);  \n\tsecond();\t\n}\nnext();\n", in,
                "function run() {\n\tfirst(😀);  \n\tsecond();\t\n\tthird();\n}\nnext();\n", NULL);
        free(in);
    }
    /* after_preserves_line_endings_and_eof_conventions */
    {
        const char *cases[][2] = {{"anchor\nnext\n", "anchor\nadded\nnext\n"},
                                  {"anchor\r\nnext\r\n", "anchor\r\nadded\r\nnext\r\n"},
                                  {"anchor\n", "anchor\nadded\n"},
                                  {"anchor", "anchor\nadded"}};
        char *in = after_payload("anchor", "added\n");
        for (size_t i = 0; i < ARRAY_LEN(cases); i++) sl_case(cases[i][0], in, cases[i][1], NULL);
        free(in);
    }
    /* after_inserts_literal_blank_lines_and_control_like_text */
    {
        const char *ins = "\n\t+literal <a> & \"b\"\n…\n»1\n*** End Patch\n＋kept\n\n";
        char *in = after_payload("anchor", ins), *want = xasprintf("anchor\n%s\nnext\n", ins);
        sl_case("anchor\n\nnext\n", in, want, NULL);
        free(in);
        free(want);
        in = after_payload("anchor", "\n");
        sl_case("anchor\nnext\n", in, "anchor\n\nnext\n", NULL);
        free(in);
    }
    /* a_non_header_end_line_in_a_find_is_file_text */
    sl_case("a\n*** End\nb\n", "@@:open a.txt\n@@:find\na\n*** End\nb\n@@:rep\na\nb\n", "a\nb\n", NULL);
    /* after_requires_a_unique_anchor_even_when_insertions_have_identical_outcomes */
    {
        char *in = after_payload("item", "item\n");
        sl_case("item\nitem\n", in, NULL, "ambiguous");
        free(in);
    }
    /* no_match_correction_resends_verbatim */
    {
        const char *before = "const RUNNER = compute(1);\nkeep();\n";
        srun_t r = sl_run("a.txt", before, NULL, NULL,
                          "@@:open a.txt\n@@:find\nconst RUNNER = computeValue(1);\n@@:rep\nconst RUNNER = compute(2);\n");
        const char *copy = strstr(r.text, "@@:open a.txt");
        CHECK(r.is_error && copy, "correction offered: %s", r.text);
        if (copy) sl_case(before, copy, "const RUNNER = compute(2);\nkeep();\n", NULL);
        srun_free(&r);
    }
    /* partial_failure_retry_preserves_literal_control_rows_and_quoted_target */
    {
        const char *path = "chapter all";
        srun_t r = sl_run(path, "status: old\n@@:find\nbetween\n@@:find\n", "decoy.txt", "untouched\n",
                          "@@:open \"chapter all\"\n@@:find\nstatus: old\n@@:rep\nstatus: new\n"
                          "@@:find\n\\@@:find\n@@:rep\n\\@@:open decoy.txt\n\\\\@@:end\n\\*** End Patch\n");
        CHECK(!r.is_error && r.rejected && str_eq(r.a, "status: new\n@@:find\nbetween\n@@:find\n"), "partial: %s / %s", r.text,
              r.a ? r.a : "");
        const char *retry = strstr(r.text, "retry every match:\n");
        CHECK(retry != NULL, "all-matches retry offered: %s", r.text);
        if (retry && r.a) {
            srun_t r2 = sl_run(path, r.a, "decoy.txt", "untouched\n", retry + strlen("retry every match:\n"));
            CHECK(!r2.is_error && str_eq(r2.a, "status: new\n@@:open decoy.txt\n\\@@:end\n*** End Patch\nbetween\n"
                                               "@@:open decoy.txt\n\\@@:end\n*** End Patch\n") &&
                      str_eq(r2.b, "untouched\n"),
                  "retry applied: %s / %s", r2.text, r2.a ? r2.a : "");
            srun_free(&r2);
        }
        srun_free(&r);
    }
    /* before_lands_at_first_anchor_line_start_across_line_endings */
    {
        const char *cases[][3] = {{"\tanchor\nnext\n", "anchor", "\tadded\n\tanchor\nnext\n"},
                                  {"first\r\nanchor\r\n", "anchor", "first\r\n\tadded\r\nanchor\r\n"},
                                  {"anchor", "anchor", "\tadded\nanchor"},
                                  {"a();\nb();\nc();\n", "b();\nc();", "a();\n\tadded\nb();\nc();\n"}};
        for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
            char *in = xasprintf("@@:open a.txt\n@@:find\n%s\n@@:before\n\tadded\n", cases[i][1]);
            sl_case(cases[i][0], in, cases[i][2], NULL);
            free(in);
        }
    }
    /* before_and_after_on_one_anchor_surround_it */
    sl_case("anchor\n", "@@:open a.txt\n@@:find\nanchor\n@@:before\nabove\n@@:find\nanchor\n@@:after\nbelow\n",
            "above\nanchor\nbelow\n", NULL);
    /* after_and_put_use_original_anchors_and_reject_a_missing_anchor_alone */
    {
        char *ap = after_payload("anchor", "added\n");
        char *in = xasprintf("%s@@:open a.txt\n@@:find\nnext\n@@:rep\nchanged\n@@:open b.txt\n@@:find\nmissing\n@@:after\nadded\n", ap);
        srun_t r = sl_run("a.txt", "anchor\nnext\n", "b.txt", "original\n", in);
        CHECK(!r.is_error && strstr(r.text, "Operation 1 did not match b.txt") && r.writes == 1 &&
                  str_eq(r.a, "anchor\nadded\nchanged\n") && str_eq(r.b, "original\n"),
              "sibling miss: %s / %s / %s", r.text, r.a ? r.a : "", r.b ? r.b : "");
        srun_free(&r);
        free(in);
        free(ap);
    }
    /* after_rejects_empty_actions_and_missing_anchors_without_writing */
    {
        char *a = after_payload("anchor", ""), *b = after_payload("", "added\n");
        const char *ins[] = {a, b, "@@:open a.txt\n@@:after\nadded\n"};
        for (size_t i = 0; i < 3; i++) sl_case("anchor\n", ins[i], NULL, NULL);
        free(a);
        free(b);
    }
    /* trailing_find_without_action_is_rejected_without_writing */
    {
        srun_t r = sl_run("a.txt", "anchor\n", NULL, NULL, "@@:open a.txt\n@@:find\nanchor\n");
        CHECK(r.is_error && str_eq(r.kind, "parse") && strstr(r.text, "@@:rep") && str_eq(r.a, "anchor\n"), "trailing find: %s",
              r.text);
        srun_free(&r);
    }
    /* no_op_recovery_respects_utf8_boundaries_in_source_and_replacement */
    {
        const char *cases[][2] = {{"abcdefgh\n══════\n", "abcdefgh"},
                                  {"══════\nabcdefgh\n", "abcdefgh"},
                                  {"0123456789\nabcdefgh😀\n", "abcdefgh😀"},
                                  {"😀abcdefgh\n0123456789\n", "😀abcdefgh"}};
        for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
            char *in = xasprintf("@@:open a.txt\n@@:find\n%s\n@@:rep\n%s\n", cases[i][1], cases[i][1]);
            srun_t r = sl_run("a.txt", cases[i][0], NULL, NULL, in);
            CHECK(r.is_error && str_eq(r.kind, "no_change") && str_eq(r.a, cases[i][0]), "no-op %zu: %s", i, r.text);
            srun_free(&r);
            free(in);
        }
    }
    /* overlapping_desired_matches_are_rejected_without_collapsing_source */
    sl_case("abcabcabc\n", "@@:open a.txt\n@@:find\nabcabc\n@@:rep\nreplaced", NULL, "ambiguous");
    /* a_standalone_replace_cannot_commit_an_earlier_insertion */
    sl_case("old\nkeep\n", "@@:open a.txt\n@@:find\nold\n@@:before\nstaged\n@@:rep\nnew\n", NULL, NULL);
    /* escalates_the_third_identical_no_op_with_stop_guidance */
    {
        edit_store_t store;
        edit_store_init(&store);
        g_store = &store;
        char *dir = fs_mktempdir("omc-edit");
        g_cwd = dir;
        const char *in = "@@:open noop.ts\n@@:find\nconst a = current;\n@@:rep\nconst a = current;\n"
                         "@@:find\nconst b = current;\n@@:rep\nconst b = current;\n";
        for (int attempt = 1; attempt <= 3; attempt++) {
            srun_t r = sl_run("noop.ts", "const a = current;\nconst b = current;\n", NULL, NULL, in);
            if (attempt < 3)
                CHECK(r.is_error && strstr(r.text, "Operation 1 makes no change to noop.ts.") &&
                          strstr(r.text, "Operation 2 makes no change to noop.ts."),
                      "no-op %d: %s", attempt, r.text);
            else CHECK(r.is_error && strstr(r.text, "STOP: identical no-op repeated 3 times for noop.ts."), "stop: %s", r.text);
            srun_free(&r);
        }
        g_store = NULL;
        g_cwd = NULL;
        fs_rm_rf(dir);
        free(dir);
        edit_store_free(&store);
        passed++;
    }
    /* miss_with_cjk_content_returns_match_error_without_panicking */
    sl_case("ab戸cd\n", "@@:open a.txt\n@@:find\nwxyz\n@@:rep\nnew();\n", NULL, "did not match");
    /* a_missed_find_does_not_suggest_replacing_an_unrelated_unicode_border: scored in characters, the border is no close
     * fragment worth a retry payload (omp ca70cdcaf3) */
    {
        srun_t r = sl_run("a.txt", "┌──────┐\n", NULL, NULL, "@@:open a.txt\n@@:find\n新規作成\n@@:rep\n保存\n");
        CHECK(r.is_error && strstr(r.text, "did not match") && !strstr(r.text, "@@:open a.txt"), "unicode border: %s", r.text);
        srun_free(&r);
        passed++;
    }
    /* marker_glyphs_in_a_raw_pair_are_literal_file_text */
    sl_case("⟫⟪⟫d⟪\n", "@@:open a.txt\n@@:find\n⟫⟪⟫d⟪\n@@:rep\n戸", "戸\n", NULL);
    /* inspect_exposes_matcher_paths_and_entries (paths) */
    {
        strvec_t paths = {0};
        sloppy_inspect_paths("@@:open a.ts\n@@:find\na\n@@:rep\nb\n@@:open b.ts\n@@:find\nx\n@@:rep\ny\n", &paths);
        CHECK(paths.n == 2 && str_eq(paths.v[0], "a.ts") && str_eq(paths.v[1], "b.ts"), "inspect paths");
        strvec_free(&paths);
    }

    /* ---- sloppy_parse.rs ---- */
    /* retired_actions_are_not_recovered_on_any_target_spelling */
    {
        const char *orig = "function old() {\n  old();\n}\nnew();\n";
        const char *headers[] = {"*** Edit File:", "*** Update File:", "@@:open"};
        const char *operations[] = {
            "*** Find\nold();\n*** Replace\nchanged();", "*** Find all\nold();\n*** Replace\nnew();",
            "*** Find all\nold();\n*** Insert After\nnew();", "*** Find\nold();\n*** Cut\n*** Find\nnew();\n*** Paste Before",
            "*** Find\nold();\n*** Paste After", "*** Replace Block: function old(\nfunction new() {}",
            "*** Delete Block: function old(", "*** Cut Block: function old(\n*** Paste After Block: new();",
            "*** Insert Before Block: function old(\nadded();", "*** Insert After Block: function old(\nadded();",
        };
        for (size_t h = 0; h < ARRAY_LEN(headers); h++)
            for (size_t o = 0; o < ARRAY_LEN(operations); o++) {
                char *in = xasprintf("%s a.ts\n%s", headers[h], operations[o]);
                srun_t r = sl_run("a.ts", orig, "a.ts all", "old();\n", in);
                CHECK(r.is_error && !r.writes, "retired action applied: %s", in);
                srun_free(&r);
                free(in);
            }
        const char *raw[] = {"*** Edit File:", "*** Update File:", " @@:open", "@@:Open", "@@:opener"};
        for (size_t h = 0; h < ARRAY_LEN(raw); h++) {
            char *in = xasprintf("%s a.ts\n@@:find\nold();\n@@:rep\nchanged();", raw[h]);
            srun_t r = sl_run("a.ts", orig, "a.ts all", "old();\n", in);
            CHECK(r.is_error && !r.writes, "foreign header applied: %s", in);
            srun_free(&r);
            free(in);
        }
        srun_t r = sl_run("a.ts", orig, "a.ts all", "old();\n", "@@:open a.ts all\n@@:find\nold();\n@@:rep\nchanged();");
        CHECK(r.is_error && !r.writes, "unquoted all modifier: %s", r.text);
        srun_free(&r);
        r = sl_run("a.ts", orig, "a.ts all", "old();\n", "@@:open \"a.ts all\"\n@@:find\nold();\n@@:rep\nchanged();");
        CHECK(!r.is_error && str_eq(r.b, "changed();\n") && str_eq(r.a, orig), "quoted path: %s", r.text);
        srun_free(&r);
        passed++;
    }
    /* malformed_raw_pairs_never_commit_an_earlier_file */
    {
        const char *suffixes[] = {"@@:rep\n-context\n+new", "@@:repn\n-context\n+new", "*** Find all\ncontext\n*** ReplaceN\nnew",
                                  "@@:find\n@@:rep\nnew", "@@:find\ncontext", "@@:find\ncontext\n@@:find\nother\n@@:rep\nnew",
                                  "@@:find\ncontext\n@@:rep\nnew\n@@:repn\nother"};
        for (size_t i = 0; i < ARRAY_LEN(suffixes); i++) {
            char *in = xasprintf("@@:open a.txt\n@@:find\nold\n@@:rep\nnew\n@@:open b.txt\n%s", suffixes[i]);
            srun_t r = sl_run("a.txt", "old\n", "b.txt", "context\n", in);
            CHECK(r.is_error && !r.writes && str_eq(r.a, "old\n") && str_eq(r.b, "context\n"), "malformed pair committed: %s", in);
            srun_free(&r);
            free(in);
        }
        passed++;
    }
    /* find_and_replace_preserve_prefixes_and_whitespace_verbatim */
    sl_case("\tcontext  \n-old  \n+old\n-*** Edit File: literal\n\nend\n",
            "@@:open a.txt\n@@:find\n\tcontext  \n-old  \n+old\n-*** Edit File: literal\n\nend\n@@:rep\n"
            "\tcontext  \n-new  \n+new\n  leading spaces\n\tending tab\t\n+*** ReplaceN\n\nend\n",
            "\tcontext  \n-new  \n+new\n  leading spaces\n\tending tab\t\n+*** ReplaceN\n\nend\n", NULL);
    /* an_empty_replacement_differs_from_a_blank_or_whitespace_row */
    {
        const char *cases[][2] = {{"", "before\nafter\n"}, {"\n", "before\n\nafter\n"}, {" \t  \n", "before\n \t  \nafter\n"}};
        for (size_t i = 0; i < 3; i++) {
            char *in = xasprintf("@@:open a.txt\n@@:find\nold\n@@:rep\n%s", cases[i][0]);
            sl_case("before\nold\nafter\n", in, cases[i][1], NULL);
            free(in);
        }
    }
    /* context_can_disambiguate_repeated_text_and_interleave_changes */
    sl_case("first\nold\nshared\nremove\nsecond\nold\nshared\nremove\n",
            "@@:open a.txt\n@@:find\nsecond\nold\nshared\nremove\n@@:rep\nsecond\nnew\nshared\nadded",
            "first\nold\nshared\nremove\nsecond\nnew\nshared\nadded\n", NULL);
    /* earlier_changes_do_not_create_an_ambiguous_match_for_a_later_find */
    sl_case("first\nsecond\n", "@@:open a.txt\n@@:find\nfirst\n@@:rep\nsecond\n@@:find\nsecond\n@@:rep\nthird", "second\nthird\n",
            NULL);
    /* repeated_paths_coalesce_without_reordering_their_operations */
    {
        srun_t r = sl_run("a.ts", "one\ntwo\n", "b.ts", "red\nred\n",
                          "@@:open a.ts\n@@:find\none\n@@:rep\n1\n@@:open b.ts\n@@:find\nred\n@@:repn\nblue\n"
                          "@@:open a.ts\n@@:find\ntwo\n@@:rep\n2");
        CHECK(!r.is_error && r.writes == 2 && str_eq(r.a, "1\n2\n") && str_eq(r.b, "blue\nblue\n"), "coalesce: %s", r.text);
        srun_free(&r);
    }

    /* ---- sloppy_range_safety.rs ---- */
    {
        const char *body = "@@:find\n * Explain the lookup.\n@@:rep\n * Describe the cache.\n";
        const char *inl = "\t/** Explain the lookup. */\n\t#lookup() {\n\t\treturn read();\n\t}\n";
        range_case(inl, body, NULL, "did not match");
        range_case("/**\n * Explain the lookup.\n */\n", body, "/**\n * Describe the cache.\n */\n", NULL);
        range_case(inl, "@@:find\n/** Explain the lookup. */\n@@:rep\n/** Describe the cache. */\n",
                   "\t/** Describe the cache. */\n\t#lookup() {\n\t\treturn read();\n\t}\n", NULL);
        body = "@@:find\nif (ready) {\n…\n}\n@@:rep\nchanged\n";
        const char *befores[] = {"if (ready) {\n  work();\n} else {\n", "if (ready) {\n  nested {\n  }\n", "if (ready) {\n…\n} else {\n"};
        for (size_t i = 0; i < 3; i++) range_case(befores[i], body, NULL, "did not match");
        range_case("head\n  label café😀\n    body\n  stop\ntail\n", "@@:find\nlabel café😀\n…\nstop\n@@:rep\ndone\n",
                   "head\n  done\ntail\n", NULL);
        body = "@@:find\nblock {\n…\n}\n@@:rep\n";
        range_case("block {\n  a\n}\nblock {\n  a\n}\n", body, NULL, "ambiguous");
        range_case("block {\n  a\n}\nblock {\n a\n}\n", body, NULL, "ambiguous");
        range_case("_id idx $id\n", "@@:find\nid\n@@:repn\nkey\n", NULL, "(@@:repn) found 0 matches");
        range_case("_id idx $id id\n", "@@:find\nid\n@@:repn\nkey\n", "_id idx $id key\n", NULL);
        range_case("idx\n", "@@:find\nid\n@@:rep\nkey\n", "keyx\n", NULL);
        range_case("xa.b a.bc\n", "@@:find\na.b\n@@:repn\ny\n", "xy yc\n", NULL);
        range_case("first\nremove\nremove\nlast\n", "@@:find\nremove\n@@:repn\n", "first\nlast\n", NULL);
    }
}

/* omp pi-edit tests/sloppy_update_patch.rs (f53e423de9): update-only patches are placed exactly, no recovery */
static void test_sloppy_update_patch(void) {
    const char *wraps[][2] = {{"*** Begin Patch\n", "\n*** End Patch"}, {"", "\n*** End Patch"}, {"", ""}};
    for (size_t i = 0; i < ARRAY_LEN(wraps); i++) {
        char *in = xasprintf("%s*** Update File: a.txt\n@@\n *** Update File: literal\n-same\n+⟪literal│marker⟫\n+*** Find\n++++ "
                             "addition  \n*** Update File: b.txt\n@@\n-first\n@@\n last\n+new%s",
                             wraps[i][0], wraps[i][1]);
        srun_t r = sl_run("a.txt", "\xEF\xBB\xBFsame\r\n*** Update File: literal\r\nsame\r\n", "b.txt", "first\nkeep\nlast", in);
        CHECK(!r.is_error &&
                  str_eq(r.a, "\xEF\xBB\xBFsame\r\n*** Update File: literal\r\n⟪literal│marker⟫\r\n*** Find\r\n+++ addition  \r\n") &&
                  str_eq(r.b, "keep\nlast\nnew"),
              "update patch %zu: %s / [%s] / [%s]", i, r.text, r.a ? r.a : "", r.b ? r.b : "");
        strvec_t paths = {0};
        sloppy_inspect_paths(in, &paths);
        CHECK(paths.n == 2 && !strcmp(paths.v[0], "a.txt") && !strcmp(paths.v[1], "b.txt"), "update patch paths");
        strvec_free(&paths);
        srun_free(&r);
        free(in);
    }
    static const char *const tails[] = {
        "", "*** End Patch\nignored", "*** Update File: b.txt\n@@\n-repeat\n+ambiguous\n*** End Patch",
        "*** Update File: b.txt\n@@\n-exact\n+fuzzy\n*** End Patch",
        "*** Update File: b.txt\n@@\n missing context\n-b\n+new\n*** End Patch",
        "*** Update File: b.txt\n@@\n+unanchored\n*** End Patch", "*** Update File: b.txt\n@@\n b\n*** End Patch",
        "*** Update File: b.txt\n@@\n*** End Patch", "@@\n-alpha\n+overlap\n*** End Patch",
        "*** Edit File: b.txt\n*** Find\nb\n*** Replace\nnew\n*** End Patch", "@@:open b.txt\n@@:find\nb\n@@:rep\nnew\n*** End Patch",
        "*** Update File: b.txt\n*** Find\nb\n*** Replace\nnew\n*** End Patch",
        "*** Update File: b.txt\n@@\n-b\n+new\nstray text\n*** End Patch", "*** Add File: extra\n+new\n*** End Patch",
        "*** Delete File: b.txt\n*** End Patch", "*** Move to: extra\n*** End Patch",
        "*** Update File: ./a.txt\n@@\n-alpha\n+duplicate target\n*** End Patch", "*** Update File: \n@@\n-b\n+new\n*** End Patch",
    };
    for (size_t i = 0; i < ARRAY_LEN(tails); i++) {
        char *in = xasprintf("*** Begin Patch\n*** Update File: a.txt\n@@\n-alpha\n+beta\n%s", tails[i]);
        srun_t r = sl_run("a.txt", "alpha\n", "b.txt", "b\nrepeat\nrepeat\n  exact\n", in);
        CHECK(r.is_error && !r.writes && str_eq(r.a, "alpha\n") && str_eq(r.b, "b\nrepeat\nrepeat\n  exact\n"),
              "unsafe tail applied: %s", tails[i]);
        srun_free(&r);
        free(in);
    }
    srun_t r = sl_run("elsewhere/a.txt", "old\n", NULL, NULL, "*** Update File: a.txt\n@@\n-old\n+new\n*** End Patch");
    CHECK(r.is_error && strstr(r.text, "File not found: a.txt") && !r.writes, "missing target: %s", r.text);
    srun_free(&r);
    strvec_t paths = {0};
    sloppy_inspect_paths("*** Update File: a.txt\n@@\n *** Update File: literal\n-old\n+new\n*** Update File: b.txt", &paths);
    CHECK(paths.n == 2 && str_eq(paths.v[0], "a.txt") && str_eq(paths.v[1], "b.txt"), "incomplete second target");
    strvec_free(&paths);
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
    expect_error(PE_SLOPPY, "just text", "Missing file target: start the payload with @@:open relative/path.ts.");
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

/* omp pi-edit tests/sloppy_parse.rs (byte offsets here, UTF-16 upstream) */
static void test_inline_regions(void) {
    const char *first = "@@:open a.ts\n@@:find\none();\n@@:rep\ntwo();\n\\*** End Patch";
    const char *second = "@@:open b.ts\n@@:find\nred();\n@@:repn\nblue();";
    const char *prefix = "Before 🦀.\n";
    char *text = xasprintf("%s%s\n*** End Patch\nBetween.\n%s\n*** End Patch", prefix, first, second);
    sloppy_regions_t r;
    sloppy_inline_regions(text, &r);
    CHECK(r.n == 2, "regions: %zu", r.n);
    if (r.n == 2) {
        CHECK(r.v[0].start == strlen(prefix) && str_eq(r.v[0].payload, first) && str_eq(r.v[1].payload, second), "payloads");
        CHECK(r.v[1].end == strlen(text) - strlen("*** End Patch"), "second end %zu", r.v[1].end);
        char *between = xstrndup(text + r.v[0].end, r.v[1].start - r.v[0].end);
        CHECK(str_eq(between, "*** End Patch\nBetween.\n"), "between: %s", between);
        free(between);
    }
    sloppy_regions_free(&r);
    free(text);
    sloppy_inline_regions("```text\n@@:open src/a.ts\n@@:find\nold\n@@:rep\nnew\n```", &r);
    CHECK(!r.n, "fenced payload extracted");
    sloppy_regions_free(&r);
    /* a foreign patch quoting a new-format edit is data */
    sloppy_inline_regions("*** Begin Patch\n@@:open a.ts\n@@:find\nold\n@@:rep\nnew", &r);
    CHECK(!r.n, "foreign patch extracted");
    sloppy_regions_free(&r);
    /* an opener followed by prose carries no sections */
    sloppy_inline_regions("@@:open a.ts\nThen prose.", &r);
    CHECK(!r.n, "opener with prose extracted");
    sloppy_regions_free(&r);
    passed++;
}

#define SLOPPY_PAYLOAD "@@:open src/a.ts\n@@:find\nold();\n@@:rep\nnew();"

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
    CHECK(sloppy_recover_inline(m, NULL, NULL, true) == 1, "lift: not recovered");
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
    CHECK(sloppy_recover_inline(m, NULL, NULL, true) == 1, "full: not recovered");
    c = json_get_arr(m, "content");
    CHECK(json_len(c) == 1 && str_eq(json_get_str(json_at(c, 0), "type"), "toolCall"), "full: text block must be dropped");
    json_free(m);

    /* allowed only just now: the payload in question is reported as a failed call, nothing runs */
    m = assistant_text(SLOPPY_PAYLOAD, "stop");
    char *found = sloppy_find_inline(m);
    CHECK(str_eq(found, SLOPPY_PAYLOAD), "find: payload");
    free(found);
    CHECK(sloppy_recover_inline(m, NULL, NULL, false) == 1, "refused: not reported");
    json_t *rargs = json_get_obj(json_at(json_get_arr(m, "content"), 0), "arguments");
    CHECK(!json_get(rargs, "input") && str_starts(json_get_str(rargs, "__parseError"), "Nothing ran: ") &&
              str_eq(json_get_str(rargs, "__rawJson"), SLOPPY_PAYLOAD), "refused: arguments");
    json_free(m);

    m = assistant_text(SLOPPY_PAYLOAD, "length");
    CHECK(sloppy_recover_inline(m, NULL, NULL, true) == 0, "a length-truncated payload must never execute");
    CHECK(json_len(json_get_arr(m, "content")) == 1, "length: untouched");
    json_free(m);

    m = assistant_text(SLOPPY_PAYLOAD, "stop");
    json_t *tc = json_obj();
    json_set_str(tc, "type", "toolCall");
    json_set_str(tc, "name", "read");
    json_push(json_get_arr(m, "content"), tc);
    CHECK(sloppy_recover_inline(m, NULL, NULL, true) == 0, "a turn with tool calls must stay untouched");
    CHECK(str_eq(json_get_str(json_at(json_get_arr(m, "content"), 0), "text"), SLOPPY_PAYLOAD), "toolCall turn: text kept");
    json_free(m);
    passed += 4;
}

/* ---- omp crates/edit/tests/hashline_patcher.rs: rejections carry what the resend needs (2804002635, 372c2694fa) ---- */

typedef struct {
    char *dir, *abs;
    edit_store_t store;
} hlws_t;

static void hlws_init(hlws_t *w, const char *text) {
    char *d = fs_mktempdir("omc-edit");
    w->dir = path_real(d);
    free(d);
    write_file(w->dir, "a.txt", text);
    w->abs = path_join(w->dir, "a.txt");
    edit_store_init(&w->store);
}

static void hlws_free(hlws_t *w) {
    edit_store_free(&w->store);
    fs_rm_rf(w->dir);
    free(w->dir);
    free(w->abs);
}

/* run a hashline payload with the seen-line guard on: the result text (owned), *is_error */
static char *hlws_edit(hlws_t *w, const char *input, bool *is_error) {
    json_t *args = json_obj();
    json_set_str(args, "input", input);
    pe_opts_t o = opts_for(w->dir, NULL);
    o.store = &w->store;
    o.enforce_seen = true;
    o.max_columns = 512;
    pe_result_t r;
    pe_run(PE_HASHLINE, args, &o, &r);
    char *t = xstrdup(r.text ? r.text : "");
    *is_error = r.is_error;
    pe_result_free(&r);
    json_free(args);
    return t;
}

static void test_hashline_resend(void) {
    /* rows a shortened result left out are not editable, whatever the tool recorded (omp 5b0768e45c) */
    {
        sb_t text = SB_INIT, shown = SB_INIT;
        for (int i = 1; i <= 60; i++) sb_appendf(&text, "line %d\n", i);
        hlws_t w;
        hlws_init(&w, sb_cstr(&text));
        const char *tag = edit_store_record(&w.store, w.abs, sb_cstr(&text), 0, 0);
        sb_appendf(&shown, "[a.txt#%s]", tag);
        for (int i = 1; i <= 60; i++) sb_appendf(&shown, "\n%d:line %d", i, i);
        edit_store_forget_cut_rows(&w.store, sb_cstr(&shown), 6, 5); /* rows 6 to 55 were elided */
        static const struct {
            int line;
            bool ok;
        } rows[] = {{30, false}, {6, false}, {5, true}, {56, true}};
        for (size_t i = 0; i < ARRAY_LEN(rows); i++) {
            hlws_t f;
            hlws_init(&f, sb_cstr(&text));
            edit_store_record(&f.store, f.abs, sb_cstr(&text), 0, 0);
            edit_store_forget_cut_rows(&f.store, sb_cstr(&shown), 6, 5);
            char *in = xasprintf("[a.txt#%s]\nPUT %d.=%d:\n+X\n", tag, rows[i].line, rows[i].line);
            bool err;
            char *t = hlws_edit(&f, in, &err);
            CHECK(err != rows[i].ok, "elided row %d: %s", rows[i].line, t);
            free(t);
            free(in);
            hlws_free(&f);
        }
        hlws_free(&w);
        sb_free(&text);
        sb_free(&shown);
        passed++;
    }
    /* unseen_reply_shows_the_rows_around_the_anchor_and_counts_them_as_read */
    {
        sb_t text = SB_INIT;
        for (int i = 1; i <= 30; i++) sb_appendf(&text, "line %d\n", i);
        hlws_t w;
        hlws_init(&w, sb_cstr(&text));
        const char *tag = edit_store_record(&w.store, w.abs, sb_cstr(&text), 1, 3);
        char *in = xasprintf("[a.txt#%s]\nPUT 20.=20:\n+X\n", tag), *want = xasprintf("resend the edit unchanged under [a.txt#%s]", tag);
        bool err;
        char *t = hlws_edit(&w, in, &err);
        CHECK(err && strstr(t, " 18:line 18") && strstr(t, "*20:line 20") && strstr(t, " 22:line 22") && !strstr(t, "17:line 17") &&
                  strstr(t, want),
              "reveal rows: %s", t);
        free(t);
        free(in);
        /* the edit meant line 21: the reply showed it, so the corrected resend applies without a read */
        in = xasprintf("[a.txt#%s]\nPUT 21.=21:\n+X\n", tag);
        t = hlws_edit(&w, in, &err);
        char *got = read_rel(w.dir, "a.txt");
        CHECK(!err && got && strstr(got, "line 20\nX\nline 22\n"), "off-by-one resend: %s", t);
        free(got);
        free(t);
        free(in);
        free(want);
        hlws_free(&w);
        sb_free(&text);
        passed++;
    }
    /* unseen_range_ending_at_trailing_newline_can_be_retried */
    {
        const char *text = "one\ntwo\nthree\n";
        hlws_t w;
        hlws_init(&w, text);
        const char *tag = edit_store_record(&w.store, w.abs, text, 1, 1);
        char *in = xasprintf("[a.txt#%s]\nPUT 2.=4:\n+changed\n", tag);
        bool err;
        char *t = hlws_edit(&w, in, &err);
        CHECK(err && strstr(t, "resend the edit unchanged") && strstr(t, "\n*4:\n"), "terminal anchor reveal: %s", t);
        free(t);
        t = hlws_edit(&w, in, &err);
        char *got = read_rel(w.dir, "a.txt");
        CHECK(!err && str_eq(got, "one\nchanged\n"), "terminal anchor resend: %s / %s", t, got ? got : "");
        free(got);
        free(t);
        free(in);
        hlws_free(&w);
        passed++;
    }
    /* head_and_tail_inserts_need_a_tag_this_session_issued_for_the_file (omp a1d9a747db) */
    {
        const char *text = "alpha\nbeta\n";
        hlws_t w;
        hlws_init(&w, text);
        const char *ops[] = {"PUT >$:", "PUT <1:"};
        bool err;
        for (size_t i = 0; i < ARRAY_LEN(ops); i++) {
            char *in = xasprintf("[a.txt#0000]\n%s\n+pwned\n", ops[i]);
            char *t = hlws_edit(&w, in, &err);
            char *got = read_rel(w.dir, "a.txt");
            CHECK(err && str_eq(got, text), "unissued tag %s: %s / %s", ops[i], t, got ? got : "");
            free(got);
            free(t);
            free(in);
        }
        const char *stale = edit_store_record(&w.store, w.abs, "alpha\n", 1, 1);
        char *in = xasprintf("[a.txt#%s]\nPUT >$:\n+delta\n", stale);
        char *t = hlws_edit(&w, in, &err);
        char *got = read_rel(w.dir, "a.txt");
        CHECK(!err && strstr(t, "despite a stale snapshot tag") && str_eq(got, "alpha\nbeta\ndelta\n"), "issued stale tag: %s / %s", t,
              got ? got : "");
        free(got);
        free(t);
        free(in);
        hlws_free(&w);
        passed++;
    }
    /* header_only_input_gets_the_current_tag: the reply names the op forms */
    {
        hlws_t w;
        hlws_init(&w, "alpha\n");
        char *tag = file_tag("alpha\n", 6);
        char *in = xasprintf("[a.txt#%s]", tag);
        bool err;
        char *t = hlws_edit(&w, in, &err);
        const char *forms[] = {"`PUT N.=M:`", "`PUT <N:`", "`PUT >N:`", "`+`-prefixed body rows", "`CUT N.=M`"};
        for (size_t i = 0; i < ARRAY_LEN(forms); i++) CHECK(err && strstr(t, forms[i]), "header-only %s: %s", forms[i], t);
        free(t);
        free(in);
        free(tag);
        hlws_free(&w);
        passed++;
    }
    /* rescue_shifted_anchors: a follow-up edit below an earlier shifting edit anchors the moved line at its new number */
    {
        const char *v1 = "head\nfirst line here\nkeep\nconst target = compute(1);\ntail\n";
        const char *v2 = "head\nfirst line here\nadded line\nkeep\nconst target = compute(1);\ntail\n";
        hlws_t w;
        hlws_init(&w, v2);
        edit_store_record(&w.store, w.abs, v1, 4, 4); /* the read showed `const target` as line 4 */
        const char *tag = edit_store_record(&w.store, w.abs, v2, 1, 3);
        char *in = xasprintf("[a.txt#%s]\nPUT 5.=5:\n+const target = compute(1); // checked\n", tag);
        bool err;
        char *t = hlws_edit(&w, in, &err);
        char *got = read_rel(w.dir, "a.txt");
        CHECK(!err && got && strstr(got, "compute(1); // checked"), "shifted anchor rescued: %s", t);
        free(got);
        free(t);
        free(in);
        /* a stale number whose payload does not carry the line's content stays rejected */
        in = xasprintf("[a.txt#%s]\nPUT 6.=6:\n+other\n", tag);
        hlws_free(&w);
        hlws_init(&w, v2);
        edit_store_record(&w.store, w.abs, v1, 5, 5);
        tag = edit_store_record(&w.store, w.abs, v2, 1, 3);
        free(in);
        in = xasprintf("[a.txt#%s]\nPUT 6.=6:\n+other\n", tag);
        t = hlws_edit(&w, in, &err);
        CHECK(err && strstr(t, "never displayed"), "unrescued anchor: %s", t);
        free(t);
        free(in);
        hlws_free(&w);
        passed++;
    }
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

/* a missed multi-line find: the correction keeps every line and can be sent back as it is (sloppy.rs, omp a68762c1a9) */
static void test_sloppy_multiline_correction(void) {
    static const char *const cases[][3] = {
        {"\tlet a = one(1);\n\tlet b = two(2);\nend();\n",
         "@@:open a.txt\n@@:find\nlet a = one(9);\nlet b = two(9);\n@@:rep\n\tlet a = 1;\n\tlet b = 2;\n",
         "\tlet a = 1;\n\tlet b = 2;\nend();\n"},
        {"let a = one(1);\nmid();\nend();\n",
         "@@:open a.txt\n@@:find\nlet a = one(9);\n…\nend();\n@@:rep\nlet a = 1;\n…\nend();\n",
         "let a = 1;\nmid();\nend();\n"},
        {"let a = one(1);\nlet b = two(2); // keep\n",
         "@@:open a.txt\n@@:find\nlet a = one(9);\nlet b = two(2);\n@@:rep\nlet a = 1;\nlet b = 2;\n",
         "let a = 1;\nlet b = 2; // keep\n"},
    };
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        srun_t r = sl_run("a.txt", cases[i][0], NULL, NULL, cases[i][1]);
        const char *payload = strstr(r.text, "@@:open a.txt");
        CHECK(r.is_error && payload, "drifted find %zu: %s", i, r.text);
        if (payload) sl_case(cases[i][0], payload, cases[i][2], NULL);
        srun_free(&r);
    }
    static const char *const none[] = {"let a = one(1);\nunrelated text\n",
                                       "let a = one(1);\nlet b = two(2);\n\nlet a = one(1);\nlet b = two(2);\n"};
    for (size_t i = 0; i < ARRAY_LEN(none); i++) {
        srun_t r = sl_run("a.txt", none[i], NULL, NULL, "@@:open a.txt\n@@:find\nlet a = one(9);\nlet b = two(9);\n@@:rep\nx\n");
        CHECK(r.is_error && !strstr(r.text, "@@:open a.txt") && strstr(r.text, "1: let a = one(1);"), "no single match %zu: %s", i, r.text);
        srun_free(&r);
        passed++;
    }
}

/* a rejected operation that overlapped an applied one says so once (sloppy.rs, omp 41fc6d9bdb) */
static void test_sloppy_overlap_note(void) {
    const char *note = "Note: operation 2 overlaps operation 1, so it was located in the file as operation 1 left it.";
    srun_t r = sl_run("a.txt", "const value = oldValue;\n", NULL, NULL,
                      "@@:open a.txt\n@@:find\nconst value = oldValue;\n@@:rep\nconst value = newValue;\n@@:find\noldValue\n"
                      "@@:rep\nnewerValue\n");
    char *want = xasprintf("%s\nOperation 2 did not match a.txt", note);
    CHECK(r.rejected && str_count(r.text, note) == 1 && strstr(r.text, want), "overlap note: %s", r.text);
    free(want);
    srun_free(&r);
    passed++;
}

/* every file of one payload is in the repository of the first (payload-scope.ts, omp 912419108b) */
static void test_payload_scope(void) {
    char *dir = fs_mktempdir("omc-scope"), *root = path_real(dir);
    write_file(root, "one/.git/HEAD", "ref: refs/heads/main\n");
    write_file(root, "two/.git/HEAD", "ref: refs/heads/main\n");
    write_file(root, "tree/.git", "gitdir: ../one/.git/worktrees/tree\n");
    write_file(root, "one/.git/worktrees/tree/commondir", "../..\n");
    write_file(root, "loose/x", "");
    char *cwd = path_join(root, "one");
    pe_opts_t o = opts_for(cwd, NULL);
    static const struct {
        const char *a, *b;
        bool ok;
    } cases[] = {{"a.c", "src/new/b.c", true},   {"a.c", "../tree/b.c", true}, {"a.c", "../two/b.c", false},
                 {"a.c", "../loose/x", false},   {"a.c", ".git/hooks/pre-commit", false}, {"../loose/a", "../loose/x", true},
                 {"local://a.md", "local://b.md", true}, {"a.c", "local://b.md", false}, {"ssh://h/a", "ssh://i/a", false}};
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        strvec_t t = {0};
        strvec_push(&t, cases[i].a);
        strvec_push(&t, cases[i].b);
        char *why = pe_outside_first(&o, &t, "`# path` line", "put it in a code fence");
        CHECK(!why == cases[i].ok, "scope %s + %s: %s", cases[i].a, cases[i].b, why ? why : "allowed");
        if (i == 2)
            CHECK(str_eq(why, "Nothing was edited: `../two/b.c` is outside the repository of `a.c`, the first file of this call. If "
                              "you meant to edit it, use a separate edit call. If a `# path` line is file text you are writing, not "
                              "a file to edit, put it in a code fence."),
                  "scope text: %s", why ? why : "");
        free(why);
        strvec_free(&t);
        passed++;
    }
    free(cwd);
    fs_rm_rf(root);
    free(root);
    free(dir);
}

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_post_write_verification();
    test_fuzzy_replace_all_blank();
    test_diff_renderers();
    test_parser_errors();
    test_sloppy_parse_units();
    test_sloppy_upstream();
    test_sloppy_update_patch();
    test_sloppy_multiline_correction();
    test_sloppy_overlap_note();
    test_payload_scope();
    test_hashline_resend();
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
