/* gl_tool.c - the `gitlab` tool (port of omp's tools/gl.ts, gl-view.ts, gl-mr.ts, gl-search.ts and
 * gl-mr-checkout.ts; the CI ops are gl_ci.c). Every op shells out to the `glab` CLI (mostly its `api` passthrough)
 * with omp's exact argv and renders omp's exact result text. Registered only when `glab` is on PATH and
 * `gitlab.enabled` is on (a tool command while bash is on). */
#include "gl_int.h"

#include "config/settings.h"
#include "core/fs.h"
#include "session/worktree.h"

#include <ctype.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    tool_env_t *env;
} gl_tool_t;

/* ---------- shared helpers (gl_int.h) ---------- */

char *gl_opt(const json_t *args, const char *key) { return gh_norm_opt(json_get_str(args, key)); }

void gl_fail(tool_result_t *out, char *msg) {
    tool_result_error(out, "%s", msg ? msg : "GitLab CLI command failed");
    free(msg);
}

void gl_result(tool_result_t *out, const char *text, json_t *details, const char *artifact_id, const char *artifact_label,
               bool useless) {
    gh_text_result(out, text, artifact_id, artifact_label, useless);
    if (details) {
        json_free(out->details);
        out->details = details;
    }
}

void gl_det_str(json_t *d, const char *k, const char *v) {
    if (v) json_set_str(d, k, v);
}

void gl_det_json(json_t *d, const char *k, const json_t *v) {
    if (v) json_set(d, k, json_clone(v));
}

static json_t *det_repo(const char *repo, const char *branch) {
    json_t *d = json_obj();
    gl_det_str(d, "repo", repo);
    gl_det_str(d, "branch", branch);
    return d;
}

/* Date#toISOString of seconds since the epoch (millisecond precision) */
static char *iso_ms(double t) {
    double ms = floor(t * 1000.0 + 0.5);
    time_t s = (time_t)floor(ms / 1000.0);
    int frac = (int)(ms - (double)s * 1000.0);
    struct tm tm;
    gmtime_r(&s, &tm);
    return xasprintf("%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                     tm.tm_sec, frac);
}

char *gl_iso_date_bound(const char *raw, bool end, char **err) {
    char *t = gh_js_trim(raw);
    /* relativeDurationBound: /^(\d+)\s*(m|h|d|w|mo|y)$/i */
    size_t nd = strspn(t, "0123456789");
    if (nd) {
        const char *u = t + nd;
        while (*u && isspace((unsigned char)*u)) u++;
        char unit[3] = {0};
        size_t ul = strlen(u);
        if (ul >= 1 && ul <= 2) {
            for (size_t i = 0; i < ul; i++) unit[i] = (char)tolower((unsigned char)u[i]);
            if (!strcmp(unit, "m") || !strcmp(unit, "h") || !strcmp(unit, "d") || !strcmp(unit, "w") || !strcmp(unit, "mo") ||
                !strcmp(unit, "y")) {
                double count = strtod(t, NULL);
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                double now = (double)ts.tv_sec + (double)(ts.tv_nsec / 1000000) / 1000.0;
                double bound;
                if (!strcmp(unit, "mo") || !strcmp(unit, "y")) {
                    time_t s = ts.tv_sec;
                    struct tm tm;
                    gmtime_r(&s, &tm);
                    if (unit[0] == 'm') tm.tm_mon -= (int)count;
                    else tm.tm_year -= (int)count;
                    bound = (double)timegm(&tm) + (now - floor(now));
                } else {
                    double sec = unit[0] == 'm' ? 60 : unit[0] == 'h' ? 3600 : unit[0] == 'd' ? 86400 : 7 * 86400;
                    bound = now - count * sec;
                }
                free(t);
                return iso_ms(bound);
            }
        }
    }
    if (strlen(t) == 10 && strspn(t, "0123456789-") == 10 && t[4] == '-' && t[7] == '-' && strspn(t, "0123456789") == 4 &&
        strspn(t + 5, "0123456789") == 2 && strspn(t + 8, "0123456789") == 2) {
        int y = atoi(t), m = atoi(t + 5), d = atoi(t + 8);
        struct tm tm = {0};
        tm.tm_year = y - 1900;
        tm.tm_mon = m - 1;
        tm.tm_mday = d;
        time_t s = timegm(&tm);
        struct tm chk;
        gmtime_r(&s, &chk);
        if (chk.tm_year + 1900 != y || chk.tm_mon != m - 1 || chk.tm_mday != d) {
            *err = xasprintf("Invalid calendar date: %s", raw);
            free(t);
            return NULL;
        }
        char *r = xasprintf("%s%s", t, end ? "T23:59:59.999Z" : "T00:00:00.000Z");
        free(t);
        return r;
    }
    double secs;
    if (*t && gh_parse_datetime(t, &secs)) {
        free(t);
        return iso_ms(secs);
    }
    free(t);
    return gh_date_bound(raw, err);
}

/* ---------- repo_view (gl-view.ts) ---------- */

/* `s` cut to n UTF-16 code units (String.prototype.slice), owned */
static char *utf16_slice(const char *s, size_t n, bool *cut) {
    size_t units = 0;
    const unsigned char *p = (const unsigned char *)s;
    *cut = false;
    while (*p) {
        size_t len = *p < 0x80 ? 1 : (*p >> 5) == 6 ? 2 : (*p >> 4) == 14 ? 3 : 4;
        size_t u = len == 4 ? 2 : 1;
        if (units + u > n) {
            *cut = true;
            break;
        }
        units += u;
        for (size_t k = 0; k < len && *p; k++) p++;
    }
    return xstrndup(s, (size_t)((const char *)p - s));
}

static char *readme_path(const json_t *readme_url) {
    const char *u = json_sv(readme_url);
    if (u && *u) {
        const char *c = strstr(u, "://");
        if (c) {
            const char *path = c + 3 + strcspn(c + 3, "/?#");
            char *pathc = xstrndup(path, strcspn(path, "?#"));
            strvec_t all = str_split(pathc, "/"), segs = {0};
            free(pathc);
            for (size_t i = 0; i < all.n; i++)
                if (*all.v[i]) strvec_push(&segs, all.v[i]);
            strvec_free(&all);
            for (size_t i = 0; i < segs.n; i++) {
                if (strcmp(segs.v[i], "blob")) continue;
                if (i + 2 < segs.n) {
                    bool ok = true;
                    for (size_t k = i + 2; k < segs.n; k++) ok &= gl_segment_ok(segs.v[k]);
                    if (ok) {
                        sb_t b = SB_INIT;
                        for (size_t k = i + 2; k < segs.n; k++) sb_appendf(&b, "%s%s", k > i + 2 ? "/" : "", segs.v[k]);
                        strvec_free(&segs);
                        return sb_detach(&b);
                    }
                }
                break;
            }
            strvec_free(&segs);
        }
    }
    return xstrdup("README.md");
}

static void op_repo_view(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *repo = gl_opt(args, "repo"), *err = NULL;
    gl_ref_t ref;
    if (!gl_resolve_project(env->cwd, repo, NULL, &ref, &err)) {
        free(repo);
        return gl_fail(out, err);
    }
    free(repo);
    char *enc = gl_encode(ref.path);
    char *ep = xasprintf("projects/%s", enc);
    json_t *data = gl_api_json(env->cwd, ref.host, ep, NULL, NULL, NULL, &err);
    free(ep);
    if (!data) {
        free(enc);
        gl_ref_free(&ref);
        return gl_fail(out, err);
    }
    char *requested = gl_opt(args, "ref");
    const json_t *db = gh_nn(json_get(data, "default_branch"));
    char *target = requested ? xstrdup(requested) : db ? gh_jsv(db) : NULL;
    char *readme = NULL;
    {
        char *rp = readme_path(json_get(data, "readme_url"));
        char *erp = gl_encode(rp);
        char *fep = xasprintf("projects/%s/repository/files/%s", enc, erp);
        json_t *q = NULL;
        if (target) {
            q = json_obj();
            json_set_str(q, "ref", target);
        }
        char *e = NULL;
        json_t *file = gl_api_json(env->cwd, ref.host, fep, NULL, q, NULL, &e);
        free(e);
        json_free(q);
        if (file && str_eq(json_get_str(file, "encoding"), "base64") && json_is_str(json_get(file, "content"))) {
            sb_t b64 = SB_INIT;
            for (const char *p = json_get_str(file, "content"); *p; p++)
                if (!isspace((unsigned char)*p)) sb_putc(&b64, *p);
            size_t n = 0;
            unsigned char *bytes = base64_decode(b64.s ? b64.s : "", b64.len, &n);
            sb_free(&b64);
            char *text = utf8_sanitize(bytes ? (const char *)bytes : "", bytes ? n : 0);
            free(bytes);
            char *norm = gh_js_trim(text);
            free(text);
            if (*norm) {
                bool cut = false;
                char *head = utf16_slice(norm, 4000, &cut);
                readme = cut ? xasprintf("%s\n\n[\xe2\x80\xa6README truncated\xe2\x80\xa6]", head) : xstrdup(norm);
                free(head);
            }
            free(norm);
        }
        json_free(file);
        free(fep);
        free(erp);
        free(rp);
    }
    const json_t *web = json_get(data, "web_url");
    char *canonical = gh_truthy(web) ? gl_project_from_web_url(json_sv(web)) : NULL;
    if (!canonical) canonical = xstrdup(ref.full);
    strvec_t L = {0};
    const json_t *pwn = gh_nn(json_get(data, "path_with_namespace"));
    char *title = pwn ? gh_jsv(pwn) : xstrdup(canonical);
    strvec_push_own(&L, xasprintf("# %s", title));
    free(title);
    strvec_push(&L, "");
    char *desc = gh_norm_text(json_sv(json_get(data, "description")));
    strvec_push(&L, *desc ? desc : "No description provided.");
    free(desc);
    strvec_push(&L, "");
    gh_push(&L, "URL", json_get(data, "web_url"));
    gh_push(&L, "Visibility", json_get(data, "visibility"));
    gh_push(&L, "Default branch", db);
    gh_push_s(&L, "Ref", requested);
    gh_push(&L, "Stars", json_get(data, "star_count"));
    gh_push(&L, "Forks", json_get(data, "forks_count"));
    gh_push(&L, "Open issues", json_get(data, "open_issues_count"));
    gh_push(&L, "Archived", json_get(data, "archived"));
    const json_t *topics = json_get(data, "topics");
    char *ts = gl_labels(json_is_arr(topics) && json_len(topics) ? topics : json_get(data, "tag_list"));
    gh_push_s(&L, "Topics", ts);
    free(ts);
    gh_push(&L, "SSH URL", json_get(data, "ssh_url_to_repo"));
    gh_push(&L, "HTTP URL", json_get(data, "http_url_to_repo"));
    gh_push(&L, "Last activity", json_get(data, "last_activity_at"));
    if (readme) {
        strvec_push(&L, "");
        strvec_push(&L, "## README");
        strvec_push(&L, "");
        strvec_push(&L, readme);
    }
    char *text = gh_join_trim(&L);
    gl_result(out, text, det_repo(canonical, target), NULL, NULL, false);
    free(text);
    strvec_free(&L);
    free(readme);
    free(canonical);
    free(target);
    free(requested);
    json_free(data);
    free(enc);
    gl_ref_free(&ref);
}

/* ---------- file_read (gl.ts) ---------- */

static bool list_tree(tool_env_t *env, const gl_ref_t *ref, const char *dir, const char *branch, bool empty_missing,
                      tool_result_t *out, char **err) {
    char *enc = gl_encode(ref->path);
    char *ep = xasprintf("projects/%s/repository/tree", enc);
    free(enc);
    json_t *q = json_obj();
    if (dir) json_set_str(q, "path", dir);
    if (branch) json_set_str(q, "ref", branch);
    bool truncated = false;
    json_t *items = gl_api_paginated(env->cwd, ref->host, ep, q, 10, &truncated, err);
    json_free(q);
    free(ep);
    if (!items) return false;
    if (empty_missing && !json_len(items)) {
        json_free(items);
        return false;
    }
    strvec_t L = {0};
    strvec_push_own(&L, xasprintf("# Directory %s%s in %s", dir ? dir : "/", dir ? "/" : "", ref->full));
    strvec_push(&L, "");
    gh_push_s(&L, "Ref", branch);
    if (truncated) strvec_push_own(&L, xasprintf("Entries: %zu+ (truncated)", json_len(items)));
    else strvec_push_own(&L, xasprintf("Entries: %zu", json_len(items)));
    strvec_push(&L, "");
    if (!json_len(items)) strvec_push(&L, "_Empty directory._");
    for (size_t i = 0; i < json_len(items); i++) {
        const json_t *e = json_at(items, i);
        const json_t *nm = gh_nn(json_get(e, "name"));
        if (!nm) nm = gh_nn(json_get(e, "path"));
        char *name = nm ? gh_jsv(nm) : xstrdup("(unknown)");
        const char *type = json_get_str(e, "type");
        const char *kind = str_eq(type, "tree") ? "dir" : str_eq(type, "commit") ? "submodule" : "file";
        strvec_push_own(&L, xasprintf("- [%s] %s%s", kind, name, str_eq(type, "tree") ? "/" : ""));
        free(name);
    }
    if (json_len(items) && truncated) {
        strvec_push(&L, "");
        strvec_push(&L, "_Directory listing truncated after 1,000 entries._");
    }
    char *text = gh_join_trim(&L);
    gl_result(out, text, det_repo(ref->full, branch), NULL, NULL, false);
    free(text);
    strvec_free(&L);
    json_free(items);
    return true;
}

static void op_file_read(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *repo = gl_opt(args, "repo"), *err = NULL;
    gl_ref_t ref;
    if (!gl_resolve_project(env->cwd, repo, NULL, &ref, &err)) {
        free(repo);
        return gl_fail(out, err);
    }
    free(repo);
    char *raw = gl_opt(args, "path"), *branch = gl_opt(args, "ref");
    char *file_path = NULL, *endpoint = NULL, *enc = NULL, *src = NULL;
    json_t *file = NULL;
    if (raw && raw[0] == '/') {
        gl_fail(out, xstrdup("path must be repository-relative"));
        goto done;
    }
    if (!raw || !strcmp(raw, ".")) {
        if (!list_tree(env, &ref, NULL, branch, false, out, &err)) gl_fail(out, err);
        goto done;
    }
    {
        size_t n = strlen(raw);
        while (n && raw[n - 1] == '/') n--;
        file_path = xstrndup(raw, n);
        strvec_t segs = str_split(file_path, "/");
        sb_t b = SB_INIT;
        for (size_t i = 0; i < segs.n; i++) {
            char *e = gl_encode(segs.v[i]);
            sb_appendf(&b, "%s%s", i ? "/" : "", e);
            free(e);
        }
        strvec_free(&segs);
        endpoint = sb_detach(&b);
    }
    const char *revision = branch ? branch : "HEAD";
    enc = gl_encode(ref.path);
    {
        char *ef = gl_encode(file_path);
        char *ep = xasprintf("projects/%s/repository/files/%s", enc, ef);
        free(ef);
        json_t *q = json_obj();
        json_set_str(q, "ref", revision);
        file = gl_api_json(env->cwd, ref.host, ep, NULL, q, NULL, &err);
        json_free(q);
        free(ep);
    }
    if (!file) {
        if (strstr(err, "404") || strstr(err, "Not Found")) {
            char *e2 = NULL;
            if (list_tree(env, &ref, file_path, branch, true, out, &e2)) {
                free(err);
                goto done;
            }
            if (e2) { /* the tree listing's own failure propagates */
                free(err);
                gl_fail(out, e2);
                goto done;
            }
        }
        gl_fail(out, xasprintf("GitLab file read failed for '%s@%s:%s': %s", ref.full, revision, file_path, err));
        free(err);
        goto done;
    }
    {
        const json_t *fr = json_get(file, "ref");
        char *effective = branch ? xstrdup(branch) : fr && !json_is_null(fr) ? gh_jsv(fr) : NULL;
        char *er = gl_encode(effective ? effective : "HEAD");
        src = xasprintf("https://%s/%s/-/blob/%s/%s", ref.host, ref.path, er, endpoint);
        free(er);
        const json_t *content = json_get(file, "content");
        if (!str_eq(json_get_str(file, "encoding"), "base64") || !json_is_str(content)) {
            const json_t *sz = json_get(file, "size");
            char *size = json_is_num(sz) && json_get_num(file, "size", -1) >= 0 ? gh_fmt_bytes(json_d2i(json_get_num(file, "size", 0)))
                                                                               : xstrdup("unknown size");
            char *t = xasprintf("[GitLab did not return file bytes for '%s' (%s). Open %s to view it.]", file_path, size, src);
            gl_result(out, t, det_repo(ref.full, effective), NULL, NULL, false);
            free(t);
            free(size);
        } else {
            gh_forge_file_result(env, file_path, json_sv(content), src, NULL, NULL, out);
            if (!out->is_error) {
                json_free(out->details);
                out->details = det_repo(ref.full, effective);
            }
        }
        free(effective);
    }
done:
    json_free(file);
    free(src);
    free(enc);
    free(endpoint);
    free(file_path);
    free(branch);
    free(raw);
    gl_ref_free(&ref);
}

/* ---------- issue_view (gl-view.ts) ---------- */

static char *format_issue(const json_t *issue, const json_t *notes) {
    strvec_t L = {0};
    const json_t *iid = gh_nn(json_get(issue, "iid")), *title = gh_nn(json_get(issue, "title"));
    char *is = iid ? gh_jsv(iid) : xstrdup("?"), *ts = title ? gh_jsv(title) : xstrdup("Untitled");
    strvec_push_own(&L, xasprintf("# Issue #%s: %s", is, ts));
    free(is);
    free(ts);
    strvec_push(&L, "");
    gh_push(&L, "State", json_get(issue, "state"));
    gh_push(&L, "Type", json_get(issue, "issue_type"));
    if (gh_truthy(json_get(issue, "confidential"))) gh_push_b(&L, "Confidential", true);
    char *s;
    if ((s = gl_user(json_get(issue, "author")))) gh_push_s(&L, "Author", s), free(s);
    if ((s = gl_users(json_get(issue, "assignees")))) gh_push_s(&L, "Assignees", s), free(s);
    if ((s = gl_labels(json_get(issue, "labels")))) gh_push_s(&L, "Labels", s), free(s);
    gh_push(&L, "Milestone", gh_oc(json_get(issue, "milestone"), "title"));
    gh_push(&L, "Created", json_get(issue, "created_at"));
    gh_push(&L, "Updated", json_get(issue, "updated_at"));
    gh_push(&L, "URL", json_get(issue, "web_url"));
    strvec_push(&L, "");
    strvec_push(&L, "## Description");
    strvec_push(&L, "");
    char *desc = gh_norm_text(json_sv(json_get(issue, "description")));
    strvec_push(&L, *desc ? desc : "No description provided.");
    free(desc);
    size_t visible = 0;
    for (size_t i = 0; i < json_len(notes); i++) visible += !gh_truthy(json_get(json_at(notes, i), "system"));
    if (visible) {
        strvec_push(&L, "");
        strvec_push_own(&L, xasprintf("## Comments (%zu)", visible));
        strvec_push(&L, "");
        for (size_t i = 0; i < json_len(notes); i++) {
            const json_t *n = json_at(notes, i);
            if (gh_truthy(json_get(n, "system"))) continue;
            char *author = gl_user(json_get(n, "author"));
            const json_t *ca = json_get(n, "created_at");
            char *created = gh_truthy(ca) ? gh_jsv(ca) : NULL;
            strvec_push_own(&L, xasprintf("### %s%s%s%s", author ? author : "unknown", created ? " \xc2\xb7 " : "", created ? created : "",
                                          gh_truthy(json_get(n, "internal")) ? " [internal]" : ""));
            strvec_push(&L, "");
            char *body = gh_norm_text(json_sv(json_get(n, "body")));
            strvec_push(&L, *body ? body : "No comment body.");
            strvec_push(&L, "");
            free(body);
            free(created);
            free(author);
        }
    }
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

static void op_issue_view(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *id = gl_opt(args, "issue"), *err = NULL, *url_project = NULL, *repo = NULL;
    gl_ref_t ref = {0};
    if (!id) return gl_fail(out, xstrdup("issue must not be empty"));
    if (id[0] == '-') {
        gl_fail(out, xasprintf("Invalid issue identifier '%s'. Pass an issue IID, #IID, or URL.", id));
        goto done;
    }
    int64_t iid = gl_parse_resource_url(id, "issues", &url_project);
    repo = gl_opt(args, "repo");
    if (!gl_resolve_project(env->cwd, repo, url_project, &ref, &err)) {
        gl_fail(out, err);
        goto done;
    }
    if (iid < 0) iid = gh_parse_pos_int(id + (id[0] == '#'));
    if (iid < 0) {
        gl_fail(out, xasprintf("Invalid GitLab issue identifier '%s'. Pass an issue IID, #IID, or URL.", id));
        goto done;
    }
    char *enc = gl_encode(ref.path);
    char *ep = xasprintf("projects/%s/issues/%lld", enc, (long long)iid);
    free(enc);
    json_t *issue = gl_api_json(env->cwd, ref.host, ep, NULL, NULL, NULL, &err);
    json_t *notes = NULL;
    if (issue) {
        char *nep = xasprintf("%s/notes", ep);
        json_t *q = json_obj();
        json_set_str(q, "sort", "asc");
        notes = gl_api_paginated(env->cwd, ref.host, nep, q, 10, NULL, &err);
        json_free(q);
        free(nep);
    }
    free(ep);
    if (!issue || !notes) gl_fail(out, err);
    else {
        char *t = format_issue(issue, notes);
        gl_result(out, t, det_repo(ref.full, NULL), NULL, NULL, false);
        free(t);
    }
    json_free(issue);
    json_free(notes);
done:
    gl_ref_free(&ref);
    free(repo);
    free(url_project);
    free(id);
}

/* ---------- merge requests (gl-mr.ts) ---------- */

static void push_flags(strvec_t *a, const char *flag, const json_t *v) {
    for (size_t i = 0; json_is_arr(v) && i < json_len(v); i++) {
        char *t = gh_norm_opt(json_sv(json_at(v, i)));
        if (!t) continue;
        strvec_push(a, flag);
        strvec_push_own(a, t);
    }
}

static size_t nonblank_count(const json_t *v) {
    size_t n = 0;
    for (size_t i = 0; json_is_arr(v) && i < json_len(v); i++) {
        char *t = gh_norm_opt(json_sv(json_at(v, i)));
        n += t != NULL;
        free(t);
    }
    return n;
}

static char *format_mr_summary(const char *heading, const json_t *mr) {
    strvec_t L = {0};
    strvec_push(&L, heading);
    strvec_push(&L, "");
    const json_t *iid = json_get(mr, "iid");
    if (iid) {
        char *s = gh_jsv(iid);
        strvec_push_own(&L, xasprintf("IID: !%s", s));
        free(s);
    }
    gh_push(&L, "Title", json_get(mr, "title"));
    bool draft = gh_truthy(json_get(mr, "draft")) || gh_truthy(json_get(mr, "work_in_progress"));
    const json_t *st = json_get(mr, "state");
    if (gh_truthy(st)) {
        char *s = gh_jsv(st);
        strvec_push_own(&L, xasprintf("State: %s%s", s, draft ? " [draft]" : ""));
        free(s);
    }
    const json_t *sb = gh_nn(json_get(mr, "source_branch")), *tb = gh_nn(json_get(mr, "target_branch"));
    if (gh_truthy(sb) || gh_truthy(tb)) {
        char *a = sb ? gh_jsv(sb) : xstrdup("?"), *b = tb ? gh_jsv(tb) : xstrdup("?");
        strvec_push_own(&L, xasprintf("Branch: %s \xe2\x86\x92 %s", a, b));
        free(a);
        free(b);
    }
    char *s;
    if ((s = gl_user(json_get(mr, "author")))) gh_push_s(&L, "Author", s), free(s);
    if ((s = gl_users(json_get(mr, "assignees")))) gh_push_s(&L, "Assignees", s), free(s);
    if ((s = gl_users(json_get(mr, "reviewers")))) gh_push_s(&L, "Reviewers", s), free(s);
    if ((s = gl_labels(json_get(mr, "labels")))) gh_push_s(&L, "Labels", s), free(s);
    if (json_get(mr, "remove_source_branch")) gh_push(&L, "Remove source branch", json_get(mr, "remove_source_branch"));
    if (json_get(mr, "squash")) gh_push(&L, "Squash", json_get(mr, "squash"));
    gh_push(&L, "URL", json_get(mr, "web_url"));
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

/* a temp dir holding `name` with `content`; the path is pushed after `flag` (dir owned, NULL on failure) */
static char *temp_file_arg(strvec_t *a, const char *prefix, const char *name, const char *content, const char *flag) {
    const char *tmp = env_get("TMPDIR");
    char *tmpl = xasprintf("%s/%s-XXXXXX", tmp && *tmp ? tmp : "/tmp", prefix);
    if (!mkdtemp(tmpl)) {
        free(tmpl);
        return NULL;
    }
    char *f = path_join(tmpl, name);
    fs_write(f, content, strlen(content));
    strvec_push(a, flag);
    strvec_push_own(a, f);
    return tmpl;
}

static void rm_temp(char *dir) {
    if (dir) fs_rm_rf(dir);
    free(dir);
}

/* the first `https?://…/-/merge_requests/<n>[/?#…]` URL in `text` (owned) or NULL */
static char *find_mr_url(const char *text) {
    for (const char *p = text; *p; p++) {
        size_t sl = !strncasecmp(p, "https://", 8) ? 8 : !strncasecmp(p, "http://", 7) ? 7 : 0;
        if (!sl) continue;
        const char *q = p + sl;
        size_t run = strcspn(q, " \t\r\n\v\f<>\"'");
        if (!run) continue;
        const char *end = q + run;
        bool ok = false;
        for (const char *m = q + 1; m < end && !ok; m++) {
            if (strncmp(m, "/-/merge_requests/", 18)) continue;
            const char *d = m + 18;
            size_t nd = 0;
            while (d + nd < end && isdigit((unsigned char)d[nd])) nd++;
            if (nd && (d + nd == end || strchr("/?#", d[nd]))) ok = true;
        }
        if (ok) return xstrndup(p, (size_t)(end - p));
    }
    return NULL;
}

static void op_mr_create(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *repo = gl_opt(args, "repo"), *title = gl_opt(args, "title"), *err = NULL;
    bool fill = json_get_bool(args, "fill", false) && json_is_bool(json_get(args, "fill"));
    const json_t *bodyv = json_get(args, "body");
    gl_ref_t ref = {0};
    bool have_ref = false;
    char *src = gl_opt(args, "sourceBranch"), *dst = gl_opt(args, "targetBranch"), *tmpdir = NULL, *output = NULL, *url = NULL,
         *url_project = NULL;
    strvec_t a = {0};
    if (!fill && !title) {
        gl_fail(out, xstrdup("title is required unless fill is true"));
        goto done;
    }
    if (fill && (title || bodyv)) {
        gl_fail(out, xstrdup("fill is mutually exclusive with title and body"));
        goto done;
    }
    if (repo) {
        if (!gl_resolve_project(env->cwd, repo, NULL, &ref, &err)) {
            gl_fail(out, err);
            goto done;
        }
        have_ref = true;
    }
    a = gh_args("mr", "create", "--push=false", "--yes", NULL);
    if (have_ref) {
        strvec_push(&a, "-R");
        strvec_push_own(&a, xasprintf("https://%s", ref.full));
    }
    if (src) strvec_push(&a, "--source-branch"), strvec_push(&a, src);
    if (dst) strvec_push(&a, "--target-branch"), strvec_push(&a, dst);
    if (json_get_bool(args, "draft", false)) strvec_push(&a, "--draft");
    if (fill) strvec_push(&a, "--fill");
    else if (title) strvec_push(&a, "--title"), strvec_push(&a, title);
    const json_t *rsb = json_get(args, "removeSourceBranch"), *sq = json_get(args, "squash");
    if (json_is_bool(rsb)) strvec_push_own(&a, xasprintf("--remove-source-branch=%s", rsb->u.b ? "true" : "false"));
    if (json_is_bool(sq)) strvec_push_own(&a, xasprintf("--squash-before-merge=%s", sq->u.b ? "true" : "false"));
    push_flags(&a, "--reviewer", json_get(args, "reviewer"));
    push_flags(&a, "--assignee", json_get(args, "assignee"));
    push_flags(&a, "--label", json_get(args, "label"));
    if (!fill) {
        char *nb = gh_norm_block(json_sv(bodyv));
        if (*nb) tmpdir = temp_file_arg(&a, "gl-mr-body", "body.md", nb, "--description-file");
        if (!*nb || !tmpdir) strvec_push(&a, "--description"), strvec_push(&a, *nb && !tmpdir ? nb : "");
        free(nb);
    }
    output = gl_text(env->cwd, &a, true, &err);
    rm_temp(tmpdir);
    if (!output) {
        gl_fail(out, err);
        goto done;
    }
    url = find_mr_url(output);
    int64_t iid = gl_parse_resource_url(url, "merge_requests", &url_project);
    gl_ref_t target = {0};
    bool have_target = false;
    if (have_ref) {
        target = ref;
        memset(&ref, 0, sizeof ref);
        have_target = true;
    } else if (url_project) {
        char *e = NULL;
        have_target = gl_parse_canonical(url_project, &target, &e);
        free(e);
    }
    if (have_target && iid > 0) {
        char *enc = gl_encode(target.path);
        char *ep = xasprintf("projects/%s/merge_requests/%lld", enc, (long long)iid);
        free(enc);
        char *e = NULL;
        json_t *mr = gl_api_json(env->cwd, target.host, ep, NULL, NULL, NULL, &e);
        free(e);
        free(ep);
        if (mr) {
            char *h = xasprintf("# Created Merge Request !%lld", (long long)iid);
            char *t = format_mr_summary(h, mr);
            json_t *d = json_obj();
            gl_det_str(d, "repo", target.full);
            gl_det_json(d, "branch", gh_nn(json_get(mr, "source_branch")));
            gl_result(out, t, d, NULL, NULL, false);
            free(t);
            free(h);
            json_free(mr);
            gl_ref_free(&target);
            goto done;
        }
    }
    {
        char *t = gh_js_trim(output);
        json_t *d = det_repo(have_target ? target.full : NULL, src);
        gl_result(out, *t ? t : "Merge request created.", d, NULL, NULL, false);
        free(t);
    }
    gl_ref_free(&target);
done:
    strvec_free(&a);
    gl_ref_free(&ref);
    free(url_project);
    free(url);
    free(output);
    free(src);
    free(dst);
    free(title);
    free(repo);
}

/* the project and iid of a single-MR op (requireSingleMrIdentifier, parseGitlabMrUrl, resolveGitlabProject,
 * resolveGitlabMrIid); false + *err */
static bool mr_target(tool_env_t *env, const json_t *args, const char *op, gl_ref_t *ref, int64_t *iid, char **err) {
    memset(ref, 0, sizeof *ref);
    char *mr = NULL;
    if (!gl_single_mr(json_get(args, "mr"), op, &mr, err)) return false;
    char *url_project = NULL;
    gl_parse_resource_url(mr, "merge_requests", &url_project);
    char *repo = gl_opt(args, "repo");
    bool ok = gl_resolve_project(env->cwd, repo, url_project, ref, err);
    free(repo);
    free(url_project);
    if (ok) {
        *iid = gl_resolve_mr_iid(env->cwd, ref, mr, err);
        if (*iid < 0) {
            gl_ref_free(ref);
            ok = false;
        }
    }
    free(mr);
    return ok;
}

static char *mr_base(const gl_ref_t *ref, int64_t iid) {
    char *enc = gl_encode(ref->path);
    char *r = xasprintf("projects/%s/merge_requests/%lld", enc, (long long)iid);
    free(enc);
    return r;
}

static void op_mr_update(tool_env_t *env, const json_t *args, tool_result_t *out) {
    gl_ref_t ref;
    int64_t iid = 0;
    char *err = NULL;
    if (!mr_target(env, args, "mr_update", &ref, &iid, &err)) return gl_fail(out, err);
    char *title = gl_opt(args, "title"), *target = gl_opt(args, "targetBranch"), *nb = NULL, *base = mr_base(&ref, iid);
    const json_t *bodyv = json_get(args, "body"), *draft = json_get(args, "draft");
    const json_t *rsb = json_get(args, "removeSourceBranch"), *sq = json_get(args, "squash");
    bool has_body = bodyv != NULL;
    if (has_body) nb = gh_norm_block(json_sv(bodyv));
    bool clearing = has_body && !*nb, nonempty_body = has_body && *nb;
    bool api_updates = clearing || rsb || sq;
    bool cli_updates = title || nonempty_body || draft || target || nonblank_count(json_get(args, "reviewer")) ||
                       nonblank_count(json_get(args, "assignee")) || nonblank_count(json_get(args, "label"));
    json_t *latest = NULL;
    if (!cli_updates && !api_updates) {
        gl_fail(out, xstrdup("mr_update requires at least one field to update."));
        goto done;
    }
    if (cli_updates) {
        char *iids = xasprintf("%lld", (long long)iid), *proj = xasprintf("https://%s", ref.full);
        strvec_t a = gh_args("mr", "update", iids, "-R", proj, "--yes", NULL);
        free(iids);
        free(proj);
        if (title) strvec_push(&a, "--title"), strvec_push(&a, title);
        if (json_is_bool(draft)) strvec_push(&a, draft->u.b ? "--draft" : "--ready");
        if (target) strvec_push(&a, "--target-branch"), strvec_push(&a, target);
        push_flags(&a, "--reviewer", json_get(args, "reviewer"));
        push_flags(&a, "--assignee", json_get(args, "assignee"));
        push_flags(&a, "--label", json_get(args, "label"));
        char *tmpdir = nonempty_body ? temp_file_arg(&a, "gl-mr-update", "body.md", nb, "--description-file") : NULL;
        char *r = gl_text(env->cwd, &a, true, &err);
        rm_temp(tmpdir);
        strvec_free(&a);
        if (!r) {
            gl_fail(out, err);
            goto done;
        }
        free(r);
    }
    if (api_updates) {
        json_t *body = json_obj();
        if (clearing) json_set_str(body, "description", "");
        if (rsb) json_set(body, "remove_source_branch", json_clone(rsb));
        if (sq) json_set(body, "squash", json_clone(sq));
        latest = gl_api_json(env->cwd, ref.host, base, "PUT", NULL, body, &err);
        json_free(body);
    } else {
        latest = gl_api_json(env->cwd, ref.host, base, NULL, NULL, NULL, &err);
    }
    if (!latest) {
        gl_fail(out, err);
        goto done;
    }
    {
        char *h = xasprintf("# Updated Merge Request !%lld", (long long)iid);
        char *t = format_mr_summary(h, latest);
        json_t *d = json_obj();
        gl_det_str(d, "repo", ref.full);
        gl_det_json(d, "branch", gh_nn(json_get(latest, "source_branch")));
        gl_result(out, t, d, NULL, NULL, false);
        free(t);
        free(h);
    }
done:
    json_free(latest);
    free(base);
    free(nb);
    free(title);
    free(target);
    gl_ref_free(&ref);
}

static bool note_is_system(const json_t *n) { return gh_truthy(json_get(n, "system")); }
static bool is_true_bool(const json_t *v) { return json_is_bool(v) && v->u.b; }

static void op_mr_discussions(tool_env_t *env, const json_t *args, tool_result_t *out) {
    gl_ref_t ref;
    int64_t iid = 0;
    char *err = NULL;
    if (!mr_target(env, args, "mr_discussions", &ref, &iid, &err)) return gl_fail(out, err);
    const char *state = json_get_str(args, "state"), *note_type = json_get_str(args, "noteType");
    json_t *all = NULL;
    char *path = NULL, *base = mr_base(&ref, iid);
    if (state && strcmp(state, "unresolved") && strcmp(state, "resolved") && strcmp(state, "all")) {
        gl_fail(out, xasprintf("Invalid discussion state '%s'. Expected unresolved, resolved, or all.", state));
        goto done;
    }
    if (note_type && strcmp(note_type, "diff") && strcmp(note_type, "general") && strcmp(note_type, "system") &&
        strcmp(note_type, "all")) {
        gl_fail(out, xasprintf("Invalid noteType '%s'. Expected diff, general, system, or all.", note_type));
        goto done;
    }
    {
        char *ep = xasprintf("%s/discussions", base);
        all = gl_api_paginated(env->cwd, ref.host, ep, NULL, 10, NULL, &err);
        free(ep);
    }
    if (!all) {
        gl_fail(out, err);
        goto done;
    }
    const char *sf = state ? state : "all";
    path = gl_opt(args, "path");
    json_t *filtered = json_arr();
    size_t unresolved = 0, resolved = 0;
    for (size_t i = 0; i < json_len(all); i++) {
        const json_t *d = json_at(all, i);
        const json_t *notes = json_get_arr(d, "notes");
        bool any_non_system = false, any_diff = false, any_general = false, any_system = false, path_hit = false;
        for (size_t k = 0; k < json_len(notes); k++) {
            const json_t *n = json_at(notes, k);
            bool sys = note_is_system(n);
            bool diffnote = str_eq(json_get_str(n, "type"), "DiffNote");
            any_non_system |= !sys;
            any_diff |= !sys && diffnote;
            any_general |= !sys && !diffnote;
            any_system |= is_true_bool(json_get(n, "system"));
            const json_t *pos = json_get(n, "position");
            if (path && (str_eq(json_get_str(pos, "new_path"), path) || str_eq(json_get_str(pos, "old_path"), path))) path_hit = true;
        }
        if (any_non_system) {
            unresolved += gl_discussion_unresolved(d);
            resolved += gl_discussion_resolved(d);
        }
        if (!note_type ? !any_non_system
                       : str_eq(note_type, "diff") ? !any_diff
                       : str_eq(note_type, "general") ? !any_general
                       : str_eq(note_type, "system") ? !any_system
                                                      : false)
            continue;
        if (str_eq(sf, "unresolved") && !gl_discussion_unresolved(d)) continue;
        if (str_eq(sf, "resolved") && !gl_discussion_resolved(d)) continue;
        if (path && !path_hit) continue;
        json_push(filtered, json_clone(d));
    }
    strvec_t L = {0};
    strvec_push_own(&L, xasprintf("# Discussions on %s!%lld", ref.full, (long long)iid));
    strvec_push(&L, "");
    strvec_push_own(&L, xasprintf("Summary: %zu unresolved, %zu resolved (%zu shown)", unresolved, resolved, json_len(filtered)));
    gh_push_s(&L, "Note type", note_type);
    if (strcmp(sf, "all")) gh_push_s(&L, "State filter", sf);
    gh_push_s(&L, "Path filter", path);
    strvec_t F = {0};
    gl_format_discussions(&F, filtered, false, str_eq(note_type, "system") || str_eq(note_type, "all"));
    strvec_push(&L, "");
    if (!F.n) strvec_push(&L, "No matching discussions found.");
    for (size_t i = 0; i < F.n; i++) strvec_push(&L, F.v[i]);
    char *t = gh_join_trim(&L);
    gl_result(out, t, det_repo(ref.full, NULL), NULL, NULL, false);
    free(t);
    strvec_free(&F);
    strvec_free(&L);
    json_free(filtered);
done:
    json_free(all);
    free(path);
    free(base);
    gl_ref_free(&ref);
}

/* resolveDiscussionId (owned) or NULL + *err */
static char *resolve_discussion(tool_env_t *env, const gl_ref_t *ref, int64_t iid, const char *prefix, char **err) {
    char *t = gh_js_trim(prefix);
    if (strlen(t) >= 40) return t;
    if (strlen(t) < 8) {
        *err = xstrdup("discussionId prefix must be at least 8 characters (or pass the full discussion ID).");
        free(t);
        return NULL;
    }
    char *base = mr_base(ref, iid);
    char *ep = xasprintf("%s/discussions", base);
    free(base);
    json_t *all = gl_api_paginated(env->cwd, ref->host, ep, NULL, 10, NULL, err);
    free(ep);
    char *r = NULL;
    if (all) {
        size_t n = 0;
        const char *hit = NULL;
        for (size_t i = 0; i < json_len(all); i++) {
            const char *id = json_get_str(json_at(all, i), "id");
            if (id && str_starts(id, t)) n++, hit = id;
        }
        if (!n) *err = xasprintf("No discussion matching prefix '%s' found on %s!%lld.", t, ref->full, (long long)iid);
        else if (n > 1)
            *err = xasprintf("Ambiguous discussionId prefix '%s' matched %zu discussions; pass more characters or the full ID.", t, n);
        else r = xstrdup(hit);
        json_free(all);
    }
    free(t);
    return r;
}

static void op_mr_note(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *nbody = gh_norm_block(json_sv(json_get(args, "body")));
    char *body = gh_norm_opt(nbody);
    free(nbody);
    if (!body) return gl_fail(out, xstrdup("body must not be empty"));
    char *did_in = gl_opt(args, "discussionId"), *note_path = gl_opt(args, "path"), *err = NULL, *base = NULL, *mr_url = NULL;
    char *discussion_id = NULL, *mode = NULL;
    const json_t *line = json_get(args, "line"), *old_line = json_get(args, "oldLine"), *note_id = NULL;
    const json_t *resolvable = json_get(args, "resolvable"), *internal = json_get(args, "internal");
    bool resolvable_false = json_is_bool(resolvable) && !resolvable->u.b, internal_true = json_is_bool(internal) && internal->u.b;
    gl_ref_t ref = {0};
    int64_t iid = 0;
    json_t *created = NULL;
    if (did_in && (note_path || line || old_line || resolvable_false || internal_true)) {
        gl_fail(out, xstrdup("discussionId cannot be combined with path, line, oldLine, internal=true, or resolvable=false."));
        goto done;
    }
    if ((line || old_line) && !note_path) {
        gl_fail(out, xstrdup("path is required when line or oldLine is specified."));
        goto done;
    }
    if (note_path && (internal_true || resolvable_false)) {
        gl_fail(out, xstrdup("Diff comments cannot be internal or non-resolvable."));
        goto done;
    }
    if (line && (!json_is_num(line) || json_get_num(args, "line", 0) != floor(json_get_num(args, "line", 0)) ||
                 json_get_num(args, "line", 0) <= 0)) {
        gl_fail(out, xstrdup("line must be a positive integer."));
        goto done;
    }
    if (old_line && (!json_is_num(old_line) || json_get_num(args, "oldLine", 0) != floor(json_get_num(args, "oldLine", 0)) ||
                     json_get_num(args, "oldLine", 0) <= 0)) {
        gl_fail(out, xstrdup("oldLine must be a positive integer."));
        goto done;
    }
    if (!mr_target(env, args, "mr_note", &ref, &iid, &err)) {
        gl_fail(out, err);
        goto done;
    }
    base = mr_base(&ref, iid);
    mr_url = xasprintf("https://%s/%s/-/merge_requests/%lld", ref.host, ref.path, (long long)iid);
    if (did_in) {
        discussion_id = resolve_discussion(env, &ref, iid, did_in, &err);
        if (!discussion_id) {
            gl_fail(out, err);
            goto done;
        }
        char *ed = gl_encode(discussion_id);
        char *ep = xasprintf("%s/discussions/%s/notes", base, ed);
        free(ed);
        json_t *b = json_obj();
        json_set_str(b, "body", body);
        created = gl_api_json(env->cwd, ref.host, ep, "POST", NULL, b, &err);
        json_free(b);
        free(ep);
        if (created) note_id = json_get(created, "id");
        mode = xstrdup("Replied to discussion");
    } else if (note_path) {
        json_t *mr = gl_api_json(env->cwd, ref.host, base, NULL, NULL, NULL, &err);
        if (!mr) {
            gl_fail(out, err);
            goto done;
        }
        char *dep = xasprintf("%s/diffs", base);
        char *e2 = NULL;
        json_t *diffs = gl_api_paginated(env->cwd, ref.host, dep, NULL, 10, NULL, &e2);
        free(e2);
        free(dep);
        if (!diffs) diffs = json_arr();
        const json_t *refs = gh_nn(json_get(mr, "diff_refs"));
        const json_t *bs = json_get(refs, "base_sha"), *ss = json_get(refs, "start_sha"), *hs = json_get(refs, "head_sha");
        if (!gh_truthy(bs) || !gh_truthy(ss) || !gh_truthy(hs)) {
            gl_fail(out, xasprintf("MR !%lld has no diff_refs; cannot post a diff comment.", (long long)iid));
            json_free(mr);
            json_free(diffs);
            goto done;
        }
        const json_t *matched = NULL;
        const char *first = old_line ? "old_path" : "new_path", *second = old_line ? "new_path" : "old_path";
        for (size_t i = 0; i < json_len(diffs) && !matched; i++)
            if (str_eq(json_get_str(json_at(diffs, i), first), note_path)) matched = json_at(diffs, i);
        for (size_t i = 0; i < json_len(diffs) && !matched; i++)
            if (str_eq(json_get_str(json_at(diffs, i), second), note_path)) matched = json_at(diffs, i);
        const json_t *mo = json_get(matched, "old_path"), *mn = json_get(matched, "new_path");
        json_t *pos = json_obj();
        json_set_str(pos, "position_type", line || old_line ? "text" : "file");
        json_set(pos, "base_sha", json_clone(bs));
        json_set(pos, "start_sha", json_clone(ss));
        json_set(pos, "head_sha", json_clone(hs));
        if (gh_truthy(mo)) json_set(pos, "old_path", json_clone(mo));
        else json_set_str(pos, "old_path", note_path);
        if (gh_truthy(mn)) json_set(pos, "new_path", json_clone(mn));
        else json_set_str(pos, "new_path", note_path);
        if (line) json_set(pos, "new_line", json_clone(line));
        if (old_line) json_set(pos, "old_line", json_clone(old_line));
        json_t *b = json_obj();
        json_set_str(b, "body", body);
        json_set(b, "position", pos);
        char *ep = xasprintf("%s/discussions", base);
        created = gl_api_json(env->cwd, ref.host, ep, "POST", NULL, b, &err);
        free(ep);
        json_free(b);
        json_free(mr);
        json_free(diffs);
        mode = xstrdup("Posted diff comment");
    } else if (resolvable_false || internal_true) {
        json_t *b = json_obj();
        json_set_str(b, "body", body);
        if (internal_true) json_set_bool(b, "internal", true);
        char *ep = xasprintf("%s/notes", base);
        created = gl_api_json(env->cwd, ref.host, ep, "POST", NULL, b, &err);
        free(ep);
        json_free(b);
        if (created) note_id = json_get(created, "id");
        mode = xstrdup(internal_true ? "Posted internal note" : "Posted note");
    } else {
        json_t *b = json_obj();
        json_set_str(b, "body", body);
        char *ep = xasprintf("%s/discussions", base);
        created = gl_api_json(env->cwd, ref.host, ep, "POST", NULL, b, &err);
        free(ep);
        json_free(b);
        mode = xstrdup("Posted discussion");
    }
    if (!created) {
        gl_fail(out, err);
        goto done;
    }
    if (!did_in && (note_path || !(resolvable_false || internal_true))) {
        /* a created discussion: its id, and its first note's id */
        const json_t *id = gh_nn(json_get(created, "id"));
        if (id) discussion_id = gh_jsv(id);
        note_id = gh_oc(json_at(json_get_arr(created, "notes"), 0), "id");
    }
    {
        strvec_t L = {0};
        strvec_push_own(&L, xasprintf("# %s on %s!%lld", mode, ref.full, (long long)iid));
        strvec_push(&L, "");
        gh_push(&L, "Note ID", note_id);
        gh_push_s(&L, "Discussion ID", discussion_id);
        if (note_path) {
            char *suffix = NULL;
            if (line) {
                char *s = gh_jsv(line);
                suffix = xasprintf(":%s", s);
                free(s);
            } else if (old_line) {
                char *s = gh_jsv(old_line);
                suffix = xasprintf(":%s (old)", s);
                free(s);
            }
            strvec_push_own(&L, xasprintf("Location: %s%s", note_path, suffix ? suffix : ""));
            free(suffix);
        }
        gh_push_s(&L, "MR URL", mr_url);
        char *t = gh_join_trim(&L);
        gl_result(out, t, det_repo(ref.full, NULL), NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(created);
    free(mode);
    free(discussion_id);
    free(mr_url);
    free(base);
    free(did_in);
    free(note_path);
    free(body);
    gl_ref_free(&ref);
}

static void op_mr_discussion_resolve(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *did = gl_opt(args, "discussionId"), *err = NULL;
    if (!did) return gl_fail(out, xstrdup("discussionId must not be empty"));
    const json_t *rv = json_get(args, "resolved");
    bool resolved = json_is_bool(rv) ? rv->u.b : true;
    gl_ref_t ref;
    int64_t iid = 0;
    if (!mr_target(env, args, "mr_discussion_resolve", &ref, &iid, &err)) {
        free(did);
        return gl_fail(out, err);
    }
    char *full = resolve_discussion(env, &ref, iid, did, &err);
    if (full) {
        char *base = mr_base(&ref, iid), *ed = gl_encode(full);
        char *ep = xasprintf("%s/discussions/%s", base, ed);
        json_t *b = json_obj();
        json_set_bool(b, "resolved", resolved);
        json_t *r = gl_api_json(env->cwd, ref.host, ep, "PUT", NULL, b, &err);
        json_free(b);
        if (!r) gl_fail(out, err);
        else {
            char *t = xasprintf("# %s Discussion on %s!%lld\n\nDiscussion ID: `%s`\nResolved: %s\nMR URL: https://%s/%s/-/merge_requests/%lld",
                                resolved ? "Resolved" : "Reopened", ref.full, (long long)iid, full, resolved ? "true" : "false",
                                ref.host, ref.path, (long long)iid);
            gl_result(out, t, det_repo(ref.full, NULL), NULL, NULL, false);
            free(t);
        }
        json_free(r);
        free(ep);
        free(ed);
        free(base);
        free(full);
    } else {
        gl_fail(out, err);
    }
    free(did);
    gl_ref_free(&ref);
}

/* ---------- search (gl-search.ts) ---------- */

typedef enum { SC_PROJECT, SC_GROUP, SC_GLOBAL } scope_kind_t;
typedef struct {
    scope_kind_t kind;
    char *host;
    gl_ref_t ref; /* project / group */
} scope_t;

static void scope_free(scope_t *s) {
    free(s->host);
    gl_ref_free(&s->ref);
}

static bool resolve_scope(tool_env_t *env, const json_t *args, scope_t *s, char **err) {
    memset(s, 0, sizeof *s);
    char *repo = gl_opt(args, "repo"), *group = gl_opt(args, "group");
    bool ok = false;
    if (repo && group) *err = xstrdup("repo and group are mutually exclusive.");
    else if (repo) {
        if ((ok = gl_resolve_project(env->cwd, repo, NULL, &s->ref, err))) {
            s->kind = SC_PROJECT;
            s->host = xstrdup(s->ref.host);
        }
    } else if (group) {
        char *fallback = gl_has_explicit_host(group, 1) ? xstrdup("gitlab.com") : gl_default_host(env->cwd);
        if (gl_parse_group_ref(group, fallback, &s->ref, err) && gl_host_trusted(s->ref.host, env->cwd, err)) {
            s->kind = SC_GROUP;
            s->host = xstrdup(s->ref.host);
            ok = true;
        }
        free(fallback);
    } else {
        char *root = gh_git_repo_root(env->cwd);
        bool tried = false;
        if (root) {
            char *e = NULL;
            char *def = gl_default_project(env->cwd, &e);
            if (def && gl_parse_canonical(def, &s->ref, &e) && gl_host_trusted(s->ref.host, env->cwd, &e)) {
                s->kind = SC_PROJECT;
                s->host = xstrdup(s->ref.host);
                ok = tried = true;
            } else {
                gl_ref_free(&s->ref);
                char *m = str_lower(e ? e : "");
                bool no_project = strstr(m, "not a git repository") || strstr(m, "no git remotes") || strstr(m, "none of the git remotes") ||
                                  strstr(m, "no remotes") || strstr(m, "not a gitlab");
                free(m);
                if (!no_project) {
                    *err = e;
                    e = NULL;
                    tried = true;
                }
            }
            free(e);
            free(def);
            free(root);
        }
        if (!tried) {
            s->host = gl_default_host(env->cwd);
            if ((ok = gl_host_trusted(s->host, env->cwd, err))) s->kind = SC_GLOBAL;
        }
    }
    free(repo);
    free(group);
    if (!ok) scope_free(s);
    return ok;
}

static char *scope_label(const scope_t *s) { return s->ref.full ? xstrdup(s->ref.full) : xasprintf("%s (global)", s->host); }

static char *scoped_endpoint(const scope_t *s, const char *resource) {
    if (s->kind == SC_GLOBAL) return xstrdup(resource);
    char *enc = gl_encode(s->ref.path);
    char *r = xasprintf("%s/%s/%s", s->kind == SC_PROJECT ? "projects" : "groups", enc, resource);
    free(enc);
    return r;
}

/* the trimmed non-empty strings of an array */
static strvec_t clean_list(const json_t *v) {
    strvec_t r = {0};
    for (size_t i = 0; json_is_arr(v) && i < json_len(v); i++) {
        char *t = gh_norm_opt(json_sv(json_at(v, i)));
        if (t) strvec_push_own(&r, t);
    }
    return r;
}

static void set_comma_list(json_t *q, const char *k, const json_t *v) {
    strvec_t l = clean_list(v);
    if (l.n) json_set(q, k, json_str_own(strvec_join(&l, ",")));
    strvec_free(&l);
}

/* buildDateQueryParams into q; false + *err */
static bool date_params(json_t *q, const json_t *args, char **err) {
    bool updated = str_eq(json_get_str(args, "dateField"), "updated");
    char *since = gl_opt(args, "since"), *until = gl_opt(args, "until");
    bool ok = true;
    if (since) {
        char *b = gl_iso_date_bound(since, false, err);
        if (b) json_set(q, updated ? "updated_after" : "created_after", json_str_own(b));
        else ok = false;
    }
    if (ok && until) {
        char *b = gl_iso_date_bound(until, true, err);
        if (b) json_set(q, updated ? "updated_before" : "created_before", json_str_own(b));
        else ok = false;
    }
    free(since);
    free(until);
    return ok;
}

static void op_search_list(tool_env_t *env, const json_t *args, bool mrs, tool_result_t *out) {
    scope_t s;
    char *err = NULL, *query = NULL, *state = NULL;
    json_t *q = NULL, *items = NULL;
    if (!resolve_scope(env, args, &s, &err)) return gl_fail(out, err);
    state = gl_opt(args, "state");
    if (!state) state = xstrdup("all");
    bool state_ok = !strcmp(state, "opened") || !strcmp(state, "closed") || !strcmp(state, "all") || (mrs && !strcmp(state, "merged"));
    if (!state_ok) {
        gl_fail(out, xasprintf("Invalid %s search state '%s'. Expected %s.", mrs ? "MR" : "issue", state,
                               mrs ? "opened, closed, merged, or all" : "opened, closed, or all"));
        goto done;
    }
    int64_t limit = gh_search_limit(args, &err);
    if (limit < 0) {
        gl_fail(out, err);
        goto done;
    }
    query = gl_opt(args, "query");
    strvec_t reviewers = clean_list(json_get(args, "reviewer"));
    if (mrs && reviewers.n > 1) {
        strvec_free(&reviewers);
        gl_fail(out, xstrdup("GitLab merge request search supports at most one reviewer; pass a single username in reviewer."));
        goto done;
    }
    q = json_obj();
    if (s.kind == SC_GLOBAL) json_set_str(q, "scope", "all");
    json_set_str(q, "state", state);
    if (query) json_set_str(q, "search", query);
    char *author = gl_opt(args, "author");
    if (author) json_set(q, "author_username", json_str_own(author));
    strvec_t assignees = clean_list(json_get(args, "assignee"));
    if (assignees.n == 1) json_set_str(q, "assignee_username", assignees.v[0]);
    else if (assignees.n > 1) {
        json_t *arr = json_arr();
        for (size_t i = 0; i < assignees.n; i++) json_push_str(arr, assignees.v[i]);
        json_set(q, "assignee_username[]", arr);
    }
    strvec_free(&assignees);
    if (mrs) {
        if (reviewers.n) json_set_str(q, "reviewer_username", reviewers.v[0]);
        set_comma_list(q, "labels", json_get(args, "label"));
        char *sb = gl_opt(args, "sourceBranch"), *tb = gl_opt(args, "targetBranch");
        if (sb) json_set(q, "source_branch", json_str_own(sb));
        if (tb) json_set(q, "target_branch", json_str_own(tb));
        const json_t *draft = json_get(args, "draft");
        if (json_is_bool(draft)) json_set_str(q, "wip", draft->u.b ? "yes" : "no");
    } else {
        set_comma_list(q, "labels", json_get(args, "label"));
    }
    strvec_free(&reviewers);
    if (!date_params(q, args, &err)) {
        gl_fail(out, err);
        goto done;
    }
    json_set_int(q, "per_page", limit);
    json_set_str(q, "order_by", "updated_at");
    json_set_str(q, "sort", "desc");
    {
        char *ep = scoped_endpoint(&s, mrs ? "merge_requests" : "issues");
        items = gl_api_json(env->cwd, s.host, ep, NULL, q, NULL, &err);
        free(ep);
    }
    if (!items) {
        gl_fail(out, err);
        goto done;
    }
    {
        strvec_t L = {0};
        strvec_push(&L, mrs ? "# GitLab merge requests search" : "# GitLab issues search");
        strvec_push(&L, "");
        char *sl = scope_label(&s);
        gh_push_s(&L, "Scope", sl);
        free(sl);
        gh_push_s(&L, "Query", query);
        gh_push_s(&L, "State", state);
        gh_push_i(&L, "Results", (int64_t)json_len(items));
        if (!json_len(items)) {
            strvec_push(&L, "");
            strvec_push(&L, mrs ? "No merge requests found." : "No issues found.");
        }
        for (size_t i = 0; i < json_len(items); i++) {
            const json_t *it = json_at(items, i);
            const json_t *iid = gh_nn(json_get(it, "iid")), *title = gh_nn(json_get(it, "title"));
            char *is = iid ? gh_jsv(iid) : xstrdup("?"), *ts = title ? gh_jsv(title) : xstrdup("Untitled");
            strvec_push(&L, "");
            strvec_push_own(&L, xasprintf("- %s%s %s", mrs ? "!" : "#", is, ts));
            free(is);
            free(ts);
            if (mrs) {
                bool draft = gh_truthy(json_get(it, "draft")) || gh_truthy(json_get(it, "work_in_progress"));
                const json_t *st = gh_nn(json_get(it, "state"));
                char *ss = st ? gh_jsv(st) : xstrdup("unknown");
                strvec_push_own(&L, xasprintf("  State: %s%s", ss, draft ? " [draft]" : ""));
                free(ss);
                const json_t *sb = gh_nn(json_get(it, "source_branch")), *tb = gh_nn(json_get(it, "target_branch"));
                if (gh_truthy(sb) || gh_truthy(tb)) {
                    char *a = sb ? gh_jsv(sb) : xstrdup("?"), *b = tb ? gh_jsv(tb) : xstrdup("?");
                    strvec_push_own(&L, xasprintf("  Branch: %s \xe2\x86\x92 %s", a, b));
                    free(a);
                    free(b);
                }
            } else {
                gh_push(&L, "  State", json_get(it, "state"));
            }
            char *v;
            if ((v = gl_user(json_get(it, "author")))) gh_push_s(&L, "  Author", v), free(v);
            if ((v = gl_labels(json_get(it, "labels")))) gh_push_s(&L, "  Labels", v), free(v);
            gh_push(&L, "  Created", json_get(it, "created_at"));
            gh_push(&L, "  Updated", json_get(it, "updated_at"));
            gh_push(&L, "  URL", json_get(it, "web_url"));
        }
        char *t = gh_join_trim(&L);
        gl_result(out, t, det_repo(s.kind == SC_PROJECT ? s.ref.full : NULL, NULL), NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(items);
    json_free(q);
    free(query);
    free(state);
    scope_free(&s);
}

/* normalizeText(v).split("\n") */
static strvec_t text_lines(const json_t *v) {
    char *t = gh_norm_text(json_sv(v));
    strvec_t r = str_split(t, "\n");
    free(t);
    return r;
}

static void op_search_code(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *since = gl_opt(args, "since"), *until = gl_opt(args, "until"), *err = NULL;
    bool dates = since || until;
    free(since);
    free(until);
    if (dates) return gl_fail(out, xstrdup("search_code does not support since or until date filters."));
    char *query = gl_opt(args, "query");
    if (!query) return gl_fail(out, xstrdup("query must not be empty"));
    scope_t s;
    if (!resolve_scope(env, args, &s, &err)) {
        free(query);
        return gl_fail(out, err);
    }
    char *ref_name = NULL;
    json_t *items = NULL;
    int64_t limit = gh_search_limit(args, &err);
    if (limit < 0) {
        gl_fail(out, err);
        goto done;
    }
    ref_name = gl_opt(args, "ref");
    {
        json_t *q = json_obj();
        json_set_str(q, "scope", "blobs");
        json_set_str(q, "search", query);
        if (s.kind == SC_PROJECT && ref_name) json_set_str(q, "ref", ref_name);
        json_set_int(q, "per_page", limit);
        char *ep = scoped_endpoint(&s, "search");
        items = gl_api_json(env->cwd, s.host, ep, NULL, q, NULL, &err);
        free(ep);
        json_free(q);
    }
    if (!items) {
        gl_fail(out, err);
        goto done;
    }
    {
        strvec_t L = {0};
        strvec_push(&L, "# GitLab code search");
        strvec_push(&L, "");
        char *sl = scope_label(&s);
        gh_push_s(&L, "Scope", sl);
        free(sl);
        gh_push_s(&L, "Query", query);
        gh_push_i(&L, "Results", (int64_t)json_len(items));
        if (!json_len(items)) {
            strvec_push(&L, "");
            strvec_push(&L, "No code matches found.");
        }
        for (size_t i = 0; i < json_len(items); i++) {
            const json_t *it = json_at(items, i);
            const json_t *p = gh_nn(json_get(it, "path"));
            if (!p) p = gh_nn(json_get(it, "filename"));
            char *ps = p ? gh_jsv(p) : xstrdup("(unknown path)");
            const json_t *sl2 = json_get(it, "startline");
            char *ls = sl2 ? gh_jsv(sl2) : NULL;
            strvec_push(&L, "");
            strvec_push_own(&L, xasprintf("- %s%s%s", ps, ls ? ":" : "", ls ? ls : ""));
            free(ps);
            free(ls);
            gh_push(&L, "  Ref", json_get(it, "ref"));
            gh_push(&L, "  Project ID", json_get(it, "project_id"));
            strvec_t lines = text_lines(json_get(it, "data"));
            sb_t b = SB_INIT;
            for (size_t k = 0; k < lines.n && k < 3; k++) sb_appendf(&b, "%s%s", k ? " | " : "", lines.v[k]);
            gh_push_s(&L, "  Match", sb_cstr(&b));
            sb_free(&b);
            strvec_free(&lines);
        }
        char *t = gh_join_trim(&L);
        gl_result(out, t, det_repo(s.kind == SC_PROJECT ? s.ref.full : NULL, ref_name), NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(items);
    free(ref_name);
    free(query);
    scope_free(&s);
}

static void op_search_commits(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *query = gl_opt(args, "query"), *since = gl_opt(args, "since"), *until = gl_opt(args, "until"), *ref_name = gl_opt(args, "ref");
    char *err = NULL;
    scope_t s = {0};
    json_t *items = NULL;
    int64_t limit = gh_search_limit(args, &err);
    if (limit < 0) {
        gl_fail(out, err);
        goto done;
    }
    if (!resolve_scope(env, args, &s, &err)) {
        gl_fail(out, err);
        goto done;
    }
    if (query && (since || until)) {
        gl_fail(out, xstrdup("search_commits with query uses GitLab's search API, which does not support since/until date filters; "
                             "omit query to filter repository commits by date."));
        goto done;
    }
    json_t *q = json_obj();
    char *ep;
    if (query) {
        json_set_str(q, "scope", "commits");
        json_set_str(q, "search", query);
        if (s.kind == SC_PROJECT && ref_name) json_set_str(q, "ref", ref_name);
        json_set_int(q, "per_page", limit);
        ep = scoped_endpoint(&s, "search");
    } else {
        if (s.kind != SC_PROJECT) {
            json_free(q);
            gl_fail(out, xstrdup("search_commits without query requires a project scope (pass repo or run in a GitLab repo)."));
            goto done;
        }
        if (ref_name) json_set_str(q, "ref_name", ref_name);
        bool ok = true;
        if (since) {
            char *b = gl_iso_date_bound(since, false, &err);
            if (b) json_set(q, "since", json_str_own(b));
            else ok = false;
        }
        if (ok && until) {
            char *b = gl_iso_date_bound(until, true, &err);
            if (b) json_set(q, "until", json_str_own(b));
            else ok = false;
        }
        if (!ok) {
            json_free(q);
            gl_fail(out, err);
            goto done;
        }
        json_set_int(q, "per_page", limit);
        char *enc = gl_encode(s.ref.path);
        ep = xasprintf("projects/%s/repository/commits", enc);
        free(enc);
    }
    items = gl_api_json(env->cwd, s.host, ep, NULL, q, NULL, &err);
    free(ep);
    json_free(q);
    if (!items) {
        gl_fail(out, err);
        goto done;
    }
    {
        strvec_t L = {0};
        strvec_push(&L, "# GitLab commits search");
        strvec_push(&L, "");
        char *sl = scope_label(&s);
        gh_push_s(&L, "Scope", sl);
        free(sl);
        gh_push_s(&L, "Query", query);
        gh_push_s(&L, "Ref", ref_name);
        gh_push_i(&L, "Results", (int64_t)json_len(items));
        if (!json_len(items)) {
            strvec_push(&L, "");
            strvec_push(&L, "No commits found.");
        }
        for (size_t i = 0; i < json_len(items); i++) {
            const json_t *it = json_at(items, i);
            const json_t *sid = gh_nn(json_get(it, "short_id"));
            if (!sid) sid = gh_nn(json_get(it, "id"));
            char *sv = sid && gh_truthy(sid) ? gh_jsv(sid) : NULL;
            char *sha = sv ? gh_short_sha(sv) : NULL;
            const json_t *tm = gh_nn(json_get(it, "title"));
            if (!tm) tm = json_get(it, "message");
            strvec_t lines = text_lines(tm);
            const char *subject = lines.n && *lines.v[0] ? lines.v[0] : "(no commit message)";
            strvec_push(&L, "");
            strvec_push_own(&L, xasprintf("- %s %s", sha ? sha : "(unknown sha)", subject));
            strvec_free(&lines);
            free(sha);
            free(sv);
            gh_push(&L, "  Project ID", json_get(it, "project_id"));
            gh_push(&L, "  Author", json_get(it, "author_name"));
            const json_t *date = gh_nn(json_get(it, "committed_date"));
            gh_push(&L, "  Date", date ? date : json_get(it, "authored_date"));
            gh_push(&L, "  URL", json_get(it, "web_url"));
        }
        char *t = gh_join_trim(&L);
        gl_result(out, t, det_repo(s.kind == SC_PROJECT ? s.ref.full : NULL, ref_name), NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(items);
    free(query);
    free(since);
    free(until);
    free(ref_name);
    scope_free(&s);
}

static void op_search_projects(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *query = gl_opt(args, "query"), *err = NULL, *host = NULL, *ep = NULL;
    json_t *items = NULL, *q = NULL;
    if (!query) return gl_fail(out, xstrdup("query must not be empty"));
    int64_t limit = gh_search_limit(args, &err);
    char *group = gl_opt(args, "group");
    if (limit < 0) {
        gl_fail(out, err);
        goto done;
    }
    q = json_obj();
    if (group) {
        char *fallback = gl_has_explicit_host(group, 1) ? xstrdup("gitlab.com") : gl_default_host(env->cwd);
        gl_ref_t g;
        bool ok = gl_parse_group_ref(group, fallback, &g, &err) && gl_host_trusted(g.host, env->cwd, &err);
        free(fallback);
        if (!ok) {
            gl_ref_free(&g);
            gl_fail(out, err);
            goto done;
        }
        host = xstrdup(g.host);
        char *enc = gl_encode(g.path);
        ep = xasprintf("groups/%s/projects", enc);
        free(enc);
        gl_ref_free(&g);
        json_set_bool(q, "include_subgroups", true);
    } else {
        host = gl_default_host(env->cwd);
        if (!gl_host_trusted(host, env->cwd, &err)) {
            gl_fail(out, err);
            goto done;
        }
        ep = xstrdup("projects");
    }
    json_set_str(q, "search", query);
    json_set_bool(q, "simple", true);
    json_set_int(q, "per_page", limit);
    json_set_str(q, "order_by", "last_activity_at");
    json_set_str(q, "sort", "desc");
    items = gl_api_json(env->cwd, host, ep, NULL, q, NULL, &err);
    if (!items) {
        gl_fail(out, err);
        goto done;
    }
    {
        strvec_t L = {0};
        strvec_push(&L, "# GitLab projects search");
        strvec_push(&L, "");
        gh_push_s(&L, "Host", host);
        gh_push_s(&L, "Query", query);
        gh_push_i(&L, "Results", (int64_t)json_len(items));
        if (!json_len(items)) {
            strvec_push(&L, "");
            strvec_push(&L, "No projects found.");
        }
        for (size_t i = 0; i < json_len(items); i++) {
            const json_t *it = json_at(items, i);
            const json_t *nm = gh_nn(json_get(it, "path_with_namespace"));
            if (!nm) nm = gh_nn(json_get(it, "name"));
            char *ns = nm ? gh_jsv(nm) : xstrdup("(unknown project)");
            strvec_push(&L, "");
            strvec_push_own(&L, xasprintf("- %s", ns));
            free(ns);
            strvec_t lines = text_lines(json_get(it, "description"));
            if (lines.n && *lines.v[0]) gh_push_s(&L, "  Description", lines.v[0]);
            strvec_free(&lines);
            gh_push(&L, "  Visibility", json_get(it, "visibility"));
            gh_push(&L, "  Default branch", gh_nn(json_get(it, "default_branch")));
            gh_push(&L, "  Stars", json_get(it, "star_count"));
            gh_push(&L, "  Forks", json_get(it, "forks_count"));
            gh_push(&L, "  Last activity", json_get(it, "last_activity_at"));
            gh_push(&L, "  URL", json_get(it, "web_url"));
        }
        char *t = gh_join_trim(&L);
        gl_result(out, t, NULL, NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(items);
    json_free(q);
    free(ep);
    free(host);
    free(group);
    free(query);
}

/* ---------- mr_checkout / mr_push (gl-mr-checkout.ts) ---------- */

/* URL.hostname of the authority [s, e): userinfo and port dropped, lowercased (owned) */
static char *authority_hostname(const char *s, const char *e) {
    const char *at = NULL;
    for (const char *p = s; p < e; p++)
        if (*p == '@') at = p;
    if (at) s = at + 1;
    const char *colon = NULL;
    for (const char *p = s; p < e; p++)
        if (*p == ':') colon = p;
    char *h = xstrndup(s, (size_t)((colon ? colon : e) - s));
    for (char *c = h; *c; c++) *c = (char)tolower((unsigned char)*c);
    return h;
}

/* `path` without a trailing `.git` (owned) */
static char *strip_git(const char *p) {
    size_t n = strlen(p);
    char *r = xstrndup(p, n);
    if (n >= 4 && !strcmp(r + n - 4, ".git")) r[n - 4] = 0;
    return r;
}

/* parseGitUrl(url) as `<host>/<path>` (the parts the MR checkout compares), or NULL when it does not parse */
static char *git_url_host_path(const char *raw) {
    char *t = gh_js_trim(raw);
    const char *u = t;
    if (!strncasecmp(u, "git+", 4)) u += 4;
    bool git_prefix = !strncasecmp(u, "git:", 4) && strncmp(u + 4, "//", 2);
    char *url = git_prefix ? gh_js_trim(u + 4) : xstrdup(u);
    free(t);
    bool proto = false;
    static const char *const P[] = {"http://", "https://", "ssh://", "git://"};
    for (size_t i = 0; i < ARRAY_LEN(P); i++) proto |= !strncasecmp(url, P[i], strlen(P[i]));
    bool scp = !strncmp(url, "git@", 4) && strchr(url + 4, ':') && strchr(strchr(url + 4, ':'), '/');
    if (!git_prefix && !proto && !scp) {
        free(url);
        return NULL;
    }
    char *host = NULL, *path = NULL;
    url[strcspn(url, "#")] = 0;
    if (!strncmp(url, "git@", 4) && strchr(url + 4, ':')) {
        const char *c = strchr(url + 4, ':');
        host = authority_hostname(url + 4, c);
        path = xstrdup(c + 1);
    } else if (strstr(url, "://")) {
        const char *a = strstr(url, "://") + 3;
        const char *e = a + strcspn(a, "/?");
        host = authority_hostname(a, e);
        const char *p = e;
        while (*p == '/') p++;
        path = xstrndup(p, strcspn(p, "?"));
    } else {
        const char *sl = strchr(url, '/');
        if (sl) {
            host = authority_hostname(url, sl);
            path = xstrdup(sl + 1);
            if (!strchr(host, '.') && strcmp(host, "localhost")) {
                free(host);
                host = NULL;
            }
        }
    }
    free(url);
    if (!host || !*host || !path) {
        free(host);
        free(path);
        return NULL;
    }
    path[strcspn(path, "@")] = 0; /* splitRef: `@ref` */
    char *r = NULL;
    const char *hn = str_starts(host, "www.") ? host + 4 : host;
    strvec_t segs = str_split(path, "/");
    if (!strcmp(hn, "gitlab.com")) { /* extractGitLab */
        if (!strstr(path, "/-/") && !strstr(path, "/archive.tar.gz") && segs.n >= 2 && *segs.v[segs.n - 1]) {
            char *proj = strip_git(segs.v[segs.n - 1]);
            sb_t b = SB_INIT;
            for (size_t i = 0; i + 1 < segs.n; i++) sb_appendf(&b, "%s%s", i ? "/" : "", segs.v[i]);
            if (b.len && *proj) r = xasprintf("%s/%s/%s", hn, sb_cstr(&b), proj);
            sb_free(&b);
            free(proj);
        }
    } else if (!strcmp(hn, "github.com") || !strcmp(hn, "bitbucket.org") || !strcmp(hn, "git.sr.ht") || !strcmp(hn, "codeberg.org")) {
        if (segs.n >= 2 && *segs.v[0] && *segs.v[1]) {
            char *proj = strip_git(segs.v[1]);
            r = xasprintf("%s/%s/%s", hn, segs.v[0], proj);
            free(proj);
        }
    } else {
        char *norm = strip_git(path);
        size_t lead = strspn(norm, "/");
        if (*(norm + lead) && strchr(norm + lead, '/')) r = xasprintf("%s/%s", host, norm + lead);
        free(norm);
    }
    strvec_free(&segs);
    free(host);
    free(path);
    return r;
}

/* redactUrlForLog */
static char *redact_url(const char *url) {
    const char *c = strstr(url, "://");
    bool scheme_ok = c && c > url && isalpha((unsigned char)url[0]);
    for (const char *p = url; scheme_ok && p < c; p++)
        if (!isalnum((unsigned char)*p) && !strchr("+-.", *p)) scheme_ok = false;
    if (!scheme_ok) {
        /* not a URL: cut at ?/# and drop a `scheme://userinfo@` */
        size_t n = strcspn(url, "?#");
        return xstrndup(url, n);
    }
    const char *a = c + 3, *e = a + strcspn(a, "/?#");
    const char *at = NULL;
    for (const char *p = a; p < e; p++)
        if (*p == '@') at = p;
    const char *h = at ? at + 1 : a;
    sb_t b = SB_INIT;
    for (const char *p = url; p < c; p++) sb_putc(&b, (char)tolower((unsigned char)*p));
    sb_append(&b, "://");
    for (const char *p = h; p < e; p++) sb_putc(&b, (char)tolower((unsigned char)*p));
    const char *rest = e;
    size_t pl = strcspn(rest, "?#");
    if (!pl) sb_putc(&b, '/');
    else sb_appendn(&b, rest, pl);
    if (rest[pl] == '?') {
        const char *q = rest + pl + 1;
        size_t ql = strcspn(q, "#");
        char *qs = xstrndup(q, ql);
        strvec_t parts = str_split(qs, "&");
        sb_putc(&b, '?');
        for (size_t i = 0; i < parts.n; i++) {
            char *eq = strchr(parts.v[i], '=');
            char *k = eq ? xstrndup(parts.v[i], (size_t)(eq - parts.v[i])) : xstrdup(parts.v[i]);
            bool sens = str_istr(k, "key") || str_istr(k, "token") || str_istr(k, "secret") || str_istr(k, "auth");
            if (i) sb_putc(&b, '&');
            if (sens) sb_appendf(&b, "%s=%%5Bredacted%%5D", k);
            else sb_append(&b, parts.v[i]);
            free(k);
        }
        strvec_free(&parts);
        free(qs);
    }
    return sb_detach(&b);
}

/* mrLocalBranchName: `mr-<hashPath(project)>-<iid>` (hashPath resolves the project ref against the process cwd) */
static char *mr_local_branch(const char *project_full, int64_t iid) {
    char *low = str_lower(project_full);
    char cwd[4096];
    char *abs = getcwd(cwd, sizeof cwd) ? path_join(cwd, low) : xstrdup(low);
    char *h = wt_hash_path(abs);
    char *r = xasprintf("mr-%.8s-%lld", h, (long long)iid);
    free(h);
    free(abs);
    free(low);
    return r;
}

typedef struct {
    char *name, *url;
} remote_t;
typedef VEC(remote_t) remotes_t;

static void remotes_free(remotes_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].name), free(r->v[i].url);
    vec_free(r);
}

static void list_remotes(const char *root, remotes_t *out) {
    memset(out, 0, sizeof *out);
    char *names = gh_git_out(root, NULL, "remote", NULL);
    strvec_t rl = names ? str_split(names, "\n") : (strvec_t){0};
    free(names);
    for (size_t i = 0; i < rl.n; i++) {
        if (!*rl.v[i]) continue;
        char *u = gh_git_out(root, NULL, "remote", "get-url", rl.v[i], NULL);
        if (u && *u) vec_push(out, ((remote_t){xstrdup(rl.v[i]), u}));
        else free(u);
    }
    strvec_free(&rl);
}

static const char *remote_url(const remotes_t *r, const char *name) {
    for (size_t i = 0; i < r->n; i++)
        if (!strcmp(r->v[i].name, name)) return r->v[i].url;
    return NULL;
}

static bool remote_matches(const char *url, const char *expected, const json_t *src_project) {
    if (src_project) {
        const char *h = json_get_str(src_project, "http_url_to_repo"), *s = json_get_str(src_project, "ssh_url_to_repo");
        if ((h && *h && !strcmp(url, h)) || (s && *s && !strcmp(url, s))) return true;
    }
    if (!expected) return false;
    char *hp = git_url_host_path(url);
    bool ok = hp && !strcasecmp(hp, expected);
    free(hp);
    return ok;
}

static const remote_t *find_remote(const remotes_t *r, const char *expected, const json_t *src_project) {
    for (size_t i = 0; i < r->n; i++)
        if (!strcmp(r->v[i].name, "origin") && remote_matches(r->v[i].url, expected, src_project)) return &r->v[i];
    for (size_t i = 0; i < r->n; i++)
        if (remote_matches(r->v[i].url, expected, src_project)) return &r->v[i];
    return NULL;
}

static bool local_only_url(const char *url) {
    char *hp = url ? git_url_host_path(url) : NULL;
    bool r = url && !hp;
    free(hp);
    return r;
}

/* ensureMrRemoteWithRepo */
static bool ensure_mr_remote(const char *root, bool cross, const char *expected, const json_t *src_project, char **name, char **url,
                             char **err) {
    remotes_t rs;
    list_remotes(root, &rs);
    bool ok = false;
    const remote_t *m = find_remote(&rs, expected, src_project);
    const char *origin = remote_url(&rs, "origin");
    if (m) {
        *name = xstrdup(m->name), *url = xstrdup(m->url), ok = true;
    } else if (!cross && !src_project && origin && local_only_url(origin)) {
        *name = xstrdup("origin"), *url = xstrdup(origin), ok = true;
    } else if (!src_project) {
        *err = xasprintf("No local git remote matches %s and source project clone metadata is unavailable.",
                         expected ? expected : "the MR source project");
    } else {
        char *hu = gh_norm_opt(json_get_str(src_project, "http_url_to_repo")), *su = gh_norm_opt(json_get_str(src_project, "ssh_url_to_repo"));
        char *ru;
        if (origin && (str_starts(origin, "http://") || str_starts(origin, "https://"))) ru = hu ? xstrdup(hu) : su ? xstrdup(su) : xstrdup("");
        else ru = su ? xstrdup(su) : hu ? xstrdup(hu) : xstrdup("");
        free(hu);
        free(su);
        const json_t *pwn = gh_nn(json_get(src_project, "path_with_namespace"));
        if (!*ru) {
            char *p = pwn ? gh_jsv(pwn) : xstrdup("MR source");
            *err = xasprintf("Could not determine a clone URL for %s.", p);
            free(p);
            free(ru);
        } else {
            for (size_t i = 0; i < rs.n && !ok; i++)
                if (!strcmp(rs.v[i].url, ru)) *name = xstrdup(rs.v[i].name), *url = xstrdup(ru), ok = true;
            if (!ok) { /* addForkRemote */
                char *owner = pwn ? gh_jsv(pwn) : xstrdup("fork");
                owner[strcspn(owner, "/")] = 0;
                char *sl = gh_slugify(owner);
                char *pref = *sl ? xasprintf("fork-%s", sl) : xstrdup("fork");
                char *rn = xstrdup(pref);
                for (int suffix = 2; remote_url(&rs, rn); suffix++) {
                    free(rn);
                    rn = xasprintf("%s-%d", pref, suffix);
                }
                char *r = gh_git_out(root, err, "remote", "add", rn, ru, NULL);
                if (r) *name = rn, *url = xstrdup(ru), ok = true;
                else free(rn);
                free(r);
                free(pref);
                free(sl);
                free(owner);
            }
            free(ru);
        }
    }
    remotes_free(&rs);
    return ok;
}

typedef struct {
    json_t *mr;
    char *project, *local_branch, *worktree, *remote, *remote_url, *source_branch;
    bool cross, reused;
} mr_checkout_t;

static void mr_checkout_free(mr_checkout_t *c) {
    json_free(c->mr);
    free(c->project);
    free(c->local_branch);
    free(c->worktree);
    free(c->remote);
    free(c->remote_url);
    free(c->source_branch);
}

static bool git_cfg_set(const char *root, const char *pfx, const char *k, const char *v, char **err) {
    char *key = xasprintf("%s%s", pfx, k);
    char *r = gh_git_out(root, err, "config", key, v, NULL);
    free(key);
    bool ok = r != NULL;
    free(r);
    return ok;
}

static bool checkout_mr(tool_env_t *env, const char *mr_ref, const char *repo, bool force, mr_checkout_t *c, char **err) {
    memset(c, 0, sizeof *c);
    if (mr_ref && mr_ref[0] == '-') {
        *err = xasprintf("Invalid MR identifier '%s'. Pass an MR IID, URL, or branch name.", mr_ref);
        return false;
    }
    char *url_project = NULL;
    gl_parse_resource_url(mr_ref, "merge_requests", &url_project);
    gl_ref_t ref;
    bool okp = gl_resolve_project(env->cwd, repo, url_project, &ref, err);
    free(url_project);
    if (!okp) return false;
    bool ok = false;
    char *root = NULL, *primary = NULL, *head_sha = NULL, *expected = NULL, *mr_web = NULL, *wt_base = NULL, *lref = NULL,
         *rtrack = NULL, *fetched = NULL, *pfx = NULL;
    json_t *src_project = NULL;
    gh_wt_list_t wts = {0};
    int64_t iid = gl_resolve_mr_iid(env->cwd, &ref, mr_ref, err);
    if (iid < 0) goto out;
    {
        char *base = mr_base(&ref, iid);
        c->mr = gl_api_json(env->cwd, ref.host, base, NULL, NULL, NULL, err);
        free(base);
    }
    if (!c->mr) goto out;
    const json_t *iidv = gh_nn(json_get(c->mr, "iid"));
    int64_t mr_iid = iidv ? json_get_int(c->mr, "iid", iid) : iid;
    c->source_branch = gh_norm_opt(json_get_str(c->mr, "source_branch"));
    if (!c->source_branch) {
        *err = xstrdup("source branch must not be empty");
        goto out;
    }
    {
        const json_t *sha = gh_nn(json_get(c->mr, "sha"));
        if (!sha) sha = gh_nn(gh_oc(gh_nn(json_get(c->mr, "diff_refs")), "head_sha"));
        head_sha = sha ? gh_jsv(sha) : NULL;
        const json_t *sp = gh_nn(json_get(c->mr, "source_project_id")), *tp = gh_nn(json_get(c->mr, "target_project_id"));
        c->cross = sp && tp && !json_equal(sp, tp);
    }
    root = gh_git_repo_root(env->cwd);
    primary = root ? gh_git_primary_root(root) : NULL;
    if (!root || !primary) {
        *err = xstrdup("Current git repository is unavailable.");
        goto out;
    }
    if (c->cross) {
        char *ids = gh_jsv(json_get(c->mr, "source_project_id"));
        char *ep = xasprintf("projects/%s", ids);
        free(ids);
        src_project = gl_api_json(env->cwd, ref.host, ep, NULL, NULL, NULL, err);
        free(ep);
        if (!src_project) goto out;
        const json_t *pwn = json_get(src_project, "path_with_namespace");
        if (gh_truthy(pwn)) {
            char *p = gh_jsv(pwn);
            expected = xasprintf("%s/%s", ref.host, p);
            free(p);
        }
    } else {
        expected = xstrdup(ref.full);
        remotes_t rs;
        list_remotes(root, &rs);
        const remote_t *m = find_remote(&rs, expected, NULL);
        bool local_origin = local_only_url(remote_url(&rs, "origin"));
        if (!m && !local_origin) {
            char *enc = gl_encode(ref.path);
            char *ep = xasprintf("projects/%s", enc);
            free(enc);
            src_project = gl_api_json(env->cwd, ref.host, ep, NULL, NULL, NULL, err);
            free(ep);
        }
        remotes_free(&rs);
        if (!m && !local_origin && !src_project) goto out;
    }
    char *project_key = str_lower(ref.full);
    c->project = xstrdup(ref.full);
    c->local_branch = mr_local_branch(project_key, mr_iid);
    {
        char *dir = wt_base_dir(), *h = wt_hash_path(primary);
        char *seg = xasprintf("%s-%s", c->local_branch, h);
        wt_base = path_join(dir, seg);
        free(seg);
        free(h);
        free(dir);
    }
    {
        const json_t *wu = gh_nn(json_get(c->mr, "web_url"));
        mr_web = wu ? gh_jsv(wu) : xasprintf("https://%s/%s/-/merge_requests/%lld", ref.host, ref.path, (long long)mr_iid);
    }
    gh_git_worktrees(root, &wts);
    lref = xasprintf("refs/heads/%s", c->local_branch);
    const gh_wt_entry_t *existing = NULL;
    for (size_t i = 0; i < wts.n; i++)
        if (str_eq(wts.v[i].branch, lref)) existing = &wts.v[i];
    pfx = xasprintf("branch.%s.", c->local_branch);
    {
        char *k = xasprintf("%sompMrProject", pfx);
        char *rec = gh_git_config_get(root, k);
        free(k);
        char *rl = rec ? str_lower(rec) : NULL;
        free(rec);
        if (rl && *rl && strcmp(rl, project_key)) {
            *err = xasprintf("Local branch %s belongs to %s, not %s; refusing to overwrite its MR metadata.", c->local_branch, rl,
                             project_key);
            free(rl);
            free(project_key);
            goto out;
        }
        free(rl);
    }
    if (!ensure_mr_remote(root, c->cross, expected, src_project, &c->remote, &c->remote_url, err)) {
        free(project_key);
        goto out;
    }
    rtrack = xasprintf("refs/remotes/%s/%s", c->remote, c->source_branch);
    {
        char *spec = xasprintf("+refs/heads/%s:%s", c->source_branch, rtrack);
        char *r = gh_git_out(root, err, "fetch", "--quiet", "--no-tags", c->remote, spec, NULL);
        free(spec);
        if (!r) {
            free(project_key);
            goto out;
        }
        free(r);
    }
    fetched = gh_git_out(root, NULL, "rev-parse", "--verify", "--quiet", rtrack, NULL);
    if (head_sha && fetched && strcmp(head_sha, fetched)) {
        char *a = gh_short_sha(fetched), *b = gh_short_sha(head_sha);
        *err = xasprintf("Fetched %s/%s (%s) does not match MR !%lld head commit (%s).", c->remote, c->source_branch, a,
                         (long long)mr_iid, b);
        free(a);
        free(b);
        free(project_key);
        goto out;
    }
    if (existing) {
        char *cur = gh_git_out(root, NULL, "rev-parse", "--verify", "--quiet", lref, NULL);
        if (force && fetched && !str_eq(cur, fetched)) {
            char *dirty = gh_git_out(existing->path, NULL, "status", "--porcelain", NULL);
            if (dirty && *dirty) {
                *err = xasprintf("Existing MR worktree at %s has uncommitted changes; commit or discard them before passing force=true.",
                                 existing->path);
                free(dirty);
                free(cur);
                free(project_key);
                goto out;
            }
            free(dirty);
            char *r = gh_git_out(existing->path, err, "reset", "--hard", rtrack, NULL);
            free(cur);
            if (!r) {
                free(project_key);
                goto out;
            }
            free(r);
        } else {
            free(cur);
        }
    } else {
        const char *want = head_sha ? head_sha : fetched;
        char *r = NULL;
        if (!gh_git_ref_exists(root, lref)) {
            r = gh_git_out(root, err, "branch", "--no-track", c->local_branch, rtrack, NULL);
        } else {
            char *cur = gh_git_out(root, NULL, "rev-parse", "--verify", "--quiet", lref, NULL);
            if (str_eq(cur, want)) r = xstrdup("");
            else if (!force) {
                char *s = gh_short_sha(cur);
                *err = xasprintf("local branch %s already exists at %s; pass force=true to reset it", c->local_branch,
                                 s ? s : cur ? cur : "unknown commit");
                free(s);
            } else {
                r = gh_git_out(root, err, "branch", "--no-track", "-f", c->local_branch, rtrack, NULL);
            }
            free(cur);
        }
        if (!r) {
            free(project_key);
            goto out;
        }
        free(r);
    }
    {
        char *merge = xasprintf("refs/heads/%s", c->source_branch);
        char *exp_low = expected ? str_lower(expected) : NULL;
        bool okc = git_cfg_set(root, pfx, "remote", c->remote, err) && git_cfg_set(root, pfx, "merge", merge, err) &&
                   git_cfg_set(root, pfx, "pushRemote", c->remote, err) && git_cfg_set(root, pfx, "ompMrProject", project_key, err) &&
                   (!exp_low || git_cfg_set(root, pfx, "ompMrSourceProject", exp_low, err)) &&
                   git_cfg_set(root, pfx, "ompMrHeadRef", c->source_branch, err) && git_cfg_set(root, pfx, "ompMrUrl", mr_web, err) &&
                   git_cfg_set(root, pfx, "ompMrIsCrossRepository", c->cross ? "true" : "false", err) &&
                   git_cfg_set(root, pfx, "ompMrAllowCollaboration", gh_truthy(json_get(c->mr, "allow_collaboration")) ? "true" : "false",
                               err);
        free(exp_low);
        free(merge);
        free(project_key);
        if (!okc) goto out;
    }
    {
        char *final = existing ? xstrdup(existing->path) : gh_worktree_add(root, c->local_branch, wt_base, &wts, err);
        if (!final) goto out;
        char *real = path_real(final);
        c->worktree = real ? real : xstrdup(final);
        free(final);
    }
    c->reused = existing != NULL;
    /* the outcome's MR carries the resolved iid and URL */
    json_set_int(c->mr, "iid", mr_iid);
    json_set_str(c->mr, "web_url", mr_web);
    ok = true;
out:
    gh_wt_list_free(&wts);
    json_free(src_project);
    free(pfx);
    free(fetched);
    free(rtrack);
    free(lref);
    free(wt_base);
    free(mr_web);
    free(expected);
    free(head_sha);
    free(primary);
    free(root);
    gl_ref_free(&ref);
    return ok;
}

static char *format_mr_checkout(const mr_checkout_t *c) {
    strvec_t L = {0};
    const json_t *iid = gh_nn(json_get(c->mr, "iid"));
    char *is = iid ? gh_jsv(iid) : xstrdup("?");
    strvec_push_own(&L, c->reused ? xasprintf("# Merge Request !%s Worktree", is) : xasprintf("# Checked Out Merge Request !%s", is));
    free(is);
    strvec_push(&L, "");
    gh_push(&L, "Title", gh_nn(json_get(c->mr, "title")));
    gh_push(&L, "URL", json_get(c->mr, "web_url"));
    gh_push(&L, "Target branch", json_get(c->mr, "target_branch"));
    gh_push_s(&L, "Source branch", c->source_branch);
    gh_push_s(&L, "Local branch", c->local_branch);
    gh_push_s(&L, "Worktree", c->worktree);
    gh_push_s(&L, "Remote", c->remote);
    char *ru = redact_url(c->remote_url);
    gh_push_s(&L, "Remote URL", ru);
    free(ru);
    gh_push_b(&L, "Cross repository", c->cross);
    if (json_get(c->mr, "allow_collaboration")) gh_push(&L, "Allow collaboration", json_get(c->mr, "allow_collaboration"));
    strvec_push(&L, "");
    strvec_push(&L, c->reused ? "Reused the existing MR worktree."
                              : "Created a dedicated worktree for this MR and configured the local branch to push back to the MR source branch.");
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

static json_t *mr_checkout_summary(const mr_checkout_t *c) {
    json_t *o = json_obj();
    gl_det_json(o, "mrIid", gh_nn(json_get(c->mr, "iid")));
    gl_det_json(o, "url", gh_nn(json_get(c->mr, "web_url")));
    gl_det_str(o, "branch", c->local_branch);
    gl_det_str(o, "worktreePath", c->worktree);
    gl_det_str(o, "remote", c->remote);
    gl_det_str(o, "remoteBranch", c->source_branch);
    json_set_bool(o, "reused", c->reused);
    return o;
}

/* normalizePrIdentifierList */
static strvec_t mr_ref_list(const json_t *mr) {
    strvec_t r = {0};
    if (json_is_str(mr)) {
        char *t = gh_norm_opt(json_sv(mr));
        if (t) strvec_push_own(&r, t);
    } else if (json_is_arr(mr)) {
        for (size_t i = 0; i < json_len(mr); i++) {
            char *t = gh_norm_opt(json_sv(json_at(mr, i)));
            if (t) strvec_push_own(&r, t);
        }
    }
    return r;
}

static void op_mr_checkout(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *repo = gl_opt(args, "repo");
    const json_t *fv = json_get(args, "force");
    bool force = json_is_bool(fv) && fv->u.b;
    strvec_t refs = mr_ref_list(json_get(args, "mr"));
    size_t n = refs.n ? refs.n : 1;
    mr_checkout_t *cs = xcalloc(n, sizeof *cs);
    char **errs = xcalloc(n, sizeof(char *));
    size_t okn = 0, failn = 0;
    for (size_t i = 0; i < n; i++) {
        if (checkout_mr(env, refs.n ? refs.v[i] : NULL, repo, force, &cs[i], &errs[i])) okn++;
        else {
            failn++;
            if (!errs[i]) errs[i] = xstrdup("checkout failed");
        }
    }
    if (failn && !okn) {
        if (failn == 1) tool_result_error(out, "%s", errs[0]);
        else {
            sb_t b = SB_INIT;
            sb_appendf(&b, "all %zu MR checkouts failed:", failn);
            for (size_t i = 0; i < n; i++) sb_appendf(&b, "\n- %s: %s", refs.n ? refs.v[i] : "(current branch)", errs[i]);
            tool_result_error(out, "%s", sb_cstr(&b));
            sb_free(&b);
        }
    } else if (failn || n > 1) {
        strvec_t L = {0};
        char **secs = xcalloc(okn, sizeof(char *));
        json_t *sums = json_arr();
        size_t k = 0, reused = 0;
        for (size_t i = 0; i < n; i++)
            if (!errs[i]) {
                secs[k++] = format_mr_checkout(&cs[i]);
                json_push(sums, mr_checkout_summary(&cs[i]));
                reused += cs[i].reused;
            }
        if (failn) strvec_push_own(&L, xasprintf("# %zu/%zu Merge Request Worktrees checked out (%zu failed)", okn, n, failn));
        else {
            strvec_t parts = {0};
            if (okn - reused) strvec_push_own(&parts, xasprintf("%zu checked out", okn - reused));
            if (reused) strvec_push_own(&parts, xasprintf("%zu reused", reused));
            char *pj = strvec_join(&parts, ", ");
            strvec_push_own(&L, xasprintf("# %zu Merge Request Worktrees (%s)", okn, pj));
            free(pj);
            strvec_free(&parts);
        }
        strvec_push(&L, "");
        gh_sections_join(&L, secs, okn);
        if (failn) {
            strvec_push(&L, "");
            strvec_push(&L, "## Failed");
            for (size_t i = 0; i < n; i++)
                if (errs[i]) strvec_push_own(&L, xasprintf("- %s: %s", refs.n ? refs.v[i] : "(current branch)", errs[i]));
        }
        char *t = gh_join_trim(&L);
        json_t *d = json_obj();
        const char *r = repo;
        if (!failn && !r) r = cs[0].project; /* repo ?? outcomes[0]?.project */
        gl_det_str(d, "repo", r);
        json_set(d, "checkouts", sums);
        gl_result(out, t, d, NULL, NULL, false);
        free(t);
        for (size_t i = 0; i < okn; i++) free(secs[i]);
        free(secs);
        strvec_free(&L);
    } else {
        char *t = format_mr_checkout(&cs[0]);
        json_t *d = json_obj();
        gl_det_str(d, "repo", cs[0].project);
        gl_det_str(d, "branch", cs[0].local_branch);
        gl_det_str(d, "worktreePath", cs[0].worktree);
        gl_det_str(d, "remote", cs[0].remote);
        gl_det_str(d, "remoteBranch", cs[0].source_branch);
        json_t *sums = json_arr();
        json_push(sums, mr_checkout_summary(&cs[0]));
        json_set(d, "checkouts", sums);
        gl_result(out, t, d, NULL, NULL, false);
        free(t);
    }
    for (size_t i = 0; i < n; i++) {
        mr_checkout_free(&cs[i]);
        free(errs[i]);
    }
    free(cs);
    free(errs);
    strvec_free(&refs);
    free(repo);
}

static void op_mr_push(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *root = gh_git_repo_root(env->cwd);
    if (!root) return gl_fail(out, xstrdup("Current git repository is unavailable."));
    char *explicit_ref = gl_opt(args, "ref"), *explicit_repo = gl_opt(args, "repo"), *err = NULL, *local = NULL, *expected = NULL;
    char *head = NULL, *push_remote = NULL, *remote = NULL, *mr_url = NULL, *recorded = NULL, *recorded_src = NULL, *branch_key = NULL,
         *push_url = NULL, *lref = NULL, *cur = NULL, *pushed_project = NULL;
    strvec_t list = mr_ref_list(json_get(args, "mr"));
    if (list.n > 1) {
        gl_fail(out, xstrdup("mr_push accepts a single MR identifier."));
        goto done;
    }
    if (explicit_ref || !list.n) {
        if (explicit_ref) local = xstrdup(explicit_ref);
        else if (!(local = gl_current_branch(root, &err))) {
            gl_fail(out, err);
            goto done;
        }
        if (explicit_repo) {
            gl_ref_t r;
            if (!gl_resolve_project(env->cwd, explicit_repo, NULL, &r, &err)) {
                gl_fail(out, err);
                goto done;
            }
            expected = str_lower(r.full);
            gl_ref_free(&r);
        }
    } else {
        const char *mr_ref = list.v[0];
        char *url_project = NULL;
        int64_t iid = gl_parse_resource_url(mr_ref, "merge_requests", &url_project);
        gl_ref_t r;
        bool ok = gl_resolve_project(env->cwd, explicit_repo, url_project, &r, &err);
        free(url_project);
        if (!ok) {
            gl_fail(out, err);
            goto done;
        }
        if (iid < 0) {
            const char *d = mr_ref[0] == '!' ? mr_ref + 1 : mr_ref;
            if (*d && strspn(d, "0123456789") == strlen(d)) iid = gh_parse_pos_int(d);
        }
        if (iid < 0) iid = gl_resolve_mr_iid(env->cwd, &r, mr_ref, &err);
        if (iid < 0) {
            gl_ref_free(&r);
            gl_fail(out, err);
            goto done;
        }
        expected = str_lower(r.full);
        local = mr_local_branch(expected, iid);
        gl_ref_free(&r);
    }
    lref = xasprintf("refs/heads/%s", local);
    if (!gh_git_ref_exists(root, lref)) {
        gl_fail(out, xasprintf("local branch %s does not exist", local));
        goto done;
    }
#define CFG(var, key)                                                                                                          \
    do {                                                                                                                       \
        char *k_ = xasprintf("branch.%s.%s", local, key);                                                                      \
        var = gh_git_config_get(root, k_);                                                                                     \
        free(k_);                                                                                                              \
    } while (0)
    CFG(head, "ompMrHeadRef");
    CFG(push_remote, "pushRemote");
    CFG(remote, "remote");
    CFG(mr_url, "ompMrUrl");
    CFG(recorded, "ompMrProject");
    CFG(recorded_src, "ompMrSourceProject");
#undef CFG
    if (!head) {
        gl_fail(out, xasprintf("branch %s has no MR push metadata; check it out via op: mr_checkout first", local));
        goto done;
    }
    if (recorded) branch_key = str_lower(recorded);
    else {
        char *p = NULL;
        gl_parse_resource_url(mr_url, "merge_requests", &p);
        if (p) branch_key = str_lower(p);
        free(p);
    }
    if (expected && branch_key && strcmp(expected, branch_key)) {
        gl_fail(out, xasprintf("Branch %s is linked to %s, not %s; refusing to push.", local, branch_key, expected));
        goto done;
    }
    const char *rn = push_remote ? push_remote : remote;
    if (!rn) {
        gl_fail(out, xasprintf("branch %s has no configured push remote", local));
        goto done;
    }
    {
        char *k = xasprintf("remote.%s.pushurl", rn);
        push_url = gh_git_config_get(root, k);
        free(k);
        if (!push_url) push_url = gh_git_out(root, NULL, "remote", "get-url", rn, NULL);
    }
    if (!push_url) {
        gl_fail(out, xasprintf("Remote '%s' has no configured push URL; refusing to push.", rn));
        goto done;
    }
    {
        char *exp_push = recorded_src ? str_lower(recorded_src) : branch_key ? xstrdup(branch_key) : NULL;
        if (exp_push) {
            char *hp = git_url_host_path(push_url);
            bool local_path = path_is_absolute(push_url) || str_starts(push_url, "./") || str_starts(push_url, "../");
            char *msg = NULL;
            if (!hp) {
                if (!local_path) {
                    char *ru = redact_url(push_url);
                    msg = xasprintf("Cannot verify push destination for remote '%s' (%s) against MR source project '%s'; refusing to push.", rn,
                                    ru, exp_push);
                    free(ru);
                }
            } else if (strcasecmp(hp, exp_push)) {
                msg = xasprintf("Push destination for remote '%s' (%s) does not match MR source project '%s'; refusing to push.", rn, hp,
                                exp_push);
            }
            free(hp);
            free(exp_push);
            if (msg) {
                gl_fail(out, msg);
                goto done;
            }
        }
    }
    cur = gh_git_current_branch(root);
    {
        char *spec = xasprintf("%s:refs/heads/%s", str_eq(cur, local) ? "HEAD" : lref, head);
        const json_t *lv = json_get(args, "forceWithLease");
        bool lease = json_is_bool(lv) && lv->u.b;
        char *r = lease ? gh_git_out(root, &err, "push", "--quiet", "--force-with-lease", rn, spec, NULL)
                        : gh_git_out(root, &err, "push", "--quiet", rn, spec, NULL);
        free(spec);
        if (!r) {
            gl_fail(out, err);
            goto done;
        }
        free(r);
        gl_parse_resource_url(mr_url, "merge_requests", &pushed_project);
        strvec_t L = {0};
        strvec_push(&L, "# Pushed Merge Request Branch");
        strvec_push(&L, "");
        gh_push_s(&L, "Local branch", local);
        gh_push_s(&L, "Remote", rn);
        gh_push_s(&L, "Remote branch", head);
        char *ru = redact_url(push_url);
        gh_push_s(&L, "Remote URL", ru);
        free(ru);
        gh_push_s(&L, "MR", mr_url);
        gh_push_b(&L, "Force with lease", lease);
        strvec_push_own(&L, xasprintf("Pushed %s to %s:%s.", local, rn, head));
        char *t = gh_join_trim(&L);
        json_t *d = json_obj();
        gl_det_str(d, "repo", pushed_project);
        gl_det_str(d, "branch", local);
        gl_det_str(d, "remote", rn);
        gl_det_str(d, "remoteBranch", head);
        gl_result(out, t, d, NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    strvec_free(&list);
    free(pushed_project);
    free(cur);
    free(lref);
    free(push_url);
    free(branch_key);
    free(recorded_src);
    free(recorded);
    free(mr_url);
    free(remote);
    free(push_remote);
    free(head);
    free(expected);
    free(local);
    free(explicit_repo);
    free(explicit_ref);
    free(root);
}

/* ---------- tool ---------- */

static int gitlab_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    gl_tool_t *g = self->ud;
    tool_env_t *env = g->env;
    const char *op = json_get_str(args, "op");
    if (str_eq(op, "repo_view")) op_repo_view(env, args, out);
    else if (str_eq(op, "file_read")) op_file_read(env, args, out);
    else if (str_eq(op, "issue_view")) op_issue_view(env, args, out);
    else if (str_eq(op, "mr_create")) op_mr_create(env, args, out);
    else if (str_eq(op, "mr_update")) op_mr_update(env, args, out);
    else if (str_eq(op, "mr_checkout")) op_mr_checkout(env, args, out);
    else if (str_eq(op, "mr_push")) op_mr_push(env, args, out);
    else if (str_eq(op, "mr_discussions")) op_mr_discussions(env, args, out);
    else if (str_eq(op, "mr_note")) op_mr_note(env, args, out);
    else if (str_eq(op, "mr_discussion_resolve")) op_mr_discussion_resolve(env, args, out);
    else if (str_eq(op, "search_mrs")) op_search_list(env, args, true, out);
    else if (str_eq(op, "search_issues")) op_search_list(env, args, false, out);
    else if (str_eq(op, "search_code")) op_search_code(env, args, out);
    else if (str_eq(op, "search_commits")) op_search_commits(env, args, out);
    else if (str_eq(op, "search_projects")) op_search_projects(env, args, out);
    else if (str_eq(op, "pipeline_list")) gl_op_pipeline_list(env, args, out);
    else if (str_eq(op, "pipeline_view")) gl_op_pipeline_view(env, args, out);
    else if (str_eq(op, "pipeline_watch")) gl_op_pipeline_watch(env, ctx, args, out);
    else if (str_eq(op, "job_log")) gl_op_job_log(env, args, out);
    else if (str_eq(op, "job_retry")) gl_op_job_retry(env, args, out);
    else if (str_eq(op, "ci_lint")) gl_op_ci_lint(env, args, out);
    else tool_result_error(out, "Unknown gitlab op: %s", op ? op : "(missing)");
    return 0;
}

static void gitlab_destroy(agent_tool_t *t) { free(t->ud); }

agent_tool_t *tool_gitlab_new(tool_env_t *env) {
    if (!gl_available()) return NULL;
    char *desc = tool_prompt("gitlab", NULL);
    json_t *s = schema_lit(
        "{\"type\":\"object\",\"properties\":{"
        "\"op\":{\"type\":\"string\",\"enum\":[\"repo_view\",\"file_read\",\"issue_view\",\"mr_create\",\"mr_update\",\"mr_checkout\","
        "\"mr_push\",\"mr_discussions\",\"mr_note\",\"mr_discussion_resolve\",\"search_mrs\",\"search_issues\",\"search_code\","
        "\"search_commits\",\"search_projects\",\"pipeline_list\",\"pipeline_view\",\"pipeline_watch\",\"job_log\",\"job_retry\","
        "\"ci_lint\"],\"description\":\"gitlab operation\"},"
        "\"repo\":{\"type\":\"string\",\"description\":\"[host/]group/project (nested groups supported)\"},"
        "\"group\":{\"type\":\"string\",\"description\":\"[host/]group path for search scoping\"},"
        "\"ref\":{\"type\":\"string\",\"description\":\"branch, tag, commit sha, or local mr branch\"},"
        "\"path\":{\"type\":\"string\",\"description\":\"repository-relative file or directory path\"},"
        "\"mr\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"array\",\"items\":{\"type\":\"string\"}}],\"description\":\"merge request iid, !iid, url, or branch\"},"
        "\"issue\":{\"type\":\"string\",\"description\":\"issue iid, #iid, or url\"},"
        "\"force\":{\"type\":\"boolean\",\"description\":\"reset existing local branch\"},"
        "\"forceWithLease\":{\"type\":\"boolean\",\"description\":\"force-with-lease push\"},"
        "\"title\":{\"type\":\"string\",\"description\":\"merge request title\"},"
        "\"body\":{\"type\":\"string\",\"description\":\"markdown body or comment text\"},"
        "\"sourceBranch\":{\"type\":\"string\",\"description\":\"mr source branch\"},"
        "\"targetBranch\":{\"type\":\"string\",\"description\":\"mr target branch\"},"
        "\"draft\":{\"type\":\"boolean\",\"description\":\"mark mr as draft/ready or filter draft state\"},"
        "\"fill\":{\"type\":\"boolean\",\"description\":\"auto-fill mr title and description from commits\"},"
        "\"removeSourceBranch\":{\"type\":\"boolean\",\"description\":\"delete source branch when mr is merged\"},"
        "\"squash\":{\"type\":\"boolean\",\"description\":\"squash commits when mr is merged\"},"
        "\"reviewer\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"reviewer usernames\"},"
        "\"assignee\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"assignee usernames\"},"
        "\"label\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"labels\"},"
        "\"discussionId\":{\"type\":\"string\",\"description\":\"discussion id or >=8-char prefix\"},"
        "\"resolved\":{\"type\":\"boolean\",\"description\":\"set discussion resolved state\"},"
        "\"line\":{\"type\":\"number\",\"description\":\"new-side line number for diff comment\"},"
        "\"oldLine\":{\"type\":\"number\",\"description\":\"old-side line number for diff comment\"},"
        "\"resolvable\":{\"type\":\"boolean\",\"description\":\"create general note as resolvable discussion (default true)\"},"
        "\"internal\":{\"type\":\"boolean\",\"description\":\"post internal note (not allowed on diff comments)\"},"
        "\"state\":{\"type\":\"string\",\"description\":\"filter state (opened/closed/merged/all/unresolved/resolved or pipeline status)\"},"
        "\"noteType\":{\"type\":\"string\",\"enum\":[\"diff\",\"general\",\"system\",\"all\"],\"description\":\"discussion note type filter\"},"
        "\"author\":{\"type\":\"string\",\"description\":\"author username filter\"},"
        "\"query\":{\"type\":\"string\",\"description\":\"search query\"},"
        "\"since\":{\"type\":\"string\",\"description\":\"lower-bound date filter\"},"
        "\"until\":{\"type\":\"string\",\"description\":\"upper-bound date filter\"},"
        "\"dateField\":{\"type\":\"string\",\"enum\":[\"created\",\"updated\"],\"description\":\"date field for search filters\"},"
        "\"limit\":{\"type\":\"number\",\"description\":\"max results\"},"
        "\"pipeline\":{\"type\":\"string\",\"description\":\"pipeline id or url\"},"
        "\"job\":{\"type\":\"string\",\"description\":\"job id, url, or job name\"},"
        "\"tail\":{\"type\":\"number\",\"description\":\"log lines to show\"},"
        "\"dryRun\":{\"type\":\"boolean\",\"description\":\"run ci_lint as dry run\"},"
        "\"includeJobs\":{\"type\":\"boolean\",\"description\":\"include expanded jobs in ci_lint output\"}"
        "},\"required\":[\"op\"],\"additionalProperties\":false}");
    agent_tool_t *t = agent_tool_new("gitlab", "GitLab", desc, s, gitlab_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    gl_tool_t *g = xcalloc(1, sizeof *g);
    g->env = env;
    t->ud = g;
    t->destroy = gitlab_destroy;
    return t;
}
