/* composer_facts.c - the status line's facts inside the native composer, where no status strip is drawn (port of omp
 * ui/status/composer-facts.tsx, and of the model, effort and rate chips AppFrame.setStatusLine builds in
 * modes/interactive/frame.tsx): the context meter along the field's top edge, the model and effort chips, the session cost, and
 * every other item of `composer.bar` as a fact of the bar's flexible space, in the setting's order.
 *
 * Items shown elsewhere stay out of the extras: the cost (its own readout) and what Tern's own chips show: the folder (path), the
 * branch's pull request (pr) and, while Tern shows the checkout (the facts then carry none), the branch and changes (git). */
#include "ui/status/status.h"

#include "coding/agents.h"
#include "coding/loop.h"
#include "coding/slashcmd.h"
#include "config/keybindings.h"
#include "config/settings.h"
#include "modes/interactive.h"
#include "ui/messages/messages.h"

#include <ctype.h>
#include <math.h>

/* DEFAULT_COMPOSER_BAR (config/status-line-schema.ts) */
static const char *const DEFAULT_BAR[] = {"mode", "path", "git", "pr", "collab", "stream", "cost"};

static bool bar_item(size_t i, const char **id) {
    const json_t *bar = settings_get("composer.bar");
    if (!json_is_arr(bar)) {
        if (i >= ARRAY_LEN(DEFAULT_BAR)) return false;
        *id = DEFAULT_BAR[i];
        return true;
    }
    if (i >= json_len(bar)) return false;
    *id = json_is_str(json_at(bar, i)) ? json_sv(json_at(bar, i)) : "";
    return true;
}

static size_t bar_count(void) {
    const json_t *bar = settings_get("composer.bar");
    return json_is_arr(bar) ? json_len(bar) : ARRAY_LEN(DEFAULT_BAR);
}

static bool bar_has(const char *want) {
    const char *id;
    for (size_t i = 0; bar_item(i, &id); i++)
        if (!strcmp(id, want)) return true;
    return false;
}

/* a control: what a click asks composer_bar_action() for */
static json_t *click(const char *act) {
    json_t *a = json_obj();
    json_set_str(a, "click", act);
    return a;
}

/* spans of a view read faint while a subagent's session is viewed; takes them */
static json_t *dimmed(const status_facts_t *f, json_t *spans) {
    json_t *x;
    if (f->focused_agent) json_arr_foreach(spans, i, x) {
        const char *s = json_get_str(x, "s");
        char *dim = s ? xasprintf("%s dim", s) : xstrdup("dim");
        json_set(x, "s", json_str_own(dim));
    }
    return spans;
}

/* ---------- the context meter ---------- */

/* where a context level starts, as a share of the window: its percent or its token count, whichever comes first */
static double level_share(int64_t window, double percent, double tokens) {
    return (window > 0 ? MIN(percent, tokens / (double)window * 100) : percent) / 100;
}

static json_t *mark(double at, const char *icon, char *title, const char *tone) {
    json_t *m = json_obj();
    json_set_num(m, "at", at);
    json_set_str(m, "icon", icon);
    json_set(m, "title", json_str_own(title));
    if (tone) json_set_str(m, "tone", tone);
    return m;
}

/* COMPACTION_LABELS' `pending` (session/compaction/labels.ts) */
static const char *compaction_name(const char *method) {
    static const char *const NAMES[][2] = {
        {"remote", "Server compaction"}, {"snapcompact", "Snapcompact"}, {"handoff", "Handoff"},   {"soft", "Soft compaction"},
        {"spotlight", "Spotlight"},      {"shake", "Shake"},             {"smolscan", "Smolscan"},
    };
    for (size_t i = 0; method && i < ARRAY_LEN(NAMES); i++)
        if (!strcmp(method, NAMES[i][0])) return NAMES[i][1];
    return "Compaction";
}

/* The mark of the compaction queued for the next send, at its target, else at the fill's end. omp's cancels it on a click; omc
 * has no such action. */
static json_t *pending_mark(const status_pending_t *p, double at) {
    char *budget = NULL;
    if (p->target_tokens >= 0) {
        char *n = fmt_number((double)p->target_tokens, -1);
        for (char *c = n; *c; c++) *c = (char)tolower((unsigned char)*c);
        budget = xasprintf(" to <%s tokens", n);
        free(n);
    }
    const char *why = !p->reason ? "" : !strcmp(p->reason, "model-switch") ? " (model switch)" : " (cold resume)";
    char *title = xasprintf("%s%s on send%s", compaction_name(p->method), budget ? budget : "", why);
    free(budget);
    return mark(at, "context.shrink", title, "accent");
}

/* the meter's two parts, split at `at`; the second is what `key` says of it */
static json_t *split(double at, double used, const char *key, json_t *val) {
    json_t *parts = json_arr(), *a = json_obj(), *b = json_obj();
    json_set_num(a, "value", at);
    json_set_num(b, "value", used - at);
    json_set(b, key, val);
    json_push(parts, a);
    json_push(parts, b);
    return parts;
}

tui_node_t *composer_context_meter(const status_facts_t *f) {
    double percent = f->context.percent;
    int64_t window = f->context.window;
    bool known = percent >= 0, bounded = f->auto_compact && f->threshold >= 0;
    tui_node_t *n = msg_node(NULL, "meter", "context", "omp.composer.context");
    tui_node_set_str(n, "style", "bar");
    tui_node_set(n, "actions", click("status.context"));

    char *tokens = fmt_number((double)f->context.tokens, -1), *size = fmt_number((double)window, -1);
    sb_t title = SB_INIT;
    if (known) sb_appendf(&title, "Context %.0f%% used\n", floor(percent + 0.5));
    else sb_append(&title, "Context usage unknown\n");
    if (window > 0) sb_appendf(&title, "%s of %s tokens", tokens, size);
    else sb_append(&title, "No context window");
    if (f->context.compactions == 1) sb_append(&title, "\nCompacted once");
    else if (f->context.compactions) sb_appendf(&title, "\nCompacted %d times", f->context.compactions);
    if (bounded) sb_appendf(&title, "\nAuto-compact at %.0f%%", floor(f->threshold + 0.5));
    if (f->speculation == STATUS_SPECULATION_RUNNING) sb_append(&title, "\nCompaction summary in progress");
    else if (f->speculation == STATUS_SPECULATION_ARMED) sb_append(&title, "\nCompaction summary ready");
    tui_node_set_str(n, "title", sb_cstr(&title));
    sb_free(&title);

    json_t *levels = json_obj();
    json_set_num(levels, "warn", level_share(window, 50, 150000));
    json_set_num(levels, "bad", level_share(window, 90, 500000));
    tui_node_set(n, "thresholds", levels);

    double used = known ? MIN(1, percent / 100) : 0;
    if (known) {
        tui_node_set(n, "value", json_num(used));
        char *label = xasprintf("%.0f%%", floor(percent + 0.5));
        tui_node_set_str(n, "label", label);
        free(label);
    }
    if (window > 0) {
        char *times = status_compaction_mark(f); /* a dim span: hosts set it smaller than the window it follows */
        tui_node_set(n, "total", *times ? msg_span(msg_span(NULL, size, NULL), times, "dim") : json_str(size));
        free(times);
    }
    free(tokens), free(size);

    json_t *marks = json_arr();
    double summary = bounded && f->speculate_at >= 0 ? MIN(1, f->speculate_at / 100) : -1;
    if (summary >= 0)
        json_push(marks, mark(summary, "context.speculation", xasprintf("Compaction summary starts at %.0f%%", floor(summary * 100 + 0.5)),
                              f->speculation ? "accent" : NULL));
    if (bounded)
        json_push(marks, mark(MIN(1, f->threshold / 100), "context.compaction",
                              xasprintf("Auto-compact at %.0f%%", floor(f->threshold + 0.5)), NULL));
    double target = f->pending && f->pending->target_tokens >= 0 && window > 0
                        ? MIN(1, (double)f->pending->target_tokens / (double)window) : -1;
    if (f->pending) json_push(marks, pending_mark(f->pending, target >= 0 ? target : used));
    /* what the queued compaction cuts is hatched; that outranks the speculation split */
    if (known && target >= 0 && used > target) tui_node_set(n, "parts", split(target, used, "hatch", json_bool(true)));
    else if (known && summary >= 0 && used > summary) tui_node_set(n, "parts", split(summary, used, "token", json_str("accent")));
    if (json_len(marks)) tui_node_set(n, "marks", marks);
    else json_free(marks);
    return n;
}

/* ---------- the chips ---------- */

/* keyedTitle: `label`, then the key bound to `action` after two spaces. A tooltip has unicode keycaps whatever the preset, since
 * Tern's UI font lacks the nerd icons, and Escape as `esc`, Tern's own keycap (formatTooltipKey). */
static void keyed_title(tui_node_t *n, const char *label, const char *action) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    if (!keys || !keys->n) {
        tui_node_set_str(n, "title", label);
        return;
    }
    char *key = !strcmp(keys->v[0], "escape") ? xstrdup("esc") : tui_key_hint_in(keys->v[0], "unicode", omc_platform_darwin());
    char *title = xasprintf("%s  %s", label, key);
    tui_node_set_str(n, "title", title);
    free(title), free(key);
}

static tui_node_t *effort_node(tui_node_t *parent, const char *key, const char *role, const char *level, const strvec_t *levels) {
    tui_node_t *n = msg_node(parent, "effort", key, role);
    tui_node_set_str(n, "level", level);
    json_t *all = json_arr();
    for (size_t i = 0; i < levels->n; i++) json_push(all, json_str(levels->v[i]));
    tui_node_set(n, "levels", all);
    return n;
}

static void effort_control(tui_node_t *n, const char *level) {
    char *label = xasprintf("Thinking effort: %s", level);
    keyed_title(n, label, "app.thinking.cycle");
    free(label);
    msg_click(n, "thinking.cycle");
}

/* ternLogo (config/provider-icons.ts): the icon of the logo Tern ships for `provider`, `provider:<id>` (owned), or NULL */
static char *provider_logo(const char *provider) {
    static const char LOGOS[] = " openai openai-codex anthropic google gemini google-vertex google-antigravity xai meta mistral deepseek moonshot "
        "kimi-code zai zhipu-coding-plan minimax minimax-code qwen-portal alibaba-coding-plan qianfan stepfun xiaomi yandex gigachat "
        "sakana sarvam cohere perplexity poolside inception liquid nace typesafe nvidia amazon-bedrock azure snowflake apple-intelligence "
        "github-copilot gitlab-duo cursor devin kiro cline-pass commandcode charm-hyper kilo opencode opencode-zen stencil openrouter "
        "vercel-ai-gateway cloudflare-ai-gateway huggingface groq cerebras sambanova fireworks together deepinfra baseten friendli novita "
        "nanogpt siliconflow synthetic venice coreweave modal modular verda arkanecloud helmcode coralbricks chutes singularityapi-dev "
        "abliteration refuseless yolo-auto scaleway ovhai gmi-cloud aimlapi aiand zenmux umans wafer-serverless litellm bifrost otari "
        "ollama lm-studio llama-cpp vllm exa tavily kagi parallel ";
    const char *borrowed = catalog_provider_auth_text(provider, "logo");
    sb_t id = SB_INIT;
    sb_putc(&id, ' ');
    bool other = false; /* a run of any other characters is one dash */
    for (const char *p = borrowed ? borrowed : provider; *p; p++) {
        bool plain = isalnum((unsigned char)*p) || *p == '-';
        if (plain) sb_putc(&id, (char)tolower((unsigned char)*p));
        else if (!other) sb_putc(&id, '-');
        other = !plain;
    }
    sb_putc(&id, ' ');
    char *icon = strstr(LOGOS, id.s) ? xasprintf("provider:%.*s", (int)(id.len - 2), id.s + 1) : NULL;
    sb_free(&id);
    return icon;
}

/* The model chip. With `statusLine.compactThinkingLevel` the effort ring stands in for its icon (it keeps its own tooltip and
 * click); otherwise the level gets a chip of its own. With `composer.providerIcon` the provider's logo takes the glyph's place. */
static tui_node_t *model_chip(const status_facts_t *f, const status_settings_t *set, const strvec_t *levels) {
    tui_node_t *n = msg_node(NULL, "row", "model", "omp.composer.model");
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "xs");
    keyed_title(n, "Switch model", "app.model.selectTemporary");
    msg_click(n, "status.model");
    const char *level = status_thinking_word(f);
    bool logo = settings_bool("composer.providerIcon", false);
    if (level && set->compact_thinking) effort_control(effort_node(n, "effort", "omp.composer.model.effort", level, levels), level);
    else if (!logo) msg_icon(n, "icon", NULL, "model");
    char *icon = logo && f->model && f->model->provider ? provider_logo(f->model->provider) : NULL;
    if (icon) msg_icon(n, "provider", NULL, icon);
    free(icon);
    /* the composer shows effort in its own chip; the user's other model options stay */
    status_settings_t own = *set;
    own.opts = json_clone(set->opts);
    json_t *options = json_get_obj(own.opts, "model");
    if (!options) json_set(own.opts, "model", options = json_obj());
    json_set_bool(options, "showThinkingLevel", false);
    status_view_t v;
    if (status_segment("model", f, &own, true, &v)) {
        if (v.tone) tui_node_set_str(n, "tone", v.tone);
        tui_node_set(msg_spans(n, "name", NULL, dimmed(f, v.spans)), "wrap", json_str("none"));
        v.spans = NULL;
        status_view_free(&v);
    }
    json_free(own.opts);
    msg_icon(n, "chev", NULL, "chev");
    return n;
}

static tui_node_t *effort_chip(const char *level, const strvec_t *levels) {
    tui_node_t *n = msg_node(NULL, "row", "effort", "omp.composer.effort");
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "xs");
    effort_control(n, level);
    effort_node(n, "glyph", NULL, level, levels);
    if (strcmp(level, "persistent")) tui_node_set_str(msg_text(n, "level", NULL, level), "wrap", "none");
    return n;
}

/* ---------- the bar's facts ---------- */

/* the prompt cache's state: a glyph on the right with a card under it */
static void cache_fact(tui_node_t *n, const status_facts_t *f) {
    char *brief[2];
    ui_prompt_cache_brief(&f->cache, f->now, brief);
    char *title = xasprintf("%s\n%s", brief[0], brief[1]);
    tui_node_set_str(n, "role", "omp.composer.cache");
    tui_node_set_str(n, "side", "right");
    tui_node_set_str(n, "aria", brief[0]);
    tui_node_set_str(n, "title", title);
    json_t *p = json_obj(), *head = json_obj(), *next = json_obj(), *rows = json_arr();
    json_set_str(p, "role", "omp.composer.cache.card");
    if (ui_prompt_cache_look(&f->cache) == CACHE_LOOK_UNCACHED) json_set(head, "spans", msg_span(NULL, brief[0], "warning"));
    else json_set_str(head, "text", brief[0]);
    json_set(next, "spans", msg_span(NULL, brief[1], "muted"));
    json_push(rows, msg_prop_node("text", head));
    json_push(rows, msg_prop_node("text", next));
    json_t *card = msg_prop_node("col", p);
    json_set(card, "c", rows);
    tui_node_set(n, "hovercard", card);
    free(title), free(brief[0]), free(brief[1]);
}

/* The age a running clock was first described with: Tern counts on from there, and another number would only start it anew. */
static int64_t clock_age(const status_facts_t *f, int64_t age) {
    static int64_t turn, first;
    if (!f->turn_started) return age;
    if (turn != f->turn_started) turn = f->turn_started, first = age;
    return first;
}

static void fact(tui_node_t *extras, const char *id, int priority, const status_facts_t *f, const status_settings_t *set) {
    static const char *const ELSEWHERE[] = {"cost", "path", "pr"};
    for (size_t i = 0; i < ARRAY_LEN(ELSEWHERE); i++)
        if (!strcmp(id, ELSEWHERE[i])) return;
    status_view_t v;
    if (!status_segment(id, f, set, true, &v)) return;
    tui_node_t *n = msg_node(extras, "seg", id, "omp.composer.fact");
    if (!strcmp(id, "cache")) cache_fact(n, f), tui_node_set(n, "actions", click("status.cache"));
    else if (v.title) tui_node_set_str(n, "title", v.title);
    if (!strcmp(id, "tree")) tui_node_set(n, "actions", click("status.tree"));
    tui_node_set_int(n, "priority", priority);
    if (v.icon) tui_node_set_str(n, "icon", v.icon);
    if (v.tone) tui_node_set_str(n, "tone", v.tone);
    tui_node_set(n, "spans", dimmed(f, v.spans));
    v.spans = NULL;
    if (v.elapsed) {
        tui_node_t *timer = msg_node(n, "elapsed", "timer", NULL);
        tui_node_set_int(timer, "age", clock_age(f, v.age));
        if (v.stopped) tui_node_set_int(timer, "stopped", v.age);
        tui_node_set_str(timer, "format", "short");
    }
    status_view_free(&v);
}

static tui_node_t *extras_status(const status_facts_t *f, const status_settings_t *set) {
    tui_node_t *n = msg_node(NULL, "status", "extras", "omp.composer.extras");
    tui_node_set_bool(n, "transparent", true);
    tui_node_set_int(n, "grow", 1);
    const char *id;
    /* in the setting's order; as the bar narrows, the first outlasts the rest */
    int priority = (int)bar_count();
    for (size_t i = 0; bar_item(i, &id); i++) fact(n, id, priority--, f, set);
    if (settings_bool("statusLine.showHookStatus", true) && !bar_has("status"))
        for (size_t i = 0; i < f->hooks->n; i++) {
            char *t = status_text(f->hooks->v[i]), key[32];
            snprintf(key, sizeof key, "hook-%zu", i);
            if (*t) {
                tui_node_t *hook = msg_node(n, "seg", key, "omp.composer.fact");
                tui_node_set_int(hook, "priority", 0);
                tui_node_set(hook, "spans", dimmed(f, msg_span(NULL, t, NULL)));
            }
            free(t);
        }
    return n;
}

/* the session's spend, none while the bar leaves the cost out */
static tui_node_t *usage_readout(const status_facts_t *f) {
    char *cost = bar_has("cost") ? status_billing(f) : NULL;
    tui_node_t *n = msg_text(NULL, "usage", "omp.composer.usage", cost);
    tui_node_set_str(n, "wrap", "none");
    msg_click(n, "status.cost");
    if (cost) {
        char *title = xasprintf("Session cost %s", cost);
        tui_node_set_str(n, "title", title);
        free(title);
        /* by billing: hosts with little room show one total from these */
        status_spend_t spend = status_spend(f);
        json_t *totals = json_obj();
        json_set_num(totals, "paid", f->subscription ? 0 : spend.own + spend.subagents);
        json_set_num(totals, "subscription", f->subscription ? spend.own + spend.subagents : 0);
        tui_node_set(n, "spend", totals);
    }
    free(cost);
    return n;
}

/* Tern's own chips the bar takes, by the item that shows each */
static json_t *host_chips(void) {
    static const char *const CHIPS[][2] = {{"path", "place"}, {"git", "git"}, {"pr", "pull"}};
    json_t *out = json_arr();
    const char *id;
    for (size_t i = 0; bar_item(i, &id); i++)
        for (size_t c = 0; c < ARRAY_LEN(CHIPS); c++)
            if (!strcmp(id, CHIPS[c][0])) json_push(out, json_str(CHIPS[c][1]));
    return out;
}

/* ---------- the slots ---------- */

void composer_facts_describe(const status_facts_t *f, const status_settings_t *set, const strvec_t *effort_levels, double rate,
                             composer_slots_t *s) {
    const char *level = status_thinking_word(f);
    s->context = composer_context_meter(f);
    s->model = model_chip(f, set, effort_levels);
    if (level && !set->compact_thinking) s->effort = effort_chip(level, effort_levels);
    if (rate >= 0) {
        s->rate = msg_node(NULL, "rate", "rate", "omp.composer.rate");
        tui_node_set(s->rate, "value", json_num(floor(rate * 10 + 0.5) / 10));
        tui_node_set_str(s->rate, "unit", "tok/s");
        tui_node_set_str(s->rate, "title", "Generation rate");
    }
    s->extras = extras_status(f, set);
    s->usage = usage_readout(f);
    s->host_chips = host_chips();
}

/* What shows a clock time as text is described again when that text changes; Tern runs the other clocks. */
static void wake_for_clocks(ui_t *u, const status_facts_t *f, const status_settings_t *set) {
    if (bar_has("time")) {
        int64_t step = json_get_bool(json_get(set->opts, "time"), "showSeconds", false) ? 1000 : 60000;
        status_wake_at(u, (f->now / step + 1) * step);
    }
    if (f->loop && f->loop->limit.kind == LOOP_LIMIT_DURATION && bar_has("mode"))
        status_wake_at(u, f->now + MAX(1, (f->loop->limit.deadline_ms - mono_ms()) % 1000));
    if (f->turn_started && f->active_ms < 1000 && bar_has("time_spent")) status_wake_at(u, f->now + 1000 - f->active_ms);
}

void composer_facts(ui_t *u, composer_slots_t *s) {
    status_settings_t set;
    status_settings(&set);
    status_facts_t f;
    status_facts(u, &set, &f);
    strvec_t levels = {0};
    slash_effort_selectors(ui_view_app(u), &levels);
    double rate = settings_bool("composer.tokenRate", false) ? tokrate_rate(&u->tokrate, (double)f.now) : -1;
    composer_facts_describe(&f, &set, &levels, rate, s);
    wake_for_clocks(u, &f, &set);
    strvec_free(&levels);
    status_facts_free(&f);
    status_settings_free(&set);
}

/* ---------- clicks (ComposerBarRoutes of modes/interactive-mode.ts) ---------- */

typedef struct {
    ui_t *u;
    void (*run)(ui_t *u, const char *value);
    char *value;
} route_run_t;

static void open_model(ui_t *u, const char *value) { ui_overlay_model_picker(u); }
static void open_context(ui_t *u, const char *value) { ix_handle_command(u, "/context"); }
static void open_usage(ui_t *u, const char *value) { ix_handle_command(u, "/usage"); }
static void open_session(ui_t *u, const char *value) { ix_handle_command(u, "/session"); }
static void open_tree(ui_t *u, const char *value) { ix_handle_command(u, "/tree"); }
static void open_folder(ui_t *u, const char *value) { ui_open_in_browser(u->app->cwd); }
static void cycle_thinking(ui_t *u, const char *value) { ix_cycle_thinking(u); }

/* a level picked in Tern's effort menu, for the viewed session */
static void set_thinking(ui_t *u, const char *value) {
    app_t *a = ui_view_app(u);
    strvec_t levels = {0};
    slash_effort_selectors(a, &levels);
    if (strvec_contains(&levels, value)) app_set_thinking_level(a, value);
    strvec_free(&levels);
}

/* the directory picked on Tern's folder chip */
static void move_session(ui_t *u, const char *value) {
    char *line = xasprintf("/move %s", value);
    ix_handle_command(u, line);
    free(line);
}

static void run_route(void *ud) {
    route_run_t *r = ud;
    r->run(r->u, r->value);
    tui_request_render(r->u->tui);
    free(r->value);
    free(r);
}

bool composer_bar_action(ui_t *u, const char *act, const char *value) {
    /* omp's `status.git` (its git screen) and `dictation.toggle` are not here: omc has neither and sends neither */
    static const struct {
        const char *act;
        void (*run)(ui_t *u, const char *value);
    } ROUTES[] = {
        {"status.model", open_model}, {"status.context", open_context}, {"status.cost", open_usage},       {"status.usage", open_usage},
        {"status.cache", open_session}, {"status.path", open_folder},   {"status.tree", open_tree},        {"thinking.cycle", cycle_thinking},
        {"thinking.set", set_thinking}, {"session.move", move_session},
    };
    for (size_t i = 0; act && i < ARRAY_LEN(ROUTES); i++) {
        if (strcmp(act, ROUTES[i].act)) continue;
        /* after the event: a route may replace what it was sent to */
        route_run_t *r = xcalloc(1, sizeof *r);
        *r = (route_run_t){u, ROUTES[i].run, xstrdup(value ? value : "")};
        tui_post(u->tui, run_route, r);
        return true;
    }
    return false;
}

/* ---------- the settings window's preview (StatusBarPreview) ---------- */

static void preview_seg(tui_node_t *bar, const char *key, bool right, int order, const status_facts_t *f, status_view_t *v) {
    static const char *const PINNED[] = {"model", "mode", "context_pct", "context_total", "git", "tree"};
    char *role = xasprintf("omp.status.%s", key);
    tui_node_t *n = msg_node(bar, "seg", key, role);
    free(role);
    for (size_t i = 0; i < ARRAY_LEN(PINNED); i++)
        if (!strcmp(key, PINNED[i])) order += 1000;
    tui_node_set_str(n, "side", right ? "right" : "left");
    tui_node_set_int(n, "priority", order);
    if (!strcmp(key, "path")) {
        json_t *min = json_obj();
        json_set_str(min, "w", "12ch");
        tui_node_set(n, "min", min);
    }
    tui_node_set(n, "spans", dimmed(f, v->spans));
    v->spans = NULL;
    tui_node_set_str(n, "icon", v->icon);
    tui_node_set_str(n, "tone", v->tone);
    tui_node_set_str(n, "title", v->title);
    if (!v->elapsed) return;
    tui_node_t *timer = msg_node(n, "elapsed", "timer", NULL);
    tui_node_set_int(timer, "age", clock_age(f, v->age));
    if (v->stopped) tui_node_set_int(timer, "stopped", v->age);
    tui_node_set_str(timer, "format", "short");
}

/* a count of live work: it leads the right group and drops first */
static void preview_badge(tui_node_t *bar, const char *key, const char *icon, size_t n, const status_facts_t *f) {
    char count[24];
    snprintf(count, sizeof count, "%zu", n);
    status_view_t v = {.spans = msg_span(NULL, count, "statusLineSubagents"), .icon = icon};
    if (n) preview_seg(bar, key, true, 0, f, &v);
}

tui_node_t *status_bar_preview(ui_t *u) {
    status_settings_t set;
    status_facts_t f;
    status_settings(&set);
    status_facts(u, &set, &f);
    tui_node_t *bar = msg_node(NULL, "status", "bar", "omp.status");
    tui_node_set_bool(bar, "transparent", settings_bool("statusLine.transparent", false));
    size_t agents = 0;
    agents_counts(&agents, NULL);
    for (int right = 0; right < 2; right++) {
        const strvec_t *ids = right ? &set.right : &set.left;
        if (right) {
            preview_badge(bar, "subagent-badge", "agents", agents, &f);
            preview_badge(bar, "jobs", "job", ui_background_job_count(u), &f);
        }
        for (size_t i = 0; i < ids->n; i++) {
            status_view_t v;
            if ((agents && !strcmp(ids->v[i], "subagents")) || !status_segment(ids->v[i], &f, &set, true, &v)) continue;
            preview_seg(bar, ids->v[i], right, (int)(right ? i + 1 : ids->n - i), &f, &v);
            status_view_free(&v);
        }
    }
    if (f.hooks->n && settings_bool("statusLine.showHookStatus", true)) {
        tui_node_t *panel = msg_node(NULL, "col", NULL, "omp.status.panel");
        tui_node_add(panel, bar);
        for (size_t i = 0; i < f.hooks->n; i++) {
            char *t = status_text(f.hooks->v[i]), key[32];
            snprintf(key, sizeof key, "hook-%zu", i);
            if (*t) tui_node_set_str(msg_text(panel, key, "omp.status.hook", t), "wrap", "none");
            free(t);
        }
        bar = panel;
    }
    status_facts_free(&f);
    status_settings_free(&set);
    return bar;
}
