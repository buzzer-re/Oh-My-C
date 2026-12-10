/* settings.h - layered settings (defaults < global config.yml < project .omc|.omp/config.yml < --config < runtime). */
#ifndef OMC_SETTINGS_H
#define OMC_SETTINGS_H

#include "tui/motion.h"
#include "core/core.h"
#include "core/json.h"

void settings_init(const char *cwd, const strvec_t *overlay_files);
/* Settings.reloadForCwd: re-read only the project layer for `cwd` (session moved to another directory) */
void settings_reload_for_cwd(const char *cwd);
json_t *settings_get(const char *path);              /* borrowed effective value or NULL */
/* a list setting's layer merge (`merge:` in omp's registry): a non-empty project or `--config` list goes in front of
 * (prepend: the path-scoped bash.patterns, bashInterceptor.patterns, toolInterceptor.rules) or after (append:
 * disabledExtensions, enabledExtensions) the lower layers' list instead of replacing it */
enum { SETTINGS_MERGE_NONE = 0, SETTINGS_MERGE_PREPEND, SETTINGS_MERGE_APPEND };
int settings_list_merge(const char *path);
/* cfgDisabledExtensions: `id` (`slash-command:<name>`, `skill:<name>`, ...) is in disabledExtensions and not in
 * enabledExtensions, both merged across layers */
bool settings_extension_disabled(const char *id);
/* DEFAULT_TOOL_INTERCEPTOR_RULES, the default of toolInterceptor.rules (owned) */
json_t *settings_tool_interceptor_default_rules(void);
const char *settings_str(const char *path, const char *def);
int64_t settings_int(const char *path, int64_t def);
double settings_num(const char *path, double def);
bool settings_bool(const char *path, bool def);
bool settings_is_configured(const char *path); /* set in a config layer (not only the built-in default) */
void settings_set_runtime(const char *path, json_t *val); /* in-memory override (takes ownership) */
/* the same before a session exists: listeners of a run that ended may still be registered (omc_main twice) */
void settings_set_runtime_quiet(const char *path, json_t *val);
int settings_set_global(const char *path, json_t *val);   /* persist to config.yml (takes ownership) */
void settings_unset_runtime(const char *path);           /* drop an in-memory override */
int settings_unset_global(const char *path);
json_t *settings_effective(void);  /* borrowed merged tree */
json_t *settings_global(void);     /* borrowed global layer */
const char *settings_global_path(void);
/* getConfigFiles' overlays: the `--config` files in order, absolute (borrowed) */
const strvec_t *settings_overlay_paths(void);
const char *settings_project_dir(void); /* <cwd>/.omc or <cwd>/.omp if present, else NULL */
/* set/delete (val NULL) one key of the object at a dotted parent path (keys may contain dots/slashes) in the
 * global layer, persisted to config.yml; takes ownership of val */
int settings_set_global_entry(const char *parent, const char *key, json_t *val);
json_t *settings_project(void); /* borrowed project layer (null model roles kept: cleared values) */
char *settings_project_config_path(void); /* <project dir>/config.yml, <cwd>/.omc/config.yml when none (owned) */
/* omp project writes (setProjectModelRole / clearProjectModelRole store null): one key of the project
 * config.yml, merged into the re-read file; val NULL deletes; takes ownership of val */
int settings_set_project_entry(const char *parent, const char *key, json_t *val);
/* Setting.listen: fn(ud) runs after every runtime/global set or unset, on the writing thread */
/* parseSpinnerInterval / parseMaxFps / parseMotionMode on text: false when rejected; *err (optional, owned) is omp's message */
bool settings_parse_spinner_interval(const char *s, int *out, char **err);
bool settings_parse_max_fps(const char *s, int *out, char **err);
bool settings_parse_motion_mode(const char *s, tui_motion_mode_t *out, char **err);
void settings_on_change(void (*fn)(void *ud), void *ud);
void settings_off_change(void (*fn)(void *ud), void *ud);
/* layer that supplies `path` (omp SettingProvenance without the env layer): "runtime" | "overlay" | "project" |
 * "global" | "default" (static string) */
const char *settings_provenance(const char *path);
/* one layer's value ("runtime", "env", "overlay", "project", "global"): an owned clone, NULL when unset or null */
json_t *settings_layer_get(const char *layer, const char *path);
/* omp Setting.isConfigured: a layer above the defaults holds a non-null value at `path` */
bool settings_configured(const char *path);
/* omp Settings.grantAuthority().get(path): the effective value from the default, global, --config, environment and
 * runtime layers without the project layer (repository settings are writable by the agent); owned clone or NULL */
json_t *settings_operator_get(const char *path);


#endif
