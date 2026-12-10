/* settings read on several threads while another writes (an embedder runs sessions on several threads, and creating
 * one writes a runtime setting): readers take no lock and keep borrowed pointers into the effective tree, so a
 * rebuild publishes a new tree and never frees one a reader may hold; a write that changes nothing does not rebuild.
 * Built with ASan (`make OPT="-O1 -g -fsanitize=address" ...`) the threaded part fails on any read of a freed tree. */
#include "config/settings.h"
#include "core/fs.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h> /* mkdtemp on macOS */
#include <time.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

static atomic_bool g_stop;

static void *reader(void *ud) {
    (void)ud;
    size_t seen = 0;
    while (!atomic_load(&g_stop)) {
        const char *s = settings_str("modelRoles.default", "");
        seen += strlen(s);  /* walks the string: a freed one is caught by ASan */
        seen += settings_bool("compaction.enabled", false);
        seen += (size_t)settings_int("task.maxConcurrency", 0);
        json_t *eff = settings_effective();
        seen += json_path(eff, "theme.dark") != NULL;
    }
    return (void *)seen;
}

int main(void) {
    char tmpl[512];
    char *tmpd = path_normalize(getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    snprintf(tmpl, sizeof tmpl, "%s/omc-settings-threads-XXXXXX", tmpd);
    free(tmpd);
    char *root = mkdtemp(tmpl);
    if (!root) return 1;
    char *agent = path_join(root, "agent");
    fs_mkdir_p(agent, 0700);
    setenv("OMC_CODING_AGENT_DIR", agent, 1);
    char *cwd = path_join(root, "work");
    fs_mkdir_p(cwd, 0700);
    settings_init(cwd, NULL);

    /* a write that changes nothing keeps the tree */
    settings_set_runtime_quiet("modelRoles.default", json_str("p/one"));
    json_t *before = settings_effective();
    settings_set_runtime_quiet("modelRoles.default", json_str("p/one"));
    CHECK(settings_effective() == before);
    /* a value read before a change stays valid after it, and the change shows */
    const char *old = settings_str("modelRoles.default", NULL);
    settings_set_runtime_quiet("modelRoles.default", json_str("p/two"));
    CHECK(settings_effective() != before);
    CHECK(old && !strcmp(old, "p/one"));
    CHECK(!strcmp(settings_str("modelRoles.default", ""), "p/two"));

    /* readers on three threads while one writes, about half a second */
    pthread_t r[3];
    for (int i = 0; i < 3; i++) pthread_create(&r[i], NULL, reader, NULL);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int writes = 0;
    do {
        settings_set_runtime_quiet("modelRoles.default", json_str(writes % 2 ? "p/one" : "p/two"));
        writes++;
        clock_gettime(CLOCK_MONOTONIC, &t);
    } while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 500);
    atomic_store(&g_stop, true);
    for (int i = 0; i < 3; i++) pthread_join(r[i], NULL);
    CHECK(writes > 10);

    /* the main config listed as a --config overlay: global writes show at once, clearing too, and a later overlay
     * still wins (omp b449ff0e82) */
    settings_unset_runtime("modelRoles.default");
    char *main_cfg = path_join(agent, "config.yml"), *later = path_join(root, "later.yml");
    const char *main_text = "task:\n  maxConcurrency: 4\n", *later_text = "startup:\n  quiet: true\n";
    fs_write_atomic(main_cfg, main_text, strlen(main_text), 0600);
    fs_write_atomic(later, later_text, strlen(later_text), 0600);
    strvec_t ov = {0};
    strvec_push(&ov, main_cfg);
    strvec_push(&ov, later);
    settings_init(cwd, &ov);
    CHECK(settings_int("task.maxConcurrency", 0) == 4);
    settings_set_global("task.maxConcurrency", json_num(8));
    CHECK(settings_int("task.maxConcurrency", 0) == 8);
    settings_unset_global("task.maxConcurrency");
    CHECK(settings_int("task.maxConcurrency", 0) == 32);
    settings_set_global_entry("task", "maxConcurrency", json_num(6));
    CHECK(settings_int("task.maxConcurrency", 0) == 6);
    settings_set_global("startup.quiet", json_bool(false));
    CHECK(settings_bool("startup.quiet", false));
    strvec_free(&ov);
    free(main_cfg);
    free(later);

    fs_rm_rf(root);
    free(agent);
    free(cwd);
    if (fails) fprintf(stderr, "test_settings_threads: %d failure(s)\n", fails);
    else printf("test_settings_threads: ok (%d writes)\n", writes);
    return fails ? 1 : 0;
}
