/* tc_forge.c - github and gitlab (port of omp ui/tools/{github,gitlab}.tsx and ui/styles/tools/github.ts): the operation as the
 * title (`GitHub Search Issues`), its subject (repo, query, branch) after it. Results are the CLI's Markdown; a watch shows
 * each run with its jobs (folded to the current or failed step) and their steps, then the failed jobs' log tails. Both
 * tools share one look. */
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

#include <ctype.h>
#include <math.h>

/* cells of the subject a call shows; output and log lines of a collapsed card */
#define SUBJECT_WIDTH 80
#define COLLAPSED_LINES 10

typedef struct {
    const char *op, *title;
} op_title_t;

static const op_title_t GITHUB_OPS[] = {{"pr_view", ""},        {"repo_view", "Repo"},          {"issue_view", "Issue"},      {"pr_push", "PR Push"},
                                        {"pr_diff", "PR Diff"}, {"pr_checkout", "PR Checkout"}, {"run_watch", "Run Watch"}};
static const op_title_t GITLAB_OPS[] = {
    {"repo_view", "Project"},           {"file_read", "File"},           {"issue_view", "Issue"},
    {"mr_create", "MR Create"},         {"mr_update", "MR Update"},      {"mr_checkout", "MR Checkout"},
    {"mr_push", "MR Push"},             {"mr_discussions", "MR Discussions"}, {"mr_note", "MR Note"},
    {"mr_discussion_resolve", "MR Resolve"}, {"search_mrs", "MR Search"}, {"search_issues", "Issue Search"},
    {"search_code", "Code Search"},     {"search_commits", "Commit Search"}, {"search_projects", "Project Search"},
    {"pipeline_list", "Pipelines"},     {"pipeline_view", "Pipeline"},   {"pipeline_watch", "Pipeline Watch"},
    {"job_log", "Job Log"},             {"job_retry", "Job Retry"},      {"ci_lint", "CI Lint"}};
static const op_title_t WORDS[] = {{"pr", "PR"}, {"prs", "PRs"}, {"mr", "MR"}, {"mrs", "MRs"}, {"ci", "CI"}};

/* forgeOpTitle: a known title, else the op's `_` words capitalized (acronyms kept) */
static char *op_title(const char *brand, const char *op, const op_title_t *ops, size_t n) {
    if (!op || !*op) return xstrdup(brand);
    for (size_t i = 0; i < n; i++)
        if (str_eq(op, ops[i].op)) return *ops[i].title ? xasprintf("%s %s", brand, ops[i].title) : xstrdup(brand);
    sb_t b = SB_INIT;
    strvec_t words = str_split(op, "_");
    sb_append(&b, brand);
    for (size_t i = 0; i < words.n; i++) {
        char *w = words.v[i];
        const char *known = NULL;
        for (size_t k = 0; k < ARRAY_LEN(WORDS); k++)
            if (str_eq(w, WORDS[k].op)) known = WORDS[k].title;
        *w = (char)toupper((unsigned char)*w);
        sb_appendf(&b, " %s", known ? known : w);
    }
    strvec_free(&words);
    return sb_detach(&b);
}

/* String(value) of an arg, NULL when absent, null or empty */
static char *arg_str(const json_t *v) {
    if (!v || json_is_null(v)) return NULL;
    char *r = json_is_str(v) ? xstrdup(json_sv(v)) : json_dump_js(v);
    if (*r) return r;
    free(r);
    return NULL;
}

static char *id_of(const json_t *o, const char *key) {
    char *s = arg_str(json_get(o, key));
    return s ? s : xstrdup("undefined");
}

/* seconds(): `45s`, `2m30s`; NULL without a value */
static char *seconds(const json_t *v) {
    if (!json_is_num(v)) return NULL;
    double s = v->u.num.d;
    if (s < 60) return xasprintf("%.0fs", floor(s + 0.5));
    return xasprintf("%.0fm%.0fs", floor(s / 60), floor(fmod(s, 60) + 0.5));
}

static bool blank(const char *l) { return !l[strspn(l, " \t\r\n\v\f")]; }

/* outputLines: without leading and trailing blank lines */
static char *output_lines(const char *text) {
    strvec_t all = {0}, kept = {0};
    tc_split_lines(text, &all);
    size_t s = 0, e = all.n;
    while (s < e && blank(all.v[s])) s++;
    while (e > s && blank(all.v[e - 1])) e--;
    for (size_t i = s; i < e; i++) strvec_push(&kept, all.v[i]);
    char *r = strvec_join(&kept, "\n");
    strvec_free(&kept);
    strvec_free(&all);
    return r;
}

/* what both presenters fill in: the title and its subject as the head, the facts of the look */
static void forge_head(tc_view_t *v, const char *title, const strvec_t *parts, const char *icon) {
    json_t *term = tc_view_term(v);
    v->label = tc_spans(title, "toolTitle strong");
    for (size_t i = 0; i < parts->n; i++) {
        json_push(v->label, tc_span(" ", NULL));
        json_push(v->label, tc_span(parts->v[i], "muted"));
    }
    json_set_str(term, "look", "github");
    json_set_str(term, "icon", icon);
    json_set_str(term, "title", title);
    if (parts->n) json_set(term, "subject", json_str_own(strvec_join(parts, " \xc2\xb7 ")));
}

static void wait_text(tc_view_t *v, const char *text, bool branch) {
    json_t *term = tc_view_term(v);
    tc_view_add(v, tc_spans_node(tc_spans(text, "muted"), "word"));
    json_set_bool(term, "watch", true);
    json_set_bool(term, "branch", branch);
    json_set_str(term, "waitText", text);
}

/* a result that is text: Markdown, an error, or nothing; `lines` (owned) is what the terminal lists, NULL: nothing */
static void text_result(tc_view_t *v, const char *raw, char *lines, bool failed) {
    char *text = str_trim(raw);
    tui_node_t *n;
    json_set_bool(tc_view_term(v), "result", true);
    if (failed) {
        const char *message = *text ? text : "request failed";
        v->tone = "error";
        n = tc_spans_role("omp.tool.error", tc_spans(message, "error"), "word");
    } else if (*text) {
        char *t = tc_replace_tabs(text);
        v->preview = tc_preview_lines(COLLAPSED_LINES);
        n = tc_text_node("md", t);
        free(t);
    } else {
        v->tone = "warning";
        n = tc_spans_node(tc_spans("no output", "muted"), "word");
    }
    if (lines) {
        char *t = tc_replace_tabs(lines);
        free(lines);
        lines = t;
    }
    tc_term_text(v, n, lines);
    tc_view_add(v, n);
    free(text);
}

/* a run as the terminal draws it: {id, name, jobs: [{name, state, duration, summary, steps}]} */
typedef enum { SUCCESS, RUNNING, FAILURE, PENDING } state_t;
static const char *const STATE_NAME[] = {"success", "running", "failure", "pending"};
static const char *const STATE_TONE[] = {"success", "warning", "error", "muted"};

static state_t state_named(const char *s) {
    for (int i = 0; i < 4; i++)
        if (str_eq(s, STATE_NAME[i])) return (state_t)i;
    return PENDING;
}

static json_t *failed_log(const char *job, char *context, const json_t *log, char *reason) {
    json_t *o = json_obj();
    const char *tail = json_get_str(log, "tail");
    char *name = tc_clean_text(job ? job : "");
    json_set_str(o, "jobName", name);
    json_set(o, "context", json_str_own(context));
    if (json_get_bool(log, "available", false) && tail && *tail) {
        strvec_t all = {0}, kept = {0};
        char *t = tc_clean_text(tail);
        tc_split_lines(t, &all);
        for (size_t i = 0; i < all.n; i++)
            if (*all.v[i]) strvec_push(&kept, all.v[i]);
        json_set(o, "tail", tc_lines_json(&kept));
        strvec_free(&kept);
        strvec_free(&all);
        free(t);
    } else
        json_set(o, "unavailable", json_str_own(reason && *reason ? xasprintf("log tail unavailable: %s", reason) : xstrdup("log tail unavailable")));
    free(reason);
    free(name);
    return o;
}

static char *join_tail(const json_t *log) {
    strvec_t l = {0};
    tc_json_lines(json_get(log, "tail"), &l);
    char *r = strvec_join(&l, "\n");
    strvec_free(&l);
    return r;
}

/* ---------- github ---------- */

/* callSubject: a watch's `#run`, branch or `current HEAD`, else the query and the repo */
static void github_subject(const json_t *a, bool watch, strvec_t *parts) {
    if (watch) {
        char *run = arg_str(json_get(a, "run")), *branch = arg_str(json_get(a, "branch"));
        strvec_push_own(parts, run ? xasprintf("#%s", run) : xstrdup(branch ? branch : "current HEAD"));
        free(branch), free(run);
        return;
    }
    char *query = arg_str(json_get(a, "query")), *repo = arg_str(json_get(a, "repo"));
    if (query) strvec_push_own(parts, query);
    if (repo) strvec_push_own(parts, repo);
}

static state_t state_of(const json_t *o) {
    const char *status = json_get_str(o, "status"), *end = json_get_str(o, "conclusion");
    if (str_eq(status, "in_progress")) return RUNNING;
    if (!str_eq(status, "completed")) return PENDING;
    return str_eq(end, "success") || str_eq(end, "skipped") || str_eq(end, "neutral") ? SUCCESS : FAILURE;
}

/* `success`, `in progress`, `queued` */
static char *status_text(const json_t *o) {
    const char *status = json_get_str(o, "status"), *end = json_get_str(o, "conclusion");
    return str_replace(str_eq(status, "completed") ? (end ? end : "completed") : status ? status : "queued", "_", " ");
}

static json_t *github_job(const json_t *job) {
    json_t *o = json_obj(), *steps = json_arr();
    const json_t *raw = json_get_arr(job, "steps"), *s;
    ssize_t running = -1, failed = -1;
    json_arr_foreach(raw, i, s) {
        json_t *step = json_obj();
        char *num = arg_str(json_get(s, "number")), *name = tc_clean_text(json_get_str(s, "name"));
        state_t st = state_of(s);
        if (running < 0 && st == RUNNING) running = (ssize_t)i;
        if (failed < 0 && st == FAILURE) failed = (ssize_t)i;
        json_set_str(step, "number", num ? num : "");
        json_set_str(step, "name", name);
        json_set_str(step, "state", STATE_NAME[st]);
        json_set(step, "status", json_str_own(status_text(s)));
        char *d = seconds(json_get(s, "durationSeconds"));
        tc_set_str(step, "duration", d);
        free(d), free(name), free(num);
        json_push(steps, step);
    }
    json_set(o, "id", json_get(job, "id") ? json_clone(json_get(job, "id")) : json_int(0));
    json_set(o, "name", json_str_own(tc_clean_text(json_get_str(job, "name"))));
    json_set_str(o, "state", STATE_NAME[state_of(job)]);
    char *d = seconds(json_get(job, "durationSeconds"));
    tc_set_str(o, "duration", d);
    free(d);
    if (running >= 0 || failed >= 0) {
        const json_t *step = json_at(steps, (size_t)(running >= 0 ? running : failed));
        const char *num = json_get_str(step, "number"), *name = json_get_str(step, "name"), *st = json_get_str(step, "status");
        size_t n = json_len(steps);
        json_set(o, "summary", json_str_own(running >= 0 ? xasprintf("%zd/%zu #%s %s \xc2\xb7 %s", running + 1, n, num, name, st)
                                                         : xasprintf("#%s %s \xc2\xb7 %s \xc2\xb7 %zd/%zu", num, name, st, failed + 1, n)));
    }
    json_set(o, "steps", steps);
    return o;
}

static tui_node_t *job_section(const json_t *job, bool expanded) {
    char *num = id_of(job, "id"), *key = xasprintf("job:%s", num), *steps_key = xasprintf("steps:%s", num);
    const char *tone = STATE_TONE[state_named(json_get_str(job, "state"))], *summary = json_get_str(job, "summary"),
               *duration = json_get_str(job, "duration");
    json_t *head = tc_spans(json_get_str(job, "name"), tone);
    if (summary) {
        json_push(head, tc_span("  ", NULL));
        json_push(head, tc_span(summary, tone));
    }
    if (duration) {
        char *d = xasprintf("  %s", duration);
        json_push(head, tc_span(d, tone));
        free(d);
    }
    tui_node_t *sec = tui_node_new("section"), *list = tui_node_new("list");
    tui_node_set_key(sec, key);
    tui_node_set(sec, "head", head);
    tui_node_set_bool(sec, "collapsible", true);
    tui_node_set_bool(sec, "collapsed", !expanded);
    tui_node_set_key(list, steps_key);
    const json_t *s;
    json_arr_foreach(json_get(job, "steps"), i, s) {
        const char *st = STATE_TONE[state_named(json_get_str(s, "state"))], *took = json_get_str(s, "duration");
        char *n = xasprintf("#%s ", json_get_str(s, "number")), *k = xasprintf("step:%s", json_get_str(s, "number"));
        json_t *label = tc_spans(n, "muted"), *value = tc_spans(json_get_str(s, "status"), st);
        json_push(label, tc_span(json_get_str(s, "name"), st));
        if (took) {
            json_push(value, tc_span(" ", NULL));
            json_push(value, tc_span(took, "muted"));
        }
        tui_node_t *item = tui_node_new("item");
        tui_node_set_key(item, k);
        tui_node_set(item, "label", label);
        tui_node_set_str(item, "tone", st);
        tui_node_set(item, "value", value);
        tui_node_add(list, item);
        free(k), free(n);
    }
    tui_node_add(sec, list);
    free(steps_key), free(key), free(num);
    return sec;
}

static tui_node_t *run_section(const json_t *run, bool expanded) {
    char *id = id_of(run, "id"), *key = xasprintf("run:%s", id), *num = xasprintf("#%s", id);
    tui_node_t *sec = tui_node_new("section"), *col = tui_node_new("col");
    json_t *head = tc_spans(json_get_str(run, "name"), "accent");
    const json_t *job;
    json_push(head, tc_span("  ", NULL));
    json_push(head, tc_span(num, "muted"));
    tui_node_set_key(sec, key);
    tui_node_set(sec, "head", head);
    tui_node_set_key(col, "jobs");
    json_arr_foreach(json_get(run, "jobs"), i, job) tui_node_add(col, job_section(job, expanded));
    tui_node_add(sec, col);
    free(num), free(key), free(id);
    return sec;
}

static tui_node_t *github_failed(const json_t *logs) {
    tui_node_t *sec = tui_node_new("section");
    const json_t *l;
    tui_node_set_key(sec, "failed");
    tui_node_set(sec, "head", tc_spans("failed logs", "error"));
    tui_node_set_str(sec, "tone", "error");
    json_arr_foreach(logs, i, l) {
        char *context = xasprintf("  %s", json_get_str(l, "context")), *key = xasprintf("failed:%zu", i),
             *body = xasprintf(json_get(l, "tail") ? "tail:%zu" : "note:%zu", i);
        json_t *spans = tc_spans(json_get_str(l, "jobName"), "error");
        json_push(spans, tc_span(context, "muted"));
        tui_node_t *head = tc_spans_node(spans, "none"), *text;
        if (json_get(l, "tail")) {
            char *tail = join_tail(l);
            text = tc_text_node("code", tail);
            tui_node_set_str(text, "lang", "text");
            free(tail);
        } else text = tc_spans_node(tc_spans(json_get_str(l, "unavailable"), "dim"), "none");
        tui_node_set_key(head, key);
        tui_node_set_key(text, body);
        tui_node_add(sec, head);
        tui_node_add(sec, text);
        free(body), free(key), free(context);
    }
    return sec;
}

static void github_watch(const tc_call_t *c, tc_view_t *v, const json_t *watch, const char *title) {
    const char *repo = json_get_str(watch, "repo") ? json_get_str(watch, "repo") : "", *sha = json_get_str(watch, "headSha");
    bool commit = str_eq(json_get_str(watch, "mode"), "commit");
    const json_t *one = json_get_obj(watch, "run"), *r, *x;
    json_t *runs = json_arr(), *logs = json_arr();
    /* the subject reads `watching` in the terminal whatever became of the run */
    char *id = arg_str(json_get(one, "id"));
    char *what = commit ? xasprintf("%.12s", sha ? sha : "") : xasprintf("run #%s", id ? id : "?");
    strvec_t parts = {0};
    strvec_push_own(&parts, xasprintf("%s %s on %s", c->partial ? "watching" : "watched", what, repo));
    forge_head(v, title, &parts, "tool.gh");
    json_t *term = tc_view_term(v);
    json_set(term, "subject", json_str_own(xasprintf("watching %s on %s", what, repo)));
    json_set_bool(term, "result", true);
    if (c->is_error) v->tone = "error";
    for (size_t i = 0; i < (commit ? json_len(json_get_arr(watch, "runs")) : one != NULL); i++) {
        r = commit ? json_at(json_get_arr(watch, "runs"), i) : one;
        json_t *o = json_obj(), *jobs = json_arr();
        char *rid = id_of(r, "id"), *name = json_get_str(r, "workflowName") ? xstrdup(json_get_str(r, "workflowName")) : xasprintf("Run %s", rid);
        json_set_str(o, "id", rid);
        json_set(o, "name", json_str_own(tc_clean_text(name)));
        json_arr_foreach(json_get_arr(r, "jobs"), k, x) json_push(jobs, github_job(x));
        json_set(o, "jobs", jobs);
        tc_view_add(v, run_section(o, c->expanded));
        json_push(runs, o);
        free(name), free(rid);
    }
    json_arr_foreach(json_get_arr(watch, "failedLogs"), i, x) {
        const char *workflow = json_get_str(x, "workflowName"), *reason = json_get_str(x, "unavailableReason");
        char *rid = id_of(x, "runId"), *w = workflow && *workflow ? tc_clean_text(workflow) : NULL;
        json_push(logs, failed_log(json_get_str(x, "jobName"), w ? xasprintf("%s  #%s", w, rid) : xasprintf("run #%s", rid), x,
                                   reason ? tc_sanitize_line(reason) : NULL));
        free(w), free(rid);
    }
    if (json_len(logs)) {
        tc_view_add(v, github_failed(logs));
        json_set(term, "failedLogs", logs);
    } else json_free(logs);
    json_set(term, "runs", runs);
    strvec_free(&parts);
    free(what), free(id);
}

static bool github_present(const tc_call_t *c, tc_view_t *v) {
    if (!c->label) return tc_default_present(c, v); /* a tool the session does not hold */
    char *op = json_get_str(c->args, "op") ? str_trim(json_get_str(c->args, "op")) : NULL;
    char *title = op_title("GitHub", op, GITHUB_OPS, ARRAY_LEN(GITHUB_OPS));
    bool watching = str_eq(op, "run_watch");
    const json_t *watch = c->has_result ? json_get_obj(c->details, "watch") : NULL;
    if (watch) github_watch(c, v, watch, title);
    else {
        strvec_t parts = {0};
        /* a watch without its details names what it watched only in its call */
        github_subject(c->args, watching && !c->has_result, &parts);
        forge_head(v, title, &parts, "tool.gh");
        strvec_free(&parts);
        if (c->has_result) {
            char *text = tc_result_text(c->content);
            text_result(v, text, blank(text) ? NULL : output_lines(text), c->is_error);
            free(text);
        } else if (watching) {
            const char *branch = json_get_str(c->args, "branch");
            char *run = arg_str(json_get(c->args, "run"));
            wait_text(v, "waiting for workflow data...", !run && branch && *branch);
            free(run);
        }
    }
    free(title), free(op);
    return true;
}

/* ---------- gitlab ---------- */

/* formatWatchTarget: `#N`/`!N` from an id or a matching URL, else the trimmed value */
static char *watch_target(const char *v, char prefix, const char *url_part) {
    char *t = str_trim(v), *r = NULL;
    const char *d = t + (*t == '!' || *t == '#'), *m = strstr(t, url_part);
    size_t digits = m ? strspn(m + strlen(url_part), "0123456789") : 0;
    if (*d && !d[strspn(d, "0123456789")]) r = xasprintf("%c%s", prefix, d);
    else if (digits) r = xasprintf("%c%.*s", prefix, (int)digits, m + strlen(url_part));
    if (!r) return t;
    free(t);
    return r;
}

static void gitlab_subject(const json_t *a, bool watch, strvec_t *parts) {
    if (watch) {
        const char *p = json_get_str(a, "pipeline"), *mr = json_get_str(a, "mr"), *ref = json_get_str(a, "ref");
        if (p && *p) strvec_push_own(parts, watch_target(p, '#', "/pipelines/"));
        else if (mr && *mr) strvec_push_own(parts, watch_target(mr, '!', "/merge_requests/"));
        else strvec_push(parts, ref && *ref ? ref : "current branch");
        return;
    }
    static const char *const KEYS[] = {"query", "path", "repo", "group"};
    bool repo = false;
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++) {
        const char *s = json_get_str(a, KEYS[i]);
        if (!s || !*s || (i == 3 && repo)) continue;
        repo = i == 2;
        strvec_push(parts, s);
    }
}

static state_t pipeline_state(const json_t *job) {
    const char *s = json_get_str(job, "status");
    if (str_eq(s, "success") || str_eq(s, "skipped") || str_eq(s, "manual")) return SUCCESS;
    if (str_eq(s, "failed") || str_eq(s, "canceled")) return json_get_bool(job, "allowFailure", false) ? PENDING : FAILURE;
    return str_eq(s, "running") ? RUNNING : PENDING;
}

/* one line of untrusted text, home paths shortened */
static char *warning_line(const char *s) {
    char *t = tc_sanitize_line(s), *u = str_trim(t), *r = tc_shorten_embedded_paths(u);
    free(u), free(t);
    return r;
}

/* the display lines of a text, home paths shortened */
static char *display_text(const char *text) {
    char *s = tc_shorten_embedded_paths(text);
    strvec_t raw = {0}, lines = {0};
    tc_split_lines(s, &raw);
    for (size_t i = 0; i < raw.n; i++) strvec_push_own(&lines, tc_sanitize_line(raw.v[i]));
    char *r = strvec_join(&lines, "\n");
    strvec_free(&lines);
    strvec_free(&raw);
    free(s);
    return r;
}

static tui_node_t *pipeline_section(const json_t *run, const char *none) {
    tui_node_t *sec = tui_node_new("section"), *list;
    const json_t *jobs = json_get(run, "jobs"), *j;
    tui_node_set(sec, "head", tc_spans(json_get_str(run, "name"), "accent strong"));
    if (!json_len(jobs)) {
        tui_node_add(sec, tc_spans_node(tc_spans(none, "muted"), "word"));
        return sec;
    }
    list = tui_node_new("list");
    json_arr_foreach(jobs, i, j) {
        state_t st = state_named(json_get_str(j, "state"));
        char *id = id_of(j, "id"), *key = xasprintf("job:%s", id);
        tui_node_t *item = tui_node_new("item");
        tui_node_set_key(item, key);
        tui_node_set_str(item, "tone", STATE_TONE[st]);
        if (st == SUCCESS) tui_node_set_str(item, "icon", "check");
        tui_node_set(item, "label", tc_spans(json_get_str(j, "name"), STATE_TONE[st]));
        if (json_get(j, "duration")) tui_node_set(item, "value", tc_spans(json_get_str(j, "duration"), "muted"));
        tui_node_add(list, item);
        free(key), free(id);
    }
    tui_node_add(sec, list);
    return sec;
}

static tui_node_t *gitlab_failed(const json_t *logs) {
    tui_node_t *sec = tui_node_new("section");
    const json_t *l;
    tui_node_set(sec, "head", tc_spans("failed logs", "error strong"));
    tui_node_set_str(sec, "tone", "error");
    json_arr_foreach(logs, i, l) {
        char *key = xasprintf("log:%zu", i), *context = xasprintf("  %s", json_get_str(l, "context"));
        tui_node_t *col = tui_node_new("col");
        json_t *spans = tc_spans(json_get_str(l, "jobName"), "error");
        json_push(spans, tc_span(context, "muted"));
        tui_node_set_key(col, key);
        tui_node_add(col, tc_spans_node(spans, NULL));
        if (json_get(l, "tail")) {
            char *tail = join_tail(l);
            tui_node_t *a = tc_text_node("ansi", tail);
            tui_node_set_bool(a, "follow", true);
            tui_node_set(a, "preview", tc_preview_lines(COLLAPSED_LINES));
            tui_node_add(col, a);
            free(tail);
        } else tui_node_add(col, tc_spans_node(tc_spans(json_get_str(l, "unavailable"), "muted"), "word"));
        tui_node_add(sec, col);
        free(context), free(key);
    }
    return sec;
}

static void gitlab_watch(const tc_call_t *c, tc_view_t *v, const json_t *w, const char *title) {
    const char *repo = json_get_str(w, "repo"), *sha = json_get_str(w, "headSha"), *ref = json_get_str(w, "ref"), *status = json_get_str(w, "status"),
               *note = json_get_str(w, "note");
    const json_t *pid = json_get(w, "pipelineId"), *jobs = json_get_arr(w, "jobs"), *x;
    bool watching = str_eq(json_get_str(w, "state"), "watching");
    strvec_t parts = {0};
    char *id = pid ? xasprintf(" #%lld", (long long)json_get_int(w, "pipelineId", 0)) : xstrdup("");
    char *at = sha && *sha ? xasprintf(" (%.12s)", sha) : xstrdup("");
    strvec_push_own(&parts, xasprintf("pipeline%s on %s%s", id, repo ? repo : "", at));
    forge_head(v, title, &parts, "tool.gl");
    json_t *term = tc_view_term(v);
    strvec_free(&parts);
    free(at), free(id);
    json_set_bool(term, "result", true);
    if (c->is_error) v->tone = "error";
    if (!watching && !json_len(jobs) && !pid) {
        /* no pipeline: the summary text as the card's lines */
        char *raw = tc_result_text(c->content), *text = display_text(raw), *summary = str_trim(text), *lines = output_lines(text);
        if (!v->tone) v->tone = "warning";
        v->preview = tc_preview_lines(COLLAPSED_LINES);
        tui_node_t *n = tc_spans_node(tc_spans(*summary ? summary : "No pipelines found.", c->is_error ? "error" : "muted"), "word");
        tc_term_text(v, n, *lines ? xstrdup(lines) : NULL);
        tc_view_add(v, n);
        free(lines), free(summary), free(text), free(raw);
        return;
    }
    json_t *run = json_obj(), *list = json_arr(), *logs = json_arr(), *runs = json_arr();
    char *name = ref ? xasprintf("%s \xc2\xb7 %s", ref, status ? status : "unknown") : xstrdup(status ? status : "pipeline");
    json_set(run, "id", json_int(pid ? json_get_int(w, "pipelineId", 0) : 0));
    json_set(run, "name", json_str_own(tc_sanitize_line(name)));
    free(name);
    json_arr_foreach(jobs, i, x) {
        json_t *o = json_obj();
        char *n = tc_sanitize_line(json_get_str(x, "name") ? json_get_str(x, "name") : ""), *d = seconds(json_get(x, "durationSeconds"));
        json_set(o, "id", json_get(x, "id") ? json_clone(json_get(x, "id")) : json_int(0));
        json_set(o, "name", json_str_own(xasprintf("%s%s", n, json_get_bool(x, "allowFailure", false) ? " (allowed to fail)" : "")));
        json_set_str(o, "state", STATE_NAME[pipeline_state(x)]);
        tc_set_str(o, "duration", d);
        json_push(list, o);
        free(d), free(n);
    }
    json_set(run, "jobs", list);
    if (note) {
        char *n = tc_clean_text(note);
        tc_view_add(v, tc_spans_node(tc_spans(n, "muted"), "word"));
        free(n);
    }
    tc_view_add(v, pipeline_section(run, watching && c->partial ? "waiting for pipeline jobs..." : "no jobs reported."));
    json_arr_foreach(json_get_arr(w, "failedLogs"), i, x) {
        const char *stage = json_get_str(x, "stage"), *reason = json_get_str(x, "unavailableReason");
        char *s = stage ? tc_sanitize_line(stage) : NULL;
        long long job = (long long)json_get_int(x, "jobId", 0);
        json_push(logs, failed_log(json_get_str(x, "jobName"), s ? xasprintf("%s #%lld", s, job) : xasprintf("job #%lld", job), x,
                                   reason ? warning_line(reason) : NULL));
        free(s);
    }
    if (json_len(logs)) {
        tc_view_add(v, gitlab_failed(logs));
        json_set(term, "failedLogs", logs);
    } else json_free(logs);
    json_push(runs, run);
    json_set(term, "runs", runs);
}

static bool gitlab_present(const tc_call_t *c, tc_view_t *v) {
    if (!c->label) return tc_default_present(c, v);
    char *op = json_get_str(c->args, "op") ? str_trim(json_get_str(c->args, "op")) : NULL;
    char *title = op_title("GitLab", op, GITLAB_OPS, ARRAY_LEN(GITLAB_OPS));
    bool watching = str_eq(op, "pipeline_watch");
    const json_t *watch = c->has_result ? json_get_obj(c->details, "watch") : NULL;
    if (watch) gitlab_watch(c, v, watch, title);
    else {
        strvec_t parts = {0};
        gitlab_subject(c->args, watching, &parts);
        forge_head(v, title, &parts, "tool.gl");
        strvec_free(&parts);
        if (c->has_result) {
            char *raw = tc_result_text(c->content), *text = c->is_error ? display_text(raw) : tc_replace_tabs(raw);
            text_result(v, text, c->is_error ? xstrdup(text) : blank(text) ? NULL : output_lines(text), c->is_error);
            if (c->is_error) v->preview = tc_preview_lines(COLLAPSED_LINES);
            free(text), free(raw);
        } else if (watching) {
            const char *ref = json_get_str(c->args, "ref");
            wait_text(v, "waiting for pipeline data...", !json_get_str(c->args, "pipeline") && ref && *ref);
        }
    }
    free(title), free(op);
    return true;
}

/* ---------- the look ---------- */

static tui_tc_t state_color(state_t s) {
    return s == SUCCESS ? TUI_TC_SUCCESS : s == RUNNING ? TUI_TC_WARNING : s == FAILURE ? TUI_TC_ERROR : TUI_TC_MUTED;
}

static const char *state_glyph(tui_paint_t *cx, state_t s) {
    return pt_keep(cx, tc_status_icon(s == SUCCESS ? TC_ST_SUCCESS : s == RUNNING ? TC_ST_RUNNING : s == FAILURE ? TC_ST_ERROR : TC_ST_PENDING, -1));
}

static const char *cut(tui_paint_t *cx, const char *s, int w) { return pt_cut(cx, s, MAX(0, w), NULL); }

/* jobLines: the job row (duration on the right), then the folded summary or every step */
static void job_lines(const tc_facts_t *p, const json_t *job, int inner, strvec_t *out) {
    tui_paint_t *cx = p->cx;
    state_t st = state_named(json_get_str(job, "state"));
    tui_tc_t tone = state_color(st);
    const char *glyph = state_glyph(cx, st), *head = pt_fmt(cx, "%s %s", glyph, pt_fg(cx, tone, json_get_str(job, "name")));
    const char *duration = json_get_str(job, "duration"), *summary = json_get_str(job, "summary");
    const json_t *steps = json_get(job, "steps"), *s;
    if (duration) {
        const char *d = pt_fg(cx, tone, duration);
        head = pt_fmt(cx, "%s%*s%s", head, MAX(1, inner - tui_visible_width(head) - tui_visible_width(d)), "", d);
    }
    strvec_push(out, cut(cx, head, inner));
    if (!p->expanded) {
        if (!summary) return;
        const char *lead = pt_fmt(cx, "  %s %s ", pt_fg(cx, TUI_TC_DIM, "\xe2\x86\xb3"), glyph);
        const char *hint = json_len(steps) > 1 ? pt_fmt(cx, " %s", pt_keep(cx, tc_expand_hint())) : "";
        int room = inner - tui_visible_width(lead) - tui_visible_width(hint);
        strvec_push(out, cut(cx, pt_fmt(cx, "%s%s%s", lead, pt_fg(cx, tone, cut(cx, summary, room)), hint), inner));
        return;
    }
    json_arr_foreach(steps, i, s) {
        state_t ss = state_named(json_get_str(s, "state"));
        const char *lead = pt_fmt(cx, "    %s #%s ", state_glyph(cx, ss), json_get_str(s, "number")), *took = json_get_str(s, "duration");
        const char *tail = pt_fmt(cx, "  %s", pt_fg(cx, state_color(ss), json_get_str(s, "status")));
        if (took) tail = pt_fmt(cx, "%s  %s", tail, pt_fg(cx, TUI_TC_MUTED, took));
        int room = inner - tui_visible_width(lead) - tui_visible_width(tail);
        strvec_push(out, cut(cx, pt_fmt(cx, "%s%s%s", lead, pt_fg(cx, state_color(ss), cut(cx, json_get_str(s, "name"), room)), tail), inner));
    }
}

static const char *more_lines(tui_paint_t *cx, const char *indent, size_t hidden, const char *noun) {
    return pt_fmt(cx, "%s%s%s", indent, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, PT_ELLIPSIS " %zu more %s ", hidden, noun)), pt_keep(cx, tc_expand_hint()));
}

static void log_lines(const tc_facts_t *p, const json_t *logs, int inner, strvec_t *out) {
    tui_paint_t *cx = p->cx;
    const char *glyph = state_glyph(cx, FAILURE);
    const json_t *l;
    json_arr_foreach(logs, i, l) {
        const json_t *tail = json_get(l, "tail");
        size_t n = json_len(tail), shown = p->expanded ? n : MIN(n, (size_t)COLLAPSED_LINES);
        strvec_push(out, cut(cx, pt_fmt(cx, "%s %s  %s", glyph, pt_fg(cx, TUI_TC_ERROR, json_get_str(l, "jobName")),
                                        pt_fg(cx, TUI_TC_MUTED, json_get_str(l, "context"))), inner));
        if (!tail) strvec_push(out, pt_fg(cx, TUI_TC_DIM, cut(cx, pt_fmt(cx, "  %s", json_get_str(l, "unavailable")), MAX(8, inner))));
        for (size_t k = n - shown; k < n; k++)
            strvec_push(out, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "  %s", cut(cx, json_sv(json_at(tail, k)), MAX(8, inner - 2)))));
        if (n > shown) strvec_push(out, more_lines(cx, "  ", n - shown, "log lines"));
    }
}

static void call_paint(const tc_facts_t *p, const char *head, tui_block_t *out) {
    tui_paint_t *cx = p->cx;
    const char *subject = tc_term_str(p, "subject");
    bool watch = tc_term_flag(p, "watch");
    if (subject && watch) head = pt_fmt(cx, "%s  %s", head, tc_term_flag(p, "branch") ? pt_tabs(cx, subject) : pt_fg(cx, TUI_TC_MUTED, subject));
    else if (subject) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, cut(cx, pt_tabs(cx, subject), SUBJECT_WIDTH)));
    tc_push_wrapped(&out->rows, head, p->width);
    if (watch) tc_push_wrapped(&out->rows, pt_fg(cx, TUI_TC_DIM, tc_term_str(p, "waitText")), p->width);
}

static void forge_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *subject = tc_term_str(&p, "subject"), *tone = tc_look_str(n, "tone");
    const json_t *runs = tc_look_term(n, "runs"), *logs = tc_look_term(n, "failedLogs"), *r, *job;
    bool failed = str_eq(tone, "error"), result = tc_term_flag(&p, "result");
    const char *title = pt_fg(cx, failed && !p.active ? TUI_TC_ERROR : TUI_TC_ACCENT, tc_term_str(&p, "title")), *glyph;
    if (p.spinner >= 0 && (runs || !result)) glyph = tc_spinner_frame(p.spinner);
    else if (!result) glyph = state_glyph(cx, PENDING);
    else if (failed) glyph = state_glyph(cx, FAILURE);
    else if (str_eq(tone, "warning")) glyph = pt_fg(cx, TUI_TC_WARNING, tc_sym("status.warning"));
    else glyph = pt_fg(cx, TUI_TC_ACCENT, tc_sym(tc_term_str(&p, "icon")));
    const char *head = pt_fmt(cx, "%s %s", glyph, title);
    if (!result) {
        call_paint(&p, head, out);
        return;
    }
    int inner = MAX(0, p.width - 4);
    size_t ns = 1;
    tc_section_t secs[2] = {0};
    strvec_t *body = &secs[0].lines, lines = {0};
    if (runs) {
        json_arr_foreach(runs, i, r) {
            char *id = id_of(r, "id");
            strvec_push(body, cut(cx, pt_fmt(cx, "%s  %s", pt_fg(cx, TUI_TC_ACCENT, json_get_str(r, "name")), pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "#%s", id))), inner));
            json_arr_foreach(json_get(r, "jobs"), k, job) job_lines(&p, job, inner, body);
            free(id);
        }
        if (logs) {
            secs[ns].label = "failed logs";
            log_lines(&p, logs, inner, &secs[ns++].lines);
        }
    } else {
        char *text = tc_body_text(&p), *none = !text && tc_look_count(n) ? tc_node_plain(tc_look_at(n, 0)) : NULL;
        if (text) tc_split_lines(text, &lines);
        free(text);
        if (lines.n <= 1 && !subject) {
            tc_push_wrapped(&out->rows, head, p.width);
            tc_push_wrapped(&out->rows, lines.n ? pt_fg(cx, TUI_TC_MUTED, pt_tabs(cx, lines.v[0])) : pt_fg(cx, TUI_TC_DIM, none ? none : ""), p.width);
            strvec_free(&lines);
            free(none);
            return;
        }
        size_t hidden = !p.expanded && lines.n > COLLAPSED_LINES ? lines.n - COLLAPSED_LINES : 0;
        for (size_t i = 0; i < lines.n - hidden; i++)
            strvec_push(body, cut(cx, pt_fg(cx, failed ? TUI_TC_ERROR : TUI_TC_MUTED, pt_tabs(cx, lines.v[i])), inner));
        if (hidden) strvec_push(body, more_lines(cx, "", hidden, "lines"));
        if (!body->n) strvec_push(body, none ? pt_fg(cx, TUI_TC_DIM, none) : "");
        strvec_free(&lines);
        free(none);
    }
    if (subject) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, pt_tabs(cx, subject)));
    tc_block_t blk = {.header = head, .state = TC_STATE_NONE, .sections = secs, .nsections = ns, .width = p.width, .no_bg = true, .pad_left = -1,
                      .pad_right = -1, .border_slot = failed ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, &out->rows);
    for (size_t i = 0; i < ns; i++) strvec_free(&secs[i].lines);
}

void tc_forge_init(void) {
    static const tc_presenter_t GITHUB = {.present = github_present}, GITLAB = {.present = gitlab_present};
    static const tc_look_t LOOK = {.paint = forge_paint, .margin = true, .animated = true};
    tc_presenter_define("github", &GITHUB);
    tc_presenter_define("gitlab", &GITLAB);
    tc_look_define("github", &LOOK);
}
