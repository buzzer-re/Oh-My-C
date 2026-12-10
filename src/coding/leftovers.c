/* leftovers.c - the leftover-process tracker of a session (see leftovers.h) */
#include "leftovers.h"

#include "agent/agent.h"
#include "config/settings.h"
#include "config/usage.h"
#include "prompt/template.h"
#include "session/session.h"
#include "tools/jobs.h"
#include "tools/leftover.h"
#include "tools/services.h"
#include "tools/shell.h"
#include "tools/toolcmd.h"

/* Leftover roots of the session: tagged processes and the persistent shell's descendants, minus omc's shells, what a
 * running command started, the services' processes and the trees running shell jobs watch (#listOutsideJobs). -1
 * when there is nothing safe to act on. */
static int list_leftovers(app_t *a, leftovers_t *out) {
    memset(out, 0, sizeof *out);
    const char *sid = a->session ? session_id(a->session) : NULL;
    if (!sid || !*sid || !a->env) return 0;
    int64_t held = shell_pid(a->env->shell);
    size_t nshells = 0;
    leftover_shell_t *shells = shell_live_list(&nshells);
    /* services started by the bash tool or adopted with `o2ctl services add` are supervised: never leftovers */
    VEC(int64_t) excluded = {0};
    json_t *units = services_list(a->cwd), *u;
    json_arr_foreach(units, i, u) if (json_get_int(u, "pid", 0) > 0) vec_push(&excluded, json_get_int(u, "pid", 0));
    json_free(units);
    size_t njob = 0;
    int64_t *jobpids = jobs_shell_child_pids(a->env->jobs, &njob);
    for (size_t i = 0; i < njob; i++) vec_push(&excluded, jobpids[i]);
    free(jobpids);
    int rc = leftover_list(sid, &held, held > 0, shells, nshells, excluded.v, excluded.n, out);
    vec_free(&excluded);
    free(shells);
    return rc;
}

bool leftovers_remind(app_t *a) {
    /* only an interactive host's main agent scans */
    if (a->opts.subagent || !tools_interactive_lifecycle()) return false;
    leftovers_t l;
    if (list_leftovers(a, &l) != 0 || !l.n) {
        leftovers_free(&l);
        return false;
    }
    /* a running job's daemons can escape its tree, so what started since the oldest running bash job began waits until
     * the jobs end; the job ids of the processes jobs watched */
    json_t *snap = a->env->jobs ? jobs_snapshot(a->env->jobs) : json_arr(), *x;
    int64_t now = ptab_now_ms(), shift = now_ms() - now, settled_before = INT64_MAX;
    json_arr_foreach(snap, i, x) {
        if (str_eq(json_get_str(x, "type"), "bash") && str_eq(json_get_str(x, "status"), "running"))
            settled_before = MIN(settled_before, json_get_int(x, "startedAt", 0));
    }
    json_t *procs = json_arr();
    for (size_t i = 0; i < l.n; i++) {
        if (l.v[i].started_at + shift > settled_before) continue;
        char *key = xasprintf("%lld:%lld", (long long)l.v[i].pid, (long long)l.v[i].started_at);
        if (strvec_contains(&a->leftover_reported, key)) {
            free(key);
            continue;
        }
        strvec_push_own(&a->leftover_reported, key);
        json_t *p = json_obj();
        json_set_int(p, "pid", l.v[i].pid);
        json_arr_foreach(snap, k, x) if (json_get_int(x, "pid", 0) == l.v[i].pid) json_set_str(p, "jobId", json_get_str(x, "id"));
        json_set_str(p, "kind", l.v[i].nohup ? "nohup" : "&");
        char *age = usage_fmt_duration((double)MAX(0, now - l.v[i].started_at));
        json_set_str(p, "age", age);
        free(age);
        json_set_str(p, "command", l.v[i].command);
        json_push(procs, p);
    }
    json_free(snap);
    leftovers_free(&l);
    size_t fresh = json_len(procs);
    if (!fresh) {
        json_free(procs);
        return false;
    }
    json_t *ctx = json_obj();
    json_set_int(ctx, "count", (int64_t)fresh);
    json_set_bool(ctx, "plural", fresh != 1);
    json_set(ctx, "processes", procs);
    /* `o2ctl services add` is offered only where services can be managed (omp #21583, c1bd7059c0) */
    json_set_bool(ctx, "servicesEnabled", toolcmd_o2ctl_available());
    char *text = prompt_render("coding-agent/prompts/system/leftover-processes.md", ctx);
    json_free(ctx);
    LOGD("leftover processes: sending reminder (%zu)", fresh);
    json_t *m = msg_developer_text(text);
    free(text);
    json_set_str(m, "attribution", "agent");
    if (a->session) session_append_message(a->session, m);
    agent_append_message(a->agent, m);
    return true;
}

void leftovers_reap(app_t *a) {
    if (!tools_interactive_lifecycle()) return;
    /* ShellJobController.terminate: the session's shell jobs end first, then what nothing tracks, `nohup` included */
    if (a->env) jobs_terminate_shell_children(a->env->jobs, 5000);
    leftovers_t l;
    if (list_leftovers(a, &l) == 0 && l.n) {
        size_t killed = leftover_kill(&l);
        if (killed) LOGD("leftover processes: reaped %zu at session end", killed);
    }
    leftovers_free(&l);
}
