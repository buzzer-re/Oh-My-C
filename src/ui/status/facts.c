/* facts.c - the session as the status line shows it: one snapshot of plain data (port of omp ui/status/facts.ts and of
 * modes/interactive/status-line.ts, which fills it), the turn's clock and the timers that keep the bar up to date. */
#include "ui/status/status.h"

#include "coding/agents.h"
#include "coding/compaction.h"
#include "coding/goal.h"
#include "coding/loop.h"
#include "coding/modelctl.h"
#include "config/auth.h"
#include "config/settings.h"
#include "tools/jobs.h"
#include "tui/motion.h"
#include "tui/native/backend.h"

/* ---------- the working turn (markActivityStart, markActivityEnd) ---------- */

static struct {
    int64_t active_ms, started; /* turn meter: time_spent, the brand's timer */
    int timer;                  /* repaints cells while the turn runs */
} g_turn;

/* #tickIntervalMs: shimmer drives a 30 Hz repaint; otherwise the glyph's period, or once a second for a static spinner */
static int turn_period(void) {
    if (tui_shimmer_mode() != TUI_SHIMMER_DISABLED) return 33;
    return tui_spinner_animated() ? tui_spinner_interval() : 1000;
}

static void render_cb(void *ud) { tui_request_render(((ui_t *)ud)->tui); }

static void turn_tick(void *ud);

/* The brand's spinner and timer in cells move only when they are drawn again; a Tern terminal runs its own clocks. */
static void turn_timer_sync(ui_t *u) {
    bool needs = g_turn.started && !tui_native_rendering();
    if (needs && !g_turn.timer) g_turn.timer = tui_add_clock_timer(u->tui, turn_period, turn_tick, u);
    else if (!needs && g_turn.timer) {
        tui_remove_timer(u->tui, g_turn.timer);
        g_turn.timer = 0;
    }
}

static void turn_tick(void *ud) {
    turn_timer_sync(ud); /* started while another program had the terminal, it ends once Tern draws again */
    render_cb(ud);
}

void ui_chrome_turn(ui_t *u, bool active) {
    if (active) {
        if (g_turn.started) return;
        g_turn.started = mono_ms();
    } else {
        if (!g_turn.started) return;
        g_turn.active_ms += MAX(0, mono_ms() - g_turn.started);
        g_turn.started = 0;
    }
    turn_timer_sync(u);
    tui_request_render(u->tui);
}

static bool g_recording;
void ui_status_set_recording(bool on) { g_recording = on; }

/* setAwaitingAnswer: the turn waits on an ask the user hasn't answered; the brand's spinner turns into a question mark */
static bool g_awaiting_answer;
void ui_status_set_awaiting_answer(ui_t *u, bool awaiting) {
    if (g_awaiting_answer == awaiting) return;
    g_awaiting_answer = awaiting;
    if (u && u->tui) tui_request_render(u->tui);
}

/* ---------- waking up ---------- */

static int g_clock_timer; /* #syncClock: 1 s repaints while the bar shows a clock (time, a running time_spent, a /loop deadline) */
static int g_wake_timer;
static int64_t g_wake_at;

/* #syncClock: run the clock while a segment reads it, also with nothing else repainting the idle screen; checked on
 * every bar render, so a mode change (a duration-limited /loop starting or ending) or a settings preview syncs it */
void status_clock_sync(ui_t *u, const status_settings_t *s) {
    if (!u->tui) return;
    bool needs = !tui_native_rendering() &&
                 (status_shows(s, "time") || (status_shows(s, "time_spent") && g_turn.started) ||
                  (u->loop && u->loop->enabled && u->loop->limit.kind == LOOP_LIMIT_DURATION));
    if (needs && !g_clock_timer) g_clock_timer = tui_add_timer(u->tui, 1000, true, render_cb, u);
    else if (!needs && g_clock_timer) {
        tui_remove_timer(u->tui, g_clock_timer);
        g_clock_timer = 0;
    }
}

static void wake_cb(void *ud) {
    g_wake_timer = 0;
    g_wake_at = 0;
    render_cb(ud);
}

void status_wake_at(ui_t *u, int64_t at) {
    int64_t now = now_ms();
    if (!u->tui || at <= now || (g_wake_timer && g_wake_at <= at)) return;
    if (g_wake_timer) tui_remove_timer(u->tui, g_wake_timer);
    g_wake_at = at;
    g_wake_timer = tui_add_timer(u->tui, (int)MIN(at - now, (int64_t)86400000), false, wake_cb, u);
}

void ui_chrome_renderer_changed(ui_t *u) {
    turn_timer_sync(u);
    if (g_clock_timer) { /* the next bar drawn in cells starts it again */
        tui_remove_timer(u->tui, g_clock_timer);
        g_clock_timer = 0;
    }
}

/* ---------- counts ---------- */

/* runningBackgroundJobCount: running jobs of the viewed session outside the subagent badge (a task job counts only
 * until its agent shows as running) */
size_t ui_background_job_count(ui_t *u) {
    app_t *a = ui_view_app(u);
    if (!a || !a->env || !a->env->jobs) return 0;
    /* every running job of the viewed session's tree (its subagents' managers too: omp shares one manager) */
    json_t *snap = agents_job_tree(a, 0), *running = agents_running(), *j;
    size_t n = 0;
    json_arr_foreach(json_get_arr(snap, "running"), i, j) {
        const char *aid = json_get_str(j, "agentId");
        bool badge = false;
        json_t *r;
        json_arr_foreach(running, k, r) if (str_eq(json_get_str(r, "id"), aid) && str_eq(json_get_str(j, "type"), "task")) badge = true;
        if (!badge) n++;
    }
    json_free(snap);
    json_free(running);
    return n;
}

/* SessionManager.getTreePosition, memoized while the session's entries and leaf stay the same (the walk is linear in
 * the session) */
static bool tree_position(const session_t *s, session_tree_pos_t *out) {
    static struct {
        const session_t *s;
        size_t n;
        char *leaf;
        bool ok;
        session_tree_pos_t pos;
    } memo;
    if (!s) return false;
    session_lock(s);
    size_t n = json_len(s->entries);
    if (memo.s != s || memo.n != n || !str_eq(memo.leaf, s->leaf_id)) {
        free(memo.leaf);
        memo.s = s;
        memo.n = n;
        memo.leaf = s->leaf_id ? xstrdup(s->leaf_id) : NULL;
        memo.ok = session_tree_position(s, &memo.pos);
    }
    session_unlock(s);
    *out = memo.pos;
    return memo.ok;
}

/* The session's token counts as the terminal's bar has always shown them: of the messages the agent holds. Summed again only when
 * those changed. */
static void message_tokens(app_t *a, status_facts_t *f) {
    static struct {
        const agent_t *agent;
        size_t n;
        const json_t *last;
        double input, output, cache_read, cache_write;
    } memo;
    pthread_mutex_lock(&a->agent->mu);
    size_t n = json_len(a->agent->messages);
    const json_t *last = n ? json_at(a->agent->messages, n - 1) : NULL;
    pthread_mutex_unlock(&a->agent->mu);
    if (memo.agent != a->agent || memo.n != n || memo.last != last) {
        json_t *st = app_stats(a);
        memo.agent = a->agent, memo.n = n, memo.last = last;
        memo.input = json_get_num(st, "input", 0), memo.output = json_get_num(st, "output", 0);
        memo.cache_read = json_get_num(st, "cacheRead", 0), memo.cache_write = json_get_num(st, "cacheWrite", 0);
        json_free(st);
    }
    f->usage.input = memo.input, f->usage.output = memo.output;
    f->usage.cache_read = memo.cache_read, f->usage.cache_write = memo.cache_write;
}

/* The same as omp counts them (SessionManager.getUsageStatistics): of everything the session recorded, requests beside the
 * conversation and finished `task` calls included. Entries are only ever added, so each is read once. */
static void session_tokens(const session_t *s, status_facts_t *f) {
    static struct {
        const session_t *s;
        char *id;
        size_t n;
        double input, output, cache_read, cache_write;
    } memo;
    if (!s) return;
    session_lock(s);
    size_t n = json_len(s->entries);
    if (memo.s != s || memo.n > n || !str_eq(memo.id, session_id(s))) {
        free(memo.id);
        memset(&memo, 0, sizeof memo);
        memo.s = s;
        memo.id = xstrdup(session_id(s));
    }
    for (; memo.n < n; memo.n++) {
        const json_t *e = json_at(s->entries, memo.n), *m = json_get_obj(e, "message"), *u = NULL;
        const char *type = json_get_str(e, "type"), *role = json_get_str(m, "role");
        if (str_eq(type, "model_usage")) u = json_get_obj(e, "usage");
        else if (str_eq(type, "message") && str_eq(role, "assistant")) u = json_get_obj(m, "usage");
        else if (str_eq(type, "message") && str_eq(role, "toolResult") && str_eq(json_get_str(m, "toolName"), "task"))
            u = json_get_obj(json_get_obj(m, "details"), "usage");
        memo.input += json_get_num(u, "input", 0), memo.output += json_get_num(u, "output", 0);
        memo.cache_read += json_get_num(u, "cacheRead", 0), memo.cache_write += json_get_num(u, "cacheWrite", 0);
    }
    session_unlock(s);
    f->usage.input = memo.input, f->usage.output = memo.output;
    f->usage.cache_read = memo.cache_read, f->usage.cache_write = memo.cache_write;
}

/* what requests beside the conversation (a prediction, a title) cost that the next turn will charge to the session */
static double uncharged_cost(app_t *a) {
    double sum = 0;
    json_t *e;
    pthread_mutex_lock(&a->mu);
    json_arr_foreach(a->side_usage, i, e) sum += json_get_num(e, "cost", 0);
    pthread_mutex_unlock(&a->mu);
    return sum;
}

/* isUsingSubscription: the provider's stored credential is a plan's login */
static bool uses_subscription(const ai_model_t *m) {
    if (!m || !m->provider) return false;
    json_t *cred = auth_get_credential_raw(m->provider);
    bool r = str_eq(json_get_str(cred, "type"), "oauth");
    json_free(cred);
    return r;
}

/* ---------- the snapshot ---------- */

static void checkout_facts(const app_t *a, const status_settings_t *s, status_facts_t *f) {
    static bool homed; /* the terminal reads and shows the checkout itself (Tern's `checkout` event) */
    bool now_homed = tui_native_checkout_shown();
    if (homed && !now_homed) status_vcs_invalidate();
    homed = now_homed;
    if (homed) return;
    bool git = (status_shows(s, "git") || status_shows(s, "pr")) && settings_bool("git.enabled", true);
    bool path = status_shows(s, "path") && json_get_bool(json_get(s->opts, "path"), "stripWorkPrefix", true);
    if (!git && !path) return;
    status_git_head(a->cwd, &f->git.branch, &f->worktree);
    if (!git) {
        free(f->git.branch);
        f->git.branch = NULL;
    } else if (f->git.branch) {
        f->git.known = status_git_counts(a->cwd, &f->git.staged, &f->git.unstaged, &f->git.untracked);
    }
}

void status_facts(ui_t *u, const status_settings_t *s, status_facts_t *f) {
    app_t *a = ui_view_app(u);
    bool native = tui_native_rendering();
    *f = (status_facts_t){
        .model = a->model,
        .effort = a->thinking,
        .auto_thinking = a->auto_thinking,
        .auto_resolved = a->auto_resolved,
        .advisor = !a->advisor_enabled ? STATUS_ADVISOR_NONE : a->advisor ? STATUS_ADVISOR_RUNNING : STATUS_ADVISOR_IDLE,
        .focused_agent = u->focus_id,
        .usage.cost = a->total_cost + (native ? uncharged_cost(a) : 0), /* the terminal's bar follows the charges */
        .usage.subagent_cost = a->subagent_cost,
        .subscription = uses_subscription(a->model),
        .speculation = cmp_speculation(a),
        .cwd = a->cwd,
        .now = now_ms(),
        .plan = a->plan_mode,
        .goal = app_goal(a),
        .goal_budget = settings_bool("goal.statusInFooter", true),
        .loop = u->loop && u->loop->enabled ? u->loop : NULL,
        .recording = g_recording,
        .active_ms = g_turn.active_ms + (g_turn.started ? MAX(0, mono_ms() - g_turn.started) : 0),
        .turn_started = g_turn.started,
        .awaiting_answer = g_awaiting_answer,
        .hooks = ui_hook_statuses(),
    };
    /* facts.fastTier: Ultrafast draws the rocket */
    if (app_fast_mode_active(a)) f->fast_tier = str_eq(app_effective_service_tier(a, a->model), "ultrafast") ? "ultrafast" : "priority";
    f->slow_label = app_anthropic_slow_label(a); /* wrap-up allowance or low priority */
    const char *title = ui_session_title(u);     /* the main session's, also while a subagent is viewed */
    if (title && *title) f->session_name = title;
    if (a->session) {
        f->session_id = session_id(a->session);
        f->pinned = session_pin_cached(f->session_id);
        /* a fork or branch counts from zero and shows what its copy held (omp 7ec130f963) */
        const json_t *held = a->session->header ? json_get_obj(a->session->header, "forkBaseline") : NULL;
        if (held) {
            f->forked = true;
            f->fork_own = MAX(0, json_get_num(held, "own", 0));
            f->fork_subagents = MAX(0, json_get_num(held, "subagents", 0));
        }
    }
    if (u->editor) {
        char *draft = tui_editor_get_text(u->editor);
        f->draft = ui_draft_mode(draft, &f->draft_excluded, NULL, NULL);
        free(draft);
    }
    status_context(a, f);
    checkout_facts(a, s, f);
    static const char *const COUNTED[] = {"token_in", "token_out", "token_total", "cache_read", "cache_write"};
    for (size_t i = 0; i < ARRAY_LEN(COUNTED); i++)
        if (status_shows(s, COUNTED[i])) {
            if (native) session_tokens(a->session, f);
            else message_tokens(a, f);
            break;
        }
    if (status_shows(s, "cache_hit") && a->session) {
        /* the session's own assistant turns in the active window, so side requests, subagent rollups and history
         * before a compaction do not skew current cache health (omp cfe964d2ab) */
        session_assistant_cache_usage(a->session, &f->usage.agent_input, &f->usage.agent_cache_read, &f->usage.agent_cache_write);
    }
    /* none while a subagent is focused: /tree acts on main */
    if (status_shows(s, "tree") && !f->focused_agent) f->has_tree = tree_position(a->session, &f->tree);
    if (status_shows(s, "cache")) {
        f->has_cache = cachewarm_status(a, f->now, f->context.tokens, &f->cache);
        /* #syncCacheExpiryTimer: nothing else repaints as a warm entry expires */
        if (f->has_cache && !f->cache.cold && f->cache.expires_at >= 0) status_wake_at(u, f->cache.expires_at);
    }
}

void status_facts_free(status_facts_t *f) {
    free(f->slow_label), free(f->worktree), free(f->git.branch);
    if (f->has_cache) cache_status_free(&f->cache);
}
