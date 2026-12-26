/* modelbrowser.h - searchable model list (port of omp overlays/model-browser.ts ModelBrowser). */
#ifndef OMC_UI_MODELBROWSER_H
#define OMC_UI_MODELBROWSER_H

#include "ai/ai.h"
#include "tui/fuzzy.h"
#include "tui/keys.h"

typedef struct {
    const ai_model_t *model;
    char *selector;  /* provider/id, or the virtual `@role` of a quick-role row */
    char *label;     /* shown in place of the model id (quick-role rows), NULL = model id */
    int label_color; /* tui_tc_t of the label (ModelBrowserItem.labelColor), -1 = default styling */
} ui_model_item_t;

typedef struct {
    VEC(ui_model_item_t) items;
    VEC(size_t) visible;
    size_t selected; /* index into visible */
    int window;      /* first visible row */
    int max_visible;
    char *query;
    size_t caret;    /* byte offset in `query`; a Tern terminal only: in cells the query is edited at its end */
    struct ui_model_rank *rank; /* of `items`, made when a query first needs it */
    uint64_t rev;    /* another number whenever `visible` was made anew */
    char *current;    /* current model selector (green dot) */
    bool focused, show_provider;
    /* setPickerNames (the /switch picker): rows show model names with the provider after them, dim, and the detail
     * line leads with the highlighted model's exact `provider/id` */
    bool picker_names;
    bool single_pool; /* roles resolve over a single candidate (role chips) */
    /* hub mode (ModelBrowser.setRoles / setMruOrder): role chips from these assignments, a separator
     * after the recent/role-assigned rows, hover band, perf + intelligence columns */
    struct ui_role_assign *roles;
    size_t nroles;
    bool hub;
    strvec_t mru;
    int hovered;     /* visible index under the pointer, -1 none */
    int window_count;
    char *empty_text; /* overrides "No models available in this scope" when set */
    /* model picker (markOverContext): rows whose context window is below the session's tokens are grayed */
    bool mark_over_context;
    int64_t ctx_tokens;
} ui_model_browser_t;

/* a role resolved to a model (RoleAssignment) with its chip label/color (getRoleInfo) */
typedef struct ui_role_assign {
    char *role;
    const ai_model_t *model;
    const char *level; /* thinking level selector (static) */
    bool auto_selected;
    char *label; /* (tag ?? name ?? role).toLowerCase() */
    int color;   /* tui_tc_t */
    bool hidden;
} ui_role_assign_t;

#define UI_MB_SEPARATOR ((size_t)-1)
bool ui_model_is_free(const ai_model_t *m); /* isFreeModel: the `free` label and search word */
/* hub data: copies `roles` and `mru` */
void ui_model_browser_set_roles(ui_model_browser_t *b, const ui_role_assign_t *roles, size_t n, const strvec_t *mru);
/* omp sortModelItems: role rank (MODEL_ROLE_IDS order), MRU, provider, priority, version, date */
void ui_model_sort_items(const ai_model_t **models, size_t n, const ui_role_assign_t *roles, size_t nroles,
                         const strvec_t *mru);
/* each model's place in the same order without roles (modelItemComparator with skipRoleRank); models it does not tell apart
 * share one: ModelItemRanker's order groups */
void ui_model_order_groups(const ai_model_t *const *models, size_t n, const strvec_t *mru, long *groups);
/* priceWith(model, sep): `$3·15` (sep "·"), `free`, the credit badge (owned) */
char *ui_model_price(const ai_model_t *m, const char *sep);
char *ui_model_facts(const ai_model_t *m);   /* for a Tern terminal: detailFacts without badges and blurb: `200k ctx · 32k out · $3/15 per M` (owned) */
char *ui_model_metrics(const ai_model_t *m); /* a row's columns in one text: `200k ◫  $3/15` (owned) */
char *ui_model_cost_leg(double n); /* formatCostLeg: `0.25`, `12.5`; `?` unknown (owned) */
/* getRoleInfo(role): its chip text (`tag ?? role`, owned) and whether modelTags hides it (modelhub.c) */
char *ui_model_role_tag(const char *role, bool *hidden);
char *ui_model_role_name(const char *role); /* its name: `Fast` for smol (owned) */
/* getConfiguredThinkingLevelMetadata(level).label: `min` for minimal */
const char *ui_thinking_label(const char *level);
/* mouse (routeMouse): wheel pans, motion hovers, click selects / activates; line is browser-local */
int ui_model_browser_mouse(ui_model_browser_t *b, int line, int wheel, bool motion, bool click);
void ui_model_browser_set_query(ui_model_browser_t *b, const char *q);
/* the cancel key's first step; in cells the highlighted model stays it */
void ui_model_browser_clear_query(ui_model_browser_t *b);
/* #applyQuery with an edited query (its caret in bytes): the selection goes back to the first row unless every row up to it is
 * the same */
void ui_model_browser_edit_query(ui_model_browser_t *b, const char *q, size_t caret);
bool ui_model_browser_select(ui_model_browser_t *b, const char *selector);

enum { UI_MB_IGNORED, UI_MB_HANDLED, UI_MB_ACTIVATE, UI_MB_CANCEL };

ui_model_browser_t *ui_model_browser_new(void);
void ui_model_browser_free(ui_model_browser_t *b);
void ui_model_browser_add(ui_model_browser_t *b, const ai_model_t *m);
/* a virtual row (quick role): `selector` and `label` are copied; color -1 = default styling */
void ui_model_browser_add_labeled(ui_model_browser_t *b, const ai_model_t *m, const char *selector, const char *label,
                                  int color);
/* setItems: drop every item (query, roles and MRU stay); re-add, then ui_model_browser_done_adding */
void ui_model_browser_clear_items(ui_model_browser_t *b);
/* isOverContext */
bool ui_model_browser_over_context(const ui_model_browser_t *b, const ui_model_item_t *it);
void ui_model_browser_done_adding(ui_model_browser_t *b);
void ui_model_browser_load_available(ui_model_browser_t *b);
void ui_model_browser_set_current(ui_model_browser_t *b, const char *selector);
void ui_model_browser_set_max_visible(ui_model_browser_t *b, int rows);
const ui_model_item_t *ui_model_browser_selected(const ui_model_browser_t *b);
int ui_model_browser_key(ui_model_browser_t *b, const tui_key_t *k); /* UI_MB_* */
/* search row + blank + max_visible rows + blank + 2 detail rows */
void ui_model_browser_render(const ui_model_browser_t *b, int width, strvec_t *out);
/* modelhub.c buildSessionModelScope: a browser over the available chat models (sortModelItems order) with the
 * role assignments (chips) and MRU order; call ui_model_browser_done_adding after adjusting it */
ui_model_browser_t *ui_session_model_browser(void);
/* thinkingSlider (modelpicker.c): the slider steps of `m` (auto, off, its efforts; *disabled when it has no effort to
 * pick) and `level` as one of them in *value; returns the step count (at most cap) */
size_t ui_thinking_slider(const ai_model_t *m, const char *level, const char **steps, size_t cap, const char **value,
                          bool *disabled); /* upstream formatNumber: 4096 -> "4.1K" */

#endif
