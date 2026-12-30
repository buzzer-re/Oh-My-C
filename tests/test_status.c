/* test_status.c - the status line: every segment's terminal look against tests/fixtures/chrome/status.txt (its bytes, escapes
 * written as `\e`; `test_status record` writes it), the segments' views and the composer's facts for a Tern terminal. */
#include "coding/app.h"
#include "coding/goal.h"
#include "config/settings.h"
#include "core/fs.h"
#include "core/proc.h"
#include "session/session.h"
#include "tui/symbols.h"
#include "ui/status/status.h"

#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
            fprintf(stderr, __VA_ARGS__);                                      \
            fputc('\n', stderr);                                               \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static ai_model_t g_model;
static ui_t *g_u;
static sb_t g_rows;

static void set(const char *path, const char *json) { settings_set_runtime(path, json ? json_parse_str(json) : NULL); }

static ui_t *make_ui(const char *cwd) {
    app_t *a = xcalloc(1, sizeof *a);
    a->agent = agent_new();
    a->session = session_in_memory(cwd);
    a->cwd = xstrdup(cwd);
    a->auto_resolved = a->effort_ceiling = -1;
    a->env = xcalloc(1, sizeof *a->env);
    pthread_mutex_init(&a->tier_mu, NULL);
    g_model = (ai_model_t){.provider = "mock", .id = "mock-1", .name = "Mock One", .context_window = 100000, .reasoning = true};
    a->model = &g_model;
    a->thinking = EFFORT_HIGH;
    agent_set_system_prompt(a->agent, "You are a helper.");
    ui_t *u = xcalloc(1, sizeof *u);
    g_ui = u;
    u->app = a;
    int pfd[2];
    if (pipe(pfd) != 0) exit(1);
    u->tui = tui_new(tui_term_new(-1, pfd[1]));
    u->editor = tui_editor_new();
    ui_chrome_setup(u);
    tui_set_focus(u->tui, &u->editor->base);
    return u;
}

/* ---------- the terminal's rows ---------- */

static void row(const char *state, const char *layout, int width) {
    char *s = ui_status_render(g_u, width, layout);
    sb_appendf(&g_rows, "%s/%s/%d ", state, layout, width);
    for (const char *p = s; *p; p++) {
        if (*p == '\x1b') sb_append(&g_rows, "\\e");
        else sb_putc(&g_rows, *p);
    }
    sb_putc(&g_rows, '\n');
    free(s);
}

static void rows(const char *state) {
    row(state, "box", 200);
    row(state, "band", 90);
    row(state, "plain-full", 60);
    row(state, "plain-left", 200);
    row(state, "plain-right", 120);
}

static void all_segments(void) {
    set("statusLine.preset", "\"custom\"");
    set("statusLine.leftSegments", "[\"pi\",\"vim\",\"model\",\"mode\",\"collab\",\"stream\",\"path\",\"git\",\"pr\",\"tree\"]");
    set("statusLine.rightSegments", "[\"session_name\",\"subagents\",\"cache_hit\",\"token_in\",\"token_out\",\"token_total\",\"token_rate\","
                                    "\"cache_read\",\"cache_write\",\"cache\",\"usage\",\"cost\",\"context_pct\",\"context_total\",\"status\"]");
}

static void only(const char *left) {
    set("statusLine.preset", "\"custom\"");
    set("statusLine.leftSegments", left);
    set("statusLine.rightSegments", "[]");
}

static void title(const char *t) {
    session_t *s = g_u->app->session;
    free(s->title);
    s->title = t ? xstrdup(t) : NULL;
}

static void message(const char *json) {
    pthread_mutex_lock(&g_u->app->agent->mu);
    json_push(g_u->app->agent->messages, json_parse_str(json));
    pthread_mutex_unlock(&g_u->app->agent->mu);
}

static void used(int64_t tokens) {
    char *m = xasprintf("{\"role\":\"assistant\",\"stopReason\":\"stop\",\"timestamp\":2,\"content\":[],"
                        "\"usage\":{\"input\":%lld,\"output\":1234,\"cacheRead\":2000,\"cacheWrite\":300}}", (long long)(tokens - 2300));
    message(m);
    free(m);
}

static void model_rows(const char *name) {
    static const char *const SYMBOLS[] = {"unicode", "nerd", "ascii"};
    for (int compact = 1; compact >= 0; compact--) {
        set("statusLine.compactThinkingLevel", compact ? "true" : "false");
        for (size_t i = 0; i < ARRAY_LEN(SYMBOLS); i++) {
            tui_sym_set_preset(SYMBOLS[i]);
            char *state = xasprintf("%s-%s-%s", name, compact ? "compact" : "suffix", SYMBOLS[i]);
            row(state, "plain-left", 200);
            free(state);
        }
    }
    tui_sym_set_preset("unicode");
    set("statusLine.compactThinkingLevel", NULL);
}

static void wait_git(const char *what) {
    for (int i = 0; i < 300; i++) { /* the reads run on threads of their own */
        char *s = ui_status_render(g_u, 300, "plain-left");
        bool there = strstr(s, what) != NULL;
        free(s);
        if (there) return;
        usleep(20000);
    }
    CHECK(false, "git facts did not arrive: %s", what);
}

static bool git(const char *dir, const char *script) {
    const char *argv[] = {"sh", "-c", script, NULL};
    char *out = proc_capture(argv, dir, 20000);
    bool ok = out && strstr(out, "done");
    free(out);
    return ok;
}

static void terminal_rows(const char *repo) {
    app_t *a = g_u->app;
    static const char *const PRESETS[] = {"default", "minimal", "compact", "ascii", "custom"};
    static const char *const SYMBOLS[] = {"unicode", "nerd", "ascii"};
    static const char *const SEPARATORS[] = {"powerline", "powerline-thin", "slash", "pipe", "block", "none", "ascii"};
    static const char *const LAYOUTS[] = {"box", "band", "plain-full", "plain-left", "plain-right"};
    wait_git("?1");
    rows("fresh");
    title("Fix the parser");
    a->total_cost = 0.42;
    used(12345);
    for (size_t p = 0; p < ARRAY_LEN(PRESETS); p++) {
        char *json = xasprintf("\"%s\"", PRESETS[p]);
        set("statusLine.preset", json);
        free(json);
        for (size_t y = 0; y < ARRAY_LEN(SYMBOLS); y++) {
            tui_sym_set_preset(SYMBOLS[y]);
            char *state = xasprintf("%s-%s", PRESETS[p], SYMBOLS[y]);
            for (size_t l = 0; l < ARRAY_LEN(LAYOUTS); l++) row(state, LAYOUTS[l], 200), row(state, LAYOUTS[l], 90), row(state, LAYOUTS[l], 44);
            free(state);
        }
        tui_sym_set_preset("unicode");
    }
    all_segments();
    rows("all");
    for (size_t i = 0; i < ARRAY_LEN(SEPARATORS); i++) {
        char *json = xasprintf("\"%s\"", SEPARATORS[i]), *state = xasprintf("sep-%s", SEPARATORS[i]);
        set("statusLine.separator", json);
        rows(state);
        free(json), free(state);
    }
    set("statusLine.separator", NULL);
    set("statusLine.transparent", "true"), rows("transparent"), set("statusLine.transparent", NULL);
    set("statusLine.sessionAccent", "false"), rows("no-accent"), set("statusLine.sessionAccent", NULL);
    static const char *const LINES[] = {"off", "percentage", "annotated"};
    for (size_t i = 0; i < ARRAY_LEN(LINES); i++) {
        char *json = xasprintf("\"%s\"", LINES[i]);
        set("statusLine.contextLine", json);
        rows(LINES[i]);
        free(json);
    }
    set("statusLine.contextLine", NULL);
    for (int w = 200; w > 0; w -= 9) row("narrow", "box", w), row("narrow", "plain-full", w);
    /* how full the context is */
    static const int64_t USED[] = {3000, 49999, 50000, 70000, 90000, 123456};
    for (size_t i = 0; i < ARRAY_LEN(USED); i++) {
        used(USED[i]);
        char *state = xasprintf("used-%lld", (long long)USED[i]);
        rows(state);
        free(state);
    }
    used(12345);
    set("compaction.enabled", "false"), rows("no-compaction"), set("compaction.enabled", NULL);
    g_model.context_window = 0, rows("no-window"), g_model.context_window = 1000000, rows("million"), g_model.context_window = 100000;
    /* the brand's place */
    static const char *const DRAFTS[] = {"!ls", "!!ls", "$ 1+1", "$$ 1+1", "?why", ""};
    only("[\"pi\",\"model\"]");
    for (size_t i = 0; i < ARRAY_LEN(DRAFTS); i++) {
        tui_editor_set_text(g_u->editor, DRAFTS[i]);
        row(DRAFTS[i], "plain-left", 200);
    }
    only("[\"model\"]");
    tui_editor_set_text(g_u->editor, "!!ls"), row("draft-leads", "band", 90), tui_editor_set_text(g_u->editor, "");
    only("[\"pi\",\"stream\",\"model\"]");
    g_u->focus_id = "Scout", rows("focus"), g_u->focus_id = NULL;
    ui_status_set_recording(true), row("recording", "plain-left", 200), ui_status_set_recording(false);
    /* model */
    only("[\"model\"]");
    model_rows("high");
    a->thinking = EFFORT_OFF, model_rows("off");
    a->auto_thinking = true, model_rows("auto");
    a->auto_resolved = EFFORT_MEDIUM, model_rows("auto-medium");
    a->auto_resolved = EFFORT_OFF, model_rows("auto-off");
    a->auto_thinking = false, a->auto_resolved = -1, a->thinking = EFFORT_HIGH;
    a->advisor_enabled = true, model_rows("advisor-idle");
    a->advisor = (struct advisor *)a, model_rows("advisor"), a->advisor = NULL;
    a->advisor_enabled = false;
    g_model.provider = "openai", g_model.api = "openai-responses", g_model.id = "gpt-5.4";
    a->tiers.openai = "priority", model_rows("fast"), a->tiers.openai = NULL;
    title(NULL), model_rows("untitled"), title("Fix the parser");
    set("statusLine.segmentOptions", "{\"model\":{\"display\":\"full\",\"showProvider\":true,\"maxLength\":14,\"showThinkingLevel\":false}}");
    model_rows("options");
    set("statusLine.segmentOptions", NULL);
    g_model.provider = "mock", g_model.api = NULL, g_model.id = "mock-1";
    g_model.reasoning = false, model_rows("plain"), g_model.reasoning = true;
    a->model = NULL, model_rows("none"), a->model = &g_model;
    /* mode */
    only("[\"mode\"]");
    a->plan_mode = true, row("plan", "plain-left", 200), a->plan_mode = false;
    loop_state_t loop = {.enabled = true};
    g_u->loop = &loop, row("loop", "plain-left", 200);
    loop_limit_init(&loop.limit, LOOP_LIMIT_ITERATIONS, 10, 0);
    loop.has_cond = true, loop.cond = (loop_cond_t){.command = "make -j3 build/tests/test_status && build/tests/test_status", .until = true};
    row("loop-limit", "plain-left", 200);
    loop.paused = true, row("loop-paused", "plain-left", 200), g_u->loop = NULL;
    char *err = NULL;
    CHECK(app_goal_create(a, "ship it", 50000, &err) == 0, "goal: %s", err ? err : "");
    row("goal", "plain-left", 200);
    set("goal.statusInFooter", "false"), row("goal-no-budget", "plain-left", 200), set("goal.statusInFooter", NULL);
    app_goal_pause(a), row("goal-paused", "plain-left", 200);
    app_goal_drop(a);
    /* cost */
    only("[\"cost\"]");
    a->total_cost = 3.52;
    json_set(a->session->header, "forkBaseline", json_parse_str("{\"own\":3.0,\"subagents\":0.1}"));
    row("fork", "plain-left", 200);
    a->total_cost = 1, row("fork-below", "plain-left", 200);
    json_del(a->session->header, "forkBaseline"), a->total_cost = 0;
    row("no-cost", "plain-left", 200);
    /* path and git */
    only("[\"path\",\"git\"]");
    static const char *const OPTIONS[] = {
        "{\"path\":{\"maxLength\":12}}", "{\"path\":{\"maxLength\":12,\"truncate\":\"end\"}}", "{\"path\":{\"stripWorkPrefix\":false}}",
        "{\"git\":{\"showBranch\":false}}", "{\"git\":{\"showUnstaged\":false,\"showUntracked\":false}}",
        "{\"git\":{\"showBranch\":false,\"showUnstaged\":false,\"showStaged\":false,\"showUntracked\":false}}",
    };
    for (size_t i = 0; i < ARRAY_LEN(OPTIONS); i++) {
        set("statusLine.segmentOptions", OPTIONS[i]);
        char *state = xasprintf("options-%zu", i);
        row(state, "plain-left", 200);
        free(state);
    }
    set("statusLine.segmentOptions", NULL);
    set("git.enabled", "false"), row("no-git", "plain-left", 200), set("git.enabled", NULL);
    free(a->cwd);
    a->cwd = path_join(home_dir(), "Projects/deep/er");
    row("projects", "plain-left", 200);
    free(a->cwd);
    a->cwd = path_join(home_dir(), "elsewhere/x");
    row("home", "plain-left", 200);
    free(a->cwd);
    char *wt = path_join(repo, "../side");
    a->cwd = path_normalize(wt);
    free(wt);
    wait_git("side");
    row("worktree", "plain-left", 200);
    free(a->cwd);
    a->cwd = xstrdup(repo);
    /* a running turn, its spinner still */
    only("[\"pi\",\"time_spent\"]");
    tui_set_spinner_interval(0);
    tui_set_motion_effects(false);
    ui_chrome_turn(g_u, true), row("turn", "plain-left", 200);
    ui_status_set_awaiting_answer(g_u, true), row("awaiting", "plain-left", 200), ui_status_set_awaiting_answer(g_u, false);
    ui_chrome_turn(g_u, false);
    row("turn-over", "plain-left", 200);
}

static void test_terminal(const char *repo, bool record) {
    terminal_rows(repo);
    static const char *const PATH = "tests/fixtures/chrome/status.txt";
    if (record) {
        CHECK(fs_write_atomic(PATH, g_rows.s, g_rows.len, 0644) == 0, "cannot write %s", PATH);
        return;
    }
    char *want = fs_read(PATH, NULL);
    CHECK(want != NULL, "missing %s", PATH);
    const char *w = want ? want : "", *g = g_rows.s;
    for (int shown = 0; (*w || *g) && shown < 20;) {
        size_t wl = strcspn(w, "\n"), gl = strcspn(g, "\n");
        if (wl != gl || memcmp(w, g, wl)) {
            size_t at = 0;
            while (at < MIN(wl, gl) && w[at] == g[at]) at++;
            size_t from = at > 40 ? at - 40 : 0;
            CHECK(false, "%.*s, byte %zu\n  want %.*s\n  got  %.*s", (int)strcspn(w, " \n"), w, at, (int)MIN(wl - from, 160), w + from,
                  (int)MIN(gl - from, 160), g + from);
            shown++;
        }
        w += wl + (w[wl] == '\n'), g += gl + (g[gl] == '\n');
    }
    free(want);
}

/* ---------- what a Tern terminal gets ---------- */

static void describe(const tui_node_t *n, int depth, sb_t *b) {
    char *props = json_dump(tui_node_props(n), 0);
    sb_appendf(b, "%*s%s:%s %s\n", depth * 2, "", tui_node_kind(n), tui_node_key(n) ? tui_node_key(n) : "", props);
    free(props);
    for (size_t i = 0; i < tui_node_count(n); i++) describe(tui_node_at(n, i), depth + 1, b);
}

/* takes `n` */
static void node_is(const char *what, tui_node_t *n, const char *want) {
    sb_t b = SB_INIT;
    if (n) describe(n, 0, &b);
    CHECK(!strcmp(sb_cstr(&b), want), "%s\n  want %s  got  %s", what, want, sb_cstr(&b));
    sb_free(&b);
    if (n) tui_node_unref(n);
}

static void prop_is(const char *what, const tui_node_t *n, const char *prop, const char *want) {
    const json_t *v = n ? json_get(tui_node_props(n), prop) : NULL;
    char *got = v ? json_dump(v, 0) : xstrdup("(none)");
    CHECK(!strcmp(got, want), "%s: %s is %s, not %s", what, prop, got, want);
    free(got);
}

static status_facts_t some_facts(void) {
    static const strvec_t none;
    return (status_facts_t){.model = &g_model, .effort = EFFORT_HIGH, .auto_resolved = -1, .cwd = "/w", .now = 1766690000000, .hooks = &none,
                            .context = {.tokens = 25000, .window = 100000, .percent = 25}, .auto_compact = true, .threshold = 80,
                            .speculate_at = 70};
}

static void test_meter(void) {
    status_facts_t f = some_facts();
    node_is("a meter", composer_context_meter(&f),
            "meter:context {\"role\":\"omp.composer.context\",\"style\":\"bar\",\"actions\":{\"click\":\"status.context\"},"
            "\"title\":\"Context 25% used\\n25K of 100K tokens\\nAuto-compact at 80%\",\"thresholds\":{\"warn\":0.5,\"bad\":0.9},\"value\":0.25,"
            "\"label\":\"25%\",\"total\":\"100K\",\"marks\":[{\"at\":0.7,\"icon\":\"context.speculation\",\"title\":\"Compaction summary starts at "
            "70%\"},{\"at\":0.8,\"icon\":\"context.compaction\",\"title\":\"Auto-compact at 80%\"}]}\n");

    /* a large window reaches a level by tokens before it does by percent */
    f.context.window = 1000000, f.context.compactions = 2, f.context.percent = 2.5;
    tui_node_t *n = composer_context_meter(&f);
    prop_is("a large window", n, "thresholds", "{\"warn\":0.15,\"bad\":0.5}");
    prop_is("compacted twice", n, "total", "[{\"t\":\"1M\"},{\"t\":\" \xc3\x97" "2\",\"s\":\"dim\"}]");
    prop_is("compacted twice", n, "title", "\"Context 3% used\\n25K of 1M tokens\\nCompacted 2 times\\nAuto-compact at 80%\"");
    tui_node_unref(n);

    f = some_facts();
    f.context.percent = 75, f.speculation = STATUS_SPECULATION_RUNNING;
    n = composer_context_meter(&f);
    prop_is("past the summary's start", n, "parts", "[{\"value\":0.7},{\"value\":0.050000000000000044,\"token\":\"accent\"}]");
    prop_is("a summary being written", n, "title",
            "\"Context 75% used\\n25K of 100K tokens\\nAuto-compact at 80%\\nCompaction summary in progress\"");
    CHECK(str_eq(json_get_str(json_at(json_get(tui_node_props(n), "marks"), 0), "tone"), "accent"), "its mark is lit");
    tui_node_unref(n);

    /* a compaction queued for the next send: marked at its target, what it cuts hatched, also past the summary's start */
    status_pending_t pending = {"handoff", "model-switch", 20000};
    f.pending = &pending;
    n = composer_context_meter(&f);
    prop_is("a queued compaction", n, "parts", "[{\"value\":0.2},{\"value\":0.55,\"hatch\":true}]");
    char *mark = json_dump(json_at(json_get(tui_node_props(n), "marks"), 2), 0);
    CHECK(str_eq(mark, "{\"at\":0.2,\"icon\":\"context.shrink\",\"title\":\"Handoff to <20k tokens on send (model switch)\",\"tone\":\"accent\"}"),
          "its mark: %s", mark);
    free(mark);
    tui_node_unref(n);
    pending = (status_pending_t){NULL, "cold-resume", -1};
    n = composer_context_meter(&f);
    mark = json_dump(json_at(json_get(tui_node_props(n), "marks"), 2), 0);
    CHECK(str_eq(mark, "{\"at\":0.75,\"icon\":\"context.shrink\",\"title\":\"Compaction on send (cold resume)\",\"tone\":\"accent\"}"),
          "without a target it ends the fill: %s", mark);
    free(mark);
    tui_node_unref(n);

    f = some_facts();
    f.auto_compact = false, f.context.percent = 140;
    n = composer_context_meter(&f);
    prop_is("over the window", n, "value", "1");
    prop_is("over the window", n, "label", "\"140%\"");
    prop_is("no auto-compaction", n, "marks", "(none)");
    tui_node_unref(n);

    f.context.window = 0, f.context.percent = -1, f.threshold = f.speculate_at = -1, f.auto_compact = true;
    node_is("no window known", composer_context_meter(&f),
            "meter:context {\"role\":\"omp.composer.context\",\"style\":\"bar\",\"actions\":{\"click\":\"status.context\"},"
            "\"title\":\"Context usage unknown\\nNo context window\",\"thresholds\":{\"warn\":0.5,\"bad\":0.9}}\n");
}

static composer_slots_t slots(const status_facts_t *f, double rate) {
    status_settings_t set;
    status_settings(&set);
    strvec_t levels = {0};
    strvec_push(&levels, "off"), strvec_push(&levels, "high");
    composer_slots_t s = {0};
    composer_facts_describe(f, &set, &levels, rate, &s);
    strvec_free(&levels);
    status_settings_free(&set);
    return s;
}

static void slots_free(composer_slots_t *s) {
    tui_node_t *all[] = {s->context, s->model, s->effort, s->rate, s->extras, s->usage};
    for (size_t i = 0; i < ARRAY_LEN(all); i++)
        if (all[i]) tui_node_unref(all[i]);
    json_free(s->host_chips);
    *s = (composer_slots_t){0};
}

static tui_node_t *take(tui_node_t **slot) {
    tui_node_t *n = *slot;
    *slot = NULL;
    return n;
}

#define EFFORT_NODE "\"level\":\"high\",\"levels\":[\"off\",\"high\"]"

static void test_chips(void) {
    status_facts_t f = some_facts();
    set("statusLine.preset", NULL);
    composer_slots_t s = slots(&f, -1);
    node_is("the model chip", take(&s.model),
            "row:model {\"role\":\"omp.composer.model\",\"align\":\"center\",\"gap\":\"xs\",\"title\":\"Switch model  Alt+P\",\"actions\":{\"click\":\"status.model\"}}\n"
            "  effort:effort {\"role\":\"omp.composer.model.effort\"," EFFORT_NODE ",\"title\":\"Thinking effort: high  \xe2\x87\xa7\xe2\x87\xa5\","
            "\"actions\":{\"click\":\"thinking.cycle\"}}\n"
            "  text:name {\"spans\":[{\"t\":\"Mock One\",\"s\":\"statusLineModel\"}],\"wrap\":\"none\"}\n"
            "  icon:chev {\"name\":\"chev\"}\n");
    CHECK(!s.effort && !s.rate, "the level is in the model's chip, and no rate was asked for");
    node_is("no cost yet", take(&s.usage),
            "text:usage {\"role\":\"omp.composer.usage\",\"text\":\"\",\"wrap\":\"none\",\"actions\":{\"click\":\"status.cost\"}}\n");
    node_is("nothing to tell", take(&s.extras), "status:extras {\"role\":\"omp.composer.extras\",\"transparent\":true,\"grow\":1}\n");
    char *chips = json_dump(s.host_chips, 0);
    CHECK(str_eq(chips, "[\"place\",\"git\",\"pull\"]"), "host chips %s", chips);
    free(chips);
    slots_free(&s);

    /* the level in a chip of its own; what else the model's name says; faint while a subagent is viewed */
    set("statusLine.compactThinkingLevel", "false");
    f.auto_thinking = true, f.focused_agent = "Scout", f.session_name = "Fix", f.fast_tier = "ultrafast", f.advisor = STATUS_ADVISOR_IDLE;
    f.slow_label = "low priority";
    s = slots(&f, 41.26);
    prop_is("a slowed model", s.model, "tone", "\"warning\"");
    CHECK(tui_node_count(s.model) == 3 && str_eq(tui_node_key(tui_node_at(s.model, 0)), "icon"), "the model's own icon");
    sb_t spans = SB_INIT;
    sb_appendf(&spans, "[{\"t\":\"Mock One\",\"s\":\"accent dim\"},{\"t\":\" %s\",\"s\":\"dim dim\"},{\"t\":\" %s\",\"s\":\"accent dim\"},"
               "{\"t\":\"%slow priority\",\"s\":\"warning dim\"}]", tui_sym("icon.advisorClosed"), tui_sym("cmd.rocket"), tui_sym("sep.dot"));
    prop_is("the name", tui_node_at(s.model, 1), "spans", sb_cstr(&spans));
    sb_free(&spans);
    node_is("the effort chip", take(&s.effort),
            "row:effort {\"role\":\"omp.composer.effort\",\"align\":\"center\",\"gap\":\"xs\",\"title\":\"Thinking effort: auto  \xe2\x87\xa7\xe2\x87\xa5\","
            "\"actions\":{\"click\":\"thinking.cycle\"}}\n"
            "  effort:glyph {\"level\":\"auto\",\"levels\":[\"off\",\"high\"]}\n"
            "  text:level {\"text\":\"auto\",\"wrap\":\"none\"}\n");
    node_is("the rate", take(&s.rate),
            "rate:rate {\"role\":\"omp.composer.rate\",\"value\":41.3,\"unit\":\"tok/s\",\"title\":\"Generation rate\"}\n");
    slots_free(&s);
    f = some_facts();
    f.effort = EFFORT_PERSISTENT;
    s = slots(&f, -1);
    CHECK(s.effort && tui_node_count(s.effort) == 1, "the persistent level is its glyph alone");
    slots_free(&s);
    set("statusLine.compactThinkingLevel", NULL);

    /* a model without thinking, and the provider's logo */
    ai_model_t plain = g_model;
    plain.reasoning = false, plain.provider = "llama.cpp";
    f.model = &plain;
    s = slots(&f, -1);
    CHECK(!s.effort && str_eq(json_get_str(tui_node_props(tui_node_at(s.model, 0)), "name"), "model"), "no level to show");
    slots_free(&s);
    set("composer.providerIcon", "true");
    s = slots(&f, -1);
    CHECK(tui_node_count(s.model) == 3 && str_eq(tui_node_key(tui_node_at(s.model, 0)), "provider") &&
              str_eq(json_get_str(tui_node_props(tui_node_at(s.model, 0)), "name"), "provider:llama-cpp"), "the provider's logo");
    slots_free(&s);
    plain.provider = "mock";
    s = slots(&f, -1);
    CHECK(tui_node_count(s.model) == 2, "a provider without a logo: neither icon");
    slots_free(&s);
    set("composer.providerIcon", NULL);
}

static void test_cost(void) {
    status_facts_t f = some_facts();
    f.usage.cost = 1.5, f.usage.subagent_cost = 0.25;
    composer_slots_t s = slots(&f, -1);
    prop_is("own and subagents", s.usage, "text", "\"$1.25 (+0.25)\"");
    prop_is("own and subagents", s.usage, "spend", "{\"paid\":1.5,\"subscription\":0}");
    prop_is("own and subagents", s.usage, "title", "\"Session cost $1.25 (+0.25)\"");
    slots_free(&s);
    f.subscription = true, f.forked = true, f.fork_own = 1, f.fork_subagents = 0.25;
    s = slots(&f, -1);
    prop_is("a fork on a plan", s.usage, "text", "\"S0.25 [S1.25]\"");
    prop_is("a fork on a plan", s.usage, "spend", "{\"paid\":0,\"subscription\":0.25}");
    slots_free(&s);
    f.forked = false, f.usage.cost = f.usage.subagent_cost = 0;
    s = slots(&f, -1);
    char *want = xasprintf("\"%s\"", tui_sym("icon.subscription"));
    prop_is("a plan, nothing spent", s.usage, "text", want);
    free(want);
    slots_free(&s);
    set("composer.bar", "[\"path\"]");
    f.usage.cost = 1;
    s = slots(&f, -1);
    prop_is("a bar without the cost", s.usage, "text", "\"\"");
    char *chips = json_dump(s.host_chips, 0);
    CHECK(str_eq(chips, "[\"place\"]"), "host chips %s", chips);
    free(chips);
    slots_free(&s);
    set("composer.bar", NULL);
}

static void test_bar(void) {
    status_facts_t f = some_facts();
    strvec_t hooks = {0};
    strvec_push(&hooks, " two\n words "), strvec_push(&hooks, "\x1b[31m\x1b[0m"), strvec_push(&hooks, "more");
    f.hooks = &hooks;
    f.git.branch = xstrdup("main"), f.git.known = true, f.git.unstaged = 1, f.git.untracked = 3;
    f.plan = true, f.recording = true;
    composer_slots_t s = slots(&f, -1);
    /* the mode outlasts the rest as the bar narrows; omc has no git screen, so the branch is no control */
    node_is("the default bar", take(&s.extras),
            "status:extras {\"role\":\"omp.composer.extras\",\"transparent\":true,\"grow\":1}\n"
            "  seg:mode {\"role\":\"omp.composer.fact\",\"priority\":7,\"icon\":\"plan\",\"spans\":[{\"t\":\"Plan\",\"s\":\"accent\"}]}\n"
            "  seg:git {\"role\":\"omp.composer.fact\",\"priority\":5,\"icon\":\"branch\",\"tone\":\"warning\",\"spans\":[{\"t\":\"main\",\"s\":\"statusLineGitDirty\"},"
            "{\"t\":\" *1\",\"s\":\"statusLineDirty\"},{\"t\":\" ?3\",\"s\":\"statusLineUntracked\"}]}\n"
            "  seg:stream {\"role\":\"omp.composer.fact\",\"priority\":2,\"icon\":\"live\",\"tone\":\"error\",\"spans\":[{\"t\":\"REC\",\"s\":\"thinkingHigh\"}]}\n"
            "  seg:hook-0 {\"role\":\"omp.composer.fact\",\"priority\":0,\"spans\":[{\"t\":\"two words\"}]}\n"
            "  seg:hook-2 {\"role\":\"omp.composer.fact\",\"priority\":0,\"spans\":[{\"t\":\"more\"}]}\n");
    slots_free(&s);

    /* the setting's order; a running clock is Tern's own: it is described the same as it goes on */
    set("composer.bar", "[\"time_spent\",\"status\",\"tree\",\"cache\",\"nonsense\",7]");
    setenv("TZ", "UTC", 1), tzset();
    f.has_tree = true, f.tree = (session_tree_pos_t){2, 3, 1};
    f.has_cache = true;
    f.cache = (cache_status_t){.expires_at = f.now + 600000, .ttl_ms = 3600000, .cached_tokens = 9000, .next_tokens = 12000};
    f.turn_started = 77, f.active_ms = 5000;
    s = slots(&f, -1);
    f.active_ms = 9000;
    composer_slots_t later = slots(&f, -1);
    sb_t a = SB_INIT, b = SB_INIT;
    describe(s.extras, 0, &a), describe(later.extras, 0, &b);
    CHECK(!strcmp(a.s, b.s), "a running clock is described anew:\n%s%s", a.s, b.s);
    sb_free(&a), sb_free(&b);
    slots_free(&later);
    char *want = xasprintf(
        "status:extras {\"role\":\"omp.composer.extras\",\"transparent\":true,\"grow\":1}\n"
        "  seg:time_spent {\"role\":\"omp.composer.fact\",\"priority\":6,\"icon\":\"time\",\"spans\":[]}\n"
        "    elapsed:timer {\"age\":5000,\"format\":\"short\"}\n"
        "  seg:status {\"role\":\"omp.composer.fact\",\"priority\":5,\"spans\":[{\"t\":\"two words\",\"s\":\"accent\"},{\"t\":\"%s\",\"s\":\"dim\"},"
        "{\"t\":\"more\",\"s\":\"accent\"}]}\n"
        "  seg:tree {\"role\":\"omp.composer.fact\",\"title\":\"Session tree: branch 2 of 3, 1 turn ahead\\nOpen /tree to move between branches\","
        "\"actions\":{\"click\":\"status.tree\"},\"priority\":4,\"icon\":\"tree\",\"spans\":[{\"t\":\"2/3 \xc2\xb7 1 ahead\",\"s\":\"accent\"}]}\n"
        "  seg:cache {\"role\":\"omp.composer.cache\",\"side\":\"right\",\"aria\":\"Cached until 7:23 PM\","
        "\"title\":\"Cached until 7:23 PM\\nNext message reads ~9K from cache\",\"hovercard\":{\"k\":\"col\",\"p\":{\"role\":\"omp.composer.cache.card\"},"
        "\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"Cached until 7:23 PM\"}},{\"k\":\"text\",\"p\":{\"spans\":[{\"t\":\"Next message reads ~9K from cache\","
        "\"s\":\"muted\"}]}}]},\"actions\":{\"click\":\"status.cache\"},\"priority\":3,\"spans\":[{\"t\":\"%s\"}]}\n",
        tui_sym("sep.dot"), tui_sym("icon.cacheWarm"));
    node_is("a bar of one's own", take(&s.extras), want);
    free(want);
    slots_free(&s);
    f.turn_started = 0, f.cache.cold = true, f.cache.reason = "expired", f.cache.reason_at = f.now - 60000;
    s = slots(&f, -1);
    prop_is("a stopped clock", tui_node_at(tui_node_at(s.extras, 0), 0), "stopped", "9000");
    tui_node_t *cache = tui_node_at(s.extras, 3);
    prop_is("a cold cache", cache, "title", "\"Not cached \xe2\x80\x94 expired\\nNext message re-sends ~12K\"");
    prop_is("a cold cache", cache, "tone", "\"warning\"");
    slots_free(&s);
    /* no tracked lifetime: the last reply's report decides, and without one nothing is claimed (omp 866fa9772d, affa00abe7) */
    f.cache.reason = NULL, f.cache.expires_at = f.cache.ttl_ms = -1, f.cache.reported = true, f.cache.prompt_tokens = 310000;
    s = slots(&f, -1);
    cache = tui_node_at(s.extras, 3);
    prop_is("a missed cache", cache, "title",
            "\"Last reply read 0 of ~310K from cache\\nNext message sends ~12K; cache reads unknown until it replies\"");
    prop_is("a missed cache", cache, "tone", "\"warning\"");
    slots_free(&s);
    f.cache.read_tokens = 300000;
    CHECK(ui_prompt_cache_look(&f.cache) == CACHE_LOOK_CACHED, "the last reply read from the cache");
    strvec_t rows = {0};
    ui_prompt_cache_details(&f.cache, f.now, &rows);
    CHECK(rows.n >= 15 && !strcmp(rows.v[1], "Cached on last reply") && !strcmp(rows.v[4], "read ~300K of ~310K from cache") &&
              !strcmp(rows.v[7], "unknown; only replies show what the provider kept") && !strcmp(rows.v[10], "untracked"),
          "details of an untracked cache: %s / %s", rows.n > 1 ? rows.v[1] : "", rows.n > 4 ? rows.v[4] : "");
    strvec_free(&rows);
    f.cache.reported = false;
    s = slots(&f, -1);
    char *mark = xasprintf("[{\"t\":\"%s?\"}]", tui_sym("icon.cacheWarm"));
    prop_is("an unverified cache", tui_node_at(s.extras, 3), "spans", mark);
    free(mark);
    slots_free(&s);
    set("composer.bar", NULL);
    free(f.git.branch);
    strvec_free(&hooks);
}

/* the slots of a session, and what their clicks do */
static void test_session(void) {
    app_t *a = g_u->app;
    set("statusLine.preset", NULL);
    composer_slots_t s = {0};
    composer_facts(g_u, &s);
    CHECK(s.context && s.model && s.extras && s.usage && s.host_chips, "every slot that always shows");
    slots_free(&s);

    a->auto_thinking = false, a->thinking = EFFORT_HIGH;
    CHECK(composer_bar_action(g_u, "thinking.set", "low"), "thinking.set");
    tui_run_once(g_u->tui, 0);
    CHECK(a->thinking == EFFORT_LOW, "the picked level: %d", (int)a->thinking);
    composer_bar_action(g_u, "thinking.set", "enormous");
    tui_run_once(g_u->tui, 0);
    CHECK(a->thinking == EFFORT_LOW, "a level the model lacks changes nothing");
    CHECK(composer_bar_action(g_u, "thinking.cycle", NULL), "thinking.cycle");
    tui_run_once(g_u->tui, 0);
    CHECK(a->thinking == EFFORT_MEDIUM, "the next level: %d", (int)a->thinking);
    CHECK(!composer_bar_action(g_u, "status.git", NULL) && !composer_bar_action(g_u, "dictation.toggle", NULL) &&
              !composer_bar_action(g_u, "submit", NULL) && !composer_bar_action(g_u, NULL, NULL), "acts of others");
}

int main(int argc, char **argv) {
    char *dir = fs_mktempdir("omc-status");
    char *home = path_join(dir, "home"), *tmp = path_join(dir, "tmp"), *repo = path_join(tmp, "some/quite/long/way/down/to/the/repo");
    fs_mkdir_p(home, 0755), fs_mkdir_p(repo, 0755);
    setenv("HOME", "/omc-status-home", 1); /* only a name in the rows: one below /tmp would read as a scratch folder */
    setenv("OMC_CODING_AGENT_DIR", home, 1);
    setenv("TMPDIR", tmp, 1);
    setenv("COLORTERM", "truecolor", 1);
    settings_init(home, NULL);
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    tui_sym_set_context_icon("windows"); /* the same glyph on every system */
    g_u = make_ui(repo);
    bool terminal = true;
#ifdef _WIN32
    terminal = false; /* other scratch roots and separators: the recorded rows are a POSIX system's */
#endif
    if (terminal && git(repo, "g='git -c user.name=t -c user.email=t@t -c init.defaultBranch=main -c commit.gpgsign=false'; $g init -q && echo a >a && "
                  "echo b >b && $g add a b && $g commit -qm one && $g worktree add -q -b topic ../side && echo c >>a && echo d >>b && "
                  "$g add b && echo e >new && echo done"))
        test_terminal(repo, argc > 1 && !strcmp(argv[1], "record"));
    else printf("the terminal's rows are not compared (no git)\n");
    test_meter();
    test_chips();
    test_cost();
    test_bar();
    test_session();
    fs_rm_rf(dir);
    free(dir), free(home), free(tmp), free(repo);
    sb_free(&g_rows);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
