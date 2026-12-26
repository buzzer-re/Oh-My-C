/* pills.c - the HUD pills (port of omp ui/dock/pills.tsx), native only: a counter of the running agents and one of the background
 * jobs, whose clicks open the agent hub and the job list. A Tern with a tray shows neither: the row is hidden there. omc's jobs
 * draw no widgets, so the jobs have no figure, spark or hover card. */
#include "ui/dock/dock.h"
#include "ui/overlays/jobs.h"

#include "coding/agents.h"
#include "config/settings.h"
#include "tui/native/backend.h"

static void open_agents(void *ud) { ui_agent_hub_open(ud, false, false, false); }
static void open_jobs(void *ud) { ui_jobs_sheet(ud, NULL); }

static bool on_pills(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    bool agents = dock_click(ev, "agents.open"), jobs = dock_click(ev, "jobs.open");
    if (agents || jobs) tui_post(u->tui, agents ? open_agents : open_jobs, u);
    return agents || jobs;
}

/* `count` 0: the icon alone */
static void segment(tui_node_t *pill, const char *key, const char *icon, const char *tone, const char *label, const char *hint, const char *act, size_t count) {
    tui_node_t *seg = msg_node(pill, "row", key, "omp.hud.seg");
    tui_node_set_str(seg, "gap", "xs");
    tui_node_set_str(seg, "align", "center");
    tui_node_set(seg, "title", json_str_own(xasprintf("%s  %s", label, hint)));
    tui_node_set_str(seg, "aria", label);
    msg_click(seg, act);
    tui_node_set_str(msg_icon(seg, "icon", NULL, icon), "tone", tone);
    if (!count) return;
    char n[24];
    snprintf(n, sizeof n, "%zu", count);
    tui_node_set_str(msg_spans(seg, "count", NULL, msg_span(NULL, n, "num")), "wrap", "none");
}

static tui_node_t *pills_describe(tui_component_t *c) {
    ui_t *u = c->user;
    if (!tui_native_rendering()) return tui_describe_nothing();
    tui_node_t *n = msg_node(NULL, "row", NULL, "omp.hud");
    tui_node_set_str(n, "justify", "end");
    size_t running = 0, listed = 0, jobs = 0;
    if (!tui_native_feature("tray")) {
        if (!str_eq(settings_str("display.pinnedAgents", "collapsed"), "off")) agents_counts(&running, &listed);
        jobs = ui_background_job_count(u);
    }
    if (!running && !listed && !jobs) {
        tui_node_set_bool(n, "hidden", true);
        return n;
    }
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_pills, .ud = u});
    tui_node_t *pill = msg_node(n, "row", "running", "omp.hud.pill");
    tui_node_set_str(pill, "align", "center");
    if (running || listed) {
        char *left = tui_key_hint_in("left", "unicode", omc_platform_darwin()), *hint = xasprintf("%s%s", left, left);
        char *label = running ? xasprintf("%zu agent%s running", running, running == 1 ? "" : "s")
                              : xasprintf("No agents running \xc2\xb7 %zu in this session", listed);
        segment(pill, "agents", "users", running ? "accent" : "muted", label, hint, "agents.open", running);
        free(label), free(hint), free(left);
    }
    if (jobs) {
        char *label = xasprintf("%zu job%s running", jobs, jobs == 1 ? "" : "s");
        segment(pill, "jobs", "job", "warning", label, "/jobs", "jobs.open", jobs);
        free(label);
    }
    return n;
}

static const tui_component_vt PILLS_VT = {"hud-pills", NULL, NULL, NULL, NULL};

tui_component_t *dock_pills_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &PILLS_VT);
    c->describe = pills_describe;
    c->user = u;
    return c;
}
