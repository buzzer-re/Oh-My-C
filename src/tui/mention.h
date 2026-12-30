/* mention.h - the unified `@` / `^` / `#<N>` mention palette (ports of omp
 * packages/coding-agent/src/autocomplete/mentions/{types,parse,scopes,style,arbiter,engine}.ts,
 * sources/files.ts, the terminal painter of ui/styles/composer/popup.ts (`omp.mention-picker`) and
 * ui/composer/mention-chips.ts).
 *
 * Sources answer a parsed query twice: `sync` is omp's Tier 0 frame (cached data only) and `final` its
 * settled async pass. The engine keeps omp's continuity rule (a query extending or trimming the last one
 * shows the last hits that still match while a source is loading), arbitrates the categories (Files first,
 * clear winners, locks, namespace jump rows) and produces the palette view the editor paints. Work that
 * omp does off the frame (git snapshots, `gh` listings) runs on background threads in the sources; they
 * call mention_engine_notify() when new data is in, so the host refreshes an open palette.
 */
#ifndef OMC_TUI_MENTION_H
#define OMC_TUI_MENTION_H

#include "core/core.h"

/* categories, in display order (MENTION_CATEGORY_ORDER); scope ids are the same indices */
enum { MCAT_FILES, MCAT_MODELS, MCAT_CHAT, MCAT_VCS, MCAT_MCP, MCAT_SSH, MCAT_N };
#define MCAT_NONE (-1)

/* MATCH_TIER: lower is stronger */
enum { MTIER_SYNTAX, MTIER_EXACT, MTIER_STRONG, MTIER_MEDIUM, MTIER_WEAK, MTIER_NONE };

/* MentionSubKind (Git narrows) */
enum { MSUB_NONE, MSUB_BRANCH, MSUB_COMMIT, MSUB_TAG, MSUB_DIFF, MSUB_PR, MSUB_ISSUE, MSUB_GITHUB };

typedef struct {
    char trigger;      /* '@', '^' or '#' */
    char *prefix;      /* the draft from the trigger to the caret (replaced on accept) */
    char *query;       /* the search text */
    char *raw_body;
    int lock;          /* syntaxLock category or MCAT_NONE */
    int sub;           /* MSUB_* */
    bool quoted;
    char *line_suffix; /* `:12` / `:12-30` on a file mention, or NULL */
    char *effort;      /* typed `:effort` fragment on a model mention ("" right after `:`), or NULL */
} mention_query_t;

typedef struct {
    char *text;
    char *style; /* theme style tokens (a badge's tone, `accent`/`muted` for chips) */
    char *dot;   /* natively a dot in this theme token leads the chip; NULL none */
} mention_tag_t;

typedef VEC(mention_tag_t) mention_tags_t;

typedef struct mention_item {
    int refs;
    int category, tier;
    char *value, *insert;         /* AutocompleteItem.value, insertText */
    bool append_space, is_dir, is_ns;
    char *label, *description;    /* AutocompleteItem label / description (continuity and Tab acceptance) */
    char *state;                  /* files: "dirty" / "recent" (ranking boost) */
    char *glyph;                  /* the row's icon glyph */
    char *id, *plabel, *pdetail;  /* pickerItem id / label / detail */
    char *dot, *tone;             /* pickerItem dot / tone (theme tokens) */
    const char *icon;             /* the icon a Tern terminal draws, by name (static); NULL: `provider`'s logo */
    char *provider;               /* model rows: the provider their mark stands for */
    bool mono;                    /* the label is code: a path, a ref */
    mention_tags_t badges;
    mention_tags_t chips;         /* chip text with `accent` (on) or `muted` */
    char *fact_meta, *fact_right;
    /* model rows (modelEffort) */
    char *effort_selector;        /* provider/id */
    strvec_t efforts;             /* supported efforts, low to high */
    char *effort_selected;        /* "auto" or the typed level */
} mention_item_t;

mention_item_t *mention_item_new(int category, int tier);
mention_item_t *mention_item_ref(mention_item_t *it);
void mention_item_unref(mention_item_t *it);
void mention_item_badge(mention_item_t *it, const char *text, const char *style);
void mention_item_chip(mention_item_t *it, const char *text, bool on);
char *mention_thinking_dot(const char *level); /* thinkingDotToken: `high` -> `thinkingHigh`, NULL for auto (owned) */

typedef VEC(mention_item_t *) mention_items_t;

/* MentionSourceResult */
typedef struct {
    int category;
    mention_items_t items; /* references */
    int best_tier;
    size_t total;
    bool loading, available;
} mention_result_t;

void mention_result_init(mention_result_t *r, int category);
void mention_result_free(mention_result_t *r);
void mention_result_push(mention_result_t *r, mention_item_t *it); /* takes the reference */
int mention_best_tier(const mention_items_t *items);
/* rankedSourceResult: show the first `limit` of `ranked` (taken references), count them all */
void mention_result_ranked(mention_result_t *r, mention_items_t *ranked, size_t limit, bool loading, bool available);

/* the `media` eval prelude as a mention: its docs; submitting it switches media on for the session */
#define MENTION_MEDIA_URL "help://eval/media"
#define MENTION_MEDIA_LABEL "Media generation"

typedef struct mention_source mention_source_t;
struct mention_source {
    int id;
    const char *label;
    void *ud;
    void (*query_sync)(mention_source_t *s, const mention_query_t *q, mention_result_t *out);
    /* the settled async pass; false = no change (the engine clears the loading flag) */
    bool (*query_async)(mention_source_t *s, const mention_query_t *q, mention_result_t *out);
    void (*warm)(mention_source_t *s);
    void (*free)(mention_source_t *s);
};

/* one row of the palette: a category head or an item */
typedef struct {
    bool group;
    int item;    /* index into the snapshot's items */
    int cat;     /* group: its category (MCAT_NONE: the "Categories" group) */
    char *label;
    int count;   /* group: 0 = none */
} mention_row_t;

typedef struct {
    int id;
    const char *label;
    int count; /* 1..99, 0 = none */
} mention_scope_view_t;

/* MentionPaletteView */
typedef struct {
    int locked;                     /* lockedScope category or MCAT_NONE */
    mention_scope_view_t scopes[MCAT_N];
    size_t nscopes;
    int scope;                      /* the explicit scope, or MCAT_NONE */
    char *typed;
    VEC(mention_row_t) order;
    bool loading;
    char *query, *prefix;
    char trigger;
} mention_view_t;

typedef struct mention_snap {
    mention_items_t items;
    mention_view_t view;
    mention_query_t *q;
    bool pending; /* hasAsyncPending */
    /* a slash command's model argument (asModelArgument): rows insert the bare selector, no scope bar */
    bool bare;
} mention_snap_t;

void mention_snap_free(mention_snap_t *s);

typedef struct mention_engine mention_engine_t;
mention_engine_t *mention_engine_new(void);
void mention_engine_free(mention_engine_t *e);
void mention_engine_add(mention_engine_t *e, mention_source_t *src); /* takes ownership */
mention_source_t *mention_engine_source(mention_engine_t *e, int id);
/* hints for `head/tail` disambiguation (models source: known provider prefix; files: a top-level directory) */
void mention_engine_set_hints(mention_engine_t *e, bool (*known_provider)(void *ud, const char *head), void *pud,
                              bool (*known_dir)(void *ud, const char *head), void *dud);
void mention_engine_warm(mention_engine_t *e);
/* a background source got new data: call `fn` (set by the host; may run on any thread) */
void mention_engine_set_notify(mention_engine_t *e, void (*fn)(void *ud), void *ud);
void mention_engine_notify(mention_engine_t *e);

/* parse the mention token ending `before` (NULL when the caret is on none); `lock` holds an unlocked `@` token on a
 * category (the Files scope). Owned. */
mention_query_t *mention_engine_parse(mention_engine_t *e, const char *before, int lock);
void mention_query_free(mention_query_t *q);
/* querySync + queryAsync: the Tier 0 frame (`sync`) and the settled list (`fin`); false when `before` holds no
 * mention token. Free both snapshots. */
bool mention_engine_query(mention_engine_t *e, const char *before, int lock, mention_snap_t *sync, mention_snap_t *fin);
/* applyCompletion: the text replacing the live mention token (insertText plus its trailing space; a model row with
 * an effort override inserts `^selector[:level]`). Owned. */
char *mention_completion_text(const mention_item_t *it, const char *effort_override);

/* the scope bar token for `scope` (MCAT_NONE: unscoped) with `typed` after it (mentionScopeToken); owned */
char *mention_scope_token(int scope, const char *typed);
/* mentionTypedPart: the offset right after the trigger in `prefix` and what is typed after any namespace */
size_t mention_typed_part(char trigger, const char *prefix, char **typed);
/* isScopeEntry: nothing typed after `@` or its scope token (Tab walks the scopes) */
bool mention_view_scope_entry(const mention_view_t *v);
const char *mention_category_color(int cat); /* MENTION_STYLES color key */
const char *mention_category_symbol(int cat);
const char *mention_category_id(int cat);   /* MentionCategoryId */
const char *mention_scope_id(int scope);    /* MentionScopeId */
const char *mention_scope_icon(int scope);  /* its icon by name */

/* the terminal painter (`omp.mention-picker`): scope strip, rows (group heads when mixed), the window around the
 * selection with a scrollbar, and the thinking footer of a model row (`level`: show it). `effort` is the active
 * override (NULL none) applied to the selected model row's chips. */
void mention_paint(const mention_snap_t *s, int selected, const char *effort, bool level, int max_lines, int width,
                   strvec_t *out);
/* whether the selected row shows the thinking footer (an explicitly typed `:level` or a stepped override) */
bool mention_level_shown(const mention_snap_t *s, int selected, const char *effort);

/* ---------- files source (sources/files.ts) ---------- */
/* dirty / recent hooks: owned string lists (NULL = none) */
mention_source_t *mention_files_source(const char *(*cwd)(void *ud), strvec_t (*dirty)(void *ud), strvec_t (*recent)(void *ud),
                                       void *ud);
bool mention_files_known_dir(void *src, const char *head);
/* omp's native fuzzyFind over the gitignore-aware walk of atmention.c: up to `max` matches of `query` under `root`,
 * best first, as relative paths (`paths`, owned) with `dirs` flags. */
typedef VEC(bool) mention_bools_t;
void tui_ac_fuzzy_find(const char *root, const char *query, size_t max, strvec_t *paths, mention_bools_t *dirs);

/* ---------- shared helpers ---------- */
bool mention_subseq(const char *q, const char *t); /* subsequenceMatch */
char *mention_short_age(int64_t ms);              /* formatShortAge (owned) */
/* theme.style(tokens, text): color keys, tones, `strong`/`em`/`underline`/`inverse`/`faint`, background keys; owned */
char *mention_style(const char *tokens, const char *text);

/* ---------- chips (ui/composer/mention-chips.ts) ---------- */
typedef struct mention_chip_host {
    char *(*peer_label)(void *ud, long pid, const char *sub); /* NULL: none */
    char *(*agent_label)(void *ud, const char *id);
    char *(*session_title)(void *ud, const char *id);
    void *ud;
} mention_chip_host_t;

typedef struct {
    size_t from, to, match_end; /* byte offsets in the text */
    char *label, *url, *style;  /* style: theme tokens */
} mention_chip_t;
typedef VEC(mention_chip_t) mention_chips_t;
/* mentionUrlChips: the mention URLs `text` draws as chips; `taken` (optional) says a label another chip already
 * stands for. Free with mention_chips_free. */
void mention_url_chips(const char *text, const mention_chip_host_t *host,
                       bool (*taken)(void *ud, const char *label, const char *url), void *tud, mention_chips_t *out);
void mention_chips_free(mention_chips_t *c);
/* sessionMentionHead: a card title's own icon leads `CODE: title`, else the session glyph leads the title (owned) */
void mention_session_head(const char *title, char **glyph, char **label);
/* isLocalExecutionDraft: a `!cmd` / `$ code` draft (no chips) */
bool mention_local_draft(const char *text);

#endif
