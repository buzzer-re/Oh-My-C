/* settings.h - the settings window's state, between its two halves: ui/settings.c (definitions, values, search, editors and the
 * rows a text terminal gets) and ui/overlays/settings.c (the `prefs` node of a Tern terminal, its events and keys). */
#ifndef OMC_UI_OVERLAYS_SETTINGS_H
#define OMC_UI_OVERLAYS_SETTINGS_H

#include "ui/overlays/common.h"

/* ---------- definitions ---------- */

typedef struct {
    char *value, *label, *description;
    const char *condition; /* a multi-select offers and shows it only while it holds; borrowed, NULL: always */
} sv_opt_t;
typedef VEC(sv_opt_t) sv_opts_t;

typedef struct {
    const char *path, *schema, *type, *group, *label, *description, *warning, *condition;
    int tab;
    const json_t *def; /* default value (NULL = undefined) */
    const json_t *values;
    sv_opt_t *opts;
    size_t nopt;
    bool secret, ordered;
} sv_def_t;

#define SV_TABS 10
typedef struct {
    const char *id, *label, *icon;
    const json_t *groups;
} sv_tab_t;

extern size_t sv_ndefs;
extern sv_tab_t sv_tabs[SV_TABS];
extern size_t sv_ntabs;

const sv_def_t *sv_def(const char *path);
size_t sv_tab_defs(int tab, const sv_def_t **out); /* in the page's order; room for sv_ndefs */
bool sv_condition(const char *c);
bool sv_offered(const sv_def_t *d);                           /* its row shows now */
bool sv_choice_offered(const sv_def_t *d, const char *value); /* offeredOptions: a multi-select lists that choice */
const json_t *sv_value(const sv_def_t *d);
bool sv_changed(const sv_def_t *d); /* natively: it has another value than its default */
char *sv_shown(const sv_def_t *d, const json_t *value); /* a value as text */
char *sv_display(const sv_def_t *d);                    /* the setting's, as its row shows it */
char *sv_description(const sv_def_t *d); /* "" without one */
bool sv_store(const sv_def_t *d, const char *value, char **err);
bool sv_is_theme(const sv_def_t *d);

/* ---------- the list of a page or a search ---------- */

typedef struct {
    const sv_def_t *def; /* NULL for headings */
    char *label;
    char *value;
    bool heading, changed;
    char *id; /* setting path or heading id */
} sv_item_t;

typedef struct {
    VEC(sv_item_t) items;
    size_t sel;
    bool section_focus, flat;
    int max_visible;
} sv_list_t;

typedef struct {
    const char *name;
    size_t first, last;
} sv_section_t;

const sv_item_t *sv_selected(const sv_list_t *l);
size_t sv_sections(const sv_list_t *l, sv_section_t *out); /* room for items.n + 1 */
size_t sv_active_section(const sv_list_t *l, const sv_section_t *s, size_t n);
void sv_jump_section(sv_list_t *l, int delta);

/* ---------- the window ---------- */

typedef struct {
    ui_input_t in;
    bool mask;
} sv_input_t;
void sv_input_set(sv_input_t *in, const char *s);

/* the open editor; the limits editor is one only while Tern draws (a text terminal edits the map as JSON) */
enum { SUB_NONE, SUB_SELECT, SUB_TEXT, SUB_MULTI, SUB_LIMITS };

typedef struct limits_editor limits_editor_t;

typedef struct sv_view {
    tui_component_t base;
    ui_t *u;
    int tab; /* 0..SV_TABS-1; SV_TABS = plugins */
    sv_list_t list;
    /* search */
    bool searching;
    int pre_search_tab;
    sv_input_t search;
    int match_count;
    ui_tab_t *stabs; /* search-mode tab bar */
    int *stab_ids;
    size_t nstabs, stab_active;
    char **stab_labels;
    /* submenu */
    int sub;
    const sv_def_t *sub_def;
    sv_input_t mfilter; /* an open choice menu's typed filter (MenuEditing.filter) */
    tui_select_list_t *sel;
    sv_opt_t *sub_opts;
    size_t sub_nopt;
    char *preview_restore; /* theme active before preview */
    char *sub_error;
    sv_input_t input;
    json_t *multi; /* current multiselect array */
    size_t multi_cursor;
    limits_editor_t *limits;
    /* natively: the number of the last description, moved by whatever changed the window; the status line in its preview */
    uint32_t rev, described;
    char *preview;
    char *option;     /* the one highlighted in an open menu or multi-select */
    bool was_changed; /* the edited setting had another value than its default when its editor opened */
} sv_view_t;

void sv_switch_tab(sv_view_t *v, int tab);
void sv_start_search(sv_view_t *v, const char *initial);
void sv_search(sv_view_t *v); /* the query changed */
void sv_end_search(sv_view_t *v, bool jump);
void sv_refresh(sv_view_t *v); /* the rows again, the selection kept */
void sv_applied(sv_view_t *v, const char *path); /* a setting changed: what it takes effect on */
void sv_close(sv_view_t *v);

void sv_options(sv_view_t *v, const sv_def_t *d, sv_opts_t *out); /* what a menu row offers */
void sv_options_free(sv_opts_t *o);
void sv_open(sv_view_t *v, const sv_item_t *it);
void sv_close_editor(sv_view_t *v);
void sv_pick(sv_view_t *v, const char *value); /* stores a menu's choice and closes it */
bool sv_menu_filter_key(sv_view_t *v, const tui_key_t *k);
void sv_sel_preview(tui_select_list_t *l, const tui_select_item_t *it, void *ud);
void sv_sel_cancel(tui_select_list_t *l, void *ud); /* Esc on a menu: what it previewed is undone */
bool sv_in_values(const json_t *values, const char *value); /* a list of strings holds it */
/* editedValues: `next` (taken over) with the configured choices the list does not offer now, at their places */
json_t *sv_edited_values(const sv_def_t *d, json_t *next);
void sv_multi_apply(sv_view_t *v, json_t *next); /* takes `next` */

/* ---------- the native half (overlays/settings.c) ---------- */

void settings_native(sv_view_t *v); /* gives the component its description */
bool settings_native_key(sv_view_t *v, const tui_key_t *k);

/* ---------- the limits editor (overlays/provider_limits.c) ---------- */

/* createProviderLimitsEditor: a list of providers with their caps, then a number field for the picked one */
limits_editor_t *limits_editor_new(const app_t *a);
void limits_editor_free(limits_editor_t *e);
void limits_editor_describe(limits_editor_t *e, tui_node_t *parent);
/* LIMITS_APPLIED: providers.maxInFlightRequests was written, and the editor is done; LIMITS_CLOSE: nothing changed */
typedef enum { LIMITS_IGNORED, LIMITS_TAKEN, LIMITS_CLOSE, LIMITS_APPLIED } limits_result_t;
limits_result_t limits_editor_key(limits_editor_t *e, const tui_key_t *k);
limits_result_t limits_editor_event(limits_editor_t *e, const tui_event_t *ev);

#endif
