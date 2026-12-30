/* status.h - what the status line and the native composer's bar show (port of omp coding-agent/src/ui/status).
 *
 * As in omp the way goes in three steps, so that an upstream change to a segment is ported once:
 *   facts.c     status_facts(): one snapshot of the session as plain data (facts.ts, modes/interactive/status-line.ts)
 *   segments.c  status_segment(): a segment as a view, for a Tern terminal (spans with style tokens, icon, tone, title,
 *               motion) or as the look another terminal draws (pieces)
 *   look.c      status_look(): the pieces as styled text
 * statusline.c lays the looks out as the terminal's bar, composer_facts.c hands the views to the composer. */
#ifndef OMC_UI_STATUS_H
#define OMC_UI_STATUS_H

#include "coding/cachewarm.h"
#include "ui/composer/composer.h"
#include "ui/ui.h"

/* ---------- settings (view-model/status-line/presets.ts, segments.ts effectiveStatusSettings) ---------- */

typedef struct {
    strvec_t left, right;
    const char *separator;
    json_t *opts;      /* the preset's segment options under the user's (owned) */
    bool compact_thinking, session_accent;
    int path_max;      /* path.maxLength while the bar shrinks the path, -1: the option */
} status_settings_t;

void status_settings(status_settings_t *s);
void status_settings_free(status_settings_t *s);
bool status_shows(const status_settings_t *s, const char *id); /* a segment of the bar, on either side */

/* ---------- facts (facts.ts) ---------- */

/* omp ComposerPendingCompaction: a compaction queued for the next send */
typedef struct {
    const char *method;    /* compaction.methodOrder's names, else NULL */
    const char *reason;    /* "cold-resume", "model-switch" or NULL */
    int64_t target_tokens; /* -1: unknown */
} status_pending_t;

typedef enum { STATUS_SPECULATION_IDLE, STATUS_SPECULATION_RUNNING, STATUS_SPECULATION_ARMED } status_speculation_t;

/* StatusFacts; borrowed unless noted, valid until status_facts_free() and only on the UI thread */
typedef struct {
    const ai_model_t *model; /* NULL: none */
    ai_effort_t effort;
    bool auto_thinking;
    int auto_resolved;       /* the level auto thinking resolved, -1: not yet */
    const char *fast_tier;   /* "priority" or "ultrafast" */
    char *slow_label;        /* owned */
    enum { STATUS_ADVISOR_NONE, STATUS_ADVISOR_IDLE, STATUS_ADVISOR_RUNNING } advisor;
    const char *session_name, *session_id;
    bool pinned;
    const char *focused_agent;
    struct {
        double input, output, cache_read, cache_write;
        double agent_input, agent_cache_read, agent_cache_write; /* the session's own turns since the last compaction */
        double cost, subagent_cost;                              /* `cost` holds both */
    } usage;
    bool subscription;
    bool forked;
    double fork_own, fork_subagents; /* what the session held when it was forked */
    struct {
        int64_t tokens, window; /* window 0: unknown */
        double percent;         /* < 0: unknown */
        int compactions;
    } context;
    bool auto_compact;
    double threshold, speculate_at; /* where auto-compaction and its background summary start, percent of the window; -1: nowhere */
    status_speculation_t speculation;
    const status_pending_t *pending; /* omc queues no compaction for the next send, so nothing sets it yet */
    int draft;                       /* UI_DRAFT_* */
    bool draft_excluded;
    const char *cwd;
    char *worktree;                  /* `project` or `project/worktree` in a linked worktree (owned) */
    struct {
        char *branch;                /* owned; NULL: no repository, or none read */
        bool known;                  /* the counts are */
        int staged, unstaged, untracked;
    } git;
    int64_t now;                     /* wall clock */
    bool plan;
    const struct goal *goal;
    bool goal_budget;                /* goal.statusInFooter */
    const struct loop_state *loop;   /* while enabled */
    bool recording;
    int64_t active_ms;               /* time spent working, the running turn included */
    int64_t turn_started;            /* monotonic; 0: idle */
    bool awaiting_answer;
    bool has_tree;
    session_tree_pos_t tree;
    bool has_cache;
    cache_status_t cache;            /* owned contents */
    const strvec_t *hooks;
} status_facts_t;

/* The facts of the viewed session as far as the segments of `s` read them, as in omp: what a segment does not show is not
 * read. Cheap enough for every key: files, git and token counts come from caches. */
void status_facts(ui_t *u, const status_settings_t *s, status_facts_t *f);
void status_facts_free(status_facts_t *f);

/* Has the UI drawn again at `at` (wall clock, ms), when nothing else would: a shown cache entry lapses, a shown clock
 * moves on. One timer: the earliest time asked for since it last ran wins; 0 asks for nothing. */
void status_wake_at(ui_t *u, int64_t at);

/* ---------- formatting (format.ts, chrome/shared.ts) ---------- */

typedef enum { STATUS_CTX_NORMAL, STATUS_CTX_WARNING, STATUS_CTX_PURPLE, STATUS_CTX_ERROR } status_ctx_level_t;

char *status_text(const char *s); /* sanitizeStatusText: one plain line, space runs collapsed (owned) */
status_ctx_level_t status_ctx_level(double percent, int64_t window);
const char *status_ctx_color(status_ctx_level_t level); /* theme token */
const char *status_ctx_tone(status_ctx_level_t level);  /* NULL while normal */
char *status_ctx_usage(const status_facts_t *f);        /* `25.0%/200K`, `<tokens>/?` */
char *status_compaction_mark(const status_facts_t *f);  /* ` ×2`, "" before the first compaction */
char *status_window_label(const status_facts_t *f);     /* `1M ×2` */
typedef struct {
    double own, subagents;
} status_spend_t;
status_spend_t status_spend(const status_facts_t *f);   /* since the session was forked */
char *status_billing(const status_facts_t *f);          /* billingSummary: `$0.42 (+0.30) [$3.10]`, NULL: nothing to bill */
char *status_cwd(const char *cwd, bool strip, bool abbreviate, bool *scratch); /* displayCwd */
char *status_clamp_start(const char *s, int max);       /* the last `max` characters, led by `…` when cut */

/* ---------- segments (segments.ts, look.ts) ---------- */

/* One piece of a segment's look. Pieces of one style that touch are one run of color. */
typedef struct {
    enum { STATUS_TEXT, STATUS_ICON, STATUS_BRAND } kind;
    char *t;          /* text (owned); an icon's text when the preset has no glyph for it */
    const char *icon; /* symbol key */
    const char *s;    /* theme token, `sessionAccent`, either with ` faint`; NULL: unstyled */
    enum { STATUS_AFTER, STATUS_BEFORE, STATUS_NONE } space; /* the space between an icon and its neighbour */
    bool bare;        /* that space is unstyled */
    bool lead;        /* only the glyph up to its first space (`◒ high` -> `◒`) */
    bool own_run;     /* colored apart from a piece of the same style before it */
} status_piece_t;

typedef struct {
    bool native; /* set by the caller: which half is wanted */
    /* a Tern terminal's (SegView) */
    json_t *spans; /* owned, never NULL */
    const char *icon, *tone;
    char *title;
    bool elapsed; /* SegMotion: a clock Tern runs, `age` ms so far */
    bool stopped;
    int64_t age;
    /* any other terminal's (SegLook) */
    VEC(status_piece_t) pieces;
    const char *base; /* the whole segment stands in this color; pieces of other styles interrupt it */
} status_view_t;

/* The view of segment `id`; false (and nothing to free) while it shows nothing. */
bool status_segment(const char *id, const status_facts_t *f, const status_settings_t *s, bool native, status_view_t *v);
void status_view_free(status_view_t *v);
bool status_draft(const status_facts_t *f, status_view_t *v); /* draftModeView: the terminal's bar without a brand */
void status_badge(status_view_t *v, const char *icon, size_t n); /* a count of live work (`v` zeroed), for the terminal */
const char *status_thinking_word(const status_facts_t *f); /* the effort level, NULL when the model has none */

/* ---------- the look drawn (styles/status/status-line.ts LookPainter) ---------- */

typedef struct {
    ui_t *u;
    bool accent;     /* the session has a color of its own */
    uint32_t rgb;    /* which */
    int64_t turn_started;
    bool awaiting_answer;
} status_pen_t;

status_pen_t status_pen(ui_t *u, const status_facts_t *f, const status_settings_t *s);
char *status_look(const status_pen_t *pen, const status_view_t *v); /* owned */

/* ---------- the composer's facts (composer_facts.c) ---------- */

/* `omp.composer.context`: the context meter with where compaction starts, and the one queued for the next send (owned) */
tui_node_t *composer_context_meter(const status_facts_t *f);
/* The slots of `s` from facts already gathered; `effort_levels` (borrowed) are the viewed model's, `rate` < 0 for none. */
void composer_facts_describe(const status_facts_t *f, const status_settings_t *set, const strvec_t *effort_levels, double rate,
                             composer_slots_t *s);

/* StatusBarPreview: the status line as a bar of its own, for the settings window's preview (owned). omp's segments also name the
 * clicks of the composer's bar, which nothing there carries out. */
tui_node_t *status_bar_preview(ui_t *u);

/* ---------- between the files here and statusline.c ---------- */

const strvec_t *ui_hook_statuses(void); /* setHookStatus: the texts, in arrival order */
/* The cells' clock: draws the bar again each second while a segment shows time. */
void status_clock_sync(ui_t *u, const status_settings_t *s);
/* promptCacheBrief: the hover card's state and next-message lines (owned) */
/* promptCacheLook: known invalidations and a tracked expiry first, else what the last reply read */
typedef enum { CACHE_LOOK_CACHED, CACHE_LOOK_UNCACHED, CACHE_LOOK_UNVERIFIED } cache_look_t;
cache_look_t ui_prompt_cache_look(const cache_status_t *st);
void ui_prompt_cache_brief(const cache_status_t *st, int64_t now, char *out[2]);
/* vcs.c: cached reads. `*branch` and `*label` (the worktree) are owned, either can be NULL */
void status_git_head(const char *cwd, char **branch, char **label);
bool status_git_counts(const char *cwd, int *staged, int *unstaged, int *untracked);
void status_vcs_invalidate(void);
/* context_usage.c: the context, compaction and auto-compaction facts */
void status_context(app_t *a, status_facts_t *f);

#endif
