/* discovery.h - context files (AGENTS.md, CLAUDE.md, ...), skills, rules; system prompt assembly. */
#ifndef OMC_DISCOVERY_H
#define OMC_DISCOVERY_H

#include "core/core.h"
#include "core/json.h"

typedef struct {
    char *path;
    char *content;
    int depth; /* 0 = user, higher = closer to cwd */
} ctx_file_t;

typedef struct {
    char *name;
    char *description;
    char *path; /* SKILL.md */
    char *dir;
    bool hide;
    bool managed; /* auto-learn managed skill (<agentDir>/managed-skills), lowest priority */
    char *plugin_root; /* Claude plugin install path: `${CLAUDE_PLUGIN_ROOT}` / `${OMP_PLUGIN_ROOT}` in the Markdown body
                        * read through skill:// or a /skill: invocation resolve to it (owned, NULL otherwise) */
} skill_t;

typedef struct {
    char *name;
    char *description;
    char *path;
    char *content;
    strvec_t globs;
    bool always;
    /* stream triggers (capability/rule.ts parseRuleConditionAndScope), any of them makes it a TTSR rule (ttsr.h) */
    strvec_t condition;     /* regexes; file globs (`*.rs`) became edit/write scope tokens plus `.*` */
    strvec_t ast_condition; /* structural patterns against edit/write source */
    char *question;         /* yes/no question for the judge about completed output (NULL: none) */
    strvec_t scope;         /* stream scope tokens: text, thinking, tool, tool:edit(*.rs), edit(*.rs) */
    strvec_t agents;        /* lowercased agent-name globs the rule applies to; empty: every agent */
    char *interrupt_mode; /* always | prose-only | tool-only | never (NULL = setting) */
    char *repeat_mode;    /* once | after-gap | always (NULL = ttsr.repeatMode) */
    bool builtin; /* bundled builtin-defaults rule */
    const char *provider; /* native | agents | builtin-defaults (static) */
    bool user_level;      /* from a user directory (or bundled), not the project's */
    bool ttsr_rejected; /* its triggers or scope are unusable: listed like a rule without triggers */
} rule_t;

typedef struct {
    VEC(ctx_file_t) files;
    VEC(skill_t) skills;
    VEC(rule_t) rules;
} discovery_t;

void discover_all(const char *cwd, discovery_t *out, bool no_context, bool no_skills, bool no_rules);
void discovery_free(discovery_t *d);
/* readCgroupLimits (omp e5a732ed9e): the tightest memory limit (bytes, -1 none) and CPU quota (cores, -1 none) along
 * the calling process's cgroup path, v1 or v2; `root` holds proc/self/cgroup and sys/fs/cgroup ("/" but in tests) */
void discovery_cgroup_limits(const char *root, int64_t *memory_bytes, double *cpu_cores);
const skill_t *discovery_find_skill(const discovery_t *d, const char *name);
void discovery_free_skills(discovery_t *d);
/* replace dst's skills with a deep copy of src's (the system prompt's skill snapshot) */
void discovery_copy_skills(discovery_t *dst, const discovery_t *src);
/* both lists hold the same skills by name and SKILL.md path (session-tools.ts #adoptNewSkills) */
bool discovery_same_skills(const discovery_t *a, const discovery_t *b);
/* keep only the skills an agent definition's `skills` allowlist (exact names or globs) admits */
void discovery_keep_skills(discovery_t *d, const json_t *allow);
/* `--skill <path>` skills (a skill dir, a SKILL.md, or a skills root), replacing discovered skills of the same name */
void discovery_add_explicit_skills(discovery_t *d, const strvec_t *paths);
/* add a skill unless one with the same name exists (first wins); copies all strings */
bool discovery_add_skill(discovery_t *d, const char *name, const char *description, const char *path, const char *dir,
                         bool hide);
const rule_t *discovery_find_rule(const discovery_t *d, const char *name);

/* buildRuleFromMarkdown: a rule from its Markdown file text (frontmatter parsed, `name` as given). false, with *out
 * zeroed, when the frontmatter has `enabled: false`. */
bool rule_from_markdown(const char *name, const char *text, const char *path, rule_t *out);
void rule_clear(rule_t *r);
void rule_copy(rule_t *dst, const rule_t *src); /* deep copy */
bool rule_has_trigger(const rule_t *r);         /* a condition, astCondition or question */
/* ruleAppliesToAgent: `agent` is "main" for the top-level session, else the agent definition's name; NULL admits all */
bool rule_applies_to_agent(const rule_t *r, const char *agent);
/* drop the rules another agent's `agents` scope keeps from this one */
void discovery_scope_rules(discovery_t *d, const char *agent);
bool rule_disabled(const rule_t *r); /* named by ttsr.disabledRules, or a builtin with ttsr.builtinRules off */

/* parse "---\nkey: value\n---\nbody" frontmatter; returns owned object (empty if none), *body points into text */
json_t *frontmatter_parse(const char *text, const char **body);

char *find_repo_root(const char *cwd); /* nearest dir with .git, or NULL */
/* getProjectPathCandidates' walk: cwd up to the repo root (else home, else /), home itself skipped (owned) */
strvec_t discovery_project_ancestors(const char *cwd);
/* builtin.ts getProjectAncestorDirs (native .omc/.omp dirs, their skills): cwd up through the repo root (else home),
 * never at or past a ceiling (home, os.tmpdir(), /tmp, /var/tmp); home and, without a repo, inactive user layouts
 * (<dir>/.omc/agent, <dir>/.omp/agent) skipped. Closest first (owned) */
strvec_t discovery_native_ancestors(const char *cwd);
/* helpers.ts loadStandaloneContextFiles (AGENTS.md, CLAUDE.md, contextFiles.extra): the directories it reads,
 * closest first. Without a repo: up to home (included) when under it, else up to / (excluded); a repo nested below
 * home scans on to home (excluded); dot-named directories skipped (owned) */
strvec_t discovery_standalone_dirs(const char *cwd);
/* renderSkillDescriptions: a skill's description as the system prompt lists it, the authored text with whitespace runs
 * (JS \s) collapsed to one space and trimmed; never cut or condensed (owned) */
char *discovery_skill_description(const char *description);

typedef struct {
    const char *cwd;
    const char *model_name;           /* "provider/id" for <workstation> */
    const strvec_t *tool_names;       /* active tools */
    const discovery_t *disc;
    const char *custom_prompt;        /* system prompt text, or a file read as it (resolvePromptInput) */
    const char *append_prompt;        /* append text, or a file read as it with its `@path` imports */
    /* CLI prompt files (absolute; promptFiles): --system-prompt / --append-system-prompt naming a file at launch and
     * --system-prompt-template, read on every rebuild; `prompt_files` (path -> text) keeps each one's last good read */
    const char *custom_prompt_file, *append_prompt_file, *template_file;
    json_t *prompt_files;
    const char *model_key;            /* active "provider/id": selects the systemPromptTemplates file */
    const struct ai_model *instruction_model; /* selects the model-instructions files (the primary during a retry fallback) */
    bool subagent;
    bool print_mode; /* a print run: no interactiveChrome (LaTeX/color line), no personality (omp e96464cc33) */
    bool no_memory; /* `memory: false` subagent: memory.backend off (no memory:// namespace) */
    /* tool presentation (all optional) */
    const json_t *tool_labels;        /* object: tool name -> label for the Tool Inventory */
    const json_t *mounted_commands;   /* array of {name, summary, dynamic} mounted tool commands */
    const char *tool_command_docs;    /* rendered tool-command help sections / catalog */
    bool auto_qa;                     /* `report_issue` automated QA advertised */
    const json_t *tool_refs;          /* object: tool name -> name used in prompt references (e.g. edit -> apply_patch) */
    const char *delegation_bias;      /* model_delegation_bias() of the session model */
    bool irc_enabled;                 /* `write agent://<id>` peer messaging available */
    const char *generated_append;     /* memory + auto-learn blocks composed ahead of the user append */
    bool tui_transcript;              /* top-level interactive TUI session: cfg:// writes reach the user */
    bool no_mcp_servers;              /* the agent is limited to no MCP server (`mcp: none`): mcp:// goes unadvertised */
    const strvec_t *additional_roots; /* multi-root workspace: extra roots beyond cwd (<workspace-roots>, their context files) */
} sysprompt_opts_t;

/* Whether a rule renders in the system prompt (<domain-rules> / <generic-rules>). Rules with a TTSR
 * trigger (regex `condition`, `astCondition`, `question`) are stream rules while `ttsr.enabled`, unless TTSR rejected
 * them; `ttsr.disabledRules` drops a rule entirely (omp capability/rule-buckets.ts bucketRules). */
bool discovery_rule_listed(const rule_t *r);

/* Session facts the internal-URL listing depends on (omp SchemeHost + handler availability). */
typedef struct {
    bool skill_uri_access; /* a skill-reading tool is active and skills exist */
    size_t rule_count;     /* rulebook rules listed in the prompt */
    bool memory_local;     /* memory.backend=local owns the file-backed memory://root namespace */
    bool settings_approval; /* omp settingsApproval: `cfg://` writes can be approved (top-level TUI session) */
    bool subagent;         /* omp SchemeHost.subagent: `agent://all` broadcasts are refused, so they go unadvertised */
    bool messaging;        /* omp SchemeHost.agentMessaging: `write agent://<id>` peer messaging is available */
    bool mcp_uri_access;   /* omp SchemeHost.mcpUriAccess: false for an agent limited to no MCP server */
} sysprompt_url_host_t;

/* "- " lines for the "# Internal URLs" section in omp registration order (owned) */
strvec_t internal_url_docs(const sysprompt_url_host_t *h);
/* InternalUrlRouter.reference(): sub-path grammar entries (help://read/urls), owned strings */
strvec_t internal_url_reference(void);

/* model-instructions/<name>.md (session/model-instructions.ts, omp 7b603c3732): the files of the project's .omc (or .omp)
 * and of the agent dir selecting provider/id (a `models` glob matches, no `exclude` glob does) as [{at, text}], user
 * files first, then project files, each by name; a project file shadows the user file of the same name. A file with
 * an unknown key, an unknown anchor, missing or malformed globs or an empty body is skipped with a log warning. */
json_t *discovery_model_instructions(const char *cwd, const char *provider, const char *id);

/* returns owned array of system prompt blocks (strings) */
json_t *build_system_prompt(const sysprompt_opts_t *o);

#endif
