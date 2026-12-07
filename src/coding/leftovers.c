/* leftovers.c - the leftover-process tracker of a session (see leftovers.h) */
#include "leftovers.h"

#include "agent/agent.h"
#include "config/settings.h"
#include "config/usage.h"
#include "prompt/template.h"
#include "session/session.h"
#include "tools/leftover.h"
#include "tools/services.h"
#include "tools/shell.h"

/* Leftover roots of the session: tagged processes and the persistent shell's descendants, minus omc's shells, what a
 * running command started and the services' processes. -1 when there is nothing safe to act on. */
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
    int rc = leftover_list(sid, &held, held > 0, shells, nshells, excluded.v, excluded.n, out);
    vec_free(&excluded);
    free(shells);
    return rc;
}

bool leftovers_remind(app_t *a) {
    if (a->opts.subagent || !settings_bool("bash.reapBackground", true)) return false;
    leftovers_t l;
    if (list_leftovers(a, &l) != 0 || !l.n) {
        leftovers_free(&l);
        return false;
    }
    json_t *procs = json_arr();
    bool amp = false, nohup = false;
    int64_t now = ptab_now_ms();
    for (size_t i = 0; i < l.n; i++) {
        char *key = xasprintf("%lld:%lld", (long long)l.v[i].pid, (long long)l.v[i].started_at);
        if (strvec_contains(&a->leftover_reported, key)) {
            free(key);
            continue;
        }
        strvec_push_own(&a->leftover_reported, key);
        json_t *p = json_obj();
        json_set_int(p, "pid", l.v[i].pid);
        json_set_str(p, "kind", l.v[i].nohup ? "nohup" : "&");
        char *age = usage_fmt_duration((double)MAX(0, now - l.v[i].started_at));
        json_set_str(p, "age", age);
        free(age);
        json_set_str(p, "command", l.v[i].command);
        json_push(procs, p);
        if (l.v[i].nohup) nohup = true;
        else amp = true;
    }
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
    json_set_bool(ctx, "hasAmpersand", amp);
    json_set_bool(ctx, "hasNohup", nohup);
    /* `o2ctl services add` is offered only while services can launch (omp #21583) */
    json_set_bool(ctx, "servicesEnabled", settings_bool("launch.enabled", true));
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
    if (!settings_bool("bash.reapBackground", true)) return;
    leftovers_t l;
    if (list_leftovers(a, &l) == 0 && l.n) {
        size_t killed = leftover_kill(&l);
        if (killed) LOGD("leftover processes: reaped %zu at session end", killed);
    }
    leftovers_free(&l);
}
