/* foreigncfg.h - one-time offer to keep the `~/` config omc used to inherit from other agents (port of omp
 * modes/foreign-config-migration.ts, 55237d7e69).
 *
 * omp (and omc) used to read the user-level config of Claude Code, Codex, OpenCode, Cursor, Windsurf and Copilot once
 * `enabledProviders` (or a legacy `skills|commands.enable*User` toggle, or `CLAUDE_CONFIG_DIR`) opted in; only their
 * project-level config is read now. On the first interactive launch after that change, a user who had opted in sees,
 * per tool, what they were inheriting and may symlink or copy it into the agent dir. The marker file
 * `<agent dir>/foreign-config-reviewed` records that the offer ran; users who never opted in never see it. */
#ifndef OMC_FOREIGNCFG_H
#define OMC_FOREIGNCFG_H

#include "core/core.h"
#include "core/json.h"

typedef enum { FC_CONTEXT, FC_SKILL, FC_COMMAND, FC_PROMPT, FC_RULE, FC_MCP, FC_CODEX_MCP, FC_OPENCODE_MCP, FC_CLAUDE_PLUGINS } fc_kind_t;

typedef struct {
    fc_kind_t kind;
    char *path; /* a file for context, mcp and notes; a directory for skill, command, prompt and rule (owned) */
} fc_source_t;

typedef struct {
    char *label; /* "Claude Code" */
    char *root;  /* `~/` config root, for display */
    VEC(fc_source_t) sources;
} fc_tool_t;

typedef VEC(fc_tool_t) fc_tools_t;

typedef struct {
    fc_kind_t kind; /* FC_CONTEXT .. FC_MCP */
    char *name, *source, *target; /* target: NULL for an MCP server */
    json_t *config;               /* FC_MCP: the server's config (owned) */
} fc_item_t;

typedef struct {
    const fc_tool_t *tool; /* borrowed from the fc_tools_t it was found for */
    VEC(fc_item_t) items;
    strvec_t notes;
} fc_found_t;

typedef VEC(fc_found_t) fc_found_list_t;

/* pendingForeignConfigMigration: the foreign tools whose `~/` config the raw settings `layers` (global, project) had
 * omc read, limited to the sources they admitted; empty once the marker exists in `agent_dir` or when nothing was
 * opted into. `home` is the user's home; CLAUDE_CONFIG_DIR and COPILOT_HOME come from the environment. */
void fc_pending(const json_t *const *layers, size_t nlayers, const char *home, const char *agent_dir, fc_tools_t *out);
void fc_tools_free(fc_tools_t *t);

/* findInheritedConfig: what each tool left behind; tools with nothing to keep or note are omitted */
void fc_find(const fc_tools_t *tools, const char *agent_dir, fc_found_list_t *out);
void fc_found_free(fc_found_list_t *f);

/* keepInheritedConfig: files are symlinked (`copy` false) or copied to their agent-dir target, MCP servers are added
 * to `mcp_config_path`; an item whose target (or server name) is taken is left alone. Returns the number kept and
 * appends one line per item not kept to `skipped`. */
int fc_keep(const fc_found_t *found, bool copy, const char *mcp_config_path, strvec_t *skipped);

/* the offer's text for one tool (owned): what it held, what cannot be kept, and the question */
char *fc_describe(const fc_found_t *found, const char *agent_dir);
/* display(): control characters and ANSI stripped, tabs expanded (owned) */
char *fc_display(const char *text);

/* record that the offer ran */
void fc_mark_reviewed(const char *agent_dir);

#endif
