/* slash.c - slash-command autocomplete metadata: upstream registry order, type-indicator icons and
 * (live) descriptions from the shared registry (coding/slashcmd.c). Only commands omc implements are
 * offered. */
#include "ui/modelbrowser.h"
#include "ui/overlays.h"
#include "config/model_resolver.h"
#include "ui/ui.h"
#include "coding/modelpreset.h"
#include "modes/interactive.h"
#include "tools/jobs.h"

#include <math.h>

#include "coding/slashcmd.h"

#include "coding/advisor.h"
#include "coding/head.h"
#include "coding/modelctl.h"
#include "mcp/mcp.h"

#include <ctype.h>
#include <math.h>
#include "config/settings.h"

/* SlashCommandIconName -> symbol key (theme-class.ts `get cmd()`) */
static const char *icon_key(const char *name) {
    static const char *const MAP[][2] = {
        {"model", "icon.model"},     {"plan", "icon.plan"},           {"prewalk", "icon.prewalk"},
        {"goal", "icon.goal"},       {"pause", "icon.pause"},         {"loop", "icon.loop"},
        {"session", "icon.session"}, {"jobs", "icon.job"},            {"gauge", "icon.throughput"},
        {"context", "icon.context"}, {"ghost", "icon.ghost"},         {"agents", "icon.agents"},
        {"branch", "icon.branch"},   {"tree", "icon.worktree"},       {"signIn", "icon.input"},
        {"signOut", "icon.output"},  {"advisor", "icon.advisor"},     {"host", "icon.host"},
        {"package", "icon.package"}, {"fast", "icon.fast"},           {"voice", "icon.mic"},
        {"tools", "icon.extensionTool"}, {"rule", "icon.extensionRule"}, {"skill", "icon.extensionSkill"},
        {"mcp", "icon.extensionMcp"}, {"pin", "icon.pin"}, {"unpin", "icon.pin"},
    };
    for (size_t i = 0; i < ARRAY_LEN(MAP); i++)
        if (!strcmp(MAP[i][0], name)) return MAP[i][1];
    return NULL;
}

/* getSlashCommandTypeIcon: no icon column in the ascii preset */
static char *command_icon(const char *name) {
    if (!name || str_eq(tui_sym_preset(), "ascii")) return NULL;
    /* omc-only command, so its glyph is not in the generated symbols.json: nf-fa-bell_slash (U+F1F6) / U+1F515 */
    if (!strcmp(name, "quiet")) return xstrdup(str_eq(tui_sym_preset(), "nerd") ? "\xef\x87\xb6" : "\xf0\x9f\x94\x95");
    const char *k = icon_key(name);
    char *key = k ? xstrdup(k) : xasprintf("cmd.%s", name);
    const char *g = tui_sym(key);
    free(key);
    return g && *g ? xstrdup(g) : NULL;
}

/* live description (getTuiAutocompleteDescription) for the commands omc implements */
static char *live_description(void *ud, const char *name) {
    ui_t *u = ud;
    if (!u || !u->app) return NULL;
    app_t *a = u->app;
    if (!strcmp(name, "model") || !strcmp(name, "switch")) { /* modelAutocompleteDescription */
        char *m = a->model ? xasprintf("Model: %s/%s", a->model->provider, a->model->id) : xstrdup("Model: none selected");
        return m;
    }
    if (!strcmp(name, "fast") || !strcmp(name, "ultrafast")) { /* speedToggle: speedTierEnabled */
        bool ultra = name[0] == 'u', ultra_on = app_ultrafast_mode_enabled(a);
        bool on = ultra ? ultra_on : !ultra_on && app_fast_mode_enabled(a);
        return xasprintf("%s: %s", ultra ? "Ultrafast" : "Fast", on ? "on" : "off");
    }
    if (!strcmp(name, "plan")) {
        if (!settings_bool("plan.enabled", true)) return xstrdup("Plan: disabled in settings");
        if (a->plan_mode) {
            const char *pf = a->plan_file ? strrchr(a->plan_file, '/') : NULL;
            return pf ? xasprintf("Plan: on (%s)", pf + 1) : xstrdup("Plan: on");
        }
        if (app_goal(a) && goal_enabled(app_goal(a))) return xstrdup("Plan: blocked by goal mode");
        return xstrdup("Plan: off");
    }
    if (!strcmp(name, "plan-review")) return xstrdup(a->plan_mode ? "Plan review: available" : "Plan review: plan mode inactive");
    if (!strcmp(name, "modelpreset")) {
        strvec_t names = mp_names();
        char *r = names.n ? xasprintf("Presets: %zu saved", names.n) : xstrdup("Presets: none saved");
        strvec_free(&names);
        return r;
    }
    if (!strcmp(name, "todo")) { /* the session todo state */
        size_t pending = 0, active = 0, done = 0, total = 0;
        json_t *p, *t;
        pthread_mutex_lock(&a->env->mu);
        json_arr_foreach(a->env->todo.phases, i, p) json_arr_foreach(json_get(p, "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            total++;
            pending += str_eq(st, "pending");
            active += str_eq(st, "in_progress");
            done += str_eq(st, "completed");
        }
        pthread_mutex_unlock(&a->env->mu);
        if (!total) return xstrdup("Todos: none");
        return xasprintf("Todos: %zu open (%zu in progress, %zu done)", pending + active, active, done);
    }
    if (!strcmp(name, "jobs")) {
        json_t *snap = jobs_snapshot(a->env->jobs), *x;
        size_t running = 0, recent = 0;
        json_arr_foreach(snap, i, x) {
            if (str_eq(json_get_str(x, "status"), "running")) running++;
            else recent++;
        }
        json_free(snap);
        if (recent > 5) recent = 5;
        if (!running && !recent) return xstrdup("Jobs: none");
        return xasprintf("Jobs: %zu running, %zu recent", running, recent);
    }
    if (!strcmp(name, "context")) {
        if (!a->model || a->model->context_window <= 0) return xstrdup("Context: unavailable");
        int64_t used = ui_context_used(a), win = a->model->context_window;
        char *t = slash_locale_int(used), *w = slash_locale_int(win);
        char *r = xasprintf("Context: %.0f%% (%s/%s)", round((double)used / (double)win * 100), t, w);
        free(t);
        free(w);
        return r;
    }
    if (!strcmp(name, "goal")) {
        if (a->plan_mode) return xstrdup("Goal: blocked by plan mode");
        return app_goal(a) ? xstrdup(goal_enabled(app_goal(a)) ? "Goal: active" : "Goal: paused") : xstrdup("Goal: off");
    }
    if (!strcmp(name, "advisor")) {
        if (a->advisor) {
            json_t *st = advisor_stats(a->advisor), *m = json_get(st, "model");
            char *s = m ? xasprintf("Advisor: on (%s/%s)", json_get_str(m, "provider"), json_get_str(m, "id")) : xstrdup("Advisor: off");
            json_free(st);
            return s;
        }
        return xstrdup(a->advisor_enabled ? "Advisor: configured, no model" : "Advisor: off");
    }
    if (!strcmp(name, "schedule")) return ix_schedule_count() ? xasprintf("Scheduled: %zu", ix_schedule_count()) : NULL;
    if (!strcmp(name, "extended-context")) return modelctl_extended_context_description();
    if (!strcmp(name, "fast") || !strcmp(name, "ultrafast")) { /* speedToggle getTuiAutocompleteDescription */
        bool ultra = !strcmp(name, "ultrafast");
        const char *label = ultra ? "Ultrafast" : "Fast";
        if (a->model && !ai_realizes_service_tier_setting(ai_model_speed_tier(ultra ? AI_SPEED_ULTRAFAST : AI_SPEED_FAST), a->model))
            return xasprintf("%s: unavailable for %s", label, a->model->id);
        bool uon = app_ultrafast_mode_enabled(a), on = ultra ? uon : !uon && app_fast_mode_enabled(a);
        return xasprintf("%s: %s", label, on ? "on" : "off");
    }
    if (!strcmp(name, "effort")) /* configuredThinkingLevel(): none for a model without a reasoning dial */
        return xasprintf("Thinking: %s", slash_configured_thinking(a));
    if (!strcmp(name, "clear")) return xstrdup(u->worker_running ? "Clear: unavailable while streaming" : "Clear: drop context, keep session");
    if (!strcmp(name, "compact")) {
        json_t *st = app_stats(a);
        int64_t win = json_get_int(st, "contextWindow", 0);
        double pct = json_get_num(st, "contextPercent", 0);
        json_free(st);
        if (win <= 0) return xstrdup("Compact: context unavailable");
        return xasprintf("Compact: context %d%% used", (int)lround(pct));
    }
    if (!strcmp(name, "reload")) /* reloadTargetHoldsChange: the focused subagent, else main */
        return xstrdup(head_held(u->view ? u->view : a) ? "Reload: changes held to fold; /reload applies them now"
                                                        : "Reload: nothing held to fold; picks up disk edits");
    if (!strcmp(name, "tools")) {
        size_t n = a->agent->tools.n;
        return n ? xasprintf("Tools: %zu active / %zu available", n, n) : xstrdup("Tools: none available");
    }
    if (!strcmp(name, "login")) return xstrdup("Login: choose provider");
    if (!strcmp(name, "loop")) return loop_autocomplete_description(u->loop);
    return xc_description(u, name); /* modes/extractl.c */
}

/* ---------- argument completion + inline hints (builtin-completions.ts) ---------- */

static char *lower_dup(const char *s) {
    char *l = xstrdup(s);
    for (char *p = l; *p; p++) *p = (char)tolower((unsigned char)*p);
    return l;
}

/* subcommandRemainderHint: the rest of the name, then its usage */
static char *sub_remainder(const slash_sub_t *sub, size_t typed) {
    char *h = xasprintf("%s%s%s", sub->name + MIN(typed, strlen(sub->name)), sub->usage ? " " : "", sub->usage ? sub->usage : "");
    if (!*h) {
        free(h);
        return NULL;
    }
    return h;
}

/* buildModelRoleCompletions (/model, /switch): an `@` argument lists the configured role aliases (cycle order first),
 * keeping a typed `:suffix`; other arguments complete through the model mention palette (editor.c model argument) */
static void model_role_completions(const char *arg, tui_ac_result_t *out) {
    if (arg[0] != '@') return;
    const char *colon = strchr(arg, ':');
    const char *suffix = colon ? colon : "";
    char *query = colon ? xstrndup(arg, (size_t)(colon - arg)) : xstrdup(arg);
    char *lower = lower_dup(query);
    strvec_t roles = app_cycle_order(), known = mr_known_roles();
    for (size_t i = 0; i < known.n; i++)
        if (!strvec_contains(&roles, known.v[i])) strvec_push(&roles, known.v[i]);
    for (size_t i = 0; i < roles.n; i++) {
        const char *configured = mr_role_get(roles.v[i]);
        if (!configured) continue;
        char *alias = xasprintf("@%s", roles.v[i]), *la = lower_dup(alias);
        if (strstr(la, lower)) {
            char *val = xasprintf("%s%s ", alias, suffix);
            tui_ac_result_add(out, val, alias, configured);
            strvec_push(&out->ghosts, "");
            free(val);
        }
        free(la);
        free(alias);
    }
    strvec_free(&roles);
    strvec_free(&known);
    free(lower);
    free(query);
}

/* buildEffortArgumentCompletions: the live selectors the lowercased prefix starts, with their descriptions (the
 * configured one marked "(current)") */
static void effort_choices(ui_t *u, const slash_cmd_t *c, const char *low, strvec_t *names, strvec_t *descs) {
    strvec_t lv = {0};
    slash_effort_selectors(u->app, &lv);
    for (size_t i = 0; i < lv.n; i++) {
        if (!str_starts(lv.v[i], low)) continue;
        const char *desc = "";
        for (size_t k = 0; k < c->nsubs; k++)
            if (!strcmp(c->subs[k].name, lv.v[i])) desc = c->subs[k].description;
        strvec_push(names, lv.v[i]);
        strvec_push_own(descs, !strcmp(lv.v[i], slash_configured_thinking(u->app)) ? xasprintf("%s (current)", desc) : xstrdup(desc));
    }
    strvec_free(&lv);
}

static int slash_args(void *ud, const char *name, const char *arg, tui_ac_result_t *out) {
    ui_t *u = ud;
    const slash_cmd_t *c = slash_lookup(name);
    if (!c) return 0;
    bool blank = true;
    for (const char *p = arg; *p; p++)
        if (!isspace((unsigned char)*p)) blank = false;
    if (!c->allow_args) return blank ? -1 : 0;
    if (!strcmp(c->name, "mcp") && strchr(arg, ' ')) return ui_mcp_complete(u, arg, out); /* server names */
    if (strchr(arg, ' ')) return 0; /* past the subcommand */
    if (!strcmp(c->name, "switch") || !strcmp(c->name, "model")) {
        model_role_completions(arg, out);
        return out->items.n ? 1 : 0;
    }
    char *low = lower_dup(arg);
    if (!strcmp(c->name, "effort")) { /* buildEffortArgumentCompletions: the live selector list */
        strvec_t names = {0}, descs = {0};
        effort_choices(u, c, low, &names, &descs);
        for (size_t i = 0; i < names.n; i++) {
            char *val = xasprintf("%s ", names.v[i]);
            tui_ac_result_add(out, val, names.v[i], descs.v[i]);
            strvec_push(&out->ghosts, "");
            free(val);
        }
        strvec_free(&names);
        strvec_free(&descs);
        free(low);
        return out->items.n ? 1 : 0;
    }
    if (!c->nsubs || (c->sub_optional && !*arg)) {
        free(low);
        return 0;
    }
    /* buildReloadArgumentCompletions: each option notes whether context changes are held for the warm cache */
    const char *note = !strcmp(c->name, "reload") ? head_held(u->view ? u->view : u->app) ? "changes held to fold" : "nothing held to fold"
                                                  : NULL;
    for (size_t i = 0; i < c->nsubs; i++) {
        if (strncmp(c->subs[i].name, low, strlen(low))) continue;
        char *val = xasprintf("%s ", c->subs[i].name);
        char *desc = note ? xasprintf("%s (%s)", c->subs[i].description, note) : NULL;
        tui_ac_result_add(out, val, c->subs[i].name, desc ? desc : c->subs[i].description);
        free(desc);
        char *h = sub_remainder(&c->subs[i], strlen(low));
        strvec_push(&out->ghosts, h ? h : "");
        free(h);
        free(val);
    }
    free(low);
    return out->items.n ? 1 : 0;
}

/* inline slash commands (builtin-registry.ts buildTuiBuiltinSlashCommands): 2 when the command has reviewed inline
 * choices (inlineArgumentCompleter, or subcommands marked inline), 1 for a bare inline command, 0 otherwise */
static int slash_inline_kind(void *ud, const char *name) {
    const slash_cmd_t *c = slash_lookup(name);
    if (!c || !c->inline_) return 0;
    if (c->inline_args) return 2;
    for (size_t i = 0; i < c->nsubs; i++)
        if (c->subs[i].inline_) return 2;
    return 1;
}

/* getInlineArgumentCompletions: the exact, finite choices the prefix starts (on/off toggles, the live effort levels,
 * the reviewed subcommands); a focused subagent view keeps the ones it runs. Each row runs `/name choice`. */
static bool slash_inline_args(void *ud, const char *name, const char *prefix, tui_ac_result_t *out) {
    ui_t *u = ud;
    const slash_cmd_t *c = slash_lookup(name);
    if (!c || !c->inline_ || strchr(prefix, ' ')) return false;
    char *low = lower_dup(prefix);
    strvec_t names = {0}, descs = {0};
    if (str_eq(c->inline_args, "effort")) effort_choices(u, c, low, &names, &descs);
    else if (str_eq(c->inline_args, "toggle")) {
        static const char *const TOGGLE[][2] = {{"on", "Enable this mode"}, {"off", "Disable this mode"}};
        for (size_t i = 0; i < 2; i++)
            if (str_starts(TOGGLE[i][0], low)) strvec_push(&names, TOGGLE[i][0]), strvec_push(&descs, TOGGLE[i][1]);
    } else {
        for (size_t i = 0; i < c->nsubs; i++)
            if (c->subs[i].inline_ && str_starts(c->subs[i].name, low))
                strvec_push(&names, c->subs[i].name), strvec_push(&descs, c->subs[i].description);
    }
    for (size_t i = 0; i < names.n; i++) {
        if (u->view && !ix_subagent_command(c->name, names.v[i])) continue;
        char *action = xasprintf("slash:%s %s", c->name, names.v[i]);
        tui_ac_result_add_inline(out, names.v[i], descs.v[i], NULL, action, NULL);
        free(action);
    }
    strvec_free(&names);
    strvec_free(&descs);
    free(low);
    return out->items.n > 0;
}

static char *slash_inline_hint(void *ud, const char *name, const char *arg) {
    ui_t *u = ud;
    const slash_cmd_t *c = slash_lookup(name);
    if (!c) return NULL;
    while (*arg == ' ' || *arg == '\t') arg++;
    if (!strcmp(c->name, "effort")) { /* buildEffortInlineHint */
        if (!*arg || strchr(arg, ' ')) return NULL;
        char *low = lower_dup(arg), *h = NULL;
        strvec_t lv = {0};
        slash_effort_selectors(u->app, &lv);
        for (size_t i = 0; i < lv.n && !h; i++)
            if (!strncmp(lv.v[i], low, strlen(low)) && strcmp(lv.v[i], low)) h = xstrdup(lv.v[i] + strlen(low));
        strvec_free(&lv);
        free(low);
        return h;
    }
    if (c->nsubs) { /* buildSubcommandInlineHint */
        const char *sp = strchr(arg, ' ');
        if (!sp) {
            if (!*arg) {
                if (!c->sub_optional) return NULL;
                sb_t b = SB_INIT;
                sb_putc(&b, '[');
                for (size_t i = 0; i < c->nsubs; i++) sb_appendf(&b, "%s%s", i ? "|" : "", c->subs[i].name);
                sb_putc(&b, ']');
                return sb_detach(&b);
            }
            char *low = lower_dup(arg), *h = NULL;
            for (size_t i = 0; i < c->nsubs && !h; i++)
                if (!strncmp(c->subs[i].name, low, strlen(low))) h = sub_remainder(&c->subs[i], strlen(low));
            free(low);
            return h;
        }
        char *sub = xstrndup(arg, (size_t)(sp - arg));
        char *low = lower_dup(sub);
        free(sub);
        const slash_sub_t *found = NULL;
        for (size_t i = 0; i < c->nsubs; i++)
            if (!strcmp(c->subs[i].name, low)) found = &c->subs[i];
        free(low);
        if (!found || !found->usage) return NULL;
        const char *after = sp + 1;
        if (!*after) return xstrdup(found->usage);
        /* the usage words not covered by the typed ones */
        size_t typed = 0;
        bool in = false;
        for (const char *p = after; *p; p++) {
            bool ws = isspace((unsigned char)*p);
            if (!ws && !in) typed++;
            in = !ws;
        }
        const char *rest = found->usage;
        for (size_t k = 0; k < typed && rest; k++) {
            rest = strchr(rest, ' ');
            if (rest) rest++;
        }
        return rest && *rest ? xstrdup(rest) : NULL;
    }
    if (c->inline_hint && !*arg) return xstrdup(c->inline_hint); /* buildStaticInlineHint */
    return NULL;
}

/* argument hints show on one line (replaceTabs, CR/LF -> space) */
static char *one_line_hint(const char *h) {
    if (!h || !*h) return NULL;
    sb_t b = SB_INIT;
    for (const char *p = h; *p; p++) {
        if (*p == '\t') sb_append(&b, "   ");
        else if (*p == '\r' || *p == '\n') {
            while (p[1] == '\r' || p[1] == '\n') p++;
            sb_putc(&b, ' ');
        } else sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

void ui_slash_register(ui_t *u, tui_ac_default_t *ac) {
    /* #buildPendingSlashCommands (builtins, MCP prompt commands, `skill:<name>`), then the file commands and
     * the prompt templates no earlier command (or alias) names (#rebuildSlashCommandAutocomplete) */
    for (size_t i = 0; i < slash_count(); i++) {
        const slash_cmd_t *c = slash_at(i);
        char *d = slash_format_description(c->description, tui_key_hint);
        char *icon = command_icon(c->icon);
        tui_ac_default_add_command_icon(ac, c->name, d, icon);
        for (size_t k = 0; k < c->aliases.n; k++) tui_ac_default_add_alias(ac, c->name, c->aliases.v[k]);
        if (c->no_file_args) strvec_push(&ac->no_file_args, c->name);
        free(icon);
        free(d);
    }
    app_t *a = u->app;
    if (a && a->mcp) {
        char *icon = command_icon("mcp");
        json_t *mc = mcp_prompt_commands(a->mcp), *c;
        json_arr_foreach(mc, i, c) {
            char *d = xasprintf("%s (bundled)", json_get_str(c, "description"));
            tui_ac_default_add_command_icon(ac, json_get_str(c, "name"), d, icon);
            free(d);
        }
        json_free(mc);
        free(icon);
    }
    if (a && settings_bool("skills.enableSkillCommands", true)) {
        char *icon = command_icon("skill");
        for (size_t i = 0; i < a->disc.skills.n; i++) {
            char *n = xasprintf("skill:%s", a->disc.skills.v[i].name);
            tui_ac_default_add_command_icon(ac, n, a->disc.skills.v[i].description, icon);
            free(n);
        }
        free(icon);
    }
    if (a) {
        char *icon = command_icon("prompt");
        for (size_t i = 0; i < a->file_cmds.n; i++) {
            const file_cmd_t *f = &a->file_cmds.v[i];
            char *h = one_line_hint(f->argument_hint);
            tui_ac_default_add_command_hint(ac, f->name, f->description, icon, h);
            free(h);
        }
        for (size_t i = 0; i < a->prompt_tpls.n; i++) {
            const prompt_tpl_t *t = &a->prompt_tpls.v[i];
            if (strvec_contains(&ac->commands, t->name) || strvec_contains(&ac->alias_names, t->name)) continue;
            tui_ac_default_add_command_icon(ac, t->name, t->description, icon);
        }
        free(icon);
    }
    ac->describe = live_description;
    ac->describe_ud = u;
    ac->args = slash_args;
    ac->inline_hint = slash_inline_hint;
    ac->inline_kind = slash_inline_kind;
    ac->inline_args = slash_inline_args;
    ac->args_ud = u;
}
