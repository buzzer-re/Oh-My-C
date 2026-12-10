/* test_sessionlink.c - /switch-folder's session links (src/session/session.c, omc-only): a session listed in a second
 * folder through `<id>.link.json`, deduplicated in the all-projects listing, re-found after a move, pruned once gone. */
#include "session/session.h"

#include "core/fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c_)                                                                                    \
    do {                                                                                             \
        if (!(c_)) {                                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c_);                   \
            failures++;                                                                              \
        }                                                                                            \
    } while (0)

static size_t count_id(const session_list_t *l, const char *id, size_t *linked) {
    size_t n = 0;
    *linked = 0;
    for (size_t i = 0; i < l->n; i++)
        if (str_eq(l->v[i].id, id)) {
            n++;
            if (l->v[i].link) (*linked)++;
        }
    return n;
}

int main(void) {
    char *root = fs_mktempdir("omc-sessionlink");
    char *home = path_join(root, "home"), *agent = path_join(home, ".omc/agent");
    fs_mkdir_p(agent, 0700);
    setenv("HOME", home, 1); /* never the real agent dir */
    setenv("OMC_CODING_AGENT_DIR", agent, 1);
    char *a = path_join(root, "proj-a"), *b = path_join(root, "proj-b");
    fs_mkdir_p(a, 0700);
    fs_mkdir_p(b, 0700);
    char *dir_a = session_dir_for_cwd(a), *dir_b = session_dir_for_cwd(b);

    session_t *s = session_create(a, NULL);
    json_t *m = json_obj();
    json_set_str(m, "role", "user");
    json_set_str(m, "content", "hello from a");
    session_append_message(s, m);
    json_free(m);
    CHECK(session_ensure_on_disk(s) == 0);
    char *id = xstrdup(session_id(s)), *file = xstrdup(s->file);
    session_free(s);

    char *err = NULL, *link = NULL;
    /* its own folder: nothing to link */
    CHECK(session_link_here(file, dir_a, NULL, &err) == -1 && err && strstr(err, "already belongs"));
    free(err);
    err = NULL;
    CHECK(session_link_here(file, dir_b, &link, &err) == 0 && !err && link && fs_is_file(link));
    CHECK(session_link_here(file, dir_b, NULL, &err) == 0); /* again: the link is refreshed */

    session_list_t l;
    size_t linked;
    CHECK(session_list(dir_b, &l) == 0 && count_id(&l, id, &linked) == 1 && linked == 1);
    CHECK(l.n == 1 && str_eq(l.v[0].path, file) && str_eq(l.v[0].cwd, a)); /* the original file, its own cwd */
    session_list_free(&l);
    CHECK(session_list(dir_a, &l) == 0 && count_id(&l, id, &linked) == 1 && linked == 0);
    session_list_free(&l);
    CHECK(session_list_titled(dir_b, &l) == 0); /* untitled: the first pass shows nothing, the link included */
    session_list_free(&l);
    session_list_all(&l); /* once across projects */
    CHECK(count_id(&l, id, &linked) == 1 && linked == 0);
    session_list_free(&l);
    char *resolved = session_resolve(id, b); /* /resume <id> in the linked folder */
    CHECK(str_eq(resolved, file));
    free(resolved);

    /* the session moves (/move): the link follows it by id */
    char *c = path_join(root, "proj-c");
    fs_mkdir_p(c, 0700);
    session_t *o = session_open(file, &err);
    CHECK(o && session_move(o, c, &err) == 0);
    char *moved = o ? xstrdup(o->file) : NULL;
    if (o) session_free(o);
    CHECK(moved && !fs_exists(file) && fs_is_file(moved));
    CHECK(session_list(dir_b, &l) == 0 && l.n == 1 && str_eq(l.v[0].path, moved));
    session_list_free(&l);
    char *text = fs_read(link, NULL);
    CHECK(text && strstr(text, moved)); /* rewritten to the new place */
    free(text);

    /* the session is deleted: its link goes with it */
    unlink(moved);
    CHECK(session_list(dir_b, &l) == 0 && l.n == 0);
    session_list_free(&l);
    CHECK(!fs_exists(link));

    fs_rm_rf(root);
    free(moved);
    free(c);
    free(link);
    free(err);
    free(id);
    free(file);
    free(dir_a);
    free(dir_b);
    free(a);
    free(b);
    free(home);
    free(agent);
    free(root);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
