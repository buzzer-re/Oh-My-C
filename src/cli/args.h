/* args.h - launch argument parsing (port of omp cli/args.ts parseArgs + cli/flag-tables.ts) and the top-level
 * argv routing of cli-commands.ts resolveCliArgv. */
#ifndef OMC_CLI_ARGS_H
#define OMC_CLI_ARGS_H

#include "core/core.h"

typedef struct {
    const char *cwd;
    strvec_t add_dir;
    const char *provider, *model, *smol, *slow, *plan;
    const char *preset; /* --preset: a saved model preset's roles + default thinking level (ephemeral) */
    strvec_t config;
    const char *goal;
    bool plan_yolo;
    const char *plan_yolo_into;
    bool prewalk, no_prewalk;   /* --prewalk / --no-prewalk */
    const char *prewalk_into;   /* --prewalk-into */
    bool has_max_time, has_warn_cost, has_max_cost;
    double max_time, warn_cost, max_cost;
    const char *api_key, *system_prompt, *system_prompt_template, *append_system_prompt;
    const char *thinking;
    bool hide_thinking, advisor, external_thinking;
    bool wait_async; /* --wait-async: async.printWake for this run */
    bool continue_recent;
    bool resume_set;        /* --resume / -r / --session / --restore given */
    const char *resume;     /* NULL with resume_set = open the picker */
    bool restore;
    bool help, version;
    const char *mode;       /* text|json|rpc|acp|rpc-ui or NULL */
    bool no_session;
    const char *session_dir;
    const char *session_id; /* --session-id <uuid> */
    const char *fork;
    bool has_models;
    strvec_t models;
    bool has_tools;
    strvec_t tools;
    bool no_tools, no_lsp;
    bool untrusted_project; /* ignore everything the project would configure (project_trusted) */
    bool no_judge, no_spotlight, offline; /* auxiliary-model-policy: restrict auxiliary calls to the session provider */
    bool print, print_thoughts;
    const char *export_path;
    bool no_skills;
    bool has_skills;
    strvec_t skills;
    strvec_t skill_paths; /* --skill <path>, repeatable */
    bool has_only_mcp; /* --only-mcp: ephemeral mcp.allowedServers */
    strvec_t only_mcp;
    bool no_rules, no_context_files, no_title;
    /* motion flags: ephemeral setting overrides, outrank PI_SPINNER_INTERVAL / PI_MAX_FPS / PI_MOTION */
    int spinner_interval, max_fps;
    bool has_spinner_interval, has_max_fps;
    const char *motion;
    bool auto_approve;
    const char *approval_mode;
    const char *service_tier; /* --service-tier (an OpenAI tier setting value) */
    /* omc extras */
    bool plan_mode;
    int max_turns;
    strvec_t messages;
    strvec_t file_args;
    strvec_t unrecognized;
    strvec_t invalid_values;
} launch_args_t;

/* Parse launch argv (without the program name / `launch` token). Returns 0, or 2 after reporting a CliUsageError
 * (`Error: <msg>` + the `--help` hint) on stderr. */
int launch_parse_args(int argc, char **argv, launch_args_t *out);
void launch_args_free(launch_args_t *a);

/* report helpers (reportUnrecognizedFlags / reportInvalidFlagValues / reportCliUsageError): true when reported */
bool launch_report_unrecognized(const launch_args_t *a);
bool launch_report_invalid(const launch_args_t *a);
void launch_report_usage_error(const char *msg);

/* resolveCliArgv: rewrites argv into [command, args...]. Returns the new argv (owned strvec) or NULL with *err set
 * (owned message, printed as `error: <msg>` with exit 1). */
bool resolve_cli_argv(int argc, char **argv, strvec_t *out, char **err);

/* /restart (program-resume.ts buildResumeArgv over flag-tables.ts restartArgv): `--restore <resume_source>` first
 * when given (so a turn the teardown cut off goes on), then the process argv (kept by omc_main) with one-shot session
 * selectors, positionals and `--cwd` dropped, then `--cwd <cwd>` (resolved) when a non-empty `--cwd` was dropped
 * (owned, without the program name) */
void launch_remember_argv(int argc, char **argv);
strvec_t launch_restart_argv(const char *resume_source, const char *cwd);
/* the same for a report to the terminal: `--resume-prefix` goes too, its value in *resume_prefix (borrowed, untouched without one) */
strvec_t launch_resume_argv(const char *resume_source, const char *cwd, const char **resume_prefix);
const char *launch_argv0(void); /* how the process was called, borrowed; NULL before launch_remember_argv() */
/* /fork pane|window: restartArgv(argv, FORK_LAUNCH_OVERRIDES), the process argv without one-shot session selectors,
 * positionals, --config, --cwd, --model, --profile, --prompt-cache-key, --provider, --resume-prefix and --thinking (owned, without the
 * program name) */
strvec_t launch_fork_argv(void);
/* hasForkApiKeyOverride: `argv` carries --api-key (a flag, not a value another flag consumes) */
bool launch_argv_has_api_key(const strvec_t *argv);

#endif
