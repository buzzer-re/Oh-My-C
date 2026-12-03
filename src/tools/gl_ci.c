/* gl_ci.c - the `gitlab` tool's CI ops (port of omp's tools/gl-ci.ts): pipeline_list, pipeline_view,
 * pipeline_watch (live snapshots, fast-fail on real job failures, failed-job trace tails saved as an artifact),
 * job_log, job_retry and ci_lint, through `glab api` / `glab ci lint`. */
#include "gl_int.h"

#include "tui/ansi.h"

#include <ctype.h>
#include <math.h>

#define JOB_LOG_TAIL_DEFAULT 200
#define JOB_LOG_TAIL_MAX 2000
#define MAX_FAILED_JOB_TRACES 20
#define WATCH_INTERVAL_DEFAULT 3
#define WATCH_INTERVAL_SLOW 15
#define WATCH_FAST_WINDOW_MS 60000
#define WATCH_NO_RUNS_GIVE_UP_MS 90000
#define WATCH_MAX_POLL_FAILURES 5
#define WATCH_GRACE 5
#define WATCH_TAIL_DEFAULT 15
#define WATCH_TAIL_MAX 200

static const char *const MR_SCOPE = "pipeline/job operations";
static const char *const TRUNC_MARK = "[glab subprocess output truncated after 8 MiB]";

static bool terminal_status(const char *s) {
    static const char *const T[] = {"success", "failed", "canceled", "skipped", "manual", "blocked"};
    for (size_t i = 0; s && i < ARRAY_LEN(T); i++)
        if (!strcmp(s, T[i])) return true;
    return false;
}

/* Math.round */
static int64_t js_round(double v) { return (int64_t)floor(v + 0.5); }

/* parseTimestampMs (seconds; false when missing / unparseable) */
static bool ts_secs(const json_t *v, double *out) {
    const char *s = json_sv(v);
    return s && *s && gh_parse_datetime(s, out);
}

static double now_secs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)(ts.tv_nsec / 1000000) / 1000.0;
}

/* getJobDurationSeconds; -1 when unknown */
static int64_t job_duration(const json_t *job, double observed) {
    const json_t *d = json_get(job, "duration");
    if (json_is_num(d) && isfinite(json_get_num(job, "duration", 0))) {
        int64_t r = js_round(json_get_num(job, "duration", 0));
        return r < 0 ? 0 : r;
    }
    double start, end;
    if (!ts_secs(json_get(job, "started_at"), &start)) return -1;
    if (!ts_secs(json_get(job, "finished_at"), &end)) end = observed;
    int64_t r = js_round(end - start);
    return r < 0 ? 0 : r;
}

static const char *allow_badge(const json_t *job) { return gh_truthy(json_get(job, "allow_failure")) ? " (allowed to fail)" : ""; }

static bool real_failure(const json_t *job) {
    const json_t *af = json_get(job, "allow_failure");
    return str_eq(json_get_str(job, "status"), "failed") && !(json_is_bool(af) && af->u.b);
}

/* `s` or "fallback" for a JSON value read with `??` (owned) */
static char *jv_or(const json_t *v, const char *fallback) {
    v = gh_nn(v);
    return v ? gh_jsv(v) : xstrdup(fallback);
}

static char *downstream_suffix(const json_t *bridge, bool with_url) {
    const json_t *ds = gh_nn(json_get(bridge, "downstream_pipeline"));
    if (!ds) return xstrdup("");
    char *id = gh_jsv(json_get(ds, "id")), *st = jv_or(json_get(ds, "status"), "unknown");
    char *url = with_url ? jv_or(json_get(ds, "web_url"), "") : NULL;
    char *r = xasprintf(" \xe2\x86\x92 #%s [%s]%s%s", id, st, url ? " " : "", url ? url : "");
    free(id);
    free(st);
    free(url);
    return r;
}

/* parseCiId: the URL id, else `#N`/`N`; -1 when neither; false + *err for flag-like input */
static bool parse_ci_id(const char *input, int64_t url_id, const char *kind, const char *hint, int64_t *out, char **err) {
    if (input[0] == '-') {
        *err = xasprintf("Invalid %s identifier '%s'. Pass a %s.", kind, input, hint);
        return false;
    }
    *out = url_id > 0 ? url_id : gh_parse_pos_int(input + (input[0] == '#'));
    return true;
}

typedef struct {
    int64_t pipeline_id;
    char *project_api_id;
} pl_target_t;

static json_t *proj_get(tool_env_t *env, const gl_ref_t *ref, const char *path, json_t *query, char **err) {
    char *enc = gl_encode(ref->path);
    char *ep = xasprintf("projects/%s/%s", enc, path);
    free(enc);
    json_t *r = gl_api_json(env->cwd, ref->host, ep, NULL, query, NULL, err);
    free(ep);
    json_free(query);
    return r;
}

/* toTarget: false when `selected` has no id */
static bool to_target(const gl_ref_t *ref, const json_t *selected, const json_t *project_id, pl_target_t *t) {
    const json_t *id = gh_oc(selected, "id");
    if (!id) return false;
    t->pipeline_id = json_get_int(selected, "id", 0);
    t->project_api_id = project_id ? gh_jsv(project_id) : gl_encode(ref->path);
    return true;
}

static json_t *q_per_page(const char *k, const char *v) {
    json_t *q = json_obj();
    if (k) json_set_str(q, k, v);
    json_set_int(q, "per_page", 1);
    return q;
}

/* fromRef; 1 found, 0 none, -1 error */
static int from_ref(tool_env_t *env, const gl_ref_t *ref, const char *r, pl_target_t *t, char **err) {
    json_t *l = proj_get(env, ref, "pipelines", q_per_page("ref", r), err);
    if (!l) return -1;
    const json_t *sel = json_at(l, 0);
    int rc = to_target(ref, sel, gh_nn(gh_oc(sel, "project_id")), t);
    json_free(l);
    return rc;
}

/* fromMr */
static int from_mr(tool_env_t *env, const gl_ref_t *ref, const json_t *mr, int64_t iid, pl_target_t *t, char **err) {
    const json_t *sel = gh_nn(json_get(mr, "head_pipeline"));
    if (!sel) sel = gh_nn(json_get(mr, "pipeline"));
    json_t *l = NULL;
    if (!gh_oc(sel, "id")) {
        char *p = xasprintf("merge_requests/%lld/pipelines", (long long)iid);
        l = proj_get(env, ref, p, q_per_page(NULL, NULL), err);
        free(p);
        if (!l) return -1;
        sel = json_at(l, 0);
    }
    const json_t *pid = gh_nn(gh_oc(sel, "project_id"));
    if (!pid) pid = gh_nn(json_get(mr, "source_project_id"));
    int rc = to_target(ref, sel, pid, t);
    json_free(l);
    return rc;
}

/* resolvePipelineTarget; 1 found, 0 none, -1 error */
static int resolve_target(tool_env_t *env, const gl_ref_t *ref, const json_t *args, pl_target_t *t, char **err) {
    memset(t, 0, sizeof *t);
    char *pipe = gl_opt(args, "pipeline");
    if (pipe) {
        char *p = NULL;
        int64_t url_id = gl_parse_resource_url(pipe, "pipelines", &p);
        free(p);
        int64_t id = -1;
        int rc = -1;
        if (parse_ci_id(pipe, url_id, "pipeline", "pipeline ID or URL", &id, err)) {
            if (id < 0) *err = xasprintf("Invalid GitLab pipeline identifier '%s'. Pass a numeric ID or URL.", pipe);
            else {
                t->pipeline_id = id;
                t->project_api_id = gl_encode(ref->path);
                rc = 1;
            }
        }
        free(pipe);
        return rc;
    }
    char *mr = NULL;
    if (!gl_single_mr(json_get(args, "mr"), MR_SCOPE, &mr, err)) return -1;
    if (mr) {
        int64_t iid = gl_resolve_mr_iid(env->cwd, ref, mr, err);
        free(mr);
        if (iid < 0) return -1;
        char *p = xasprintf("merge_requests/%lld", (long long)iid);
        json_t *m = proj_get(env, ref, p, NULL, err);
        free(p);
        if (!m) return -1;
        int rc = from_mr(env, ref, m, iid, t, err);
        json_free(m);
        return rc;
    }
    char *r = gl_opt(args, "ref");
    if (r) {
        int rc = from_ref(env, ref, r, t, err);
        free(r);
        return rc;
    }
    char *branch = gl_current_branch(env->cwd, err);
    if (!branch) return -1;
    json_t *q = json_obj();
    json_set_str(q, "source_branch", branch);
    json_set_str(q, "state", "opened");
    json_set_int(q, "per_page", 5);
    json_t *mrs = proj_get(env, ref, "merge_requests", q, err);
    int rc = -1;
    if (mrs) {
        json_t *open = json_arr();
        for (size_t i = 0; i < json_len(mrs); i++)
            if (json_get(json_at(mrs, i), "iid")) json_push(open, json_clone(json_at(mrs, i)));
        if (json_len(open) > 1) {
            strvec_t ids = {0};
            for (size_t i = 0; i < json_len(open); i++) {
                char *s = gh_jsv(json_get(json_at(open, i), "iid"));
                strvec_push_own(&ids, xasprintf("!%s", s));
                free(s);
            }
            char *j = strvec_join(&ids, ", ");
            *err = xasprintf("Ambiguous open merge requests for current branch '%s' in %s (%s). Pass `mr` or `pipeline` explicitly.",
                             branch, ref->full, j);
            free(j);
            strvec_free(&ids);
        } else {
            rc = 0;
            const json_t *om = json_at(open, 0);
            if (om) rc = from_mr(env, ref, om, json_get_int(om, "iid", 0), t, err);
            if (rc == 0) rc = from_ref(env, ref, branch, t, err);
        }
        json_free(open);
        json_free(mrs);
    }
    free(branch);
    return rc;
}

/* resolveCiProject */
static bool ci_project(tool_env_t *env, const json_t *args, bool with_job, gl_ref_t *ref, char **err) {
    char *job_p = NULL, *pipe_p = NULL, *mr_p = NULL, *mr = NULL;
    if (with_job) {
        char *job = gl_opt(args, "job");
        gl_parse_resource_url(job, "jobs", &job_p);
        free(job);
    }
    char *pipe = gl_opt(args, "pipeline");
    gl_parse_resource_url(pipe, "pipelines", &pipe_p);
    free(pipe);
    bool ok = gl_single_mr(json_get(args, "mr"), MR_SCOPE, &mr, err);
    char *url_project = NULL;
    if (ok) {
        gl_parse_resource_url(mr, "merge_requests", &mr_p);
        const char *ps[] = {job_p, pipe_p, mr_p};
        ok = gl_consistent_url_project(ps, 3, &url_project, err);
    }
    if (ok) {
        char *repo = gl_opt(args, "repo");
        ok = gl_resolve_project(env->cwd, repo, url_project, ref, err);
        free(repo);
    }
    free(url_project);
    free(job_p);
    free(pipe_p);
    free(mr_p);
    free(mr);
    return ok;
}

typedef struct {
    gl_ref_t ref;
    int64_t job_id, pipeline_id; /* pipeline_id -1 when not looked up */
    char *job_path;
} ci_job_t;

static void ci_job_free(ci_job_t *j) {
    gl_ref_free(&j->ref);
    free(j->job_path);
}

/* resolveCiJob */
static bool ci_job(tool_env_t *env, const json_t *args, ci_job_t *j, char **err) {
    memset(j, 0, sizeof *j);
    j->pipeline_id = -1;
    if (!ci_project(env, args, true, &j->ref, err)) return false;
    char *job = gl_opt(args, "job");
    bool ok = false;
    if (!job) {
        *err = xstrdup("job must not be empty");
        goto out;
    }
    char *p = NULL;
    int64_t url_id = gl_parse_resource_url(job, "jobs", &p);
    free(p);
    int64_t id = -1;
    if (!parse_ci_id(job, url_id, "job", "job ID, URL, or job name", &id, err)) goto out;
    if (id > 0) {
        char *enc = gl_encode(j->ref.path);
        j->job_id = id;
        j->job_path = xasprintf("projects/%s/jobs/%lld", enc, (long long)id);
        free(enc);
        ok = true;
        goto out;
    }
    pl_target_t t;
    int rc = resolve_target(env, &j->ref, args, &t, err);
    if (rc < 0) goto out;
    if (rc == 0) {
        *err = xasprintf("Could not find a pipeline in %s to look up job '%s'.", j->ref.full, job);
        goto out;
    }
    char *ep = xasprintf("projects/%s/pipelines/%lld/jobs", t.project_api_id, (long long)t.pipeline_id);
    json_t *jobs = gl_api_paginated(env->cwd, j->ref.host, ep, NULL, 10, NULL, err);
    free(ep);
    if (jobs) {
        int64_t best = -1;
        for (size_t i = 0; i < json_len(jobs); i++) {
            const json_t *x = json_at(jobs, i);
            if (str_eq(json_get_str(x, "name"), job) && json_is_num(json_get(x, "id")) && json_get_int(x, "id", 0) > best)
                best = json_get_int(x, "id", 0);
        }
        if (best <= 0) {
            strvec_t names = {0};
            for (size_t i = 0; i < json_len(jobs); i++) {
                const char *n = json_get_str(json_at(jobs, i), "name");
                if (n && *n && !strvec_contains(&names, n)) strvec_push(&names, n);
            }
            char *a = strvec_join(&names, ", ");
            *err = xasprintf("Job '%s' not found in pipeline #%lld. Available jobs: %s.", job, (long long)t.pipeline_id, *a ? a : "(none)");
            free(a);
            strvec_free(&names);
        } else {
            j->job_id = best;
            j->pipeline_id = t.pipeline_id;
            j->job_path = xasprintf("projects/%s/jobs/%lld", t.project_api_id, (long long)best);
            ok = true;
        }
        json_free(jobs);
    }
    free(t.project_api_id);
out:
    free(job);
    if (!ok) gl_ref_free(&j->ref);
    return ok;
}

/* ---------- pipeline_list ---------- */

void gl_op_pipeline_list(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *mr = NULL, *err = NULL, *mr_project = NULL, *scope = NULL, *ep = NULL;
    gl_ref_t ref = {0};
    json_t *q = NULL, *items = NULL;
    if (!gl_single_mr(json_get(args, "mr"), MR_SCOPE, &mr, &err)) return gl_fail(out, err);
    gl_parse_resource_url(mr, "merge_requests", &mr_project);
    char *repo = gl_opt(args, "repo");
    bool ok = gl_resolve_project(env->cwd, repo, mr_project, &ref, &err);
    free(repo);
    if (!ok) {
        gl_fail(out, err);
        goto done;
    }
    int64_t limit = gh_search_limit(args, &err);
    if (limit < 0) {
        gl_fail(out, err);
        goto done;
    }
    char *enc = gl_encode(ref.path);
    q = json_obj();
    if (mr) {
        int64_t iid = gl_resolve_mr_iid(env->cwd, &ref, mr, &err);
        if (iid < 0) {
            free(enc);
            gl_fail(out, err);
            goto done;
        }
        scope = xasprintf("MR !%lld", (long long)iid);
        ep = xasprintf("projects/%s/merge_requests/%lld/pipelines", enc, (long long)iid);
        json_set_int(q, "per_page", limit);
    } else {
        char *since = gl_opt(args, "since"), *until = gl_opt(args, "until"), *rf = gl_opt(args, "ref"), *st = gl_opt(args, "state");
        if (rf) scope = xasprintf("ref %s", rf);
        ep = xasprintf("projects/%s/pipelines", enc);
        json_set_int(q, "per_page", limit);
        if (rf) json_set_str(q, "ref", rf);
        if (st) json_set_str(q, "status", st);
        bool dok = true;
        if (since) {
            char *b = gl_iso_date_bound(since, false, &err);
            if (b) json_set(q, "updated_after", json_str_own(b));
            else dok = false;
        }
        if (dok && until) {
            char *b = gl_iso_date_bound(until, true, &err);
            if (b) json_set(q, "updated_before", json_str_own(b));
            else dok = false;
        }
        free(since);
        free(until);
        free(rf);
        free(st);
        if (!dok) {
            free(enc);
            gl_fail(out, err);
            goto done;
        }
    }
    free(enc);
    items = gl_api_json(env->cwd, ref.host, ep, NULL, q, NULL, &err);
    if (!items) {
        gl_fail(out, err);
        goto done;
    }
    {
        strvec_t L = {0};
        strvec_push_own(&L, xasprintf("# GitLab Pipelines in %s", ref.full));
        strvec_push(&L, "");
        gh_push_s(&L, "Scope", scope);
        gh_push_i(&L, "Count", (int64_t)json_len(items));
        if (!json_len(items)) {
            strvec_push(&L, "");
            strvec_push(&L, "No pipelines found.");
        }
        for (size_t i = 0; i < json_len(items); i++) {
            const json_t *p = json_at(items, i);
            char *id = jv_or(json_get(p, "id"), "?"), *st = jv_or(json_get(p, "status"), "unknown");
            strvec_push(&L, "");
            strvec_push_own(&L, xasprintf("- #%s [%s]", id, st));
            free(id);
            free(st);
            gh_push(&L, "  Ref", json_get(p, "ref"));
            char *sha = gh_short_sha(json_get_str(p, "sha"));
            gh_push_s(&L, "  Commit", sha);
            free(sha);
            gh_push(&L, "  Source", json_get(p, "source"));
            const json_t *up = gh_nn(json_get(p, "updated_at"));
            gh_push(&L, "  Updated", up ? up : json_get(p, "created_at"));
            gh_push(&L, "  URL", json_get(p, "web_url"));
        }
        char *t = gh_join_trim(&L);
        json_t *d = json_obj();
        gl_det_str(d, "repo", ref.full);
        gl_result(out, t, d, NULL, NULL, false);
        free(t);
        strvec_free(&L);
    }
done:
    json_free(items);
    json_free(q);
    free(ep);
    free(scope);
    free(mr_project);
    free(mr);
    gl_ref_free(&ref);
}

/* ---------- pipeline snapshots ---------- */

typedef struct {
    json_t *pipeline, *jobs, *bridges;
} pl_snap_t;

static void pl_snap_free(pl_snap_t *s) {
    json_free(s->pipeline);
    json_free(s->jobs);
    json_free(s->bridges);
    memset(s, 0, sizeof *s);
}

static bool fetch_pipeline(tool_env_t *env, const char *host, const pl_target_t *t, pl_snap_t *s, char **err) {
    memset(s, 0, sizeof *s);
    char *base = xasprintf("projects/%s/pipelines/%lld", t->project_api_id, (long long)t->pipeline_id);
    s->pipeline = gl_api_json(env->cwd, host, base, NULL, NULL, NULL, err);
    if (s->pipeline) {
        char *ep = xasprintf("%s/jobs", base);
        s->jobs = gl_api_paginated(env->cwd, host, ep, NULL, 10, NULL, err);
        free(ep);
    }
    if (s->jobs) {
        char *ep = xasprintf("%s/bridges", base);
        char *e = NULL;
        s->bridges = gl_api_paginated(env->cwd, host, ep, NULL, 5, NULL, &e);
        free(e);
        free(ep);
        if (!s->bridges) s->bridges = json_arr();
    }
    free(base);
    if (!s->pipeline || !s->jobs) {
        pl_snap_free(s);
        return false;
    }
    return true;
}

/* formatPipelineReport */
static void pipeline_report(strvec_t *L, const char *repo, const pl_snap_t *s, const char *fallback, bool verbose) {
    const json_t *p = s->pipeline;
    double now = now_secs();
    char *id = jv_or(json_get(p, "id"), fallback), *st = jv_or(json_get(p, "status"), "unknown");
    strvec_push_own(L, xasprintf("# Pipeline #%s [%s]", id, st));
    free(id);
    free(st);
    strvec_push(L, "");
    gh_push_s(L, "Project", repo);
    gh_push(L, "Ref", json_get(p, "ref"));
    char *sha = gh_short_sha(json_get_str(p, "sha"));
    gh_push_s(L, "Commit", sha);
    free(sha);
    gh_push(L, "Source", json_get(p, "source"));
    if (json_is_num(json_get(p, "duration")))
        strvec_push_own(L, xasprintf("Duration: %llds", (long long)js_round(json_get_num(p, "duration", 0))));
    if (verbose) {
        gh_push(L, "Created", json_get(p, "created_at"));
        gh_push(L, "Finished", gh_nn(json_get(p, "finished_at")));
    }
    gh_push(L, "URL", json_get(p, "web_url"));
    if (!json_len(s->jobs)) {
        if (verbose) {
            strvec_push(L, "");
            strvec_push(L, "## Jobs");
            strvec_push(L, "");
            strvec_push(L, "No jobs reported.");
        }
    } else {
        strvec_push(L, "");
        strvec_push_own(L, xasprintf("## Jobs (%zu)", json_len(s->jobs)));
        strvec_t stages = {0};
        for (size_t i = 0; i < json_len(s->jobs); i++) {
            char *stage = jv_or(json_get(json_at(s->jobs, i), "stage"), "default");
            if (!strvec_contains(&stages, stage)) strvec_push(&stages, stage);
            free(stage);
        }
        for (size_t g = 0; g < stages.n; g++) {
            strvec_push(L, "");
            strvec_push_own(L, xasprintf("### Stage: %s", stages.v[g]));
            strvec_push(L, "");
            for (size_t i = 0; i < json_len(s->jobs); i++) {
                const json_t *j = json_at(s->jobs, i);
                char *stage = jv_or(json_get(j, "stage"), "default");
                bool in = !strcmp(stage, stages.v[g]);
                free(stage);
                if (!in) continue;
                char *js = jv_or(json_get(j, "status"), "unknown"), *jn = jv_or(json_get(j, "name"), "job");
                int64_t dur = job_duration(j, now);
                sb_t b = SB_INIT;
                sb_appendf(&b, "- [%s] %s", js, jn);
                if (dur >= 0) sb_appendf(&b, " (%llds)", (long long)dur);
                sb_append(&b, allow_badge(j));
                if (verbose) {
                    const json_t *fr = json_get(j, "failure_reason");
                    if (gh_truthy(fr)) {
                        char *f = gh_jsv(fr);
                        sb_appendf(&b, " \xe2\x80\x94 %s", f);
                        free(f);
                    }
                    if (json_get(j, "id")) {
                        char *i2 = gh_jsv(json_get(j, "id"));
                        sb_appendf(&b, "  id:%s", i2);
                        free(i2);
                    }
                }
                strvec_push_own(L, sb_detach(&b));
                free(js);
                free(jn);
                if (verbose && gh_truthy(json_get(j, "web_url"))) gh_push(L, "  URL", json_get(j, "web_url"));
            }
        }
        strvec_free(&stages);
    }
    if (json_len(s->bridges)) {
        strvec_push(L, "");
        strvec_push_own(L, xasprintf("## Downstream Bridges (%zu)", json_len(s->bridges)));
        strvec_push(L, "");
        for (size_t i = 0; i < json_len(s->bridges); i++) {
            const json_t *b = json_at(s->bridges, i);
            char *bs = jv_or(json_get(b, "status"), "unknown"), *bn = jv_or(json_get(b, "name"), "bridge"),
                 *bst = jv_or(json_get(b, "stage"), "default"), *ds = downstream_suffix(b, true);
            strvec_push_own(L, xasprintf("- [%s] %s (%s)%s%s", bs, bn, bst, verbose ? "" : allow_badge(b), ds));
            free(bs);
            free(bn);
            free(bst);
            free(ds);
        }
    }
}

static json_t *summary_details(const char *repo, const json_t *pipeline, int64_t pipeline_id) {
    json_t *d = json_obj();
    gl_det_str(d, "repo", repo);
    if (pipeline) {
        gl_det_json(d, "branch", json_get(pipeline, "ref"));
        gl_det_json(d, "headSha", json_get(pipeline, "sha"));
        if (pipeline_id > 0) json_set_int(d, "pipelineId", pipeline_id);
        gl_det_json(d, "status", json_get(pipeline, "status"));
    }
    return d;
}

void gl_op_pipeline_view(tool_env_t *env, const json_t *args, tool_result_t *out) {
    gl_ref_t ref;
    char *err = NULL;
    if (!ci_project(env, args, false, &ref, &err)) return gl_fail(out, err);
    pl_target_t t;
    int rc = resolve_target(env, &ref, args, &t, &err);
    if (rc <= 0) {
        if (rc == 0) err = xasprintf("No pipeline found in %s for the requested target.", ref.full);
        gl_fail(out, err);
        gl_ref_free(&ref);
        return;
    }
    pl_snap_t s;
    if (!fetch_pipeline(env, ref.host, &t, &s, &err)) gl_fail(out, err);
    else {
        strvec_t L = {0};
        char *fb = xasprintf("%lld", (long long)t.pipeline_id);
        pipeline_report(&L, ref.full, &s, fb, true);
        free(fb);
        char *text = gh_join_trim(&L);
        int64_t pid = json_is_num(json_get(s.pipeline, "id")) ? json_get_int(s.pipeline, "id", 0) : t.pipeline_id;
        gl_result(out, text, summary_details(ref.full, s.pipeline, pid), NULL, NULL, false);
        free(text);
        strvec_free(&L);
        pl_snap_free(&s);
    }
    free(t.project_api_id);
    gl_ref_free(&ref);
}

/* ---------- pipeline_watch ---------- */

static json_t *watch_job(const json_t *job, const char *name, double now) {
    json_t *o = json_obj();
    json_set(o, "id", json_clone(json_get(job, "id")));
    json_set_str(o, "name", name);
    gl_det_json(o, "stage", gh_nn(json_get(job, "stage")));
    gl_det_json(o, "status", gh_nn(json_get(job, "status")));
    gl_det_json(o, "allowFailure", gh_nn(json_get(job, "allow_failure")));
    gl_det_json(o, "failureReason", gh_nn(json_get(job, "failure_reason")));
    int64_t d = job_duration(job, now);
    if (d >= 0) json_set_int(o, "durationSeconds", d);
    gl_det_json(o, "url", gh_nn(json_get(job, "web_url")));
    return o;
}

/* buildWatchDetails */
static json_t *watch_details(const char *repo, const pl_snap_t *s, const char *state, int poll, const char *note, json_t *failed_logs,
                             const char *ref) {
    double now = now_secs();
    json_t *w = json_obj();
    json_set_str(w, "state", state);
    json_set_int(w, "pollCount", poll);
    gl_det_str(w, "note", note);
    if (failed_logs) json_set(w, "failedLogs", failed_logs);
    json_set_str(w, "repo", repo);
    const json_t *p = s ? s->pipeline : NULL;
    gl_det_json(w, "pipelineId", gh_nn(json_get(p, "id")));
    gl_det_json(w, "status", gh_nn(json_get(p, "status")));
    if (p) gl_det_json(w, "ref", gh_nn(json_get(p, "ref")));
    else gl_det_str(w, "ref", ref);
    gl_det_json(w, "headSha", gh_nn(json_get(p, "sha")));
    gl_det_json(w, "source", gh_nn(json_get(p, "source")));
    gl_det_json(w, "url", gh_nn(json_get(p, "web_url")));
    json_t *jobs = json_arr();
    for (size_t i = 0; s && i < json_len(s->jobs); i++) {
        const json_t *j = json_at(s->jobs, i);
        if (!json_is_num(json_get(j, "id"))) continue;
        char *name = gh_nn(json_get(j, "name")) ? gh_jsv(json_get(j, "name")) : xasprintf("job-%lld", (long long)json_get_int(j, "id", 0));
        json_push(jobs, watch_job(j, name, now));
        free(name);
    }
    for (size_t i = 0; s && i < json_len(s->bridges); i++) {
        const json_t *b = json_at(s->bridges, i);
        if (!json_is_num(json_get(b, "id"))) continue;
        char *bn = gh_nn(json_get(b, "name")) ? gh_jsv(json_get(b, "name")) : xasprintf("trigger-%lld", (long long)json_get_int(b, "id", 0));
        char *ds = downstream_suffix(b, false);
        char *name = xasprintf("%s [trigger]%s", bn, ds);
        json_push(jobs, watch_job(b, name, now));
        free(name);
        free(ds);
        free(bn);
    }
    json_set(w, "jobs", jobs);
    return w;
}

/* formatWatchSnapshotText (owned) */
static char *watch_snapshot_text(const char *repo, const pl_snap_t *s, int poll, const char *note) {
    if (!s) return note ? xasprintf("Watching %s (poll %d)\n%s", repo, poll, note) : xasprintf("Watching %s (poll %d)", repo, poll);
    strvec_t L = {0};
    char *id = jv_or(json_get(s->pipeline, "id"), "?"), *st = jv_or(json_get(s->pipeline, "status"), "unknown");
    strvec_push_own(&L, xasprintf("Watching pipeline #%s on %s [%s] (poll %d)", id, repo, st, poll));
    free(id);
    free(st);
    gh_push(&L, "Ref", json_get(s->pipeline, "ref"));
    char *sha = gh_short_sha(json_get_str(s->pipeline, "sha"));
    gh_push_s(&L, "Commit", sha);
    free(sha);
    if (note) strvec_push(&L, note);
    if (json_len(s->jobs) || json_len(s->bridges)) strvec_push(&L, "");
    for (size_t i = 0; i < json_len(s->jobs); i++) {
        const json_t *j = json_at(s->jobs, i);
        char *js = jv_or(json_get(j, "status"), "unknown"), *jst = jv_or(json_get(j, "stage"), "default"), *jn = jv_or(json_get(j, "name"), "job");
        strvec_push_own(&L, xasprintf("- [%s] %s/%s%s", js, jst, jn, allow_badge(j)));
        free(js);
        free(jst);
        free(jn);
    }
    for (size_t i = 0; i < json_len(s->bridges); i++) {
        const json_t *b = json_at(s->bridges, i);
        char *bs = jv_or(json_get(b, "status"), "unknown"), *bst = jv_or(json_get(b, "stage"), "default"), *bn = jv_or(json_get(b, "name"), "trigger");
        char *ds = downstream_suffix(b, false);
        strvec_push_own(&L, xasprintf("- [%s] %s/%s [trigger]%s%s", bs, bst, bn, allow_badge(b), ds));
        free(bs);
        free(bst);
        free(bn);
        free(ds);
    }
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

/* stripGitlabTraceAnsi: section markers, then ANSI, then CR line ends */
static char *strip_trace(const char *raw) {
    sb_t b = SB_INIT;
    const char *mark = "\x1b[0Ksection_";
    for (const char *p = raw; *p;) {
        if (!strncmp(p, mark, strlen(mark)) && (!strncmp(p + strlen(mark), "start:", 6) || !strncmp(p + strlen(mark), "end:", 4))) {
            const char *e = p + strcspn(p, "\r\n");
            if (*e == '\r') e++;
            p = e;
            continue;
        }
        sb_putc(&b, *p++);
    }
    char *plain = tui_strip_ansi(sb_cstr(&b));
    sb_free(&b);
    sb_t o = SB_INIT;
    for (const char *p = plain; *p; p++) {
        if (*p == '\r') {
            sb_putc(&o, '\n');
            if (p[1] == '\n') p++;
        } else sb_putc(&o, *p);
    }
    free(plain);
    return sb_detach(&o);
}

/* fetchTrace: the stripped log (owned) and whether glab's 8 MiB capture cut it; NULL + *err */
static char *fetch_trace(tool_env_t *env, const char *host, const char *job_path, bool *truncated, char **err) {
    char *ep = xasprintf("%s/trace", job_path);
    char *raw = gl_api_text(env->cwd, host, ep, NULL, false, err);
    free(ep);
    if (!raw) return NULL;
    *truncated = false;
    size_t m = strlen(raw), ml = strlen(TRUNC_MARK);
    if (m && raw[m - 1] == '\n') m--;
    if (m >= ml && !strncmp(raw + m - ml, TRUNC_MARK, ml)) { /* `\n?[marker]\n?$` */
        *truncated = true;
        m -= ml;
        if (m && raw[m - 1] == '\n') m--;
        raw[m] = 0;
    }
    char *r = strip_trace(raw);
    free(raw);
    return r;
}

/* tailLogLines (owned) or NULL when the log is blank */
static char *tail_lines(const char *log, int64_t tail) {
    char *norm = gh_norm_block(log);
    if (!*norm) {
        free(norm);
        return NULL;
    }
    strvec_t lines = str_split(norm, "\n");
    free(norm);
    size_t from = lines.n > (size_t)tail ? lines.n - (size_t)tail : 0;
    sb_t b = SB_INIT;
    for (size_t i = from; i < lines.n; i++) sb_appendf(&b, "%s%s", i > from ? "\n" : "", lines.v[i]);
    strvec_free(&lines);
    char *r = gh_js_trim_end(sb_cstr(&b));
    sb_free(&b);
    return r;
}

/* FailedJobTrace as JSON {job:{id,name,stage,status,failure_reason,web_url}, full?, tail?, available, truncated?, unavailableReason?} */
static json_t *failed_traces(tool_env_t *env, const char *host, const char *api_id, const json_t *jobs, const json_t *bridges,
                             int64_t tail) {
    json_t *out = json_arr();
    for (size_t i = 0; i < json_len(jobs); i++) {
        const json_t *j = json_at(jobs, i);
        json_t *e = json_obj();
        json_set(e, "job", json_clone(j));
        if (i >= MAX_FAILED_JOB_TRACES) {
            json_set_bool(e, "available", false);
            json_set(e, "unavailableReason", json_str_own(xasprintf("skipped trace fetch (exceeded %d failed jobs limit)", MAX_FAILED_JOB_TRACES)));
        } else if (!json_get(j, "id")) {
            json_set_bool(e, "available", false);
            json_set_str(e, "unavailableReason", "missing job ID");
        } else {
            char *jp = xasprintf("projects/%s/jobs/%lld", api_id, (long long)json_get_int(j, "id", 0));
            bool trunc = false;
            char *err = NULL;
            char *text = fetch_trace(env, host, jp, &trunc, &err);
            free(jp);
            if (text) {
                char *t = tail_lines(text, tail);
                json_set_str(e, "full", text);
                json_set_str(e, "tail", t ? t : "(empty log)");
                json_set_bool(e, "available", true);
                json_set_bool(e, "truncated", trunc);
                free(t);
                free(text);
            } else {
                json_set_bool(e, "available", false);
                json_set_str(e, "unavailableReason", err ? err : "");
            }
            free(err);
        }
        json_push(out, e);
    }
    for (size_t i = 0; i < json_len(bridges); i++) {
        const json_t *b = json_at(bridges, i);
        const json_t *ds = gh_nn(json_get(b, "downstream_pipeline"));
        char *down;
        if (ds) {
            char *id = gh_jsv(json_get(ds, "id")), *st = jv_or(json_get(ds, "status"), "unknown");
            const json_t *wu = json_get(ds, "web_url");
            char *u = gh_truthy(wu) ? gh_jsv(wu) : NULL;
            down = xasprintf("downstream pipeline #%s [%s]%s%s", id, st, u ? " " : "", u ? u : "");
            free(id);
            free(st);
            free(u);
        } else {
            down = xstrdup("no downstream pipeline info");
        }
        json_t *job = json_obj();
        gl_det_json(job, "id", json_get(b, "id"));
        char *bn = jv_or(json_get(b, "name"), "trigger");
        json_set(job, "name", json_str_own(xasprintf("%s [trigger]", bn)));
        free(bn);
        gl_det_json(job, "stage", json_get(b, "stage"));
        gl_det_json(job, "status", json_get(b, "status"));
        gl_det_json(job, "web_url", json_get(b, "web_url"));
        json_t *e = json_obj();
        json_set(e, "job", job);
        json_set_bool(e, "available", false);
        json_set(e, "unavailableReason", json_str_own(xasprintf("trigger job failed (%s); trigger jobs have no trace log", down)));
        free(down);
        json_push(out, e);
    }
    return out;
}

/* formatWatchFinalResult */
static char *watch_final(const char *repo, const pl_snap_t *s, const json_t *traces, int64_t tail, bool full) {
    strvec_t L = {0};
    pipeline_report(&L, repo, s, "?", false);
    if (json_len(traces)) {
        strvec_push(&L, "");
        strvec_push(&L, "## Failed Jobs");
        strvec_push(&L, "");
    }
    for (size_t i = 0; i < json_len(traces); i++) {
        const json_t *e = json_at(traces, i), *job = json_get(e, "job");
        char *jn = jv_or(json_get(job, "name"), "job"), *js = jv_or(json_get(job, "status"), "failed");
        strvec_push_own(&L, xasprintf("### %s [%s]", jn, js));
        free(jn);
        free(js);
        gh_push(&L, "Stage", json_get(job, "stage"));
        gh_push(&L, "Job ID", json_get(job, "id"));
        gh_push(&L, "Failure reason", gh_nn(json_get(job, "failure_reason")));
        gh_push(&L, "URL", json_get(job, "web_url"));
        strvec_push(&L, "");
        const char *text = json_get_str(e, full ? "full" : "tail");
        bool trunc = json_get_bool(e, "truncated", false);
        if (json_get_bool(e, "available", false) && text) {
            const char *note = trunc ? " (capture truncated after 8 MiB; end of job log not captured)" : "";
            char *head = full ? xasprintf("%s log%s:", trunc ? "Partial" : "Full", note)
                              : xasprintf("Last %lld%s log lines%s:", (long long)tail, trunc ? " captured" : "", note);
            strvec_push_own(&L, head);
            strvec_push(&L, "```text");
            strvec_push(&L, text);
            strvec_push(&L, "```");
        } else {
            strvec_push(&L, full ? "Full log unavailable." : "Log tail unavailable.");
            gh_push(&L, "Reason", json_get(e, "unavailableReason"));
        }
        strvec_push(&L, "");
    }
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

/* PollFailureBackoff.handle: 0 retry, -1 give up (message in *err kept), -2 aborted */
static int backoff(tool_ctx_t *ctx, int *failures, char **err) {
    if (gh_cancelled(ctx)) return -2;
    (*failures)++;
    if (!gh_rate_limited(*err) || *failures > WATCH_MAX_POLL_FAILURES) return -1;
    free(*err);
    *err = NULL;
    return gh_wait_ms(ctx, WATCH_INTERVAL_SLOW * 1000) ? 0 : -2;
}

static void emit(tool_ctx_t *ctx, const char *repo, const pl_snap_t *s, int64_t pipeline_id, int poll, const char *note,
                 const char *ref) {
    json_t *d = summary_details(repo, s ? s->pipeline : NULL, pipeline_id);
    json_set(d, "watch", watch_details(repo, s, "watching", poll, note, NULL, ref));
    gh_emit_update(ctx, watch_snapshot_text(repo, s, poll, note), d);
}

void gl_op_pipeline_watch(tool_env_t *env, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    gl_ref_t ref;
    char *err = NULL;
    if (!ci_project(env, args, false, &ref, &err)) return gl_fail(out, err);
    const char *repo = ref.full;
    char *params_ref = gl_opt(args, "ref");
    pl_target_t t = {0};
    pl_snap_t s = {0};
    int64_t tail = WATCH_TAIL_DEFAULT;
    if (json_get(args, "tail")) {
        double v = json_get_num(args, "tail", 0);
        if (!json_is_num(json_get(args, "tail")) || !isfinite(v) || v <= 0) {
            gl_fail(out, xstrdup("tail must be a positive number"));
            goto done;
        }
        tail = (int64_t)floor(v) < WATCH_TAIL_MAX ? (int64_t)floor(v) : WATCH_TAIL_MAX;
    }
    int64_t start = mono_ms();
    int failures = 0, poll = 0, rc;
#define INTERVAL_MS() ((mono_ms() - start < WATCH_FAST_WINDOW_MS ? WATCH_INTERVAL_DEFAULT : WATCH_INTERVAL_SLOW) * 1000)
#define ABORTED()                                                                                                              \
    do {                                                                                                                       \
        tool_result_error(out, "Operation aborted");                                                                           \
        goto done;                                                                                                             \
    } while (0)
#define POLL_FAILED()                                                                                                          \
    do {                                                                                                                       \
        int b_ = backoff(ctx, &failures, &err);                                                                                \
        if (b_ == -2) ABORTED();                                                                                               \
        if (b_ == -1) {                                                                                                        \
            gl_fail(out, err);                                                                                                 \
            err = NULL;                                                                                                        \
            goto done;                                                                                                         \
        }                                                                                                                      \
    } while (0)
    for (;;) {
        rc = resolve_target(env, &ref, args, &t, &err);
        if (rc >= 0) {
            failures = 0;
            break;
        }
        POLL_FAILED();
    }
    while (rc == 0) {
        if (gh_cancelled(ctx)) ABORTED();
        if (mono_ms() - start >= WATCH_NO_RUNS_GIVE_UP_MS) {
            char *txt = xasprintf("No pipelines found for %s after %llds (%d polls). Pass `pipeline`, `mr`, or `ref` explicitly.", repo,
                                  (long long)js_round((double)(mono_ms() - start) / 1000.0), poll);
            json_t *d = json_obj();
            json_set_str(d, "repo", repo);
            json_set(d, "watch", watch_details(repo, NULL, "completed", poll, NULL, NULL, params_ref));
            gl_result(out, txt, d, NULL, NULL, true);
            free(txt);
            goto done;
        }
        poll++;
        emit(ctx, repo, NULL, -1, poll, "Waiting for pipeline to appear...", params_ref);
        if (!gh_wait_ms(ctx, INTERVAL_MS())) ABORTED();
        rc = resolve_target(env, &ref, args, &t, &err);
        if (rc < 0) {
            POLL_FAILED();
            rc = 0;
        } else failures = 0;
    }
    for (;;) {
        if (gh_cancelled(ctx)) ABORTED();
        poll++;
        pl_snap_free(&s);
        if (!fetch_pipeline(env, ref.host, &t, &s, &err)) {
            POLL_FAILED();
            continue;
        }
        failures = 0;
        emit(ctx, repo, &s, t.pipeline_id, poll, NULL, params_ref);
        bool failing = false;
        for (size_t i = 0; i < json_len(s.jobs); i++) failing |= real_failure(json_at(s.jobs, i));
        for (size_t i = 0; i < json_len(s.bridges); i++) failing |= real_failure(json_at(s.bridges, i));
        bool term = terminal_status(json_get_str(s.pipeline, "status"));
        if (failing && !term) {
            char *note = xasprintf("Failure detected. Waiting %ds to capture concurrent failures before fetching logs.", WATCH_GRACE);
            emit(ctx, repo, &s, t.pipeline_id, poll, note, params_ref);
            free(note);
            if (!gh_wait_ms(ctx, WATCH_GRACE * 1000)) ABORTED();
            pl_snap_t s2;
            if (fetch_pipeline(env, ref.host, &t, &s2, &err)) {
                pl_snap_free(&s);
                s = s2;
                failing = false;
                for (size_t i = 0; i < json_len(s.jobs); i++) failing |= real_failure(json_at(s.jobs, i));
                for (size_t i = 0; i < json_len(s.bridges); i++) failing |= real_failure(json_at(s.bridges, i));
                term = terminal_status(json_get_str(s.pipeline, "status"));
            } else {
                if (gh_cancelled(ctx)) ABORTED();
                if (gh_rate_limited(err)) {
                    POLL_FAILED();
                    continue;
                }
                free(err);
                err = NULL;
            }
        }
        if (!failing && !term) {
            if (!gh_wait_ms(ctx, INTERVAL_MS())) ABORTED();
            continue;
        }
        json_t *details = summary_details(repo, s.pipeline, t.pipeline_id);
        if (!failing) {
            char *txt = watch_final(repo, &s, NULL, tail, false);
            json_set(details, "watch", watch_details(repo, &s, "completed", poll, NULL, NULL, NULL));
            gl_result(out, txt, details, NULL, NULL, false);
            free(txt);
            goto done;
        }
        json_t *fj = json_arr(), *fb = json_arr();
        for (size_t i = 0; i < json_len(s.jobs); i++)
            if (real_failure(json_at(s.jobs, i))) json_push(fj, json_clone(json_at(s.jobs, i)));
        for (size_t i = 0; i < json_len(s.bridges); i++)
            if (real_failure(json_at(s.bridges, i))) json_push(fb, json_clone(json_at(s.bridges, i)));
        json_t *traces = failed_traces(env, ref.host, t.project_api_id, fj, fb, tail);
        json_t *logs = json_arr();
        bool any_trunc = false;
        for (size_t i = 0; i < json_len(traces); i++) {
            const json_t *e = json_at(traces, i), *job = json_get(e, "job");
            any_trunc |= json_get_bool(e, "truncated", false);
            json_t *l = json_obj();
            json_set_int(l, "pipelineId", t.pipeline_id);
            json_set_int(l, "jobId", json_get_int(job, "id", 0));
            const json_t *jn = gh_nn(json_get(job, "name"));
            if (jn) json_set(l, "jobName", json_clone(jn));
            else {
                char *id = jv_or(json_get(job, "id"), "?");
                json_set(l, "jobName", json_str_own(xasprintf("job-%s", id)));
                free(id);
            }
            gl_det_json(l, "stage", gh_nn(json_get(job, "stage")));
            gl_det_json(l, "status", gh_nn(json_get(job, "status")));
            gl_det_json(l, "tail", json_get(e, "tail"));
            json_set_bool(l, "available", json_get_bool(e, "available", false));
            gl_det_json(l, "unavailableReason", json_get(e, "unavailableReason"));
            json_push(logs, l);
        }
        json_t *watch = watch_details(repo, &s, "completed", poll, NULL, logs, NULL);
        char *full = watch_final(repo, &s, traces, tail, true);
        char *aid = gh_save_artifact(env, full);
        free(full);
        const char *prefix = any_trunc ? "Partial log (capture truncated after 8 MiB)" : "Full log";
        char *label;
        if (json_len(traces) == 1) {
            const json_t *job = json_get(json_at(traces, 0), "job");
            const json_t *jn = gh_nn(json_get(job, "name"));
            char *nm = jn ? gh_jsv(jn) : gh_jsv(json_get(job, "id"));
            label = xasprintf("%s for failed job '%s'", prefix, nm);
            free(nm);
        } else {
            label = xasprintf("%ss for %zu failed jobs", prefix, json_len(traces));
        }
        json_t *names = json_arr();
        for (size_t i = 0; i < json_len(fj); i++) {
            const json_t *j = json_at(fj, i);
            const json_t *nm = gh_nn(json_get(j, "name"));
            if (nm) json_push(names, json_clone(nm));
            else json_push(names, json_str_own(jv_or(json_get(j, "id"), "job")));
        }
        for (size_t i = 0; i < json_len(fb); i++) {
            const json_t *b = json_at(fb, i);
            char *nm = gh_nn(json_get(b, "name")) ? gh_jsv(json_get(b, "name")) : jv_or(json_get(b, "id"), "trigger");
            json_push(names, json_str_own(xasprintf("%s [trigger]", nm)));
            free(nm);
        }
        char *report = watch_final(repo, &s, traces, tail, false);
        json_set(details, "failedJobs", names);
        gl_det_str(details, "artifactId", aid);
        json_set(details, "watch", watch);
        gl_result(out, report, details, aid, label, false);
        free(report);
        free(label);
        free(aid);
        json_free(traces);
        json_free(fj);
        json_free(fb);
        goto done;
    }
#undef INTERVAL_MS
#undef ABORTED
#undef POLL_FAILED
done:
    pl_snap_free(&s);
    free(t.project_api_id);
    free(params_ref);
    free(err);
    gl_ref_free(&ref);
}

/* ---------- job_log / job_retry / ci_lint ---------- */

void gl_op_job_log(tool_env_t *env, const json_t *args, tool_result_t *out) {
    const json_t *tv = json_get(args, "tail");
    double tail_d = json_get_num(args, "tail", JOB_LOG_TAIL_DEFAULT);
    if (tv && (!json_is_num(tv) || !isfinite(tail_d) || tail_d < 1)) return gl_fail(out, xstrdup("tail must be a positive number (>= 1)"));
    int64_t tail = (int64_t)floor(tail_d);
    if (tail < 1) tail = 1;
    if (tail > JOB_LOG_TAIL_MAX) tail = JOB_LOG_TAIL_MAX;
    ci_job_t j;
    char *err = NULL;
    if (!ci_job(env, args, &j, &err)) return gl_fail(out, err);
    json_t *job = gl_api_json(env->cwd, j.ref.host, j.job_path, NULL, NULL, NULL, &err);
    bool trunc = false;
    char *text = job ? fetch_trace(env, j.ref.host, j.job_path, &trunc, &err) : NULL;
    if (!job || !text) {
        gl_fail(out, err);
        json_free(job);
        ci_job_free(&j);
        return;
    }
    size_t tl = strlen(text);
    char *norm = xstrndup(text, tl && text[tl - 1] == '\n' ? tl - 1 : tl);
    strvec_t lines = *norm ? str_split(norm, "\n") : (strvec_t){0};
    bool over = lines.n > (size_t)tail;
    char *aid = over || trunc ? gh_save_artifact(env, text) : NULL;
    const json_t *pid = gh_nn(gh_oc(gh_nn(json_get(job, "pipeline")), "id"));
    strvec_t L = {0};
    char *id = gh_nn(json_get(job, "id")) ? gh_jsv(json_get(job, "id")) : xasprintf("%lld", (long long)j.job_id);
    char *nm = jv_or(json_get(job, "name"), "job"), *st = jv_or(json_get(job, "status"), "unknown");
    strvec_push_own(&L, xasprintf("# Job #%s: %s [%s]", id, nm, st));
    free(id);
    free(nm);
    free(st);
    strvec_push(&L, "");
    gh_push_s(&L, "Project", j.ref.full);
    gh_push(&L, "Stage", json_get(job, "stage"));
    if (pid) gh_push(&L, "Pipeline", pid);
    else if (j.pipeline_id > 0) gh_push_i(&L, "Pipeline", j.pipeline_id);
    gh_push(&L, "Ref", json_get(job, "ref"));
    if (gh_truthy(json_get(job, "failure_reason"))) gh_push(&L, "Failure reason", json_get(job, "failure_reason"));
    gh_push(&L, "URL", json_get(job, "web_url"));
    const char *tn = "trace truncated after 8 MiB; end of job log not captured";
    char *heading;
    if (trunc)
        heading = over ? xasprintf("Last %lld of %zu captured log lines (%s):", (long long)tail, lines.n, tn)
                       : xasprintf("Partial log (%zu lines; %s):", lines.n, tn);
    else heading = over ? xasprintf("Last %lld of %zu log lines:", (long long)tail, lines.n) : xasprintf("Log (%zu lines):", lines.n);
    strvec_push(&L, "");
    strvec_push_own(&L, heading);
    strvec_push(&L, "```text");
    if (over) {
        sb_t b = SB_INIT;
        for (size_t i = lines.n - (size_t)tail; i < lines.n; i++) sb_appendf(&b, "%s%s", i > lines.n - (size_t)tail ? "\n" : "", lines.v[i]);
        strvec_push_own(&L, sb_detach(&b));
    } else strvec_push(&L, norm);
    strvec_push(&L, "```");
    char *t = gh_join_trim(&L);
    json_t *d = json_obj();
    gl_det_str(d, "repo", j.ref.full);
    gl_det_json(d, "branch", json_get(job, "ref"));
    if (pid) gl_det_json(d, "pipelineId", pid);
    else if (j.pipeline_id > 0) json_set_int(d, "pipelineId", j.pipeline_id);
    if (gh_nn(json_get(job, "id"))) gl_det_json(d, "jobId", json_get(job, "id"));
    else json_set_int(d, "jobId", j.job_id);
    gl_det_json(d, "status", json_get(job, "status"));
    gl_det_str(d, "artifactId", aid);
    gl_result(out, t, d, aid, trunc ? "Partial job log (capture truncated after 8 MiB)" : "Full job log", false);
    free(t);
    free(aid);
    strvec_free(&L);
    strvec_free(&lines);
    free(norm);
    free(text);
    json_free(job);
    ci_job_free(&j);
}

void gl_op_job_retry(tool_env_t *env, const json_t *args, tool_result_t *out) {
    ci_job_t j;
    char *err = NULL;
    if (!ci_job(env, args, &j, &err)) return gl_fail(out, err);
    char *ep = xasprintf("%s/retry", j.job_path);
    json_t *r = gl_api_json(env->cwd, j.ref.host, ep, "POST", NULL, NULL, &err);
    free(ep);
    if (!r) {
        gl_fail(out, err);
        ci_job_free(&j);
        return;
    }
    const json_t *pid = gh_nn(gh_oc(gh_nn(json_get(r, "pipeline")), "id"));
    strvec_t L = {0};
    strvec_push_own(&L, xasprintf("# Retried Job #%lld", (long long)j.job_id));
    strvec_push(&L, "");
    gh_push(&L, "New job ID", json_get(r, "id"));
    gh_push(&L, "Name", json_get(r, "name"));
    gh_push(&L, "Stage", json_get(r, "stage"));
    gh_push(&L, "Status", json_get(r, "status"));
    if (pid) gh_push(&L, "Pipeline", pid);
    else if (j.pipeline_id > 0) gh_push_i(&L, "Pipeline", j.pipeline_id);
    gh_push(&L, "URL", json_get(r, "web_url"));
    char *t = gh_join_trim(&L);
    json_t *d = json_obj();
    gl_det_str(d, "repo", j.ref.full);
    if (pid) gl_det_json(d, "pipelineId", pid);
    else if (j.pipeline_id > 0) json_set_int(d, "pipelineId", j.pipeline_id);
    gl_det_json(d, "jobId", json_get(r, "id"));
    gl_det_json(d, "status", json_get(r, "status"));
    gl_result(out, t, d, NULL, NULL, false);
    free(t);
    strvec_free(&L);
    json_free(r);
    ci_job_free(&j);
}

void gl_op_ci_lint(tool_env_t *env, const json_t *args, tool_result_t *out) {
    char *repo = gl_opt(args, "repo"), *err = NULL, *ref_flag = gl_opt(args, "ref"), *path = gl_opt(args, "path"), *output = NULL;
    gl_ref_t ref = {0};
    strvec_t a = {0};
    if (repo && !gl_resolve_project(env->cwd, repo, NULL, &ref, &err)) {
        gl_fail(out, err);
        goto done;
    }
    a = gh_args("ci", "lint", NULL);
    if (ref.full) strvec_push(&a, "-R"), strvec_push_own(&a, xasprintf("https://%s", ref.full));
    if (json_get_bool(args, "dryRun", false)) strvec_push(&a, "--dry-run");
    if (ref_flag) strvec_push(&a, "--ref"), strvec_push(&a, ref_flag);
    if (json_get_bool(args, "includeJobs", false)) strvec_push(&a, "--include-jobs");
    if (path) {
        if (path[0] == '-') {
            gl_fail(out, xasprintf("Invalid CI config path '%s': path must not start with '-'.", path));
            goto done;
        }
        strvec_push(&a, path);
    }
    output = gl_text(env->cwd, &a, true, &err);
    if (!output) {
        gl_fail(out, err);
        goto done;
    }
    {
        char *t = gh_js_trim(output);
        json_t *d = json_obj();
        gl_det_str(d, "repo", ref.full);
        gl_det_str(d, "branch", ref_flag);
        gl_result(out, *t ? t : "CI configuration is valid.", d, NULL, NULL, false);
        free(t);
    }
done:
    strvec_free(&a);
    free(output);
    free(path);
    free(ref_flag);
    free(repo);
    gl_ref_free(&ref);
}
