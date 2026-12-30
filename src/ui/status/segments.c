/* segments.c - the status line's segments: each id becomes a view, or nothing while it has nothing to show (port of omp
 * ui/status/segments.ts, view-model/status-line/presets.ts). What changes upstream in a segment changes here, once: the spans, icon
 * and tone a Tern terminal gets, and beside them the pieces look.c draws in any other terminal. */
#include "ui/status/status.h"

#include "coding/goal.h"
#include "coding/loop.h"
#include "config/settings.h"
#include "ui/messages/messages.h"

#include <time.h>
#include <unistd.h>

/* ---------- settings ---------- */

static void preset_def(const char *name, status_settings_t *s) {
    static const struct {
        const char *name, *left, *right, *sep, *opts;
    } P[] = {
        {"default", "pi vim model mode collab stream path git pr context_pct cost", "session_name", "powerline-thin",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":40,\"stripWorkPrefix\":true},"
         "\"git\":{\"showBranch\":true,\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true}}"},
        {"minimal", "vim path git", "session_name mode context_pct", "slash",
         "{\"path\":{\"abbreviate\":true,\"maxLength\":30},\"git\":{\"showBranch\":true,\"showStaged\":false,\"showUnstaged\":false,"
         "\"showUntracked\":false}}"},
        {"compact", "vim model mode git pr", "session_name cost context_pct", "powerline-thin",
         "{\"model\":{\"showThinkingLevel\":false},\"git\":{\"showBranch\":true,\"showStaged\":true,\"showUnstaged\":true,"
         "\"showUntracked\":false}}"},
        {"full", "pi vim hostname model mode path git pr subagents",
         "session_name cache_hit token_in token_out token_rate cache_read cache usage cost context_pct time_spent time", "powerline",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":50},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true},\"time\":{\"format\":\"24h\",\"showSeconds\":false}}"},
        {"nerd", "pi vim hostname model mode path git pr session subagents",
         "session_name token_in token_out cache_read cache_write token_rate cache usage cost context_pct context_total time_spent time",
         "powerline",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":60},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true},\"time\":{\"format\":\"24h\",\"showSeconds\":true}}"},
        {"ascii", "vim model mode path git pr", "session_name token_total cost context_pct", "ascii",
         "{\"model\":{\"showThinkingLevel\":true},\"path\":{\"abbreviate\":true,\"maxLength\":40},\"git\":{\"showBranch\":true,"
         "\"showStaged\":true,\"showUnstaged\":true,\"showUntracked\":true}}"},
        {"custom", "vim model mode path git pr", "session_name token_total cost context_pct", "powerline-thin", "{}"},
    };
    size_t idx = 0;
    for (size_t i = 0; i < ARRAY_LEN(P); i++)
        if (str_eq(name, P[i].name)) idx = i;
    char *l = xstrdup(P[idx].left), *r = xstrdup(P[idx].right);
    for (char *t = strtok(l, " "); t; t = strtok(NULL, " ")) strvec_push(&s->left, t);
    for (char *t = strtok(r, " "); t; t = strtok(NULL, " ")) strvec_push(&s->right, t);
    free(l);
    free(r);
    s->separator = P[idx].sep;
    s->opts = json_parse_str(P[idx].opts);
}

/* effectiveStatusSettings: the preset's segments and options under the user's; segment lists apply to `custom` only */
void status_settings(status_settings_t *s) {
    memset(s, 0, sizeof *s);
    s->path_max = -1;
    const char *preset = settings_str("statusLine.preset", "default");
    preset_def(preset, s);
    if (str_eq(preset, "custom")) {
        json_t *l = settings_get("statusLine.leftSegments"), *r = settings_get("statusLine.rightSegments"), *x;
        if (json_is_arr(l)) {
            strvec_free(&s->left);
            json_arr_foreach(l, i, x) if (json_is_str(x)) strvec_push(&s->left, json_sv(x));
        }
        if (json_is_arr(r)) {
            strvec_free(&s->right);
            json_arr_foreach(r, i, x) if (json_is_str(x)) strvec_push(&s->right, json_sv(x));
        }
    }
    const char *sep = settings_str("statusLine.separator", NULL);
    if (sep && *sep) s->separator = sep;
    json_t *so = settings_get("statusLine.segmentOptions");
    if (json_is_obj(so)) json_merge(s->opts, so);
    s->compact_thinking = settings_bool("statusLine.compactThinkingLevel", true);
    s->session_accent = settings_bool("statusLine.sessionAccent", true);
}

void status_settings_free(status_settings_t *s) {
    strvec_free(&s->left);
    strvec_free(&s->right);
    json_free(s->opts);
}

bool status_shows(const status_settings_t *s, const char *id) { return strvec_contains(&s->left, id) || strvec_contains(&s->right, id); }

/* ---------- building a view ---------- */

typedef struct {
    const status_facts_t *f;
    const status_settings_t *s;
    status_view_t *v;
    const char *seg; /* its id: the key of its options */
    bool accent;     /* the session has a color of its own */
} seg_t;

static const json_t *option(const seg_t *g, const char *key) { return json_get(json_get(g->s->opts, g->seg), key); }
static bool flag(const seg_t *g, const char *key, bool def) { return json_get_bool(json_get(g->s->opts, g->seg), key, def); }

/* the style token of session-accented text: a Tern terminal's, and the look's */
static const char *native_accent(const seg_t *g, const char *color) { return g->accent ? "accent" : color; }
static const char *look_accent(const seg_t *g, const char *color) { return g->accent ? "sessionAccent" : color; }

static void span(const seg_t *g, const char *t, const char *s) {
    if (g->v->native) msg_span(g->v->spans, t, s);
}

static void PRINTF_LIKE(3, 4) spanf(const seg_t *g, const char *s, const char *fmt, ...) {
    if (!g->v->native) return;
    va_list ap;
    va_start(ap, fmt);
    char *t = xvasprintf(fmt, ap);
    va_end(ap);
    msg_span(g->v->spans, t, s);
    free(t);
}

static status_piece_t *add(status_view_t *v, status_piece_t p) {
    vec_push(&v->pieces, p);
    return &v->pieces.v[v->pieces.n - 1];
}

/* the piece added, for its rarer fields; a dummy while the look is not wanted */
static status_piece_t g_unused;
static status_piece_t *text(const seg_t *g, const char *t, const char *s) {
    if (g->v->native) return &g_unused;
    return add(g->v, (status_piece_t){.kind = STATUS_TEXT, .t = xstrdup(t), .s = s});
}
static status_piece_t *icon(const seg_t *g, const char *key, const char *s) {
    if (g->v->native) return &g_unused;
    return add(g->v, (status_piece_t){.kind = STATUS_ICON, .icon = key, .s = s});
}

static const char *or_sym(const char *key, const char *fallback) { return *tui_sym(key) ? key : fallback; }

/* an icon and a text in one color: most segments */
static void labelled(const seg_t *g, const char *t, const char *key, const char *name, const char *color, bool accented) {
    span(g, t, accented ? native_accent(g, color) : color);
    const char *s = accented ? look_accent(g, color) : color;
    if (key) icon(g, key, s);
    text(g, t, s);
    g->v->icon = name;
}

/* ---------- brand ---------- */

bool status_draft(const status_facts_t *f, status_view_t *v) {
    if (f->draft == UI_DRAFT_NONE) return false;
    if (f->draft == UI_DRAFT_BTW) {
        add(v, (status_piece_t){.kind = STATUS_TEXT, .t = xstrdup("btw"), .s = "btwMode"});
        return true;
    }
    bool py = f->draft == UI_DRAFT_PYTHON;
    add(v, (status_piece_t){.kind = STATUS_ICON, .icon = py ? "lang.python" : "lang.shell", .space = STATUS_NONE,
                            .s = py ? (f->draft_excluded ? "pythonMode faint" : "pythonMode")
                                    : (f->draft_excluded ? "bashMode faint" : "bashMode")});
    return true;
}

/* The brand; a viewed subagent's ghost and id, else the draft's mode, take its place. */
static bool seg_pi(const seg_t *g) {
    if (g->f->focused_agent) {
        labelled(g, g->f->focused_agent, "icon.ghost", "ghost", "warning", false);
        g->v->tone = "warning";
        return true;
    }
    if (!g->v->native && status_draft(g->f, g->v)) return true;
    if (!g->v->native) add(g->v, (status_piece_t){.kind = STATUS_BRAND});
    g->v->icon = "omp";
    g->v->tone = "muted";
    return true;
}

/* ---------- model ---------- */

const char *status_thinking_word(const status_facts_t *f) {
    if (!f->model || !f->model->reasoning) return NULL;
    if (f->auto_thinking) return f->auto_resolved < 0 ? "auto" : effort_name((ai_effort_t)f->auto_resolved);
    return effort_name(f->effort);
}

/* theme token of a thinking level's color */
static const char *thinking_token(const char *level) {
    static const char *const COLORS[][2] = {
        {"off", "thinkingOff"}, {"minimal", "thinkingMinimal"}, {"low", "thinkingLow"}, {"medium", "thinkingMedium"},
        {"high", "thinkingHigh"}, {"xhigh", "thinkingXhigh"}, {"max", "thinkingMax"}, {"persistent", "thinkingPersistent"},
    };
    for (size_t i = 0; i < ARRAY_LEN(COLORS); i++)
        if (!strcmp(level, COLORS[i][0])) return COLORS[i][1];
    return "muted";
}

/* symbol key of a level: `thinking.high`; `off` has the disabled mark */
static const char *thinking_icon(ai_effort_t level) {
    static const char *const KEYS[] = {
        [EFFORT_OFF] = "status.disabled", [EFFORT_MINIMAL] = "thinking.minimal", [EFFORT_LOW] = "thinking.low",
        [EFFORT_MEDIUM] = "thinking.medium", [EFFORT_HIGH] = "thinking.high", [EFFORT_XHIGH] = "thinking.xhigh",
        [EFFORT_MAX] = "thinking.max", [EFFORT_PERSISTENT] = "thinking.persistent",
    };
    return KEYS[level];
}

/* modelLabel: segmentOptions.model `display` id|full shows the selector instead of the name, `showProvider` prefixes
 * the provider, `maxLength` cuts the end with `…`; sanitized to one row (ids and providers come from custom configs) */
static char *model_label(const seg_t *g) {
    const ai_model_t *m = g->f->model;
    const char *id = m && m->id && *m->id ? m->id : "no-model";
    const char *raw = m && m->name && *m->name ? m->name : id;
    const char *name = str_starts(raw, "Claude ") ? raw + 7 : raw;
    const char *display = json_sv(option(g, "display"));
    bool ids = str_eq(display, "id") || str_eq(display, "full");
    char *label = str_eq(display, "full") && strcmp(name, id) ? xasprintf("%s (%s)", id, name) : xstrdup(ids ? id : name);
    if (flag(g, "showProvider", false) && m && m->provider && *m->provider) {
        /* id and full keep the provider id; name mode shows its display name */
        char *p = xasprintf("%s/%s", ids ? m->provider : catalog_provider_display_name(m->provider), label);
        free(label);
        label = p;
    }
    char *clean = status_text(label);
    free(label);
    if (json_is_num(option(g, "maxLength"))) {
        char *t = tui_truncate_to_width(clean, (int)MAX(0, json_get_int(json_get(g->s->opts, g->seg), "maxLength", 0)), NULL);
        free(clean);
        clean = t;
    }
    return clean;
}

/* the look's thinking display: `◒ high`, `⦸ off`, `⟳ auto`, `⟳ high` */
static void thinking_suffix(const seg_t *g, const char *s) {
    const status_facts_t *f = g->f;
    icon(g, "sep.dot", s)->space = STATUS_NONE;
    if (f->auto_thinking) {
        /* the auto indicator stays on a resolved level so it reads differently from a pinned one */
        icon(g, "thinking.autoPending", s);
        text(g, status_thinking_word(f), s);
    } else if (f->effort == EFFORT_OFF) {
        icon(g, "status.disabled", s);
        text(g, "off", s);
    } else {
        status_piece_t *p = icon(g, thinking_icon(f->effort), s);
        p->space = STATUS_NONE;
        if (!g->v->native) p->t = xstrdup(effort_name(f->effort));
    }
}

/* the level before the model's name, in place of the model's icon */
static void thinking_lead(const seg_t *g, const char *s) {
    const status_facts_t *f = g->f;
    if (g->v->native) return;
    if (f->auto_thinking) icon(g, "thinking.autoPending", s)->lead = true;
    if (f->auto_thinking && f->auto_resolved < 0) return;
    ai_effort_t level = f->auto_thinking ? (ai_effort_t)f->auto_resolved : f->effort;
    status_piece_t *p = icon(g, thinking_icon(level), s);
    p->lead = true;
    p->t = xasprintf("%s ", effort_name(level));
}

static bool seg_model(const seg_t *g) {
    const status_facts_t *f = g->f;
    const char *look = look_accent(g, "statusLineModel"), *native = native_accent(g, "statusLineModel");
    const char *level = flag(g, "showThinkingLevel", true) ? status_thinking_word(f) : NULL;
    bool compact = g->s->compact_thinking && level;
    if (compact) thinking_lead(g, look);
    else icon(g, "icon.model", look);
    char *name = model_label(g);
    text(g, name, look);
    if (g->v->native) {
        char *plain = tui_strip_ansi(name); /* a cut label ends in a reset */
        span(g, plain, native);
        free(plain);
    }
    free(name);
    if (f->advisor != STATUS_ADVISOR_NONE) {
        /* success while an advisor runs; a configured advisor without a model is dim, with the closed eye (nothing will
         * review the turn) */
        bool runs = f->advisor == STATUS_ADVISOR_RUNNING;
        const char *key = runs ? "icon.advisor" : or_sym("icon.advisorClosed", "icon.advisor"), *color = runs ? "success" : "dim";
        icon(g, key, color)->space = STATUS_BEFORE;
        spanf(g, color, " %s", tui_sym(key));
    }
    bool tail = false; /* what trails the name in its color is a run of its own */
    if (f->fast_tier) {
        const char *key = !strcmp(f->fast_tier, "ultrafast") ? "cmd.rocket" : "icon.fast";
        status_piece_t *p = icon(g, key, look);
        p->space = STATUS_BEFORE;
        p->own_run = tail = *tui_sym(key) != 0;
        spanf(g, native, " %s", tui_sym(key));
    }
    if (!compact && level) {
        size_t at = g->v->pieces.n;
        thinking_suffix(g, look);
        if (!g->v->native) g->v->pieces.v[at].own_run = !tail;
    }
    if (level) span(g, " \xc2\xb7 ", "dim"), span(g, level, thinking_token(level));
    if (f->slow_label) { /* Anthropic usage-limit stage (wrap-up allowance or low priority) */
        icon(g, "sep.dot", "warning")->space = STATUS_NONE;
        text(g, f->slow_label, "warning");
        spanf(g, "warning", "%s%s", tui_sym("sep.dot"), f->slow_label);
        g->v->tone = "warning";
    }
    g->v->icon = "model";
    return true;
}

/* ---------- mode ---------- */

static bool seg_goal(const seg_t *g) {
    static const struct {
        const char *status, *key, *name, *color;
    } LOOKS[] = {
        {"active", "icon.goal", "goal", "accent"},
        {"paused", "icon.pause", "pause", "warning"},
        {"complete", "status.success", "success", "success"},
        {"budget-limited", "status.warning", "warning", "warning"},
        {"dropped", "status.aborted", "aborted", "dim"},
    };
    const goal_t *goal = g->f->goal;
    const char *status = goal_enabled(goal) ? goal_status(goal) : "paused";
    size_t at = 0;
    for (size_t i = 0; i < ARRAY_LEN(LOOKS); i++)
        if (str_eq(status, LOOKS[i].status)) at = i;
    sb_t b = SB_INIT;
    sb_append(&b, "Goal");
    if (g->f->goal_budget) { /* formatGoalBudget: used[/budget] */
        char *used = fmt_number((double)goal_used(goal), -1), *budget = goal_budget(goal) ? fmt_number((double)goal_budget(goal), -1) : NULL;
        sb_appendf(&b, " %s%s%s", used, budget ? "/" : "", budget ? budget : "");
        free(used), free(budget);
    }
    const char *key = at == 1 ? or_sym("icon.pause", "status.pending") : LOOKS[at].key, *color = LOOKS[at].color;
    labelled(g, sb_cstr(&b), key, LOOKS[at].name, color, at == 0);
    if (at == 1 || at == 3) g->v->tone = "warning";
    else if (at == 2) g->v->tone = "success";
    sb_free(&b);
    return true;
}

static bool seg_loop(const seg_t *g) { /* /loop: state, budget left, condition */
    const loop_state_t *lp = g->f->loop;
    char *label = loop_status_label(lp), *limit = loop_format_limit(&lp->limit, mono_ms());
    char *cond = lp->has_cond ? loop_summarize_condition(&lp->cond, 40) : NULL;
    char *all = xasprintf("%s%s%s%s%s", label, limit ? " " : "", limit ? limit : "", cond ? " " : "", cond ? cond : "");
    labelled(g, all, lp->paused ? or_sym("icon.pause", "icon.loop") : "icon.loop", lp->paused ? "pause" : "loop",
             lp->paused ? "warning" : "customMessageLabel", false);
    if (lp->paused) g->v->tone = "warning";
    free(all), free(cond), free(limit), free(label);
    return true;
}

static bool seg_mode(const seg_t *g) {
    if (g->f->plan) {
        labelled(g, "Plan", "icon.plan", "plan", "accent", true);
        return true;
    }
    return g->f->goal ? seg_goal(g) : g->f->loop && seg_loop(g);
}

/* ---------- place ---------- */

/* the parent dims, the leaf reads strong */
static void path_spans(const seg_t *g, const char *path) {
    if (!g->v->native) return;
    const char *leaf = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' && p[1]) leaf = p + 1;
    char *parent = xstrndup(path, (size_t)(leaf - path));
    if (*parent) span(g, parent, "statusLinePath dim");
    span(g, leaf, "statusLinePath strong");
    free(parent);
}

static bool seg_path(const seg_t *g) {
    bool strip = flag(g, "stripWorkPrefix", true), scratch = false;
    const json_t *opts = json_get(g->s->opts, g->seg);
    /* a linked git worktree (/wt, PR checkouts): the project name, plus the worktree dir when it is not the branch name */
    const char *worktree = strip ? g->f->worktree : NULL;
    char *shown = worktree ? xstrdup(worktree) : status_cwd(g->f->cwd, strip, flag(g, "abbreviate", true), &scratch);
    int max = g->s->path_max >= 0 ? g->s->path_max : (int)json_get_int(opts, "maxLength", 40);
    /* `truncate`: `start` (default) keeps the tail, `end` keeps the head, cut in terminal cells */
    char *cut = str_eq(json_get_str(opts, "truncate"), "end") ? tui_truncate_to_width(shown, MAX(0, max), NULL) : status_clamp_start(shown, max);
    path_spans(g, !worktree && json_get(opts, "maxLength") ? cut : shown);
    icon(g, worktree ? "icon.worktree" : scratch ? "icon.scratchFolder" : "icon.folder", "statusLinePath");
    text(g, cut, "statusLinePath");
    g->v->icon = worktree ? "worktree" : scratch ? "scratch-folder" : "folder";
    free(cut), free(shown);
    return true;
}

static bool seg_git(const seg_t *g) {
    const status_facts_t *f = g->f;
    if (!f->git.branch) return false;
    bool branch = flag(g, "showBranch", true);
    bool dirty = f->git.known && (f->git.staged || f->git.unstaged || f->git.untracked);
    const char *color = dirty ? "statusLineGitDirty" : "statusLineGitClean";
    const struct {
        const char *option, *color;
        int n;
        char mark;
    } COUNTS[] = {
        {"showUnstaged", "statusLineDirty", f->git.unstaged, '*'},
        {"showStaged", "statusLineStaged", f->git.staged, '+'},
        {"showUntracked", "statusLineUntracked", f->git.untracked, '?'},
    };
    size_t shown = 0;
    for (size_t i = 0; i < ARRAY_LEN(COUNTS); i++) shown += f->git.known && COUNTS[i].n && flag(g, COUNTS[i].option, true);
    if (!branch && !shown) return false;
    icon(g, branch ? "icon.branch" : "icon.git", color);
    if (branch) text(g, f->git.branch, color), span(g, f->git.branch, color);
    size_t n = 0;
    for (size_t i = 0; shown && i < ARRAY_LEN(COUNTS); i++) {
        if (!COUNTS[i].n || !flag(g, COUNTS[i].option, true)) continue;
        char t[32];
        snprintf(t, sizeof t, " %c%d", COUNTS[i].mark, COUNTS[i].n);
        if (n || branch) text(g, " ", n ? NULL : color);
        text(g, t + 1, COUNTS[i].color);
        span(g, n || branch ? t : t + 1, COUNTS[i].color);
        n++;
    }
    g->v->base = color;
    g->v->icon = branch ? "branch" : "git";
    if (dirty) g->v->tone = "warning";
    return true;
}

static bool seg_tree(const seg_t *g) { /* treeSegment (omp c9f03a4657) */
    const session_tree_pos_t *p = &g->f->tree;
    if (!g->f->has_tree || (!p->branch_count && p->ahead <= 0)) return false;
    sb_t label = SB_INIT, title = SB_INIT;
    sb_append(&title, "Session tree: ");
    if (p->branch_count) {
        sb_appendf(&label, "%d/%d", p->branch_index, p->branch_count);
        sb_appendf(&title, "branch %d of %d", p->branch_index, p->branch_count);
    }
    if (p->ahead > 0) {
        sb_appendf(&label, "%s%d ahead", label.len ? " \xc2\xb7 " : "", p->ahead);
        sb_appendf(&title, "%s%d %s ahead", p->branch_count ? ", " : "", p->ahead, p->ahead == 1 ? "turn" : "turns");
    }
    sb_append(&title, "\nOpen /tree to move between branches");
    labelled(g, sb_cstr(&label), "icon.worktree", "tree", "accent", false);
    text(g, " ", NULL);
    text(g, "/tree", "dim");
    g->v->title = sb_detach(&title);
    sb_free(&label);
    return true;
}

/* ---------- usage ---------- */

static bool counted(const seg_t *g, double value, const char *key, const char *name, const char *color) {
    if (!(value > 0)) return false;
    char *n = fmt_number(value, -1);
    labelled(g, n, key, name, color, false);
    free(n);
    return true;
}

static bool seg_tokens(const seg_t *g) {
    const status_facts_t *f = g->f;
    if (!strcmp(g->seg, "token_in")) return counted(g, f->usage.input, "icon.input", "input", "statusLineSpend");
    if (!strcmp(g->seg, "token_out")) return counted(g, f->usage.output, "icon.output", "output", "statusLineOutput");
    if (!strcmp(g->seg, "token_total"))
        return counted(g, f->usage.input + f->usage.output + f->usage.cache_write, "icon.tokens", "tokens", "statusLineSpend");
    if (!strcmp(g->seg, "cache_read")) return counted(g, f->usage.cache_read, "icon.cache", "cache", "statusLineSpend");
    /* the terminal's bar has it in the color of the reads; omp has moved on */
    return counted(g, f->usage.cache_write, "icon.cache", "cache", g->v->native ? "statusLineOutput" : "statusLineSpend");
}

static bool seg_cache_hit(const seg_t *g) {
    double read = g->f->usage.agent_cache_read, all = read + g->f->usage.agent_cache_write + g->f->usage.agent_input;
    if (!read || !all) return false;
    char *rate = js_to_fixed(read / all * 100, 2), *t = xasprintf("%s%%", rate);
    icon(g, "icon.cache", NULL);
    text(g, t, "statusLineSpend");
    span(g, t, "statusLineSpend");
    g->v->icon = "cache";
    free(t), free(rate);
    return true;
}

static bool seg_cost(const seg_t *g) {
    if (g->v->native) {
        char *t = status_billing(g->f);
        if (!t) return false;
        span(g, t, "statusLineCost");
        free(t);
        return true;
    }
    /* the terminal's bar shows one sum in dollars: a fork counts from zero, what its copy held is bracketed, `$0.42 [$3.10]` */
    double held = g->f->fork_own + g->f->fork_subagents, since = MAX(0, g->f->usage.cost - held);
    if (!(since > 0) && !g->f->forked) return false;
    char t[96];
    int n = snprintf(t, sizeof t, "$%.2f", since);
    if (held > 0) snprintf(t + n, sizeof t - (size_t)n, " [$%.2f]", held);
    text(g, t, "statusLineCost");
    return true;
}

static bool seg_context(const seg_t *g) {
    const status_facts_t *f = g->f;
    status_ctx_level_t level = status_ctx_level(MAX(0, f->context.percent), f->context.window);
    const char *color = status_ctx_color(level);
    char *t = f->context.percent < 0 && f->context.window > 0 ? fmt_number((double)f->context.window, -1) : status_ctx_usage(f);
    icon(g, "icon.context", NULL);
    text(g, t, color);
    span(g, t, color);
    free(t);
    if (f->auto_compact) {
        status_piece_t *p = icon(g, "icon.auto", color);
        p->space = STATUS_BEFORE;
        p->bare = true;
        spanf(g, f->speculation ? native_accent(g, "accent") : color, " %s", tui_sym("icon.auto"));
        if (g->v->native && f->speculation == STATUS_SPECULATION_RUNNING)
            json_set_str(json_at(g->v->spans, json_len(g->v->spans) - 1), "fx", "pulse");
    }
    if (f->pending) { /* a compaction is queued for the next send */
        char *shrink = xasprintf(" %s", tui_sym("context.shrink"));
        text(g, shrink, "accent");
        span(g, shrink, "accent");
        free(shrink);
    }
    g->v->icon = "context";
    g->v->tone = status_ctx_tone(level);
    return true;
}

static bool seg_context_total(const seg_t *g) {
    if (!g->f->context.window) return false;
    char *n = fmt_number((double)g->f->context.window, -1), *mark = status_compaction_mark(g->f);
    labelled(g, n, "icon.context", "context", "statusLineContext", false);
    if (*mark) text(g, mark, "dim"), span(g, mark, "dim");
    free(n), free(mark);
    return true;
}

static bool seg_cache(const seg_t *g) {
    /* one glyph, no words: the cache icon dim while cached, struck through in the warning colour once the next message
     * re-sends the prefix */
    if (!g->f->has_cache) return false;
    cache_look_t look = ui_prompt_cache_look(&g->f->cache);
    bool cold = look == CACHE_LOOK_UNCACHED;
    const char *key = cold ? "icon.cacheCold" : "icon.cacheWarm";
    icon(g, key, cold ? "warning" : "dim")->space = STATUS_NONE;
    if (look == CACHE_LOOK_UNVERIFIED) { /* the cached glyph with a question mark: nothing confirms a read */
        text(g, "?", "dim");
        spanf(g, NULL, "%s?", tui_sym(key));
    } else span(g, tui_sym(key), cold ? "warning" : NULL);
    if (cold) g->v->tone = "warning";
    return true;
}

/* ---------- session ---------- */

static bool seg_session_name(const seg_t *g) {
    if (!g->f->session_name) return false;
    char *name = status_text(g->f->session_name);
    if (g->f->pinned) { /* a pinned session shows the pin, in the theme accent, beside its title */
        icon(g, "icon.pin", "accent")->bare = true;
        g->v->icon = "pin";
    }
    text(g, name, look_accent(g, "accent"));
    span(g, name, NULL);
    bool shown = *name || g->f->pinned;
    free(name);
    return shown;
}

static bool seg_session(const seg_t *g) {
    const char *id = g->f->session_id;
    char t[16];
    snprintf(t, sizeof t, "%.13s", id && *id ? id : "new"); /* the full UUIDv7 timestamp */
    labelled(g, t, "icon.session", "session", NULL, false);
    return true;
}

static bool seg_hostname(const seg_t *g) {
    char h[256] = "";
    if (!g->v->native || status_shows(g->s, "hostname")) { /* omp reads the name only for a segment of the bar */
        gethostname(h, sizeof h - 1);
        h[strcspn(h, ".")] = 0;
    }
    labelled(g, h, "icon.host", "host", NULL, true);
    return true;
}

static bool seg_time(const seg_t *g) {
    time_t now = (time_t)(g->f->now / 1000);
    struct tm tm;
    localtime_r(&now, &tm);
    bool h12 = str_eq(json_sv(option(g, "format")), "12h");
    int hours = h12 ? (tm.tm_hour + 11) % 12 + 1 : tm.tm_hour;
    const char *suffix = !h12 ? "" : tm.tm_hour >= 12 ? "pm" : "am";
    char t[32];
    if (flag(g, "showSeconds", false)) snprintf(t, sizeof t, "%d:%02d:%02d%s", hours, tm.tm_min, tm.tm_sec, suffix);
    else snprintf(t, sizeof t, "%d:%02d%s", hours, tm.tm_min, suffix);
    labelled(g, t, "icon.time", "time", NULL, false);
    return true;
}

static bool seg_time_spent(const seg_t *g) {
    if (g->f->active_ms < 1000) return false;
    if (!g->v->native) {
        char *t = fmt_duration((double)g->f->active_ms);
        icon(g, "icon.time", NULL);
        text(g, t, NULL);
        free(t);
    }
    g->v->icon = "time";
    g->v->elapsed = true;
    g->v->stopped = !g->f->turn_started;
    g->v->age = g->f->active_ms;
    return true;
}

static bool seg_stream(const seg_t *g) { /* `● REC` while /record runs (omc has no live stream) */
    if (!g->f->recording) return false;
    text(g, "\xe2\x97\x8f REC", "thinkingHigh");
    span(g, "REC", "thinkingHigh");
    g->v->icon = "live";
    g->v->tone = "error";
    return true;
}

static bool seg_status(const seg_t *g) {
    if (!g->v->native) return false; /* the terminal's bar has the hook rows under it */
    for (size_t i = 0; i < g->f->hooks->n; i++) {
        char *t = status_text(g->f->hooks->v[i]);
        if (*t) {
            if (json_len(g->v->spans)) span(g, tui_sym("sep.dot"), "dim");
            span(g, t, native_accent(g, "accent"));
        }
        free(t);
    }
    return json_len(g->v->spans) > 0;
}

/* ---------- by id ---------- */

bool status_segment(const char *id, const status_facts_t *f, const status_settings_t *s, bool native, status_view_t *v) {
    /* not here, since omc has no such thing to show: vim, collab, pr, usage (plan quotas), subagents (the badge counts them)
     * and token_rate (the composer's own readout) */
    static const struct {
        const char *id;
        bool (*view)(const seg_t *g);
    } SEGMENTS[] = {
        {"pi", seg_pi}, {"model", seg_model}, {"mode", seg_mode}, {"path", seg_path}, {"git", seg_git}, {"tree", seg_tree},
        {"context_pct", seg_context}, {"context_total", seg_context_total}, {"cost", seg_cost}, {"stream", seg_stream},
        {"cache", seg_cache}, {"cache_hit", seg_cache_hit}, {"session_name", seg_session_name}, {"session", seg_session},
        {"hostname", seg_hostname}, {"time", seg_time}, {"time_spent", seg_time_spent}, {"status", seg_status},
        {"token_in", seg_tokens}, {"token_out", seg_tokens}, {"token_total", seg_tokens}, {"cache_read", seg_tokens},
        {"cache_write", seg_tokens},
    };
    *v = (status_view_t){.native = native, .spans = native ? json_arr() : NULL};
    for (size_t i = 0; i < ARRAY_LEN(SEGMENTS); i++) {
        if (strcmp(id, SEGMENTS[i].id)) continue;
        seg_t g = {f, s, v, id, s->session_accent && f->session_name};
        if (SEGMENTS[i].view(&g)) return true;
        break;
    }
    status_view_free(v);
    return false;
}

void status_badge(status_view_t *v, const char *key, size_t n) {
    add(v, (status_piece_t){.kind = STATUS_ICON, .icon = key, .s = "statusLineSubagents"});
    add(v, (status_piece_t){.kind = STATUS_TEXT, .t = xasprintf("%zu", n), .s = "statusLineSubagents"});
}

void status_view_free(status_view_t *v) {
    for (size_t i = 0; i < v->pieces.n; i++) free(v->pieces.v[i].t);
    vec_free(&v->pieces);
    json_free(v->spans);
    free(v->title);
    *v = (status_view_t){0};
}
