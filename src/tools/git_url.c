/* git_url.c - `git://` internal URLs (port of omp internal-urls/git-protocol.ts) over the git CLI (omp reads through its
 * vcs natives; the CLI forms are the ones its natives use for reftable repositories):
 *   git://                 HEAD, local branches, tags and recent commits
 *   git://commit/<rev>     commit metadata, diff stats and the bounded patch (git://<rev> as a fallback)
 *   git://branch/<name>    tip commit, ahead/behind the default branch, recent commits
 *   git://tag/<name>       target commit and the tags at it
 *   git://diff[/staged|/unstaged|/<base>]   stats + patch of the uncommitted / staged / unstaged changes, or HEAD
 *                          since its merge base with <base> */
#include "tools/iurl.h"
#include "core/fs.h"
#include "core/proc.h"

#include <ctype.h>
#include <sys/stat.h>

#define MAX_PATCH_BYTES (256 * 1024)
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

/* numstat over `args` (after `git diff --numstat`): the formatNumstat lines, false when there is no change */
static bool numstat(const char *cwd, const char *const *args, size_t nargs, sb_t *b) {
    const char *argv[24];
    size_t k = 0;
    argv[k++] = "git", argv[k++] = "diff", argv[k++] = "--numstat", argv[k++] = "--no-renames";
    argv[k++] = "--no-ext-diff", argv[k++] = "--no-textconv";
    for (size_t i = 0; i < nargs && k < 22; i++) argv[k++] = args[i];
    argv[k++] = "--";
    argv[k] = NULL;
    strvec_t lines = {0};
    git_lines(cwd, argv, &lines);
    if (!lines.n) {
        strvec_free(&lines);
        return false;
    }
    long long ta = 0, tr = 0;
    sb_t body = SB_INIT;
    for (size_t i = 0; i < lines.n; i++) {
        char *t1 = strchr(lines.v[i], '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        *t1 = 0, *t2 = 0;
        const char *path = t2 + 1;
        if (!strcmp(lines.v[i], "-") && !strcmp(t1 + 1, "-")) sb_appendf(&body, "\n- `%s` (binary)", path);
        else {
            long long a = atoll(lines.v[i]), r = atoll(t1 + 1);
            ta += a, tr += r;
            sb_appendf(&body, "\n- `%s` (+%lld -%lld)", path, a, r);
        }
    }
    sb_appendf(b, "Files changed: %zu (+%lld -%lld)\n%s", lines.n, ta, tr, sb_cstr(&body));
    sb_free(&body);
    strvec_free(&lines);
    return true;
}

static char *overview(const char *cwd) {
    head_t h = read_head(cwd);
    strvec_t branches = {0}, tags = {0}, commits = {0};
    list_branches(cwd, &branches);
    list_tags(cwd, &tags);
    log_onelines(cwd, OVERVIEW_COMMIT_LIMIT, &commits);
    sb_t b = SB_INIT;
    sb_append(&b, "# Git Repository\n\n## HEAD\n");
    char *s = h.commit ? short7(h.commit) : NULL;
    if (h.branch && h.commit) sb_appendf(&b, "- Branch: `%s` (`%s`)", h.branch, s);
    else if (h.branch) sb_appendf(&b, "- Branch: `%s` (unborn)", h.branch);
    else if (h.commit) sb_appendf(&b, "- Detached HEAD: `%s`", s);
    else sb_appendf(&b, "- HEAD: %s", h.symbolic ? "ref" : "detached");
    free(s);
    sb_appendf(&b, "\n\n## Local Branches (%zu)", branches.n);
    if (!branches.n) sb_append(&b, "\n- (none)");
    for (size_t i = 0; i < branches.n; i++)
        sb_appendf(&b, "\n- `%s`%s", branches.v[i], str_eq(h.branch, branches.v[i]) ? " *(HEAD)*" : "");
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

/* extractPatchSection: from the first `diff --git` line */
static const char *patch_section(const char *show) {
    if (str_starts(show, "diff --git ")) return show;
    const char *p = strstr(show, "\ndiff --git ");
    return p ? p + 1 : "";
}

static char *commit_view(const char *cwd, const char *rev, bool *immutable, char **err) {
    commit_t c;
    char *why = NULL;
    if (!commit_details(cwd, rev, &c, &why)) {
        *err = xasprintf("Git commit '%s' could not be resolved: %s", rev, why ? why : "unknown revision");
        free(why);
        return NULL;
    }
    char *subject = subject_of(c.message), *s7 = short7(c.sha);
    sb_t b = SB_INIT;
    if (*subject) sb_appendf(&b, "# Commit `%s`: %s\n\n", s7, subject);
    else sb_appendf(&b, "# Commit `%s`\n\n", s7);
    commit_metadata(&b, &c);
    const char *base = c.parents.n ? c.parents.v[0] : EMPTY_TREE_SHA;
    const char *args[] = {"--end-of-options", base, c.sha};
    sb_t stats = SB_INIT;
    if (numstat(cwd, args, 3, &stats)) sb_appendf(&b, "\n\n## Stats\n%s", sb_cstr(&stats));
    sb_free(&stats);
    const char *argv[] = {"git", "show", "--format=medium", "-m", "--first-parent", "--no-ext-diff", "--no-textconv", "--no-color",
                          "--src-prefix=a/", "--dst-prefix=b/", "--end-of-options", c.sha, "--", NULL};
    bool truncated = false;
    char *show = git_run(cwd, argv, MAX_PATCH_BYTES, &truncated, NULL);
    if (show) {
        char *patch = trim_end(patch_section(show));
        if (*patch) {
            sb_appendf(&b, "\n\n## Patch\n```diff\n%s", patch);
            if (truncated) sb_append(&b, "\n[Patch truncated at 256 KiB]");
            sb_append(&b, "\n```");
        }
        free(patch);
    }
    free(show);
    *immutable = full_sha(rev);
    free(subject), free(s7);
    commit_free(&c);
    return sb_detach(&b);
}

static char *diff_view(const char *cwd, const char *mode, const char *base, char **err) {
    const char *args[4];
    size_t na = 0;
    char *heading, *mb = NULL;
    if (!strcmp(mode, "uncommitted")) {
        args[na++] = "--end-of-options", args[na++] = "HEAD";
        heading = xstrdup("Uncommitted changes (HEAD \xe2\x86\x92 working tree)");
    } else if (!strcmp(mode, "staged")) {
        args[na++] = "--cached";
        heading = xstrdup("Staged changes (HEAD \xe2\x86\x92 index)");
    } else if (!strcmp(mode, "unstaged")) {
        heading = xstrdup("Unstaged changes (index \xe2\x86\x92 working tree)");
    } else {
        const char *target = base ? base : "HEAD";
        const char *argv[] = {"git", "merge-base", target, "HEAD", NULL};
        mb = git_line(cwd, argv);
        if (!mb) {
            *err = xasprintf("git://diff/%s: no merge base between '%s' and HEAD", target, target);
            return NULL;
        }
        args[na++] = "--end-of-options", args[na++] = mb, args[na++] = "HEAD";
        char *s = short7(mb);
        heading = xasprintf("Changes on HEAD since `%s` (merge base `%s` \xe2\x86\x92 HEAD)", target, s);
        free(s);
    }
    sb_t b = SB_INIT;
    sb_appendf(&b, "# %s\n\n", heading);
    free(heading);
    sb_t stats = SB_INIT;
    if (!numstat(cwd, args, na, &stats)) {
        sb_append(&b, "No changes.");
        sb_free(&stats);
        free(mb);
        return sb_detach(&b);
    }
    sb_append(&b, sb_cstr(&stats));
    sb_free(&stats);
    const char *argv[16];
    size_t k = 0;
    argv[k++] = "git", argv[k++] = "diff", argv[k++] = "--no-ext-diff", argv[k++] = "--no-textconv", argv[k++] = "--no-color";
    argv[k++] = "--src-prefix=a/", argv[k++] = "--dst-prefix=b/";
    for (size_t i = 0; i < na; i++) argv[k++] = args[i];
    argv[k++] = "--";
    argv[k] = NULL;
    bool truncated = false;
    char *diff = git_run(cwd, argv, MAX_PATCH_BYTES + 1, &truncated, NULL);
    if (diff && (truncated || strlen(diff) > MAX_PATCH_BYTES))
        sb_append(&b, "\n\n[Patch exceeds 256 KiB; stats only. Read individual files for details.]");
    else if (diff) {
        char *p = trim_end(diff);
        if (*p) sb_appendf(&b, "\n\n## Patch\n```diff\n%s\n```", p);
        free(p);
    }
    free(diff);
    free(mb);
    return sb_detach(&b);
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

int git_url_resolve(const char *cwd, const char *url, char **content, bool *immutable, char **err) {
    *content = NULL;
    *err = NULL;
    *immutable = false;
    const char *rest = url + strlen("git://");
    size_t end = strcspn(rest, "?#");
    size_t hl = strcspn(rest, "/?#");
    char *host = xstrndup(rest, hl);
    char *raw_path = xstrndup(rest + hl, end - hl);
    char *target = decode_path(raw_path, err);
    if (!target) {
        free(host), free(raw_path);
        return -1;
    }
    if (!in_repo(cwd)) {
        *err = xasprintf("git:// requires a git repository (not found from '%s')", cwd);
        free(host), free(raw_path), free(target);
        return -1;
    }
    char *lh = str_lower(host);
    char *text = NULL;
    if (!*host && !*target) text = overview(cwd);
    else if (!strcmp(lh, "commit")) {
        if (!*target) *err = xstrdup("Invalid git:// URL: expected git://commit/<rev>");
        else text = commit_view(cwd, target, immutable, err);
    } else if (!strcmp(lh, "branch")) {
        if (!*target) *err = xstrdup("Invalid git:// URL: expected git://branch/<name>");
        else text = branch_view(cwd, target, err);
    } else if (!strcmp(lh, "tag")) {
        if (!*target) *err = xstrdup("Invalid git:// URL: expected git://tag/<name>");
        else text = tag_view(cwd, target, err);
    } else if (!strcmp(lh, "diff")) {
        if (!*target) text = diff_view(cwd, "uncommitted", NULL, err);
        else if (!strcmp(target, "staged") || !strcmp(target, "unstaged")) text = diff_view(cwd, target, NULL, err);
        else text = diff_view(cwd, "branch", target, err);
    } else {
        char *rev = *host ? (*target ? xasprintf("%s/%s", host, target) : xstrdup(host)) : xstrdup(target);
        text = commit_view(cwd, rev, immutable, err);
        free(rev);
    }
    free(lh), free(host), free(raw_path), free(target);
    if (!text) return -1;
    size_t n = strlen(text);
    if (n && text[n - 1] == '\n') *content = text;
    else {
        *content = xasprintf("%s\n", text);
        free(text);
    }
    return 0;
}
