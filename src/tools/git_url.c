/* git_url.c - `git://` internal URLs (port of omp internal-urls/git-protocol.ts, v19.7.0) over the git CLI (omp reads
 * through its vcs natives; the CLI forms are the ones its natives use for reftable repositories):
 *   git://                 HEAD, working tree summary, local branches (20 shown), worktrees, tags, recent commits
 *   git://status           working-tree buckets and upstream ahead/behind (?untracked=no|normal|all, ?path=)
 *   git://log[/<rev>|<a..b>]   commit history (?limit=1-200, default 30; ?path=; ?grep=, fixed string, any case)
 *   git://commit/<rev>     commit metadata, diff stats and the patch (?stat=1, ?path=; git://<rev> as a fallback)
 *   git://branch/<name>    tip commit, ahead/behind the default branch, recent commits
 *   git://tag/<name>       target commit and the tags at it
 *   git://diff[/staged|/unstaged|/<base>|/<a..b>|/<a...b>]   stats + patch (?stat=1, ?path=)
 *   git://show/<rev>:<path>    a file or directory as of <rev>, path from the repository root
 * Patches past 64 KiB spill to local://<N>.log (up to 64 MiB) when the session has spill storage. */
#include "tools/iurl.h"
#include "core/fs.h"
#include "core/proc.h"
#include "tools/artifacts.h"
#include "tools/readfmt.h"

#include <ctype.h>
#include <sys/stat.h>

#define OVERVIEW_BRANCH_LIMIT 20
#define OVERVIEW_TAG_LIMIT 20
#define OVERVIEW_COMMIT_LIMIT 15
#define BRANCH_COMMIT_LIMIT 15
#define EMPTY_TREE_SHA "4b825dc642cb6eb9a060e54bf8d69288fbee4904"

/* a git command's stdout (trailing newlines kept unless `trim`), NULL on a non-zero exit */
static char *git_run(const char *cwd, const char *const *argv, size_t cap, bool *truncated, int *exit_code) {
    proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true, .max_output = cap};
    proc_result_t r;
    if (proc_run(argv, &o, &r) != 0) return NULL;
    char *out = NULL;
    if (exit_code) *exit_code = r.exit_code;
    if (r.exit_code == 0 && !r.spawn_errno) out = xstrndup(r.out ? r.out : "", r.out_len);
    if (truncated) *truncated = r.truncated;
    proc_result_free(&r);
    return out;
}

static char *git_line(const char *cwd, const char *const *argv) {
    char *o = git_run(cwd, argv, 0, NULL, NULL);
    if (!o) return NULL;
    size_t n = strlen(o);
    while (n && (o[n - 1] == '\n' || o[n - 1] == '\r')) o[--n] = 0;
    if (!*o) {
        free(o);
        return NULL;
    }
    return o;
}

static void git_lines(const char *cwd, const char *const *argv, strvec_t *out) {
    char *o = git_run(cwd, argv, 0, NULL, NULL);
    if (!o) return;
    strvec_t l = str_split(o, "\n");
    for (size_t i = 0; i < l.n; i++) {
        size_t n = strlen(l.v[i]);
        if (n && l.v[i][n - 1] == '\r') l.v[i][n - 1] = 0;
        if (*l.v[i]) strvec_push(out, l.v[i]);
    }
    strvec_free(&l);
    free(o);
}

static bool in_repo(const char *cwd) {
    const char *argv[] = {"git", "rev-parse", "--git-dir", NULL};
    char *o = git_line(cwd, argv);
    free(o);
    return o != NULL;
}

typedef struct {
    char *branch, *commit;
    bool symbolic;
} head_t;

static head_t read_head(const char *cwd) {
    head_t h = {0};
    const char *sym[] = {"git", "symbolic-ref", "-q", "HEAD", NULL};
    char *ref = git_line(cwd, sym);
    h.symbolic = ref != NULL;
    if (ref && str_starts(ref, "refs/heads/")) h.branch = xstrdup(ref + 11);
    free(ref);
    const char *rp[] = {"git", "rev-parse", "--verify", "-q", "HEAD", NULL};
    h.commit = git_line(cwd, rp);
    return h;
}

static void head_free(head_t *h) { free(h->branch), free(h->commit); }

static char *short7(const char *sha) { return xstrndup(sha, 7); }

/* localeCompare(numeric, sensitivity base), descending, for sortTagNames */
static int natural_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (*a == '0' && isdigit((unsigned char)a[1])) a++;
            while (*b == '0' && isdigit((unsigned char)b[1])) b++;
            const char *ra = a, *rb = b;
            while (isdigit((unsigned char)*ra)) ra++;
            while (isdigit((unsigned char)*rb)) rb++;
            if (ra - a != rb - b) return (ra - a) < (rb - b) ? -1 : 1;
            int c = strncmp(a, b, (size_t)(ra - a));
            if (c) return c;
            a = ra, b = rb;
            continue;
        }
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca < cb ? -1 : 1;
        a++, b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

/* listGitTags + sortTagNames */
static void list_tags(const char *cwd, strvec_t *out) {
    const char *argv[] = {"git", "for-each-ref", "--format=%(refname)", "refs/tags", NULL};
    strvec_t refs = {0};
    git_lines(cwd, argv, &refs);
    for (size_t i = 0; i < refs.n; i++)
        if (str_starts(refs.v[i], "refs/tags/") && refs.v[i][10] && !strvec_contains(out, refs.v[i] + 10))
            strvec_push(out, refs.v[i] + 10);
    strvec_free(&refs);
    for (size_t a = 1; a < out->n; a++)
        for (size_t b = a; b > 0; b--) {
            int c = natural_cmp(out->v[b], out->v[b - 1]);
            if (!c) c = strcmp(out->v[b], out->v[b - 1]);
            if (c <= 0) break;
            char *t = out->v[b - 1];
            out->v[b - 1] = out->v[b], out->v[b] = t;
        }
}

static int strp_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void list_branches(const char *cwd, strvec_t *out) {
    const char *argv[] = {"git", "for-each-ref", "--format=%(refname)", "refs/heads", NULL};
    strvec_t refs = {0};
    git_lines(cwd, argv, &refs);
    for (size_t i = 0; i < refs.n; i++)
        if (str_starts(refs.v[i], "refs/heads/")) strvec_push(out, refs.v[i] + 11);
    strvec_free(&refs);
    xqsort(out->v, out->n, sizeof(char *), strp_cmp);
}

static void log_onelines(const char *cwd, int count, strvec_t *out) {
    char *n = xasprintf("-%d", count);
    const char *argv[] = {"git", "log", n, "--oneline", "--no-decorate", NULL};
    git_lines(cwd, argv, out);
    free(n);
}

typedef struct {
    char *sha, *name, *email, *date, *message;
    strvec_t parents;
} commit_t;

static void commit_free(commit_t *c) {
    free(c->sha), free(c->name), free(c->email), free(c->date), free(c->message);
    strvec_free(&c->parents);
}

/* commitDetails: false when `rev` names no commit */
static bool commit_details(const char *cwd, const char *rev, commit_t *c, char **err) {
    memset(c, 0, sizeof *c);
    char *peeled = xasprintf("%s^{commit}", rev);
    const char *argv[] = {"git", "show", "-s", "--format=%H%x00%P%x00%an%x00%ae%x00%aI%x00%B", "--end-of-options", peeled, NULL};
    proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true};
    proc_result_t r;
    bool ok = proc_run(argv, &o, &r) == 0 && r.exit_code == 0 && !r.spawn_errno;
    free(peeled);
    if (!ok) { /* gix's rev-parse failure, as omp's natives word it */
        if (err) *err = xasprintf("git show: couldn't parse revision, input=\"%s\"", rev);
        proc_result_free(&r);
        return false;
    }
    const char *f[6] = {0};
    size_t k = 0, at = 0;
    for (size_t i = 0; i < r.out_len && k < 6; i++)
        if (r.out[i] == 0) {
            f[k++] = r.out + at;
            at = i + 1;
        }
    if (k < 5) {
        proc_result_free(&r);
        if (err) *err = xasprintf("unknown revision '%s'", rev);
        return false;
    }
    char *msg = xstrndup(r.out + at, r.out_len - at);
    c->sha = xstrdup(f[0]);
    strvec_t ps = str_split(f[1], " ");
    for (size_t i = 0; i < ps.n; i++)
        if (*ps.v[i]) strvec_push(&c->parents, ps.v[i]);
    strvec_free(&ps);
    c->name = xstrdup(f[2]);
    c->email = xstrdup(f[3]);
    c->date = xstrdup(f[4]);
    c->message = msg;
    proc_result_free(&r);
    return true;
}

static char *subject_of(const char *message) {
    size_t n = strcspn(message, "\r\n");
    char *l = xstrndup(message, n), *t = str_trim(l);
    free(l);
    return t;
}

static char *trim_end(const char *s) {
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* formatCommitMetadata */
static void commit_metadata(sb_t *b, const commit_t *c) {
    sb_appendf(b, "- Commit: `%s`\n- Author: %s <%s>", c->sha, c->name, c->email);
    if (*c->date) sb_appendf(b, "\n- Date: %s", c->date);
    if (c->parents.n) {
        sb_append(b, "\n- Parents: ");
        for (size_t i = 0; i < c->parents.n; i++) {
            char *s = short7(c->parents.v[i]);
            sb_appendf(b, "%s`%s`", i ? ", " : "", s);
            free(s);
        }
    }
    char *m = trim_end(c->message);
    sb_appendf(b, "\n\n%s", m);
    free(m);
}

/* ---------- query parameters (URLSearchParams) ---------- */

typedef struct {
    strvec_t keys, vals;
} query_t;

static char *query_decode(const char *s, size_t n) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '+') sb_putc(&b, ' ');
        else if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char hx[3] = {s[i + 1], s[i + 2], 0};
            sb_putc(&b, (char)strtol(hx, NULL, 16));
            i += 2;
        } else sb_putc(&b, s[i]);
    }
    return sb_detach(&b);
}

static void query_parse(const char *q, query_t *out) {
    memset(out, 0, sizeof *out);
    while (q && *q) {
        size_t n = strcspn(q, "&");
        const char *eq = memchr(q, '=', n);
        size_t kl = eq ? (size_t)(eq - q) : n;
        if (n) {
            strvec_push_own(&out->keys, query_decode(q, kl));
            strvec_push_own(&out->vals, eq ? query_decode(eq + 1, n - kl - 1) : xstrdup(""));
        }
        q += n + (q[n] == '&');
    }
}

static void query_free(query_t *q) {
    strvec_free(&q->keys);
    strvec_free(&q->vals);
}

/* searchParams.get: the first value, NULL when absent */
static const char *query_get(const query_t *q, const char *key) {
    for (size_t i = 0; i < q->keys.n; i++)
        if (!strcmp(q->keys.v[i], key)) return q->vals.v[i];
    return NULL;
}

/* searchParams.getAll(key) without empty entries */
static void query_all(const query_t *q, const char *key, strvec_t *out) {
    for (size_t i = 0; i < q->keys.n; i++)
        if (!strcmp(q->keys.v[i], key) && *q->vals.v[i]) strvec_push(out, q->vals.v[i]);
}

/* parseDiffQuery: ?stat=1|true|0|false and repeatable ?path= */
static bool diff_query(const query_t *q, bool *stat_only, strvec_t *files, char **err) {
    const char *stat = query_get(q, "stat");
    *stat_only = false;
    if (stat) {
        char *t = str_trim(stat), *l = str_lower(t);
        free(t);
        if (!strcmp(l, "1") || !strcmp(l, "true")) *stat_only = true;
        else if (strcmp(l, "0") && strcmp(l, "false")) {
            *err = xasprintf("Invalid ?stat=%s: expected 1, true, 0, or false", stat);
            free(l);
            return false;
        }
        free(l);
    }
    query_all(q, "path", files);
    return true;
}

/* ---------- shared formatting ---------- */

typedef struct {
    const char *cwd;
    artifact_store_t *spill; /* local://<N>.log spills; NULL: patches past 64 KiB show stats only */
} gctx_t;

/* `:(literal)<path>` pathspecs after `--` */
static void push_pathspecs(strvec_t *argv, const strvec_t *files) {
    strvec_push(argv, "--");
    for (size_t i = 0; files && i < files->n; i++) strvec_push_own(argv, xasprintf(":(literal)%s", files->v[i]));
}

static char *git_runv(const char *cwd, const strvec_t *args, size_t cap, bool *truncated) {
    const char **argv = xcalloc(args->n + 1, sizeof *argv);
    for (size_t i = 0; i < args->n; i++) argv[i] = args->v[i];
    char *o = git_run(cwd, argv, cap, truncated, NULL);
    free(argv);
    return o;
}

/* numstat over the diff `args` (after `git diff --numstat`): the formatNumstat lines appended to `b`; the number of
 * changed files, -1 when git failed */
static long numstat(const char *cwd, const strvec_t *args, const strvec_t *files, sb_t *b) {
    strvec_t argv = {0};
    const char *pre[] = {"git", "diff", "--numstat", "--no-renames", "--no-ext-diff", "--no-textconv"};
    for (size_t i = 0; i < ARRAY_LEN(pre); i++) strvec_push(&argv, pre[i]);
    for (size_t i = 0; i < args->n; i++) strvec_push(&argv, args->v[i]);
    push_pathspecs(&argv, files);
    char *o = git_runv(cwd, &argv, 0, NULL);
    strvec_free(&argv);
    if (!o) return -1;
    strvec_t lines = str_split(o, "\n");
    free(o);
    long long ta = 0, tr = 0;
    long n = 0;
    sb_t body = SB_INIT;
    for (size_t i = 0; i < lines.n; i++) {
        char *t1 = strchr(lines.v[i], '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        *t1 = 0, *t2 = 0;
        const char *path = t2 + 1;
        n++;
        if (!strcmp(lines.v[i], "-") && !strcmp(t1 + 1, "-")) sb_appendf(&body, "\n- `%s` (binary)", path);
        else {
            long long a = atoll(lines.v[i]), r = atoll(t1 + 1);
            ta += a, tr += r;
            sb_appendf(&body, "\n- `%s` (+%lld -%lld)", path, a, r);
        }
    }
    if (n) sb_appendf(b, "Files changed: %ld (+%lld -%lld)\n%s", n, ta, tr, sb_cstr(&body));
    sb_free(&body);
    strvec_free(&lines);
    return n;
}

#define INLINE_PATCH_BYTES (64 * 1024)
#define MAX_RENDERED_PATCH_BYTES (64 * 1024 * 1024)

/* renderPatchSection: the patch inline up to 64 KiB, else spilled to local://<N>.log (up to 64 MiB) or left out;
 * false when git failed */
static bool patch_section(const gctx_t *g, const strvec_t *args, const strvec_t *files, sb_t *b) {
    bool can_spill = g->spill != NULL;
    size_t cap = can_spill ? MAX_RENDERED_PATCH_BYTES : INLINE_PATCH_BYTES;
    strvec_t argv = {0};
    const char *pre[] = {"git", "diff", "--no-renames", "--no-ext-diff", "--no-textconv", "--no-color", "--src-prefix=a/",
                         "--dst-prefix=b/"};
    for (size_t i = 0; i < ARRAY_LEN(pre); i++) strvec_push(&argv, pre[i]);
    for (size_t i = 0; i < args->n; i++) strvec_push(&argv, args->v[i]);
    push_pathspecs(&argv, files);
    bool truncated = false;
    char *raw = git_runv(g->cwd, &argv, cap + 1, &truncated);
    strvec_free(&argv);
    if (!raw) return false;
    if (truncated || strlen(raw) > cap) {
        sb_append(b, can_spill ? "\n\n[Patch exceeds 64 MiB; stats only.]\n- Scope to a file/dir: append `?path=<path>` to this "
                                 "`git://` URL"
                               : "\n\n[Patch exceeds 64 KiB; stats only. Append ?path=<path> to scope.]");
        free(raw);
        return true;
    }
    char *patch = trim_end(raw);
    size_t bytes = strlen(patch);
    if (!bytes) {
    } else if (bytes > INLINE_PATCH_BYTES) {
        char *id = can_spill ? artifacts_save(g->spill, "git", raw, strlen(raw)) : NULL;
        char *sz = rf_fmt_bytes((int64_t)bytes);
        if (id) {
            char *url = artifacts_spill_url(id);
            sb_appendf(b, "\n\n## Patch\nFull patch (%s, %zu lines) saved to `%s`.\n- Scope to a file/dir: append "
                          "`?path=<path>` to this `git://` URL",
                       sz, str_count(patch, "\n") + 1, url);
            free(url);
        } else if (can_spill)
            sb_appendf(b, "\n\n[Patch (%s) exceeds the 64 KiB inline limit and could not be saved to an artifact; stats only. "
                          "Append ?path=<path> to scope.]",
                       sz);
        else sb_append(b, "\n\n[Patch exceeds 64 KiB; stats only. Append ?path=<path> to scope.]");
        free(sz);
        free(id);
    } else
        sb_appendf(b, "\n\n## Patch\n```diff\n%s\n```", patch);
    free(patch);
    free(raw);
    return true;
}

static void head_line(sb_t *b, const head_t *h) {
    char *s = h->commit ? short7(h->commit) : NULL;
    if (h->branch && h->commit) sb_appendf(b, "- Branch: `%s` (`%s`)", h->branch, s);
    else if (h->branch) sb_appendf(b, "- Branch: `%s` (unborn)", h->branch);
    else if (h->commit) sb_appendf(b, "- Detached HEAD: `%s`", s);
    else sb_appendf(b, "- HEAD: %s", h->symbolic ? "ref" : "detached");
    free(s);
}

/* the git directory (`--git-dir`, or `--git-common-dir` with `common`) as an absolute path (owned), NULL outside a repo */
static char *git_dir(const char *cwd, bool common) {
    const char *argv[] = {"git", "rev-parse", "--path-format=absolute", common ? "--git-common-dir" : "--git-dir", NULL};
    return git_line(cwd, argv);
}

static bool dir_has(const char *dir, const char *rel) {
    char *p = path_join(dir, rel);
    bool r = fs_exists(p);
    free(p);
    return r;
}

/* operationKind: the operation underway in this checkout, or `unmerged-index`; NULL when none */
static const char *operation_kind(const char *cwd) {
    char *gd = git_dir(cwd, false);
    if (!gd) return NULL;
    const char *k = NULL;
    if (dir_has(gd, "rebase-merge")) k = "rebase";
    else if (dir_has(gd, "rebase-apply")) k = dir_has(gd, "rebase-apply/applying") ? "am" : "rebase";
    else if (dir_has(gd, "MERGE_HEAD")) k = "merge";
    else if (dir_has(gd, "CHERRY_PICK_HEAD")) k = "cherry-pick";
    else if (dir_has(gd, "REVERT_HEAD")) k = "revert";
    else {
        char *todo_path = path_join(gd, "sequencer/todo");
        char *todo = fs_read(todo_path, NULL);
        free(todo_path);
        if (todo) {
            strvec_t lines = str_split(todo, "\n");
            for (size_t i = 0; i < lines.n && !k; i++) {
                char *t = str_trim(lines.v[i]);
                bool skip = !*t || *t == '#';
                if (!skip) {
                    if (str_starts(t, "revert ")) k = "revert";
                    else if (str_starts(t, "pick ")) k = "cherry-pick";
                    free(t);
                    break;
                }
                free(t);
            }
            strvec_free(&lines);
            free(todo);
        }
        if (!k) {
            const char *argv[] = {"git", "ls-files", "--unmerged", NULL};
            char *o = git_line(cwd, argv);
            if (o) k = "unmerged-index";
            free(o);
        }
    }
    free(gd);
    return k;
}

/* git status --porcelain=v1 -z (NULL on failure) */
static char *status_porcelain(const char *cwd, const char *untracked, const strvec_t *paths) {
    strvec_t argv = {0};
    strvec_push(&argv, "git");
    strvec_push(&argv, "status");
    strvec_push(&argv, "--porcelain=v1");
    strvec_push(&argv, "-z");
    strvec_push_own(&argv, xasprintf("--untracked-files=%s", untracked));
    if (paths && paths->n) push_pathspecs(&argv, paths);
    const char **v = xcalloc(argv.n + 1, sizeof *v);
    for (size_t i = 0; i < argv.n; i++) v[i] = argv.v[i];
    proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true};
    proc_result_t r;
    char *out = NULL;
    if (proc_run(v, &o, &r) == 0 && r.exit_code == 0 && !r.spawn_errno) {
        out = xmalloc(r.out_len + 1);
        if (r.out_len) memcpy(out, r.out, r.out_len);
        out[r.out_len] = 0;
        /* NUL-separated: keep the length by turning NULs into a sentinel the parser splits on */
        for (size_t i = 0; i < r.out_len; i++)
            if (!out[i]) out[i] = '\x01';
    }
    proc_result_free(&r);
    free(v);
    strvec_free(&argv);
    return out;
}

static char *overview(const char *cwd) {
    head_t h = read_head(cwd);
    strvec_t branches = {0}, tags = {0}, commits = {0};
    list_branches(cwd, &branches);
    list_tags(cwd, &tags);
    log_onelines(cwd, OVERVIEW_COMMIT_LIMIT, &commits);
    sb_t b = SB_INIT;
    sb_append(&b, "# Git Repository\n\n## HEAD\n");
    head_line(&b, &h);
    sb_append(&b, "\n\n## Working Tree\n");
    char *st = status_porcelain(cwd, "normal", NULL);
    const char *op = operation_kind(cwd);
    if (st) {
        long staged = 0, unstaged = 0, untracked = 0;
        strvec_t ent = str_split(st, "\x01");
        for (size_t i = 0; i < ent.n; i++) {
            const char *e = ent.v[i];
            if (strlen(e) < 2) continue;
            if (e[0] == '?' && e[1] == '?') untracked++;
            else {
                staged += e[0] != ' ';
                unstaged += e[1] != ' ';
                if ((e[0] == 'R' || e[0] == 'C') && i + 1 < ent.n) i++; /* the rename's source path */
            }
        }
        strvec_free(&ent);
        bool dirty = staged || unstaged || untracked;
        if (dirty) sb_appendf(&b, "- Status: %ld staged, %ld unstaged, %ld untracked", staged, unstaged, untracked);
        else sb_append(&b, "- Status: clean");
        if (op) sb_appendf(&b, "\n- Operation: %s", op);
        sb_append(&b, dirty ? "\n- Details: `git://status`, `git://diff`" : "\n- Details: `git://status`");
    } else {
        if (op) sb_appendf(&b, "- Operation: %s\n", op);
        sb_append(&b, "- Details: `git://status`");
    }
    free(st);
    sb_appendf(&b, "\n\n## Local Branches (%zu)", branches.n);
    if (!branches.n) sb_append(&b, "\n- (none)");
    else {
        size_t shown = MIN(branches.n, (size_t)OVERVIEW_BRANCH_LIMIT);
        long head_idx = -1;
        for (size_t i = 0; i < branches.n; i++)
            if (str_eq(h.branch, branches.v[i])) head_idx = (long)i;
        bool swap = branches.n > OVERVIEW_BRANCH_LIMIT && head_idx >= OVERVIEW_BRANCH_LIMIT;
        for (size_t i = 0; i < shown; i++) {
            const char *name = swap && i == shown - 1 ? branches.v[head_idx] : branches.v[i];
            sb_appendf(&b, "\n- `%s`%s", name, str_eq(h.branch, name) ? " *(HEAD)*" : "");
        }
        if (branches.n > shown) sb_appendf(&b, "\n- \xe2\x80\xa6 (+%zu more)", branches.n - shown);
    }
    /* worktrees: the primary and linked checkouts, listed when there is more than one */
    {
        const char *argv[] = {"git", "worktree", "list", "--porcelain", NULL};
        strvec_t wl = {0};
        git_lines(cwd, argv, &wl);
        strvec_t rows = {0};
        char *path = NULL, *wt_head = NULL, *wt_branch = NULL;
        for (size_t i = 0; i <= wl.n; i++) {
            const char *l = i < wl.n ? wl.v[i] : "worktree ";
            if (str_starts(l, "worktree ")) {
                if (path) {
                    char *label = wt_branch ? xstrdup(str_starts(wt_branch, "refs/heads/") ? wt_branch + 11 : wt_branch)
                                  : wt_head ? short7(wt_head)
                                            : xstrdup("detached");
                    strvec_push_own(&rows, xasprintf("- `%s` (`%s`)", path, label));
                    free(label);
                }
                free(path), free(wt_head), free(wt_branch);
                path = i < wl.n ? xstrdup(l + 9) : NULL;
                wt_head = wt_branch = NULL;
            } else if (str_starts(l, "HEAD ")) wt_head = xstrdup(l + 5);
            else if (str_starts(l, "branch ")) wt_branch = xstrdup(l + 7);
        }
        free(path), free(wt_head), free(wt_branch);
        if (rows.n > 1) {
            sb_appendf(&b, "\n\n## Worktrees (%zu)", rows.n);
            for (size_t i = 0; i < rows.n; i++) sb_appendf(&b, "\n%s", rows.v[i]);
        }
        strvec_free(&rows);
        strvec_free(&wl);
    }
    sb_appendf(&b, "\n\n## Tags (%zu)", tags.n);
    if (!tags.n) sb_append(&b, "\n- (none)");
    for (size_t i = 0; i < tags.n && i < OVERVIEW_TAG_LIMIT; i++) sb_appendf(&b, "\n- `%s`", tags.v[i]);
    if (tags.n > OVERVIEW_TAG_LIMIT) sb_appendf(&b, "\n- \xe2\x80\xa6 (+%zu more)", tags.n - OVERVIEW_TAG_LIMIT);
    sb_appendf(&b, "\n\n## Recent Commits (%zu)", commits.n);
    if (!commits.n) sb_append(&b, "\n- (none)");
    for (size_t i = 0; i < commits.n; i++) {
        char *sp = strchr(commits.v[i], ' ');
        if (!sp) sb_appendf(&b, "\n- `%s`", commits.v[i]);
        else sb_appendf(&b, "\n- `%.*s` %s", (int)(sp - commits.v[i]), commits.v[i], sp + 1);
    }
    strvec_free(&branches), strvec_free(&tags), strvec_free(&commits);
    head_free(&h);
    return sb_detach(&b);
}

static bool full_sha(const char *s) {
    if (strlen(s) != 40) return false;
    for (; *s; s++)
        if (!isxdigit((unsigned char)*s)) return false;
    return true;
}


/* resolveRef: an object id (a tag ref keeps its tag object) */
static char *resolve_ref(const char *cwd, const char *name) {
    const char *argv[] = {"git", "rev-parse", "--verify", "-q", "--end-of-options", name, NULL};
    return git_line(cwd, argv);
}

static char *branch_view(const char *cwd, const char *name, char **err) {
    char *ref = xasprintf("refs/heads/%s", name);
    char *resolved = resolve_ref(cwd, ref);
    free(ref);
    if (!resolved) resolved = resolve_ref(cwd, name);
    if (!resolved) {
        *err = xasprintf("Git branch not found: %s", name);
        return NULL;
    }
    commit_t c;
    char *why = NULL;
    if (!commit_details(cwd, resolved, &c, &why)) {
        *err = why ? why : xasprintf("Git branch not found: %s", name);
        free(resolved);
        return NULL;
    }
    head_t h = read_head(cwd);
    /* resolveDefaultBaseRef: origin's or upstream's HEAD, unless it is this branch */
    char *def = NULL, *base_sha = NULL;
    static const char *const remotes[] = {"origin", "upstream"};
    for (size_t r = 0; r < 2 && !def; r++) {
        char *sr = xasprintf("refs/remotes/%s/HEAD", remotes[r]), *pre = xasprintf("refs/remotes/%s/", remotes[r]);
        const char *argv[] = {"git", "symbolic-ref", "-q", sr, NULL};
        char *t = git_line(cwd, argv);
        if (t && str_starts(t, pre) && t[strlen(pre)]) def = xstrdup(t + strlen(pre));
        free(t), free(sr), free(pre);
    }
    if (def && strcmp(def, name)) {
        char *lr = xasprintf("refs/heads/%s", def), *or = xasprintf("origin/%s", def);
        base_sha = resolve_ref(cwd, lr);
        if (!base_sha) base_sha = resolve_ref(cwd, def);
        if (!base_sha) base_sha = resolve_ref(cwd, or);
        free(lr), free(or);
    }
    sb_t b = SB_INIT;
    sb_appendf(&b, "# Branch `%s`\n", name);
    if (str_eq(h.branch, name)) sb_append(&b, "\n- Status: current HEAD branch");
    if (base_sha) {
        char *r1 = xasprintf("%s..%s", base_sha, resolved), *r2 = xasprintf("%s..%s", resolved, base_sha);
        const char *a1[] = {"git", "rev-list", "--reverse", r1, NULL}, *a2[] = {"git", "rev-list", "--reverse", r2, NULL};
        strvec_t ahead = {0}, behind = {0};
        git_lines(cwd, a1, &ahead);
        git_lines(cwd, a2, &behind);
        sb_appendf(&b, "\n- Compared to `%s`: %zu ahead, %zu behind", def, ahead.n, behind.n);
        strvec_free(&ahead), strvec_free(&behind);
        free(r1), free(r2);
    }
    sb_append(&b, "\n\n## Tip Commit\n");
    commit_metadata(&b, &c);
    strvec_t lines = {0};
    if (h.commit && !strcmp(h.commit, resolved)) {
        strvec_t one = {0};
        log_onelines(cwd, BRANCH_COMMIT_LIMIT, &one);
        for (size_t i = 0; i < one.n; i++) {
            char *sp = strchr(one.v[i], ' ');
            strvec_push_own(&lines, sp ? xasprintf("- `%.*s` %s", (int)(sp - one.v[i]), one.v[i], sp + 1) : xasprintf("- `%s`", one.v[i]));
        }
        strvec_free(&one);
    } else {
        const char *range_base = base_sha ? base_sha : h.commit;
        if (range_base && strcmp(range_base, resolved)) {
            char *rg = xasprintf("%s..%s", range_base, resolved);
            const char *av[] = {"git", "rev-list", "--reverse", rg, NULL};
            strvec_t shas = {0};
            git_lines(cwd, av, &shas);
            size_t from = shas.n > BRANCH_COMMIT_LIMIT ? shas.n - BRANCH_COMMIT_LIMIT : 0;
            for (size_t i = shas.n; i > from; i--) {
                commit_t rc;
                if (!commit_details(cwd, shas.v[i - 1], &rc, NULL)) continue;
                char *subj = subject_of(rc.message), *s7 = short7(rc.sha);
                strvec_push_own(&lines, *subj ? xasprintf("- `%s` %s", s7, subj) : xasprintf("- `%s`", s7));
                free(subj), free(s7);
                commit_free(&rc);
            }
            strvec_free(&shas);
            free(rg);
        }
    }
    if (lines.n) {
        sb_appendf(&b, "\n\n## Recent Commits (%zu)", lines.n);
        for (size_t i = 0; i < lines.n; i++) sb_appendf(&b, "\n%s", lines.v[i]);
    }
    strvec_free(&lines);
    free(def), free(base_sha), free(resolved);
    head_free(&h);
    commit_free(&c);
    return sb_detach(&b);
}

static char *tag_view(const char *cwd, const char *name, char **err) {
    char *ref = xasprintf("refs/tags/%s", name);
    char *resolved = resolve_ref(cwd, ref);
    free(ref);
    if (!resolved) resolved = resolve_ref(cwd, name);
    if (!resolved) {
        *err = xasprintf("Git tag not found: %s", name);
        return NULL;
    }
    commit_t c;
    char *why = NULL;
    if (!commit_details(cwd, resolved, &c, &why)) {
        *err = xasprintf("Git tag '%s' does not resolve to a commit: %s", name, why ? why : "not a commit");
        free(why), free(resolved);
        return NULL;
    }
    const char *argv[] = {"git", "for-each-ref", "--points-at", c.sha, "--sort=-version:refname", "--format=%(refname:strip=2)",
                          "refs/tags", NULL};
    strvec_t at = {0};
    git_lines(cwd, argv, &at);
    sb_t b = SB_INIT;
    sb_appendf(&b, "# Tag `%s`\n", name);
    if (strcmp(resolved, c.sha)) sb_appendf(&b, "\n- Tag Object: `%s`", resolved);
    if (at.n) {
        sb_append(&b, "\n- Tags at Commit: ");
        for (size_t i = 0; i < at.n; i++) sb_appendf(&b, "%s`%s`", i ? ", " : "", at.v[i]);
    }
    sb_append(&b, "\n\n## Target Commit\n");
    commit_metadata(&b, &c);
    sb_appendf(&b, "\n\nFull diff: `git://commit/%s`", c.sha);
    strvec_free(&at);
    free(resolved);
    commit_free(&c);
    return sb_detach(&b);
}

/* decodeTargetPath: the decoded path segments joined by `/` (NULL with *err on a malformed one) */
static char *decode_path(const char *raw, char **err) {
    const char *p = raw[0] == '/' ? raw + 1 : raw;
    size_t n = strlen(p);
    while (n && p[n - 1] == '/') n--;
    if (!n) return xstrdup("");
    char *stripped = xstrndup(p, n);
    strvec_t segs = str_split(stripped, "/");
    free(stripped);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < segs.n; i++) {
        sb_t d = SB_INIT;
        for (const char *s = segs.v[i]; *s; s++) {
            if (*s == '%') {
                if (!isxdigit((unsigned char)s[1]) || !isxdigit((unsigned char)s[2])) {
                    *err = xasprintf("Invalid git:// URL: malformed percent-encoding in '%s'", raw);
                    sb_free(&d), sb_free(&b);
                    strvec_free(&segs);
                    return NULL;
                }
                char hx[3] = {s[1], s[2], 0};
                sb_putc(&d, (char)strtol(hx, NULL, 16));
                s += 2;
            } else sb_putc(&d, *s);
        }
        if (!d.len) {
            *err = xasprintf("Invalid git:// URL: empty path segment in '%s'", raw);
            sb_free(&d), sb_free(&b);
            strvec_free(&segs);
            return NULL;
        }
        if (i) sb_putc(&b, '/');
        sb_append(&b, sb_cstr(&d));
        sb_free(&d);
    }
    strvec_free(&segs);
    return sb_detach(&b);
}

/* whether `sha` is listed in the repository's `shallow` file (a shallow-clone boundary) */
static bool shallow_boundary(const char *cwd, const char *sha) {
    char *cd = git_dir(cwd, true);
    if (!cd) return false;
    char *p = path_join(cd, "shallow");
    char *text = fs_read(p, NULL);
    bool hit = false;
    if (text) {
        strvec_t lines = str_split(text, "\n");
        for (size_t i = 0; i < lines.n && !hit; i++) {
            char *t = str_trim(lines.v[i]);
            hit = !strcmp(t, sha);
            free(t);
        }
        strvec_free(&lines);
    }
    free(text), free(p), free(cd);
    return hit;
}

static char *commit_view(const gctx_t *g, const char *rev, const query_t *q, bool *immutable, char **err) {
    commit_t c;
    char *why = NULL;
    if (!commit_details(g->cwd, rev, &c, &why)) {
        *err = xasprintf("Git commit '%s' could not be resolved: %s.", rev, why ? why : "unknown revision");
        free(why);
        return NULL;
    }
    bool stat_only;
    strvec_t files = {0};
    if (!diff_query(q, &stat_only, &files, err)) {
        commit_free(&c);
        return NULL;
    }
    strvec_t args = {0};
    strvec_push(&args, "--end-of-options");
    strvec_push(&args, c.parents.n ? c.parents.v[0] : EMPTY_TREE_SHA);
    strvec_push(&args, c.sha);
    sb_t stats = SB_INIT, patch = SB_INIT;
    long n = numstat(g->cwd, &args, &files, &stats);
    bool patch_ok = stat_only || patch_section(g, &args, &files, &patch);
    /* a commit at a shallow-clone boundary has parents that were never fetched, so its diff cannot be computed; every
     * other failure is real */
    bool failed = n < 0 || !patch_ok;
    bool shallow = failed && c.parents.n && shallow_boundary(g->cwd, c.sha);
    char *res = NULL;
    if (failed && !shallow) *err = xasprintf("Git commit '%s' could not be diffed.", rev);
    else {
        const char *unavailable = "unavailable: shallow clone boundary, parent commit not fetched";
        char *subject = subject_of(c.message), *s7 = short7(c.sha);
        sb_t b = SB_INIT;
        if (*subject) sb_appendf(&b, "# Commit `%s`: %s\n\n", s7, subject);
        else sb_appendf(&b, "# Commit `%s`\n\n", s7);
        commit_metadata(&b, &c);
        if (n < 0) sb_appendf(&b, "\n\n## Stats\n[Stats %s.]", unavailable);
        else if (n > 0) sb_appendf(&b, "\n\n## Stats\n%s", sb_cstr(&stats));
        else if (files.n) {
            sb_append(&b, "\n\nNo changes matching path filter: ");
            for (size_t i = 0; i < files.n; i++) sb_appendf(&b, "%s`%s`", i ? ", " : "", files.v[i]);
            sb_append(&b, ".");
        }
        if (patch_ok) sb_append(&b, sb_cstr(&patch));
        else sb_appendf(&b, "\n\n## Patch\n[Patch %s.]", unavailable);
        *immutable = full_sha(rev) && !shallow;
        res = sb_detach(&b);
        free(subject), free(s7);
    }
    sb_free(&stats), sb_free(&patch);
    strvec_free(&args), strvec_free(&files);
    commit_free(&c);
    return res;
}

/* parseRangeSpec: `a...b` / `a…b` (merge base) or `a..b` (range); 0 none, 1 range, 2 merge base, -1 *err */
static int range_spec(const char *spec, char **base, char **head, char **err) {
    const char *three = strstr(spec, "..."), *two = strstr(spec, ".."), *ell = strstr(spec, "\xe2\x80\xa6");
    const char *sep = three ? three : two ? two : ell;
    if (!sep) return 0;
    size_t sl = three ? 3 : two ? 2 : 3;
    *base = xstrndup(spec, (size_t)(sep - spec));
    *head = xstrdup(sep + sl);
    bool bad = !**base || !**head;
    if (three || two) bad = bad || strstr(*base, "..") || strstr(*head, "..");
    else bad = bad || strstr(*head, "\xe2\x80\xa6");
    if (bad) {
        *err = xasprintf("Invalid git range '%s': expected <base>%s<head>", spec, !three && two ? ".." : "...");
        free(*base), free(*head);
        *base = *head = NULL;
        return -1;
    }
    return three || !two ? 2 : 1;
}

static char *diff_view(const gctx_t *g, const char *mode, const char *base, const char *head_rev, const query_t *q,
                       bool *immutable, char **err) {
    bool stat_only;
    strvec_t files = {0};
    if (!diff_query(q, &stat_only, &files, err)) return NULL;
    strvec_t args = {0};
    char *heading = NULL, *mb = NULL;
    if (!strcmp(mode, "uncommitted")) {
        /* an unborn HEAD has no tree: everything tracked is new relative to the empty tree */
        head_t h = read_head(g->cwd);
        strvec_push(&args, "--end-of-options");
        strvec_push(&args, h.commit ? h.commit : EMPTY_TREE_SHA);
        heading = xstrdup(h.commit ? "Uncommitted changes (HEAD \xe2\x86\x92 working tree)"
                                   : "Uncommitted changes (unborn HEAD \xe2\x86\x92 working tree)");
        head_free(&h);
    } else if (!strcmp(mode, "staged")) {
        strvec_push(&args, "--cached");
        heading = xstrdup("Staged changes (HEAD \xe2\x86\x92 index)");
    } else if (!strcmp(mode, "unstaged")) {
        heading = xstrdup("Unstaged changes (index \xe2\x86\x92 working tree)");
    } else if (!strcmp(mode, "range")) {
        strvec_push(&args, "--end-of-options");
        strvec_push(&args, base);
        strvec_push(&args, head_rev);
        heading = xasprintf("Diff: `%s` \xe2\x86\x92 `%s`", base, head_rev);
        *immutable = full_sha(base) && full_sha(head_rev);
    } else {
        bool branch = !strcmp(mode, "branch");
        const char *target = branch ? (base ? base : "HEAD") : base, *tip = branch ? "HEAD" : head_rev;
        const char *argv[] = {"git", "merge-base", "--end-of-options", target, tip, NULL};
        mb = git_line(g->cwd, argv);
        if (!mb) {
            *err = branch ? xasprintf("git://diff/%s: no merge base between '%s' and HEAD", target, target)
                          : xasprintf("git://diff/%s...%s: no merge base between '%s' and '%s'", target, tip, target, tip);
            strvec_free(&files);
            return NULL;
        }
        strvec_push(&args, "--end-of-options");
        strvec_push(&args, mb);
        strvec_push(&args, tip);
        char *s = short7(mb);
        heading = branch ? xasprintf("Changes on HEAD since `%s` (merge base `%s` \xe2\x86\x92 HEAD)", target, s)
                         : xasprintf("Changes on `%s` since `%s` (merge base `%s` \xe2\x86\x92 `%s`)", tip, target, s, tip);
        free(s);
    }
    sb_t b = SB_INIT;
    sb_appendf(&b, "# %s\n\n", heading);
    free(heading);
    sb_t stats = SB_INIT;
    long n = numstat(g->cwd, &args, &files, &stats);
    if (n < 0) sb_append(&b, "[Stats unavailable: diff exceeds limits.]");
    else if (!n) sb_append(&b, "No changes.");
    else sb_append(&b, sb_cstr(&stats));
    sb_free(&stats);
    if (n && !stat_only) patch_section(g, &args, &files, &b);
    strvec_free(&args), strvec_free(&files);
    free(mb);
    return sb_detach(&b);
}

/* resolveUpstreamStatus: the tracked branch and ahead/behind counts; false when there is none */
static bool upstream_status(const char *cwd, const head_t *h, char **label, size_t *ahead, size_t *behind) {
    if (!h->branch || !h->commit) return false;
    char *kr = xasprintf("branch.%s.remote", h->branch), *km = xasprintf("branch.%s.merge", h->branch);
    const char *a1[] = {"git", "config", "--get", kr, NULL}, *a2[] = {"git", "config", "--get", km, NULL};
    char *remote = git_line(cwd, a1), *merge = git_line(cwd, a2);
    free(kr), free(km);
    bool ok = false;
    if (remote && merge) {
        const char *short_merge = str_starts(merge, "refs/heads/") ? merge + 11 : merge;
        char *tracking = !strcmp(remote, ".") ? xstrdup(merge) : xasprintf("refs/remotes/%s/%s", remote, short_merge);
        char *up = resolve_ref(cwd, tracking);
        if (up) {
            char *r1 = xasprintf("%s..%s", up, h->commit), *r2 = xasprintf("%s..%s", h->commit, up);
            const char *c1[] = {"git", "rev-list", "--count", r1, NULL}, *c2[] = {"git", "rev-list", "--count", r2, NULL};
            char *n1 = git_line(cwd, c1), *n2 = git_line(cwd, c2);
            if (n1 && n2) {
                *ahead = (size_t)strtoull(n1, NULL, 10);
                *behind = (size_t)strtoull(n2, NULL, 10);
                *label = !strcmp(remote, ".") ? xstrdup(short_merge) : xasprintf("%s/%s", remote, short_merge);
                ok = true;
            }
            free(n1), free(n2), free(r1), free(r2);
        }
        free(up), free(tracking);
    }
    free(remote), free(merge);
    return ok;
}

static char *status_view(const char *cwd, const query_t *q, char **err) {
    const char *um = query_get(q, "untracked");
    char *untracked = xstrdup("normal");
    if (um) {
        char *t = str_trim(um), *l = str_lower(t);
        free(t);
        if (strcmp(l, "no") && strcmp(l, "normal") && strcmp(l, "all")) {
            *err = xasprintf("Invalid ?untracked=%s: expected no, normal, or all", um);
            free(l), free(untracked);
            return NULL;
        }
        free(untracked);
        untracked = l;
    }
    strvec_t paths = {0};
    query_all(q, "path", &paths);
    char *st = status_porcelain(cwd, untracked, &paths);
    free(untracked);
    if (!st) {
        *err = xstrdup("git status failed");
        strvec_free(&paths);
        return NULL;
    }
    head_t h = read_head(cwd);
    const char *op = operation_kind(cwd);
    char *label = NULL;
    size_t ahead = 0, behind = 0;
    bool up = upstream_status(cwd, &h, &label, &ahead, &behind);
    strvec_t unmerged = {0}, staged = {0}, unstaged = {0}, untracked_paths = {0};
    strvec_t tok = str_split(st, "\x01");
    for (size_t i = 0; i < tok.n; i++) {
        const char *e = tok.v[i];
        if (strlen(e) < 4) continue;
        char x = e[0], y = e[1];
        const char *file = e + 3;
        const char *orig = NULL;
        if ((x == 'R' || x == 'C' || y == 'R' || y == 'C') && i + 1 < tok.n) orig = tok.v[++i];
        if (x == '?' && y == '?') {
            strvec_push(&untracked_paths, file);
            continue;
        }
        if (x == '!' && y == '!') continue;
        if (x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D')) {
            strvec_push_own(&unmerged, xasprintf("- `%c%c` `%s`", x, y, file));
            continue;
        }
        if (x != ' ')
            strvec_push_own(&staged, orig && (x == 'R' || x == 'C') ? xasprintf("- `%c` `%s` \xe2\x86\x92 `%s`", x, orig, file)
                                                                     : xasprintf("- `%c` `%s`", x, file));
        if (y != ' ')
            strvec_push_own(&unstaged, orig && (y == 'R' || y == 'C') ? xasprintf("- `%c` `%s` \xe2\x86\x92 `%s`", y, orig, file)
                                                                       : xasprintf("- `%c` `%s`", y, file));
    }
    strvec_free(&tok);
    free(st);
    sb_t b = SB_INIT;
    sb_append(&b, "# Git Status\n\n## HEAD\n");
    head_line(&b, &h);
    if (up) sb_appendf(&b, "\n- Upstream: `%s` (%zu ahead, %zu behind)", label, ahead, behind);
    if (op) sb_appendf(&b, "\n- Operation: %s", op);
    sb_append(&b, "\n\n");
    if (!unmerged.n && !staged.n && !unstaged.n && !untracked_paths.n) sb_append(&b, paths.n ? "No matching changes." : "Clean working tree.");
    else {
        struct {
            const char *name;
            strvec_t *v;
        } groups[] = {{"Unmerged", &unmerged}, {"Staged", &staged}, {"Unstaged", &unstaged}};
        for (size_t gi = 0; gi < 3; gi++) {
            if (!groups[gi].v->n) continue;
            sb_appendf(&b, "## %s (%zu)", groups[gi].name, groups[gi].v->n);
            for (size_t i = 0; i < groups[gi].v->n; i++) sb_appendf(&b, "\n%s", groups[gi].v->v[i]);
            sb_append(&b, "\n\n");
        }
        if (untracked_paths.n) {
            sb_appendf(&b, "## Untracked (%zu)", untracked_paths.n);
            for (size_t i = 0; i < untracked_paths.n; i++) sb_appendf(&b, "\n- `%s`", untracked_paths.v[i]);
            sb_append(&b, "\n\n");
        }
        sb_append(&b, "## Diffs");
        if (staged.n) sb_append(&b, "\n- Staged: `git://diff/staged`");
        if (unstaged.n) sb_append(&b, "\n- Unstaged: `git://diff/unstaged`");
        sb_append(&b, "\n- All uncommitted: `git://diff`");
    }
    strvec_free(&unmerged), strvec_free(&staged), strvec_free(&unstaged), strvec_free(&untracked_paths);
    strvec_free(&paths);
    free(label);
    head_free(&h);
    return sb_detach(&b);
}

#define LOG_LIMIT_DEFAULT 30
#define LOG_LIMIT_MAX 200

static char *log_view(const char *cwd, const char *target, const query_t *q, char **err) {
    long limit = LOG_LIMIT_DEFAULT;
    const char *lp = query_get(q, "limit");
    if (lp) {
        char *t = str_trim(lp);
        bool ok = *t && strspn(t, "0123456789") == strlen(t) && strlen(t) <= 15;
        long v = ok ? strtol(t, NULL, 10) : 0;
        free(t);
        if (v <= 0) {
            *err = xasprintf("Invalid ?limit=%s: expected positive integer", lp);
            return NULL;
        }
        limit = MIN(v, (long)LOG_LIMIT_MAX);
    }
    strvec_t paths = {0};
    query_all(q, "path", &paths);
    if (paths.n > 1) {
        strvec_free(&paths);
        *err = xstrdup("git://log supports a single ?path=<p> filter");
        return NULL;
    }
    const char *grep = query_get(q, "grep");
    char *base = NULL, *rev = NULL;
    if (*target) {
        char *rb = NULL, *rh = NULL;
        int k = range_spec(target, &rb, &rh, err);
        if (k < 0) {
            strvec_free(&paths);
            return NULL;
        }
        if (k == 2) {
            *err = xasprintf("git://log/%s: symmetric-difference '...' is not supported; use 'git://log/%s..%s' instead", target, rb,
                             rh);
            free(rb), free(rh);
            strvec_free(&paths);
            return NULL;
        }
        if (k == 1) base = rb, rev = rh;
        else rev = xstrdup(target);
    }
    sb_t b = SB_INIT;
    sb_appendf(&b, "# Git Log: `%s`\n\n", *target ? target : "HEAD");
    head_t h = read_head(cwd);
    strvec_t lines = {0};
    if (rev || base || h.commit) {
        strvec_t argv = {0};
        const char *pre[] = {"git", "log", "--no-show-signature", "-z", "--format=%H%x00%h%x00%an%x00%aI%x00%s"};
        for (size_t i = 0; i < ARRAY_LEN(pre); i++) strvec_push(&argv, pre[i]);
        strvec_push_own(&argv, xasprintf("--max-count=%ld", limit));
        if (grep && *grep) {
            strvec_push(&argv, "--fixed-strings");
            strvec_push(&argv, "-i");
            strvec_push_own(&argv, xasprintf("--grep=%s", grep));
        }
        strvec_push(&argv, "--end-of-options");
        strvec_push_own(&argv, base ? xasprintf("%s..%s", base, rev ? rev : "HEAD") : xstrdup(rev ? rev : "HEAD"));
        strvec_push(&argv, "--");
        if (paths.n) {
            const char *p = paths.v[0];
            size_t a = strspn(p, "/"), e = strlen(p);
            while (e > a && p[e - 1] == '/') e--;
            if (e > a) strvec_push_own(&argv, xasprintf(":(literal)%.*s", (int)(e - a), p + a));
        }
        const char **v = xcalloc(argv.n + 1, sizeof *v);
        for (size_t i = 0; i < argv.n; i++) v[i] = argv.v[i];
        proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true};
        proc_result_t r;
        bool ok = proc_run(v, &o, &r) == 0 && !r.spawn_errno && r.exit_code == 0;
        if (!ok) *err = xasprintf("git log failed: %.*s", (int)strcspn(r.err ? r.err : "", "\n"), r.err ? r.err : "");
        else {
            /* -z: records end in NUL, fields in NUL: sha, short, author, date, subject */
            size_t i = 0;
            const char *f[5];
            while (i < r.out_len) {
                int k = 0;
                while (k < 5 && i <= r.out_len) {
                    const char *s0 = r.out + i;
                    size_t l = strnlen(s0, r.out_len - i);
                    f[k++] = s0;
                    i += l + 1;
                }
                if (k < 5) break;
                const char *sha = f[0];
                while (*sha == '\n') sha++;
                char *date = xstrndup(f[3], strlen(f[3]) >= 10 ? 10 : strlen(f[3]));
                strvec_push_own(&lines, xasprintf("- `%s` (%s, %s)%s%s", f[1], *date ? date : f[3], f[2], *f[4] ? " " : "", f[4]));
                free(date);
            }
        }
        proc_result_free(&r);
        free(v);
        strvec_free(&argv);
    }
    head_free(&h);
    free(base), free(rev);
    strvec_free(&paths);
    if (*err) {
        sb_free(&b);
        strvec_free(&lines);
        return NULL;
    }
    if (!lines.n) sb_append(&b, "No commits matched.");
    for (size_t i = 0; i < lines.n; i++) sb_appendf(&b, "%s%s", i ? "\n" : "", lines.v[i]);
    strvec_free(&lines);
    return sb_detach(&b);
}

#define MAX_SHOW_BLOB_BYTES (32 * 1024 * 1024)
#define MAX_SYMLINK_TARGET_BYTES 4096

static int name_cmp_dirs_first(const void *a, const void *b) {
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    bool dx = x[strlen(x) - 1] == '/', dy = y[strlen(y) - 1] == '/';
    if (dx != dy) return dx ? -1 : 1;
    int c = strcasecmp(x, y);
    return c ? c : strcmp(x, y);
}

/* git://show/<rev>:<path>: one tree entry as of <rev>, without checking it out */
static int show_view(const char *cwd, const char *rev, const char *entry_path, git_resource_t *out, char **err) {
    /* a leading `-` would read as an option */
    if (rev[0] == '-') {
        *err = xasprintf("Invalid git revision: %s", rev);
        return -1;
    }
    char *peel = xasprintf("%s^{commit}", rev);
    char *sha = resolve_ref(cwd, peel);
    free(peel);
    if (!sha) {
        *err = xasprintf("Git revision not found: %s", rev);
        return -1;
    }
    size_t pl = strlen(entry_path);
    while (pl && entry_path[pl - 1] == '/') pl--;
    char *path = xstrndup(entry_path, pl);
    const char *shown = *path ? path : ".";
    char kind = 't'; /* t tree, b blob, l symlink, s submodule */
    char *obj = NULL;
    size_t size = 0;
    if (*path) {
        const char *argv[] = {"git", "ls-tree", "-z", "--long", "--full-tree", sha, "--", path, NULL};
        char *o = git_run(cwd, argv, 0, NULL, NULL);
        /* `<mode> <type> <object> <size>\t<path>` */
        if (o && *o) {
            char *tab = strchr(o, '\t');
            if (tab && !strcmp(tab + 1, path)) {
                char mode[16] = {0}, type[16] = {0}, oid[80] = {0}, sz[32] = {0};
                if (sscanf(o, "%15s %15s %79s %31s", mode, type, oid, sz) == 4) {
                    obj = xstrdup(oid);
                    size = (size_t)strtoull(sz, NULL, 10);
                    kind = !strcmp(type, "tree") ? 't' : !strcmp(type, "commit") ? 's' : !strcmp(mode, "120000") ? 'l' : 'b';
                }
            }
        }
        free(o);
        if (!obj) {
            *err = xasprintf("Path not found at git revision %s: %s", rev, shown);
            free(path), free(sha);
            return -1;
        }
    }
    out->immutable = true; /* no edit path reaches a revision's tree */
    int rc = 0;
    if (kind == 't') {
        char *treeish = *path ? xasprintf("%s:%s", sha, path) : xasprintf("%s^{tree}", sha);
        const char *argv[] = {"git", "ls-tree", "-z", treeish, NULL};
        proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true};
        proc_result_t r;
        strvec_t names = {0};
        if (proc_run(argv, &o, &r) == 0 && r.exit_code == 0)
            for (size_t i = 0; i < r.out_len;) {
                const char *rec = r.out + i;
                size_t l = strnlen(rec, r.out_len - i);
                const char *tab = memchr(rec, '\t', l);
                if (tab) {
                    bool dir = !strncmp(strchr(rec, ' ') ? strchr(rec, ' ') + 1 : "", "tree ", 5);
                    strvec_push_own(&names, xasprintf("%.*s%s", (int)(l - (size_t)(tab + 1 - rec)), tab + 1, dir ? "/" : ""));
                }
                i += l + 1;
            }
        proc_result_free(&r);
        free(treeish);
        if (names.n) xqsort(names.v, names.n, sizeof(char *), name_cmp_dirs_first);
        out->content = names.n ? strvec_join(&names, "\n") : xstrdup("(empty directory)");
        out->len = strlen(out->content);
        strvec_free(&names);
    } else if (kind == 's') {
        out->content = xasprintf("Submodule (gitlink) at %s (%s)", shown, rev);
        out->len = strlen(out->content);
    } else {
        size_t limit = kind == 'l' ? MAX_SYMLINK_TARGET_BYTES : MAX_SHOW_BLOB_BYTES;
        if (size > limit) {
            char *a = rf_fmt_bytes((int64_t)size), *b = rf_fmt_bytes((int64_t)limit);
            *err = kind == 'l' ? xasprintf("Symlink '%s' at git revision %s has a %s target, exceeding the %s limit.", shown, rev, a, b)
                               : xasprintf("File '%s' at git revision %s is %s, exceeding the %s read limit.", shown, rev, a, b);
            free(a), free(b);
            rc = -1;
        } else {
            const char *argv[] = {"git", "cat-file", "blob", obj, NULL};
            proc_opts_t o = {.cwd = cwd, .timeout_ms = 30000, .new_session = true, .max_output = limit + 1};
            proc_result_t r;
            if (proc_run(argv, &o, &r) != 0 || r.exit_code != 0) {
                *err = xasprintf("Path not found at git revision %s: %s", rev, shown);
                rc = -1;
            } else if (kind == 'l') {
                out->content = xasprintf("Symlink at %s (%s) -> %.*s", shown, rev, (int)r.out_len, r.out ? r.out : "");
                out->len = strlen(out->content);
            } else {
                out->content = xmalloc(r.out_len + 1);
                if (r.out_len) memcpy(out->content, r.out, r.out_len);
                out->content[r.out_len] = 0;
                out->len = r.out_len;
                /* a PDF can be plain ASCII; as bytes, `read` still converts it */
                const char *dot = strrchr(path, '.');
                bool pdf = dot && !strcasecmp(dot, ".pdf");
                out->binary = pdf || !rf_is_text(out->content, out->len);
                const char *slash = strrchr(path, '/');
                out->name = xstrdup(slash ? slash + 1 : path);
            }
            proc_result_free(&r);
        }
    }
    free(obj), free(path), free(sha);
    return rc;
}

void git_resource_free(git_resource_t *r) {
    free(r->content);
    free(r->name);
    memset(r, 0, sizeof *r);
}

int git_url_resolve(const char *cwd, artifact_store_t *spill, const char *url, git_resource_t *out, char **err) {
    memset(out, 0, sizeof *out);
    *err = NULL;
    const char *rest = url + strlen("git://");
    size_t end = strcspn(rest, "?#");
    size_t hl = strcspn(rest, "/?#");
    char *host = xstrndup(rest, hl);
    char *raw_path = xstrndup(rest + hl, end - hl);
    query_t q;
    if (rest[end] == '?') {
        char *qs = xstrndup(rest + end + 1, strcspn(rest + end + 1, "#"));
        query_parse(qs, &q);
        free(qs);
    } else query_parse(NULL, &q);
    char *target = decode_path(raw_path, err);
    if (!target) {
        free(host), free(raw_path);
        query_free(&q);
        return -1;
    }
    char *lh = str_lower(host);
    char *text = NULL;
    gctx_t g = {cwd, spill};
    bool immutable = false;
    int rc = 0;
    /* parseGitUrl first: a malformed URL is refused before the repository is looked up */
    if (!strcmp(lh, "status") && *target) *err = xstrdup("Invalid git:// URL: expected git://status");
    else if (!strcmp(lh, "commit") && !*target) *err = xstrdup("Invalid git:// URL: expected git://commit/<rev>");
    else if (!strcmp(lh, "branch") && !*target) *err = xstrdup("Invalid git:// URL: expected git://branch/<name>");
    else if (!strcmp(lh, "tag") && !*target) *err = xstrdup("Invalid git:// URL: expected git://tag/<name>");
    else if (!strcmp(lh, "show") && (!*target || *target == ':')) *err = xstrdup("Invalid git:// URL: expected git://show/<rev>:<path>");
    else if (!strcmp(lh, "tree")) *err = xstrdup("git://tree/ is not supported. Use git://show/<rev>:<path> instead.");
    char *rb = NULL, *rh = NULL;
    int range = 0;
    if (!*err && !strcmp(lh, "diff") && *target && strcmp(target, "staged") && strcmp(target, "unstaged"))
        range = range_spec(target, &rb, &rh, err);
    if (!*err && !in_repo(cwd)) *err = xasprintf("git:// requires a git repository (not found from '%s')", cwd);
    if (*err) rc = -1;
    else if (!*host && !*target) text = overview(cwd);
    else if (!strcmp(lh, "status")) text = status_view(cwd, &q, err);
    else if (!strcmp(lh, "log")) text = log_view(cwd, target, &q, err);
    else if (!strcmp(lh, "commit")) text = commit_view(&g, target, &q, &immutable, err);
    else if (!strcmp(lh, "branch")) text = branch_view(cwd, target, err);
    else if (!strcmp(lh, "tag")) text = tag_view(cwd, target, err);
    else if (!strcmp(lh, "diff")) {
        if (!*target) text = diff_view(&g, "uncommitted", NULL, NULL, &q, &immutable, err);
        else if (!strcmp(target, "staged") || !strcmp(target, "unstaged")) text = diff_view(&g, target, NULL, NULL, &q, &immutable, err);
        else if (range) text = diff_view(&g, range == 1 ? "range" : "merge-base", rb, rh, &q, &immutable, err);
        else text = diff_view(&g, "branch", target, NULL, &q, &immutable, err);
    } else if (!strcmp(lh, "show")) {
        /* ref names cannot contain `:`, so the first one ends the revision, as in `git show <rev>:<path>` */
        const char *sep = strchr(target, ':');
        char *rev = sep ? xstrndup(target, (size_t)(sep - target)) : xstrdup(target);
        rc = show_view(cwd, rev, sep ? sep + 1 : "", out, err);
        free(rev);
    } else {
        char *rev = *host ? (*target ? xasprintf("%s/%s", host, target) : xstrdup(host)) : xstrdup(target);
        text = commit_view(&g, rev, &q, &immutable, err);
        free(rev);
    }
    free(rb), free(rh);
    free(lh), free(host), free(raw_path), free(target);
    query_free(&q);
    if (rc != 0 || out->content) return rc;
    if (!text) return -1;
    size_t n = strlen(text);
    out->content = n && text[n - 1] == '\n' ? text : xasprintf("%s\n", text);
    if (out->content != text) free(text);
    out->len = strlen(out->content);
    out->immutable = immutable;
    return 0;
}
