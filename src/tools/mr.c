/* mr.c - `mr://` GitLab merge requests and diffs via `glab` (port of internal-urls/mr-protocol.ts and the
 * diff-family renderer of internal-urls/forge-diff.ts; the glab plumbing is gl.c).
 *
 *   mr://                                           open MRs of the current project (?state=&limit=&author=&reviewer=&label=&source_branch=)
 *   mr://<host>/<group…>/<project>                  MRs of an explicit project
 *   mr://<iid>, mr://<host>/<group…>/<project>/<iid> MR overview (?comments=0&unresolved=1)
 *   mr://<iid>/diff[/all|/<i>], …/<iid>/diff[…]     changed files, the full diff, one file
 *
 * omc keeps no forge view cache (like pr://), so every read is live. */
#include "tools/mr.h"

#include "tools/gh_int.h"
#include "tools/gl.h"

#include <ctype.h>

static const char *const INVALID_MR_URL =
    "Invalid mr:// URL. Expected mr://, mr://<iid>, mr://<iid>/diff, mr://<host>/<group>/<project>, or "
    "mr://<host>/<group>/<project>/<iid>[/diff[/all|/<i>]].";

bool mr_glab_available(void) { return gl_available(); }

typedef enum { MR_LIST, MR_SINGLE, MR_DIFF } mr_kind_t;

typedef struct {
    mr_kind_t kind;
    char *project; /* NULL for the current-project forms */
    /* list */
    const char *state;
    int64_t limit;
    const char *author, *reviewer, *label, *source_branch; /* borrowed from the parsed URL's query */
    /* single / diff */
    int64_t iid;
    bool comments, unresolved;
    int mode; /* diff: 0 list, 1 all, 2 slice */
    int64_t index;
} mr_url_t;

static bool parse_list(const gh_iurl_t *u, char *project, mr_url_t *p, char **err) {
    p->kind = MR_LIST;
    p->project = project;
    static const char *const STATES[] = {"opened", "closed", "merged", "all"};
    const char *st = json_get_str(u->query, "state");
    p->state = "opened";
    if (st) {
        bool ok = false;
        for (size_t i = 0; i < ARRAY_LEN(STATES); i++)
            if (!strcmp(st, STATES[i])) ok = true, p->state = STATES[i];
        if (!ok) {
            *err = xasprintf("Invalid mr:// list state '%s'. Expected one of: opened, closed, merged, all.", st);
            return false;
        }
    }
    p->limit = 30;
    const char *lim = json_get_str(u->query, "limit");
    if (lim) {
        int64_t v = gh_parse_pos_int(lim);
        if (v < 0) {
            *err = xasprintf("Invalid mr:// list limit '%s'. Expected a positive integer (max 100).", lim);
            return false;
        }
        p->limit = v < 100 ? v : 100;
    }
    p->author = json_get_str(u->query, "author");
    p->reviewer = json_get_str(u->query, "reviewer");
    p->label = json_get_str(u->query, "label");
    p->source_branch = json_get_str(u->query, "source_branch");
    if (!p->source_branch) p->source_branch = json_get_str(u->query, "sourceBranch");
    return true;
}

static void parse_single_flags(const gh_iurl_t *u, mr_url_t *p) {
    const char *un = json_get_str(u->query, "unresolved"), *c = json_get_str(u->query, "comments");
    p->unresolved = un && (!strcmp(un, "1") || !strcasecmp(un, "true"));
    p->comments = p->unresolved || !c ? true : !(!strcmp(c, "0") || !strcasecmp(c, "false"));
}

/* `<host>/<segments…>` when the host and every segment are valid and there are at least two segments (owned) */
static char *project_of(const strvec_t *all, size_t from, size_t to) {
    if (!gl_host_ok(all->v[0]) || to - from < 2) return NULL;
    for (size_t i = from; i < to; i++)
        if (!gl_segment_ok(all->v[i])) return NULL;
    sb_t b = SB_INIT;
    for (const char *c = all->v[0]; *c; c++) sb_putc(&b, (char)tolower((unsigned char)*c));
    for (size_t i = from; i < to; i++) sb_appendf(&b, "/%s", all->v[i]);
    return sb_detach(&b);
}

/* parseMrUrl */
static bool parse_mr(const gh_iurl_t *u, mr_url_t *p, char **err) {
    memset(p, 0, sizeof *p);
    strvec_t segs;
    if (!gh_split_segments(u, "mr", &segs, err)) return false;
    const char *host = u->host;
    bool ok = false;
    if (!*host && !segs.n) {
        ok = parse_list(u, NULL, p, err);
        strvec_free(&segs);
        return ok;
    }
    if (*host && !segs.n) {
        strvec_free(&segs);
        p->iid = gh_parse_pos_int(host);
        if (p->iid < 0) {
            *err = xstrdup(INVALID_MR_URL);
            return false;
        }
        p->kind = MR_SINGLE;
        parse_single_flags(u, p);
        return true;
    }
    strvec_t all = {0};
    strvec_push(&all, host);
    for (size_t i = 0; i < segs.n; i++) strvec_push(&all, segs.v[i]);
    strvec_free(&segs);
    size_t last = all.n - 1;
    long iid_index = -1;
    if (!strcmp(all.v[last], "diff") && last >= 1 && gh_parse_pos_int(all.v[last - 1]) > 0) {
        iid_index = (long)last - 1;
        p->mode = 0;
    } else if (all.n >= 3 && !strcmp(all.v[last - 1], "diff") && gh_parse_pos_int(all.v[last - 2]) > 0) {
        iid_index = (long)last - 2;
        if (!strcmp(all.v[last], "all")) p->mode = 1;
        else {
            p->index = gh_parse_pos_int(all.v[last]);
            if (p->index < 0) {
                *err = xasprintf("Invalid mr:// diff sub-path '%s'. Use 'all' or a 1-indexed file number.", all.v[last]);
                goto out;
            }
            p->mode = 2;
        }
    }
    if (iid_index >= 0) {
        p->kind = MR_DIFF;
        p->iid = gh_parse_pos_int(all.v[iid_index]);
        if (iid_index > 0 && !(p->project = project_of(&all, 1, (size_t)iid_index))) *err = xstrdup(INVALID_MR_URL);
        else ok = true;
        goto out;
    }
    int64_t trailing = all.n >= 4 ? gh_parse_pos_int(all.v[last]) : -1;
    if (trailing > 0) {
        if (!(p->project = project_of(&all, 1, last))) *err = xstrdup(INVALID_MR_URL);
        else {
            p->kind = MR_SINGLE;
            p->iid = trailing;
            parse_single_flags(u, p);
            ok = true;
        }
        goto out;
    }
    char *proj = gl_is_host_segment(host) ? project_of(&all, 1, all.n) : NULL;
    if (proj) ok = parse_list(u, proj, p, err);
    else *err = xstrdup(INVALID_MR_URL);
out:
    strvec_free(&all);
    return ok;
}

/* resolveMrProject */
static char *mr_project(const char *parsed, const char *cwd, const char *hint, char **err) {
    if (parsed) return xstrdup(parsed);
    char *e = NULL;
    char *p = gl_default_project(cwd, &e);
    if (!p) *err = xasprintf("%s could not resolve a default project from the current session: %s", hint, e ? e : "");
    free(e);
    return p;
}

/* formatMrListItem */
static void list_item(sb_t *b, const char *project, const json_t *it) {
    const json_t *iidv = gh_nn(json_get(it, "iid")), *tv = gh_nn(json_get(it, "title"));
    const json_t *sv = json_get(it, "state");
    char *iid = iidv ? gh_jsv(iidv) : xstrdup("?");
    char *title = tv ? gh_jsv(tv) : xstrdup("(no title)");
    char *state = json_is_str(sv) ? str_lower(json_sv(sv)) : xstrdup("?");
    bool draft = gh_truthy(json_get(it, "draft")) || gh_truthy(json_get(it, "work_in_progress"));
    char *author = gl_user(json_get(it, "author"));
    const json_t *up = gh_nn(json_get(it, "updated_at"));
    if (!up) up = gh_nn(json_get(it, "created_at"));
    char *updated = up ? gh_jsv(up) : xstrdup("");
    const json_t *src = json_get(it, "source_branch"), *dst = json_get(it, "target_branch");
    char *branch = NULL;
    if (gh_truthy(src) && gh_truthy(dst)) {
        char *a = gh_jsv(src), *c = gh_jsv(dst);
        branch = xasprintf("  %s \xe2\x86\x92 %s", a, c);
        free(a);
        free(c);
    }
    char *labels = gl_labels(json_get(it, "labels"));
    sb_appendf(b, "- [%s%s] !%s%s  %s  %s\n    %s%s%s\n    mr://%s", state, draft ? " [draft]" : "", iid, branch ? branch : "",
               author ? author : "?", updated, title, labels ? "  labels: " : "", labels ? labels : "", project);
    if (strcmp(iid, "?")) sb_appendf(b, "/%s", iid);
    free(labels);
    free(branch);
    free(updated);
    free(author);
    free(state);
    free(title);
    free(iid);
}

static char *render_list(tool_env_t *env, const mr_url_t *p, char **err) {
    char *project = mr_project(p->project, env->cwd, "mr://", err);
    if (!project) return NULL;
    gl_ref_t ref;
    char *content = NULL;
    if (!gl_parse_canonical(project, &ref, err)) {
        free(project);
        return NULL;
    }
    if (gl_host_trusted(ref.host, env->cwd, err)) {
        char *enc = gl_encode(ref.path);
        char *ep = xasprintf("projects/%s/merge_requests", enc);
        free(enc);
        json_t *q = json_obj();
        json_set_str(q, "state", p->state);
        json_set_int(q, "per_page", p->limit);
        json_set_str(q, "order_by", "updated_at");
        json_set_str(q, "sort", "desc");
        if (p->author) json_set_str(q, "author_username", p->author);
        if (p->reviewer) json_set_str(q, "reviewer_username", p->reviewer);
        if (p->label) json_set_str(q, "labels", p->label);
        if (p->source_branch) json_set_str(q, "source_branch", p->source_branch);
        json_t *items = gl_api_json(env->cwd, ref.host, ep, NULL, q, NULL, err);
        json_free(q);
        free(ep);
        if (items) {
            sb_t b = SB_INIT;
            sb_appendf(&b, "# Merge Requests in %s (%s, up to %lld)\n\n", project, p->state, (long long)p->limit);
            if (!json_len(items)) sb_append(&b, "_No matches._");
            for (size_t i = 0; i < json_len(items); i++) {
                if (i) sb_append(&b, "\n\n");
                list_item(&b, project, json_at(items, i));
            }
            sb_appendf(&b, "\n\n---\nRead a specific MR: `mr://%s/<iid>` (or `mr://<iid>` for the current project).", project);
            content = sb_detach(&b);
            json_free(items);
        }
    }
    gl_ref_free(&ref);
    free(project);
    return content;
}

static char *render_single(tool_env_t *env, const mr_url_t *p, char **err) {
    char *hint = xasprintf("mr://%lld", (long long)p->iid);
    char *project = mr_project(p->project, env->cwd, hint, err);
    free(hint);
    if (!project) return NULL;
    json_t *payload = gl_fetch_mr_view(env->cwd, project, p->iid, p->comments, err);
    free(project);
    if (!payload) return NULL;
    char *r = gl_format_mr_view(payload, p->unresolved);
    json_free(payload);
    return r;
}

/* renderDiffFamilyResource */
static char *render_diff(tool_env_t *env, const mr_url_t *p, char **err) {
    char *hint = xasprintf("mr://%lld/diff", (long long)p->iid);
    char *project = mr_project(p->project, env->cwd, hint, err);
    free(hint);
    if (!project) return NULL;
    char *text = gl_mr_diff_text(env->cwd, project, p->iid, err);
    if (!text) {
        free(project);
        return NULL;
    }
    char *base = xasprintf("mr://%s/%lld", project, (long long)p->iid);
    gh_diff_files_t files;
    gh_parse_unified_diff(text, &files);
    char *fc = xasprintf("%zu file%s", files.n, files.n == 1 ? "" : "s");
    char *content = NULL;
    if (p->mode == 1) content = xstrdup(text);
    else if (p->mode == 2) {
        if (p->index < 1 || p->index > (int64_t)files.n)
            *err = xasprintf("%s/diff/%lld is out of range; MR has %s. Use %s/diff to list available indices.", base,
                             (long long)p->index, fc, base);
        else {
            const gh_diff_file_t *f = &files.v[p->index - 1];
            content = xstrndup(text + f->start, f->end - f->start);
        }
    } else {
        sb_t b = SB_INIT;
        sb_appendf(&b, "# Merge Request Diff: %s!%lld (%s)\n\n", project, (long long)p->iid, fc);
        if (!files.n) sb_append(&b, "_No file changes._");
        for (size_t i = 0; i < files.n; i++) {
            const gh_diff_file_t *f = &files.v[i];
            if (i) sb_append(&b, "\n\n");
            char *stats = !strcmp(f->change_type, "binary") ? xstrdup("(binary)")
                                                            : xasprintf("+%lld -%lld", (long long)f->additions, (long long)f->deletions);
            sb_appendf(&b, "%zu. %s  %s  [%s]", i + 1, f->path, stats, f->change_type);
            if (f->old_path) sb_appendf(&b, "  (renamed from %s)", f->old_path);
            sb_appendf(&b, "\n   %s/diff/%zu", base, i + 1);
            free(stats);
        }
        sb_appendf(&b, "\n\n---\nRead all: `%s/diff/all`. Each file is also available as `%s/diff/<i>`.", base, base);
        content = sb_detach(&b);
    }
    free(fc);
    gh_diff_files_free(&files);
    free(base);
    free(text);
    free(project);
    return content;
}

int mr_resolve(tool_env_t *env, const char *url, char **content, bool *markdown, char **err) {
    *content = NULL;
    *err = NULL;
    *markdown = true;
    gh_iurl_t u;
    gh_iurl_parse(url, 5, &u);
    mr_url_t p;
    if (parse_mr(&u, &p, err)) {
        if (p.kind == MR_LIST) *content = render_list(env, &p, err);
        else if (p.kind == MR_SINGLE) *content = render_single(env, &p, err);
        else {
            *markdown = p.mode == 0; /* the file listing is markdown, diff text is text/plain */
            *content = render_diff(env, &p, err);
        }
    }
    free(p.project);
    gh_iurl_free(&u);
    if (*content) return 0;
    if (!*err) *err = xstrdup("mr:// read failed");
    return -1;
}
