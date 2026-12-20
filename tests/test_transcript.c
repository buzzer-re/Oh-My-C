/* test_transcript.c - /export-transcript and /import-transcript (src/session/transcript.c): folder rewriting rules and
 * a round trip between two "machines" (two homes, cwds and session dirs under one temp dir). */
#include "session/session.h"
#include "session/transcript.h"
#include "tools/artifacts.h"

#include "core/fs.h"

#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(c_)                                                                                    \
    do {                                                                                             \
        if (!(c_)) {                                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c_);                   \
            failures++;                                                                              \
        }                                                                                            \
    } while (0)

static char *rw(const char *s, const strvec_t *from, const strvec_t *to) {
    size_t n;
    char *r = transcript_rewrite_paths(s, strlen(s), from, to, &n);
    return r ? r : xstrdup(s);
}

static void test_rewrite(void) {
    strvec_t from = {0}, to = {0};
    strvec_push(&from, "/home/ann");
    strvec_push(&to, "/Users/bob");
    strvec_push(&from, "/home/ann/proj");
    strvec_push(&to, "/work/proj");
    static const char *const CASES[][2] = {
        {"cd /home/ann/proj && ls", "cd /work/proj && ls"},                 /* the longest match wins */
        {"/home/ann/proj/src/a.c:12", "/work/proj/src/a.c:12"},             /* below it */
        {"/home/ann/project2", "/Users/bob/project2"},                      /* a sibling is not the project */
        {"/home/ann/proj.git", "/Users/bob/proj.git"},                      /* nor a longer name */
        {"edited /home/ann/proj.", "edited /work/proj."},                   /* a sentence's full stop ends a path */
        {"/x/home/ann/proj", "/x/home/ann/proj"},                           /* not a prefix: left alone */
        {"file:///home/ann/proj/a", "file:///work/proj/a"},                 /* URIs */
        {"\"/home/ann\"", "\"/Users/bob\""},                                /* the whole home */
        {"/home/anna", "/home/anna"},                                       /* another user */
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        char *r = rw(CASES[i][0], &from, &to);
        if (strcmp(r, CASES[i][1])) {
            fprintf(stderr, "rewrite %s: got %s want %s\n", CASES[i][0], r, CASES[i][1]);
            failures++;
        }
        free(r);
    }
    size_t n;
    CHECK(!transcript_rewrite_paths("nothing here", 12, &from, &to, &n));
    strvec_free(&from);
    strvec_free(&to);
}

static json_t *text_msg(const char *role, const char *text) {
    json_t *m = json_obj(), *c = json_arr(), *b = json_obj();
    json_set_str(m, "role", role);
    json_set_str(b, "type", "text");
    json_set_str(b, "text", text);
    json_push(c, b);
    json_set(m, "content", c);
    return m;
}

static void add(session_t *s, json_t *m) {
    session_append_message(s, m);
    json_free(m);
}

/* machine A writes a session with artifacts; machine B imports it under its own cwd, home and sessions dir */
static void test_round_trip(const char *root) {
    char *home_a = path_join(root, "a-home"), *cwd_a = path_join(home_a, "proj"), *sdir_a = path_join(root, "a-sessions");
    char *home_b = home_dir() ? xstrdup(home_dir()) : NULL, *cwd_b = path_join(root, "b-work"),
         *sdir_b = path_join(root, "b-sessions");
    char *extra_b = path_join(root, "b-extra");
    fs_mkdir_p(cwd_a, 0700);
    fs_mkdir_p(cwd_b, 0700);
    fs_mkdir_p(extra_b, 0700);

    session_t *s = session_create(cwd_a, sdir_a);
    session_set_title(s, "Port the parser", "user");
    json_t *dirs = json_arr();
    json_push_str(dirs, "/nowhere/at/all");
    json_set(s->header, "additionalDirectories", dirs);
    add(s, text_msg("user", "Read the parser"));
    char *a_path = xasprintf("Found %s/src/parse.c and %s/notes.md", cwd_a, home_a);
    json_t *m = text_msg("assistant", a_path);
    json_t *think = json_obj(); /* signed: must survive byte for byte */
    json_set_str(think, "type", "thinking");
    char *thought = xasprintf("look in %s", cwd_a);
    json_set_str(think, "thinking", thought);
    json_set_str(think, "thinkingSignature", "sig");
    json_arr_insert(json_get_arr(m, "content"), 0, think);
    add(s, m);
    /* a native Anthropic compaction: its content is signed, its omc-side files list is not */
    char *signed_text = xasprintf("## Goal\nfix %s/src/parse.c", cwd_a), *files_a = xasprintf("# %s/src/", cwd_a);
    json_t *ce = json_obj(), *pd = json_obj(), *an = json_obj();
    json_set_str(ce, "type", "compaction");
    json_set_str(ce, "summary", signed_text);
    json_set_str(an, "provider", "anthropic");
    json_set_str(an, "content", signed_text);
    json_set_str(an, "signature", "sig");
    json_set_str(an, "filesText", files_a);
    json_set(pd, "anthropicCompaction", an);
    json_set(ce, "preserveData", pd);
    session_append_entry(s, ce);
    CHECK(session_ensure_on_disk(s) == 0);
    char *adir = artifacts_dir_for_session(s->file);
    char *spill = path_join(adir, "1.log"), *bin = path_join3(adir, "local", "img.bin");
    char *spill_text = xasprintf("ls %s\n", cwd_a);
    char *bin_dir = path_dirname(bin);
    fs_mkdir_p(bin_dir, 0700);
    free(bin_dir);
    fs_write(bin, "\x00\x01\xff/x", 5);
    fs_write(spill, spill_text, strlen(spill_text));

    char *out = path_join(root, "t.jsonl"), *err = NULL;
    transcript_stats_t st;
    CHECK(transcript_export(s, out, &st, &err) == 0);
    CHECK(st.entries == 3 && st.files == 2);
    /* the export ran under this process's HOME: make it look written on machine A */
    char *text = fs_read(out, NULL), *nl = text ? strchr(text, '\n') : NULL;
    CHECK(nl);
    if (nl) {
        *nl = 0;
        json_t *meta = json_parse_str(text);
        CHECK(str_eq(json_get_str(meta, "type"), "omc-transcript") && str_eq(json_get_str(meta, "cwd"), cwd_a));
        json_set_str(meta, "home", home_a);
        char *line = json_dump(meta, 0), *whole = xasprintf("%s\n%s", line, nl + 1);
        fs_write(out, whole, strlen(whole));
        free(whole);
        free(line);
        json_free(meta);
    }
    free(text);
    free(err);
    err = NULL;

    /* "the other machine": its own cwd and sessions dir, plus a map for the extra folder */
    strvec_t maps = {0};
    char *map = xasprintf("/nowhere/at/all=%s", extra_b);
    strvec_push(&maps, map);
    char *file = transcript_import(out, cwd_b, sdir_b, &maps, &st, &err);
    CHECK(file && !err);
    CHECK(st.entries == 3 && st.files == 2 && st.dropped_dirs == 0);
    session_t *n = file ? session_open(file, &err) : NULL;
    CHECK(n);
    if (n) {
        CHECK(str_eq(session_cwd(n), cwd_b));
        CHECK(!str_eq(session_id(n), session_id(s)));
        CHECK(str_eq(n->title, "Port the parser"));
        CHECK(str_starts(n->file, sdir_b));
        CHECK(str_eq(json_get_str(n->header, "timestamp"), json_get_str(s->header, "timestamp")));
        json_t *nd = json_get_arr(n->header, "additionalDirectories");
        CHECK(json_len(nd) == 1 && str_eq(json_sv(json_at(nd, 0)), extra_b));
        CHECK(json_len(n->entries) == 3);
        const json_t *content = json_get_arr(json_get(json_at(n->entries, 1), "message"), "content");
        char *want = xasprintf("Found %s/src/parse.c and %s/notes.md", cwd_b, home_b);
        CHECK(str_eq(json_get_str(json_at(content, 1), "text"), want));
        CHECK(str_eq(json_get_str(json_at(content, 0), "thinking"), thought));
        free(want);
        const json_t *nan = json_get_obj(json_get_obj(json_at(n->entries, 2), "preserveData"), "anthropicCompaction");
        char *files_b = xasprintf("# %s/src/", cwd_b);
        CHECK(str_eq(json_get_str(nan, "content"), signed_text) && str_eq(json_get_str(nan, "signature"), "sig"));
        CHECK(str_eq(json_get_str(nan, "filesText"), files_b));
        free(files_b);
        char *nadir = artifacts_dir_for_session(n->file), *nspill = path_join(nadir, "1.log");
        char *nbin = path_join3(nadir, "local", "img.bin");
        char *got = fs_read(nspill, NULL), *want_spill = xasprintf("ls %s\n", cwd_b);
        CHECK(got && str_eq(got, want_spill));
        size_t bl = 0;
        char *gb = fs_read(nbin, &bl);
        CHECK(gb && bl == 5 && !memcmp(gb, "\x00\x01\xff/x", 5));
        free(gb);
        free(got);
        free(want_spill);
        free(nspill);
        free(nbin);
        free(nadir);
        session_free(n);
    }
    free(file);
    free(err);
    err = NULL;

    /* without the map the missing folder is dropped */
    file = transcript_import(out, cwd_b, sdir_b, NULL, &st, &err);
    CHECK(file && st.dropped_dirs == 1);
    free(file);
    free(err);
    err = NULL;

    /* a file record must stay inside the new session's artifacts */
    char *evil = path_join(root, "evil.jsonl");
    const char *body = "{\"type\":\"omc-transcript\",\"version\":1,\"cwd\":\"/x\"}\n"
                       "{\"type\":\"session\",\"version\":3,\"id\":\"x\",\"cwd\":\"/x\"}\n"
                       "{\"type\":\"message\",\"id\":\"aa\",\"parentId\":null,\"message\":{\"role\":\"user\",\"content\":\"hi\"}}\n"
                       "{\"type\":\"omc-transcript-file\",\"path\":\"artifacts/../../escape\",\"encoding\":\"utf8\",\"data\":\"x\"}\n";
    fs_write(evil, body, strlen(body));
    file = transcript_import(evil, cwd_b, sdir_b, NULL, &st, &err);
    CHECK(!file && err && strstr(err, "invalid file record"));
    free(err);
    err = NULL;
    /* a session file is not a transcript */
    file = transcript_import(s->file, cwd_b, sdir_b, NULL, &st, &err);
    CHECK(!file && err && strstr(err, "is not an omc transcript"));
    free(err);
    err = NULL;
    /* an empty session has nothing to export */
    session_t *empty = session_create(cwd_a, sdir_a);
    CHECK(transcript_export(empty, out, &st, &err) == -1 && err);
    session_free(empty);
    free(err);

    free(evil);
    strvec_free(&maps);
    free(map);
    free(out);
    free(spill_text);
    free(spill);
    free(bin);
    free(adir);
    free(thought);
    free(signed_text);
    free(files_a);
    free(a_path);
    session_free(s);
    free(home_a);
    free(cwd_a);
    free(sdir_a);
    free(home_b);
    free(cwd_b);
    free(sdir_b);
    free(extra_b);
}

int main(void) {
    char *root = fs_mktempdir("omc-transcript");
    char *home = path_join(root, "b-home"), *agent = path_join(home, ".omc/agent");
    fs_mkdir_p(agent, 0700);
    setenv("HOME", home, 1); /* never the real agent dir: leases and blobs go here */
    setenv("OMC_CODING_AGENT_DIR", agent, 1);
    test_rewrite();
    test_round_trip(root);
    fs_rm_rf(root);
    free(root);
    free(home);
    free(agent);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
