/* toolcmd.c - session tools as bash commands (port of omp tools/tool-commands.ts, exec/tool-command-host.ts,
 * tools/resolve.ts, tools/report-tool-issue.ts, session/session-tools.ts' MCP command guidance). See toolcmd.h. */
#include "toolcmd.h"
#include "services.h"

#include "approval.h"
#include "qaredact.h"
#include "config/settings.h"
#include "core/compat_sys.h"
#include "core/fs.h"
#include "img/img.h"
#include "prompt/template.h"
#include "tools.h"
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DOCS_TOTAL_BUDGET 48000
#define DOCS_PER_TOOL_CAP 10000
#define EXTERNAL_DESCRIPTION_CAP 200
#define MCP_GUIDANCE_DATA_BUDGET 4000
#define MCP_GUIDANCE_MAX_MAPPINGS 64

/* ---------- names ---------- */

/* bash's reserved words and builtins: never reach a session command in command position */
static const char *const RESERVED[] = {
    "!", ".", ":", "[", "[[", "]]", "{", "}", "alias", "bg", "bind", "break", "builtin", "caller", "case", "cd",
    "command", "compgen", "complete", "compopt", "continue", "coproc", "declare", "dirs", "disown", "do", "done",
    "echo", "elif", "else", "enable", "esac", "eval", "exec", "exit", "export", "false", "fc", "fg", "fi", "for",
    "function", "getopts", "hash", "help", "history", "if", "in", "jobs", "kill", "let", "local", "logout",
    "mapfile", "popd", "printf", "pushd", "pwd", "read", "readarray", "readonly", "return", "select", "set",
    "shift", "shopt", "source", "suspend", "test", "then", "time", "times", "trap", "true", "type", "typeset",
    "ulimit", "umask", "unalias", "unset", "until", "wait", "while", "bash", "sh", NULL};

bool toolcmd_name_ok(const char *name) {
    if (!name || !(isalpha((unsigned char)*name) || *name == '_')) return false;
    for (const char *p = name + 1; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '-')) return false;
    for (size_t i = 0; RESERVED[i]; i++)
        if (!strcmp(RESERVED[i], name)) return false;
    return true;
}

bool toolcmd_transport_active(agent_t *a) { return a && a->tool_commands; }

size_t toolcmd_mounted_count(agent_t *a) {
    size_t n = 0;
    for (size_t i = 0; a && i < a->all_tools.n; i++)
        if (a->all_tools.v[i]->mounted) n++;
    return n;
}

static const char *const SPECIAL[] = {"resolve", "reject", "propose", "report_issue", NULL};

bool toolcmd_is_special(const char *name) {
    for (size_t i = 0; SPECIAL[i]; i++)
        if (str_eq(SPECIAL[i], name)) return true;
    return false;
}

static agent_tool_t *special_tool(agent_t *a, const char *name) {
    if (!toolcmd_is_special(name)) return NULL;
    agent_tool_t *t = agent_find_tool(a, name);
    return t;
}

static bool is_active(agent_t *a, const agent_tool_t *t) {
    for (size_t i = 0; i < a->tools.n; i++)
        if (a->tools.v[i] == t) return true;
    return false;
}

/* a tool's customWireName: `edit` goes on the wire as `apply_patch` in apply_patch mode (edit/index.ts) */
static const char *wire_alias(const agent_tool_t *t) {
    return str_eq(t->name, "edit") && t->ud && str_eq(((const tool_env_t *)t->ud)->edit_mode, "apply_patch") ? "apply_patch" : NULL;
}

/* resolveToolCommand: a mounted or active top-level tool by canonical name or unambiguous wire alias; an exact
 * registry name shadows aliases even when that tool is disabled */
agent_tool_t *toolcmd_resolve_tool(agent_t *a, const char *name) {
    agent_tool_t *hit = NULL;
    for (size_t i = 0; i < a->all_tools.n && !hit; i++)
        if (strcmp(a->all_tools.v[i]->name, name) == 0) hit = a->all_tools.v[i];
    if (!hit) {
        for (size_t i = 0; i < a->all_tools.n; i++) {
            agent_tool_t *t = a->all_tools.v[i];
            if (!str_eq(wire_alias(t), name)) continue;
            if (hit) return NULL;
            hit = t;
        }
    }
    return hit && (hit->mounted || is_active(a, hit)) ? hit : NULL;
}

/* built-ins are first-party; MCP and extension/custom tools carry third-party metadata (`dynamic`) */
static bool tool_is_builtin(const agent_tool_t *t) {
    return !str_starts(t->name, "mcp__");
}

/* summary, else first non-empty description line, else label/name */
static char *tool_summary(const agent_tool_t *t) {
    if (t->summary && *t->summary) return xstrdup(t->summary);
    const char *d = t->description ? t->description : "";
    while (*d) {
        const char *nl = strchr(d, '\n');
        size_t n = nl ? (size_t)(nl - d) : strlen(d);
        char *line = xstrndup(d, n);
        char *tr = str_trim(line);
        free(line);
        if (*tr) return tr;
        free(tr);
        if (!nl) break;
        d = nl + 1;
    }
    return xstrdup(t->label ? t->label : t->name);
}

/* sanitizeCatalogSummary: first line, control chars stripped, bounded in UTF-8 bytes with an ellipsis; "" when nothing
 * is left (owned; consumes `full`) */
static char *sanitize_summary(char *full, size_t max_bytes) {
    char *nl = strchr(full, '\n');
    if (nl) *nl = 0; /* a summary is one line */
    char *s = str_trim(full);
    free(full);
    sb_t b = SB_INIT;
    bool in_ctrl = false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        bool ctrl = *p < 0x20 || *p == 0x7f;
        size_t skip = 0;
        if (p[0] == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) ctrl = true, skip = 1;
        else if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0xA8 || p[2] == 0xA9)) ctrl = true, skip = 2;
        if (ctrl) {
            if (!in_ctrl) sb_putc(&b, ' ');
            in_ctrl = true;
            p += skip;
            continue;
        }
        in_ctrl = false;
        sb_putc(&b, (char)*p);
    }
    free(s);
    char *raw = sb_detach(&b);
    char *cleaned = str_trim(raw);
    free(raw);
    if (max_bytes && strlen(cleaned) > max_bytes) {
        size_t cut = max_bytes - 3; /* "…" is 3 bytes */
        while (cut > 0 && ((unsigned char)cleaned[cut] & 0xC0) == 0x80) cut--;
        cleaned[cut] = 0;
        size_t n = strlen(cleaned);
        while (n && isspace((unsigned char)cleaned[n - 1])) cleaned[--n] = 0;
        char *r = xasprintf("%s…", cleaned);
        free(cleaned);
        cleaned = r;
    }
    return cleaned;
}

/* promptCatalogSummary: the tool's summary sanitized, else its name */
static char *catalog_summary(const agent_tool_t *t, size_t max_bytes) {
    char *s = sanitize_summary(tool_summary(t), max_bytes);
    if (!*s) {
        free(s);
        s = xstrdup(t->name);
    }
    return s;
}

/* ---------- large MCP servers as one `mcp-<base>` command (mcp/namespaces.ts, tools/mcp-commands.ts) ---------- */

typedef struct {
    char *name;
    agent_tool_t *tool;
} mmember_t;
typedef VEC(mmember_t) mmembers_t;
typedef struct {
    char *name;
    mmembers_t members;
} mgroup_t;
/* MCPServerTree as a command: `mcp-<base>`, the raw server names, root members and prefix groups */
typedef struct {
    char *name, *base;
    strvec_t servers;
    mmembers_t members;
    VEC(mgroup_t) groups;
    size_t size;
} mcmd_t;
typedef VEC(mcmd_t) mcmds_t;

static void mmembers_free(mmembers_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].name);
    vec_free(v);
}

static void mcmds_free(mcmds_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        mcmd_t *c = &v->v[i];
        free(c->name), free(c->base);
        strvec_free(&c->servers);
        mmembers_free(&c->members);
        for (size_t k = 0; k < c->groups.n; k++) {
            free(c->groups.v[k].name);
            mmembers_free(&c->groups.v[k].members);
        }
        vec_free(&c->groups);
    }
    vec_free(v);
}

/* sanitizeMCPToolNamePart (digits kept): lowercase, runs outside [a-z0-9_] and of `_` become one `_`, trimmed */
static char *mcp_name_part(const char *value, const char *fallback) {
    sb_t b = SB_INIT;
    bool sep = false;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        int c = tolower(*p);
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (ok) {
            if (sep && b.len) sb_putc(&b, '_');
            sep = false;
            sb_putc(&b, (char)c);
        } else {
            sep = true;
        }
    }
    char *s = sb_detach(&b);
    if (!*s) {
        free(s);
        return xstrdup(fallback);
    }
    return s;
}

static const char *const PY_KEYWORDS[] = {"and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del",
                                          "elif", "else", "except", "finally", "for", "from", "global", "if", "import", "in",
                                          "is", "lambda", "nonlocal", "not", "or", "pass", "raise", "return", "try", "while",
                                          "with", "yield", NULL};
static const char *const GENERIC_VERBS[] = {
    "get",    "list",   "create", "update",   "delete",   "remove", "add",    "set",    "fetch",    "search", "find",   "read",
    "write",  "run",    "check",  "is",       "has",      "can",    "do",     "make",   "new",      "put",    "post",   "patch",
    "edit",   "query",  "send",   "start",    "stop",     "open",   "close",  "enable", "disable",  "describe", "show", "upload",
    "download", "retrieve", "insert", "upsert", "count", "sync",  "apply",  "cancel", "reset",    "generate", "validate", "test",
    "execute", "call",  "invoke", "lookup",   "watch",    NULL};

static bool word_listed(const char *const *list, const char *w) {
    for (size_t i = 0; list[i]; i++)
        if (!strcmp(list[i], w)) return true;
    return false;
}

static int member_cmp(const void *x, const void *y) { return strcmp(((const mmember_t *)x)->name, ((const mmember_t *)y)->name); }
static int group_cmp(const void *x, const void *y) { return strcmp(((const mgroup_t *)x)->name, ((const mgroup_t *)y)->name); }
static int cmd_cmp(const void *x, const void *y) { return strcmp(((const mcmd_t *)x)->base, ((const mcmd_t *)y)->base); }
static int tool_name_cmp(const void *x, const void *y) {
    return strcmp((*(agent_tool_t *const *)x)->name, (*(agent_tool_t *const *)y)->name);
}

/* candidatePrefix: the name's part before its first `_`, unless it starts with a digit, is a Python keyword, a generic
 * verb or itself a member name (owned or NULL) */
static char *candidate_prefix(const char *name, const mmembers_t *all) {
    const char *u = strchr(name, '_');
    if (!u || u == name || !u[1]) return NULL;
    char *p = xstrndup(name, (size_t)(u - name));
    bool bad = isdigit((unsigned char)*p) || word_listed(PY_KEYWORDS, p) || word_listed(GENERIC_VERBS, p);
    for (size_t i = 0; i < all->n && !bad; i++) bad = !strcmp(all->v[i].name, p);
    if (bad) {
        free(p);
        return NULL;
    }
    return p;
}

/* groupMembers: prefix groups of 3+ members, kept when at least two cover half the server */
static void group_members(mcmd_t *c) {
    strvec_t prefixes = {0}; /* per member: its candidate prefix or "" */
    strvec_t order = {0};    /* bucket names in first-seen order */
    for (size_t i = 0; i < c->members.n; i++) {
        char *p = candidate_prefix(c->members.v[i].name, &c->members);
        strvec_push(&prefixes, p ? p : "");
        if (p && !strvec_contains(&order, p)) strvec_push(&order, p);
        free(p);
    }
    strvec_t kept = {0};
    size_t covered = 0;
    for (size_t k = 0; k < order.n; k++) {
        size_t n = 0;
        for (size_t i = 0; i < prefixes.n; i++) n += !strcmp(prefixes.v[i], order.v[k]);
        if (n >= 3) {
            strvec_push(&kept, order.v[k]);
            covered += n;
        }
    }
    if (kept.n >= 2 && (double)covered >= (double)c->members.n * 0.5) {
        mmembers_t root = {0};
        for (size_t k = 0; k < kept.n; k++) {
            mgroup_t g = {.name = xstrdup(kept.v[k])};
            size_t pl = strlen(kept.v[k]);
            for (size_t i = 0; i < c->members.n; i++)
                if (!strcmp(prefixes.v[i], kept.v[k]))
                    vec_push(&g.members, ((mmember_t){xstrdup(c->members.v[i].name + pl + 1), c->members.v[i].tool}));
            xqsort(g.members.v, g.members.n, sizeof *g.members.v, member_cmp);
            vec_push(&c->groups, g);
        }
        for (size_t i = 0; i < c->members.n; i++) {
            if (strvec_contains(&kept, prefixes.v[i])) free(c->members.v[i].name);
            else vec_push(&root, c->members.v[i]);
        }
        vec_free(&c->members);
        c->members = root;
        xqsort(c->groups.v, c->groups.n, sizeof *c->groups.v, group_cmp);
    }
    strvec_free(&kept);
    strvec_free(&order);
    strvec_free(&prefixes);
}

/* mcpCommands over the mounted tools: one per sanitized MCP server with more than `mcp.namespaceThreshold` tools (0 or
 * less: none); a member name two tools share keeps the first by registry name */
static void mcp_commands(agent_t *a, mcmds_t *out) {
    int64_t threshold = settings_int("mcp.namespaceThreshold", 12);
    if (threshold <= 0 || !a) return;
    VEC(agent_tool_t *) tools = {0};
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (t->mounted && t->mcp_server && t->mcp_tool) vec_push(&tools, t);
    }
    xqsort(tools.v, tools.n, sizeof *tools.v, tool_name_cmp);
    mcmds_t all = {0};
    for (size_t i = 0; i < tools.n; i++) {
        agent_tool_t *t = tools.v[i];
        char *server = mcp_name_part(t->mcp_server, "server"), *tool = mcp_name_part(t->mcp_tool, "tool");
        size_t sl = strlen(server);
        if (!strncmp(tool, server, sl) && tool[sl] == '_') { /* the redundant server prefix */
            char *s = xstrdup(tool + sl + 1);
            free(tool);
            tool = s;
        }
        mcmd_t *c = NULL;
        for (size_t k = 0; k < all.n && !c; k++)
            if (!strcmp(all.v[k].base, server)) c = &all.v[k];
        if (!c) {
            vec_push(&all, ((mcmd_t){.base = server}));
            c = &all.v[all.n - 1];
        } else {
            free(server);
        }
        if (!strvec_contains(&c->servers, t->mcp_server)) strvec_push(&c->servers, t->mcp_server);
        bool dup = false;
        for (size_t k = 0; k < c->members.n && !dup; k++) dup = !strcmp(c->members.v[k].name, tool);
        if (dup) {
            LOGW("MCP tools share a namespace member name; keeping the first (member %s.%s, dropped %s)", c->base, tool, t->name);
            free(tool);
            continue;
        }
        vec_push(&c->members, ((mmember_t){tool, t}));
    }
    vec_free(&tools);
    for (size_t k = 0; k < all.n; k++) {
        mcmd_t *c = &all.v[k];
        c->size = c->members.n;
        if ((int64_t)c->size <= threshold) continue;
        xqsort(c->members.v, c->members.n, sizeof *c->members.v, member_cmp);
        strvec_sort(&c->servers);
        group_members(c);
        c->name = xasprintf("mcp-%s", c->base);
        vec_push(out, *c);
        all.v[k] = (mcmd_t){0};
    }
    mcmds_free(&all);
    xqsort(out->v, out->n, sizeof *out->v, cmd_cmp);
}

/* the command whose tree holds the tool, or NULL */
static const mcmd_t *mcp_owner(const mcmds_t *cmds, const agent_tool_t *t) {
    for (size_t k = 0; k < cmds->n; k++) {
        const mcmd_t *c = &cmds->v[k];
        for (size_t i = 0; i < c->members.n; i++)
            if (c->members.v[i].tool == t) return c;
        for (size_t g = 0; g < c->groups.n; g++)
            for (size_t i = 0; i < c->groups.v[g].members.n; i++)
                if (c->groups.v[g].members.v[i].tool == t) return c;
    }
    return NULL;
}

static json_t *str_array(const strvec_t *v) {
    json_t *a = json_arr();
    for (size_t i = 0; i < v->n; i++) json_push_str(a, v->v[i]);
    return a;
}

/* renderMCPCommandSummary sanitized and capped (third-party server names), else the command name */
static char *mcp_command_summary(const mcmd_t *c) {
    json_t *ctx = json_obj();
    json_set(ctx, "servers", str_array(&c->servers));
    json_set_int(ctx, "size", (int64_t)c->size);
    json_t *groups = json_arr();
    for (size_t g = 0; g < c->groups.n; g++) json_push_str(groups, c->groups.v[g].name);
    json_set(ctx, "groups", groups);
    char *r = prompt_render("coding-agent/prompts/tools/mcp-command-summary.md", ctx);
    json_free(ctx);
    char *s = sanitize_summary(r ? r : xstrdup(""), EXTERNAL_DESCRIPTION_CAP);
    if (!*s) {
        free(s);
        s = xstrdup(c->name);
    }
    return s;
}

static json_t *member_rows(const mmembers_t *m) {
    json_t *arr = json_arr();
    for (size_t i = 0; i < m->n; i++) {
        json_t *e = json_obj();
        json_set_str(e, "name", m->v[i].name);
        json_set(e, "summary", json_str_own(catalog_summary(m->v[i].tool, EXTERNAL_DESCRIPTION_CAP)));
        json_push(arr, e);
    }
    return arr;
}

/* renderMCPCommandHelp: usage, groups with their command names, root commands with summaries */
static char *mcp_command_help(const mcmd_t *c) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "name", c->name);
    json_set(ctx, "servers", str_array(&c->servers));
    json_set_int(ctx, "size", (int64_t)c->size);
    json_t *groups = json_arr();
    for (size_t g = 0; g < c->groups.n; g++) {
        json_t *e = json_obj();
        json_set_str(e, "name", c->groups.v[g].name);
        json_t *names = json_arr();
        for (size_t i = 0; i < c->groups.v[g].members.n; i++) json_push_str(names, c->groups.v[g].members.v[i].name);
        json_set(e, "commands", names);
        json_push(groups, e);
    }
    json_set(ctx, "groups", groups);
    json_set(ctx, "commands", member_rows(&c->members));
    char *r = prompt_render("coding-agent/prompts/tools/mcp-command-help.md", ctx);
    json_free(ctx);
    char *out = xasprintf("%s\n", r ? r : "");
    free(r);
    return out;
}

/* renderMCPCommandGroupHelp */
static char *mcp_group_help(const mcmd_t *c, const mgroup_t *g) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "name", c->name);
    json_set_str(ctx, "group", g->name);
    json_set(ctx, "servers", str_array(&c->servers));
    json_set(ctx, "commands", member_rows(&g->members));
    char *r = prompt_render("coding-agent/prompts/tools/mcp-command-group-help.md", ctx);
    json_free(ctx);
    char *out = xasprintf("%s\n", r ? r : "");
    free(r);
    return out;
}

/* presentedToolCommands: each mounted tool, or the MCP command standing for its server at its first member's place */
typedef struct {
    agent_tool_t *tool;  /* an ungrouped mounted tool */
    const mcmd_t *cmd;   /* or an MCP command */
} presented_t;
typedef VEC(presented_t) presented_v;

static void presented(agent_t *a, const mcmds_t *cmds, presented_v *out) {
    VEC(const mcmd_t *) placed = {0};
    for (size_t i = 0; a && i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (!t->mounted) continue;
        const mcmd_t *c = mcp_owner(cmds, t);
        if (!c) {
            vec_push(out, ((presented_t){t, NULL}));
            continue;
        }
        bool seen = false;
        for (size_t k = 0; k < placed.n && !seen; k++) seen = placed.v[k] == c;
        if (seen) continue;
        vec_push(&placed, c);
        vec_push(out, ((presented_t){NULL, c}));
    }
    vec_free(&placed);
}

/* toolCommandNames: mounted tools outside every MCP command, the `mcp-<base>` commands, then the special commands */
void toolcmd_names(agent_t *a, strvec_t *out) {
    if (!toolcmd_transport_active(a)) return;
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (a->all_tools.v[i]->mounted && !mcp_owner(&cmds, a->all_tools.v[i])) strvec_push(out, a->all_tools.v[i]->name);
    for (size_t i = 0; i < cmds.n; i++)
        if (!strvec_contains(out, cmds.v[i].name)) strvec_push(out, cmds.v[i].name);
    mcmds_free(&cmds);
    for (size_t i = 0; SPECIAL[i]; i++)
        if (special_tool(a, SPECIAL[i]) && !strvec_contains(out, SPECIAL[i])) strvec_push(out, SPECIAL[i]);
}

static void usage_result(toolcli_result_t *res, const char *prefix, const char *message, char *text) {
    res->out = xstrdup("");
    res->err = xasprintf("%s: %s\n%s", prefix, message, text);
    res->exit_code = 2;
    free(text);
}

static const mmember_t *find_member(const mmembers_t *m, const char *name) {
    for (size_t i = 0; i < m->n; i++)
        if (!strcmp(m->v[i].name, name)) return &m->v[i];
    return NULL;
}

static char *member_list(const mmembers_t *m) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < m->n; i++) sb_appendf(&b, "%s%s", i ? ", " : "", m->v[i].name);
    return sb_detach(&b);
}

/* resolveMCPCommand: `<group> <command>`, a root `<command>`, or `<group>_<command>` (the server's own tool name) onto
 * one member tool, with *path (owned) its full command path and *from the index of its first argument; -h/--help at the
 * root or group level prints that level's help into `res`, anything else is a usage error (exit 2); NULL then */
static agent_tool_t *mcp_resolve(const mcmd_t *c, const strvec_t *argv, char **path, size_t *from, toolcli_result_t *res) {
    const char *first = argv->n ? argv->v[0] : NULL;
    if (!first) {
        usage_result(res, c->name, "missing command", mcp_command_help(c));
        return NULL;
    }
    if (str_eq(first, "-h") || str_eq(first, "--help")) {
        res->out = mcp_command_help(c);
        res->err = xstrdup("");
        res->exit_code = 0;
        return NULL;
    }
    /* subcommand words match member and group names with dashes read as underscores */
    char *word = str_replace(first, "-", "_");
    agent_tool_t *hit = NULL;
    for (size_t g = 0; g < c->groups.n; g++) {
        const mgroup_t *grp = &c->groups.v[g];
        if (strcmp(grp->name, word)) continue;
        char *gpath = xasprintf("%s %s", c->name, grp->name);
        const char *second = argv->n > 1 ? argv->v[1] : NULL;
        if (!second) {
            usage_result(res, gpath, "missing command", mcp_group_help(c, grp));
        } else if (str_eq(second, "-h") || str_eq(second, "--help")) {
            res->out = mcp_group_help(c, grp);
            res->err = xstrdup("");
            res->exit_code = 0;
        } else {
            char *mw = str_replace(second, "-", "_");
            const mmember_t *m = find_member(&grp->members, mw);
            free(mw);
            if (m) {
                hit = m->tool;
                *path = xasprintf("%s %s", gpath, m->name);
                *from = 2;
            } else {
                char *list = member_list(&grp->members);
                char *msg = xasprintf("unknown command `%s` (available: %s)", second, list);
                usage_result(res, gpath, msg, xasprintf("%s: run `%s --help`\n", gpath, gpath));
                free(msg);
                free(list);
            }
        }
        free(gpath);
        free(word);
        return hit;
    }
    const mmember_t *root = find_member(&c->members, word);
    if (root) {
        *path = xasprintf("%s %s", c->name, root->name);
        *from = 1;
        free(word);
        return root->tool;
    }
    for (size_t g = 0; g < c->groups.n; g++) {
        const mgroup_t *grp = &c->groups.v[g];
        size_t gl = strlen(grp->name);
        if (strncmp(word, grp->name, gl) || word[gl] != '_') continue;
        const mmember_t *m = find_member(&grp->members, word + gl + 1);
        if (!m) continue;
        *path = xasprintf("%s %s %s", c->name, grp->name, m->name);
        *from = 1;
        free(word);
        return m->tool;
    }
    free(word);
    sb_t avail = SB_INIT;
    if (c->groups.n) {
        sb_append(&avail, "groups: ");
        for (size_t g = 0; g < c->groups.n; g++) sb_appendf(&avail, "%s%s", g ? ", " : "", c->groups.v[g].name);
    }
    if (c->members.n) {
        char *list = member_list(&c->members);
        sb_appendf(&avail, "%scommands: %s", avail.len ? "; " : "", list);
        free(list);
    }
    char *msg = xasprintf("unknown command `%s` (%s)", first, sb_cstr(&avail));
    usage_result(res, c->name, msg, xasprintf("%s: run `%s --help`\n", c->name, c->name));
    free(msg);
    sb_free(&avail);
    return NULL;
}

json_t *toolcmd_presented(agent_t *a) {
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    presented_v pv = {0};
    presented(a, &cmds, &pv);
    json_t *arr = json_arr();
    for (size_t i = 0; i < pv.n; i++) {
        json_t *e = json_obj(), *members = json_arr();
        if (pv.v[i].tool) {
            json_set_str(e, "name", pv.v[i].tool->name);
            json_push_str(members, pv.v[i].tool->name);
        } else {
            const mcmd_t *c = pv.v[i].cmd;
            json_set_str(e, "name", c->name);
            for (size_t k = 0; k < c->members.n; k++) json_push_str(members, c->members.v[k].tool->name);
            for (size_t g = 0; g < c->groups.n; g++)
                for (size_t k = 0; k < c->groups.v[g].members.n; k++) json_push_str(members, c->groups.v[g].members.v[k].tool->name);
        }
        json_set(e, "members", members);
        json_push(arr, e);
    }
    vec_free(&pv);
    mcmds_free(&cmds);
    return arr;
}

/* toolCommandEntries: the presented commands, an MCP command in place of its member tools */
json_t *toolcmd_entries(agent_t *a) {
    json_t *arr = json_arr();
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    presented_v pv = {0};
    presented(a, &cmds, &pv);
    for (size_t i = 0; i < pv.n; i++) {
        agent_tool_t *t = pv.v[i].tool;
        json_t *e = json_obj();
        if (!t) {
            json_set_str(e, "name", pv.v[i].cmd->name);
            json_set(e, "summary", json_str_own(mcp_command_summary(pv.v[i].cmd)));
            json_set_bool(e, "dynamic", true);
            json_push(arr, e);
            continue;
        }
        bool dynamic = !tool_is_builtin(t);
        json_set_str(e, "name", t->name);
        json_set(e, "summary", json_str_own(catalog_summary(t, dynamic ? EXTERNAL_DESCRIPTION_CAP : 0)));
        json_set_bool(e, "dynamic", dynamic);
        json_push(arr, e);
    }
    vec_free(&pv);
    mcmds_free(&cmds);
    return arr;
}

/* JS String.prototype.slice(0, n) on UTF-16 units, approximated on code points (astral counts 2) */
static size_t utf16_prefix_bytes(const char *s, size_t units) {
    size_t u = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        size_t w = *p >= 0xF0 ? 4 : *p >= 0xE0 ? 3 : *p >= 0xC0 ? 2 : 1;
        size_t cu = w == 4 ? 2 : 1;
        if (u + cu > units) break;
        u += cu;
        p += w;
    }
    return (size_t)(p - (const unsigned char *)s);
}

static size_t js_len(const char *s) { /* UTF-16 length */
    size_t u = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) u += *p >= 0xF0 ? 2 : 1;
    return u;
}

/* renderHelp: the description optionally capped for prompt inlining */
static char *render_help(const agent_tool_t *t, size_t description_cap) {
    char *desc = t->description ? xstrdup(t->description) : NULL;
    if (desc && description_cap && js_len(desc) > description_cap) {
        desc[utf16_prefix_bytes(desc, description_cap)] = 0;
        size_t n = strlen(desc);
        while (n && isspace((unsigned char)desc[n - 1])) desc[--n] = 0;
        json_t *ctx = json_obj();
        json_set_str(ctx, "name", t->name);
        char *cut = prompt_render("coding-agent/prompts/system/tool-command-description-cut.md", ctx);
        json_free(ctx);
        size_t cl = strlen(cut);
        while (cl && (cut[cl - 1] == '\n' || cut[cl - 1] == ' ')) cut[--cl] = 0;
        char *r = xasprintf("%s%s", desc, cut);
        free(cut);
        free(desc);
        desc = r;
    }
    char *h = toolcli_render_help(t->name, desc, t->parameters);
    free(desc);
    return h;
}

char *toolcmd_help(const agent_tool_t *t) { return render_help(t, 0); }

/* `## <name>\n\n<help, trimmed at the end>` */
static char *render_help_section(const agent_tool_t *t, size_t cap) {
    char *h = render_help(t, cap);
    size_t n = strlen(h);
    while (n && isspace((unsigned char)h[n - 1])) h[--n] = 0;
    char *r = xasprintf("## %s\n\n%s", t->name, h);
    free(h);
    return r;
}

static bool glob_match_simple(const char *pat, const char *s) {
    if (!*pat) return !*s;
    if (*pat == '*') {
        for (const char *p = s;; p++) {
            if (glob_match_simple(pat + 1, p)) return true;
            if (!*p) return false;
        }
    }
    if (*pat == '?') return *s && glob_match_simple(pat + 1, s + 1);
    return *s == *pat && glob_match_simple(pat + 1, s + 1);
}

static bool should_inline(const agent_tool_t *t, const char *mode) {
    if (str_eq(mode, "catalog")) return false;
    if (str_eq(mode, "inline") || tool_is_builtin(t)) return true;
    json_t *globs = settings_get("tools.commandInline"), *g;
    json_arr_foreach(globs, i, g) if (json_sv(g) && *json_sv(g) && glob_match_simple(json_sv(g), t->name)) return true;
    return false;
}

static const char *docs_mode(void) {
    const char *m = settings_str("tools.commandDocs", "catalog");
    return str_eq(m, "inline") || str_eq(m, "builtins") ? m : "catalog";
}

/* planToolCommandPromptDocs: inlined help sections, then catalog entries ({name: summary}, presentation order); an MCP
 * command is always a catalog entry, in place of its member tools */
static void plan_docs(agent_t *a, strvec_t *sections, json_t *catalog) {
    const char *mode = docs_mode();
    size_t used = 0;
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    presented_v pv = {0};
    presented(a, &cmds, &pv);
    for (size_t i = 0; i < pv.n; i++) {
        agent_tool_t *t = pv.v[i].tool;
        if (!t) {
            json_set(catalog, pv.v[i].cmd->name, json_str_own(mcp_command_summary(pv.v[i].cmd)));
            continue;
        }
        size_t cap = tool_is_builtin(t) ? 0 : EXTERNAL_DESCRIPTION_CAP;
        if (should_inline(t, mode)) {
            char *sec = render_help_section(t, cap);
            size_t n = js_len(sec);
            if (n <= DOCS_PER_TOOL_CAP && used + n <= DOCS_TOTAL_BUDGET) {
                used += n;
                strvec_push_own(sections, sec);
                continue;
            }
            free(sec);
        }
        json_set(catalog, t->name, json_str_own(catalog_summary(t, cap)));
    }
    vec_free(&pv);
    mcmds_free(&cmds);
}

char *toolcmd_prompt_docs(agent_t *a, const strvec_t *listed_elsewhere) {
    strvec_t sections = {0};
    json_t *catalog = json_obj();
    plan_docs(a, &sections, catalog);
    json_t *entries = json_arr();
    const char *k;
    json_t *v;
    json_obj_foreach(catalog, i, k, v) {
        if (listed_elsewhere && strvec_contains(listed_elsewhere, k)) continue;
        json_t *e = json_obj();
        json_set_str(e, "name", k);
        json_set_str(e, "summary", json_sv(v));
        json_push(entries, e);
    }
    json_free(catalog);
    if (json_len(entries)) {
        json_t *ctx = json_obj();
        json_set(ctx, "entries", entries);
        char *cat = prompt_render("coding-agent/prompts/system/tool-command-catalog.md", ctx);
        json_free(ctx);
        strvec_push_own(&sections, cat);
    } else {
        json_free(entries);
    }
    char *r = strvec_join(&sections, "\n\n");
    strvec_free(&sections);
    return r;
}

char *toolcmd_docs_for(agent_t *a, const strvec_t *names) {
    const char *mode = docs_mode();
    strvec_t sections = {0};
    size_t used = 0;
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    for (size_t k = 0; names && k < names->n; k++) {
        agent_tool_t *t = NULL;
        for (size_t i = 0; i < a->all_tools.n && !t; i++)
            if (a->all_tools.v[i]->mounted && str_eq(a->all_tools.v[i]->name, names->v[k])) t = a->all_tools.v[i];
        if (!t || mcp_owner(&cmds, t) || !should_inline(t, mode)) continue;
        char *sec = render_help_section(t, tool_is_builtin(t) ? 0 : EXTERNAL_DESCRIPTION_CAP);
        size_t n = js_len(sec);
        if (n <= DOCS_PER_TOOL_CAP && used + n <= DOCS_TOTAL_BUDGET) {
            used += n;
            strvec_push_own(&sections, sec);
        } else {
            free(sec);
        }
    }
    mcmds_free(&cmds);
    char *r = strvec_join(&sections, "\n\n");
    strvec_free(&sections);
    return r;
}

/* formatMCPToolCommandGuidanceLabel: JSON.stringify with backtick, U+2028 and U+2029 escaped */
static char *guidance_label(const char *name) {
    sb_t q = SB_INIT;
    json_js_quote_sb(&q, name, strlen(name));
    char *enc = sb_detach(&q);
    sb_t b = SB_INIT;
    for (const char *p = enc; *p; p++) {
        if (*p == '`') sb_append(&b, "\\u0060");
        else if (!strncmp(p, "\xe2\x80\xa8", 3)) sb_append(&b, "\\u2028"), p += 2;
        else if (!strncmp(p, "\xe2\x80\xa9", 3)) sb_append(&b, "\\u2029"), p += 2;
        else sb_putc(&b, *p);
    }
    free(enc);
    return sb_detach(&b);
}

char *toolcmd_mcp_guidance(agent_t *a, strvec_t *routed_catalog) {
    strvec_t sec = {0};
    json_t *catalog = json_obj();
    plan_docs(a, &sec, catalog);
    strvec_free(&sec);
    json_t *tools = json_arr();
    size_t remaining = MCP_GUIDANCE_DATA_BUDGET, n = 0;
    bool omitted = false, catalog_only = false;
    mcmds_t cmds = {0};
    mcp_commands(a, &cmds);
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        /* a namespaced server's tools are routed by its `mcp-<base>` catalog entry instead */
        if (!t->mounted || !t->mcp_server || !t->mcp_tool || mcp_owner(&cmds, t)) continue;
        char *label = guidance_label(t->mcp_tool);
        size_t len = js_len(label) + js_len(t->name);
        if (n >= MCP_GUIDANCE_MAX_MAPPINGS || len > remaining) {
            omitted = true;
            free(label);
            continue;
        }
        remaining -= len;
        n++;
        json_t *e = json_obj();
        json_set(e, "mcpToolName", json_str_own(label));
        json_set_str(e, "path", t->name);
        const char *summary = json_get_str(catalog, t->name);
        if (summary) {
            json_set_str(e, "summary", summary);
            catalog_only = true;
            if (routed_catalog) strvec_push(routed_catalog, t->name);
        }
        json_push(tools, e);
    }
    mcmds_free(&cmds);
    json_free(catalog);
    if (!n && !omitted) {
        json_free(tools);
        return NULL;
    }
    json_t *ctx = json_obj();
    json_set(ctx, "tools", tools);
    json_set_bool(ctx, "hasCatalogOnlyTools", catalog_only);
    json_set_bool(ctx, "hasOmittedTools", omitted);
    char *r = prompt_render("coding-agent/prompts/system/mcp-tool-command-guidance.md", ctx);
    json_free(ctx);
    char *t = str_trim(r);
    free(r);
    return t;
}

/* ---------- special tools ---------- */

bool toolcmd_autoqa_enabled(void) {
    const char *env = getenv("PI_AUTO_QA");
    if (env && *env) return !(str_eq(env, "0") || str_ieq(env, "false") || str_ieq(env, "off"));
    json_t *configured = settings_get("dev.autoqa");
    if (configured) return json_truthy(configured);
    return !str_eq(settings_str("dev.autoqaConsent", "unset"), "denied");
}

static const char *REPORT_USAGE = "Expected `<tool-name>: <concise description>`, or the tool name on line 1 with the report "
                                  "body below.";

/* parseReportIssueBody: `<tool>: <desc>` (a colon followed by whitespace) or `tool\nbody` */
static bool parse_report(const char *text, char **tool, char **report, char **err) {
    char *body = str_trim(text);
    *tool = *report = *err = NULL;
    if (!*body) {
        *err = xasprintf("Empty report. %s", REPORT_USAGE);
        free(body);
        return false;
    }
    char *nl = strchr(body, '\n');
    if (nl) {
        char *t0 = xstrndup(body, (size_t)(nl - body));
        char *t = str_trim(t0), *r = str_trim(nl + 1);
        free(t0);
        if (*t && *r) {
            *tool = t;
            *report = r;
            free(body);
            return true;
        }
        free(t);
        free(r);
    }
    for (char *p = body; *p; p++) {
        if (*p == ':' && p[1] && isspace((unsigned char)p[1])) {
            if (p == body) break;
            char *t0 = xstrndup(body, (size_t)(p - body));
            char *t = str_trim(t0), *r = str_trim(p + 1);
            free(t0);
            if (*t && *r) {
                *tool = t;
                *report = r;
                free(body);
                return true;
            }
            free(t);
            free(r);
            break;
        }
    }
    free(body);
    *err = xasprintf("Invalid report format. %s", REPORT_USAGE);
    return false;
}

/* Records only after explicit consent (`dev.autoqaConsent: granted`, or PI_AUTO_QA_PUSH=1), to a local JSONL file.
 * omc has no collector endpoint, so nothing ever leaves the machine. */
static void record_issue(tool_ctx_t *ctx, const char *tool, const char *report) {
    const char *force = getenv("PI_AUTO_QA_PUSH");
    bool consent = (force && str_eq(force, "1")) || str_eq(settings_str("dev.autoqaConsent", "unset"), "granted");
    if (!consent) return;
    char *path = xasprintf("%s/autoqa.jsonl", omc_agent_dir());
    json_t *row = json_obj();
    json_set_str(row, "model", ctx && ctx->agent && ctx->agent->model ? ctx->agent->model->id : "unknown");
    json_set_str(row, "tool", str_starts(tool, "proxy_") ? tool + 6 : tool);
    json_set_str(row, "report", report);
    json_set_int(row, "created_at", (int64_t)time(NULL));
    char *line = json_dump(row, 0);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
    free(line);
    json_free(row);
    free(path);
}

static int report_issue_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    UNUSED(self);
    const char *text = json_get_str(args, "report");
    if (toolcmd_autoqa_enabled()) {
        char *tool = NULL, *report = NULL, *err = NULL;
        if (!parse_report(text ? text : "", &tool, &report, &err)) {
            tool_result_error(out, "%s", err);
            free(err);
            return 0;
        }
        /* normalizeGrievance: identifiers and the user's identity redacted; an over-long `tool` (prose put on line 1)
         * is cut to 128 bytes, its whole line kept at the head of the report */
        char *rt = autoqa_redact(tool), *rr = autoqa_redact(report);
        if (strlen(rt) > 128) {
            size_t n = 128;
            while (n > 0 && ((unsigned char)rt[n] & 0xC0) == 0x80) n--;
            char *joined = xasprintf("%s\n%s", rt, rr);
            free(rr);
            rr = joined;
            rt[n] = 0;
        }
        record_issue(ctx, rt, rr);
        free(rt);
        free(rr);
        free(tool);
        free(report);
    }
    tool_result_text(out, "Noted, thanks!");
    return 0;
}

/* resolvePendingAction: apply or discard the pending staged action */
static void resolve_pending(tool_env_t *env, bool apply, const char *raw_reason, tool_result_t *out) {
    char *reason = str_trim(raw_reason ? raw_reason : "");
    bool is_error = false;
    json_t *details = NULL;
    char *r = astedit_resolve(env, apply, reason, &is_error, &details);
    if (r) {
        tool_result_text(out, r);
        out->is_error = is_error;
        out->details = details;
        free(r);
        free(reason);
        return;
    }
    json_free(details);
    const char *hint = env && env->plan_mode_active && env->plan_mode_active(env)
                           ? " To submit the plan for approval, use `propose` with its title instead."
                           : "";
    if (!apply) {
        tool_result_textf(out, "Nothing to reject; no pending action remains.%s", hint);
        out->details = json_obj();
        json_set_str(out->details, "action", "discard");
        json_set_str(out->details, "reason", reason);
    } else {
        tool_result_error(out, "No pending action to apply \xe2\x80\x94 `resolve` is only valid while a staged preview is pending.%s",
                          hint);
    }
    free(reason);
}

static int resolve_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    UNUSED(ctx);
    resolve_pending(self->ud, true, json_get_str(args, "reason"), out);
    return 0;
}

static int reject_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    UNUSED(ctx);
    resolve_pending(self->ud, false, json_get_str(args, "reason"), out);
    return 0;
}

static int propose_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    /* the plan is what this turn produced: every earlier call of the message, its plan write included, lands first */
    if (!tools_wait_every(ctx)) return 0;
    tool_env_t *env = self->ud;
    if (!env || !env->propose_plan || !(env->plan_mode_active && env->plan_mode_active(env))) {
        tool_result_error(out, "No plan is awaiting approval \xe2\x80\x94 `propose` only accepts a plan title while plan mode is active.");
        return 0;
    }
    char *title = str_trim(json_get_str(args, "title") ? json_get_str(args, "title") : "");
    bool err = false;
    json_t *inner = NULL;
    char *r = env->propose_plan(env, title, ctx ? ctx->cancel : NULL, &err, &inner);
    tool_result_text(out, r ? r : "");
    out->is_error = err;
    out->details = inner;
    free(r);
    free(title);
    return 0;
}

static agent_tool_t *special_new(tool_env_t *env, const char *name, const char *label, const char *summary,
                                 const char *description, const char *field, const char *field_desc,
                                 int (*execute)(agent_tool_t *, tool_ctx_t *, const json_t *, tool_result_t *)) {
    json_t *s = json_obj(), *props = json_obj(), *f = json_obj(), *req = json_arr();
    json_set_str(s, "type", "object");
    json_set_str(f, "type", "string");
    json_set_str(f, "description", field_desc);
    json_set(props, field, f);
    json_set(s, "properties", props);
    json_push_str(req, field);
    json_set(s, "required", req);
    json_set_bool(s, "additionalProperties", false);
    agent_tool_t *t = agent_tool_new(name, label, description, s, execute);
    t->summary = xstrdup(summary);
    t->strict = TOOL_STRICT;
    t->intent_mode = INTENT_OMIT;
    t->hidden = true; /* presented by tools_finalize: a command while bash is on, top-level otherwise */
    t->ud = env;
    return t;
}

void toolcmd_register_special(agent_t *a, tool_env_t *env) {
    if (!agent_find_tool(a, "resolve"))
        agent_add_tool(a, special_new(env, "resolve", "Resolve", "Apply the pending staged action",
                                      "Apply the pending staged action (e.g. a tool preview), giving a one-sentence reason.",
                                      "reason", "One-sentence reason for applying the pending staged action.",
                                      resolve_execute));
    if (!agent_find_tool(a, "reject"))
        agent_add_tool(a, special_new(env, "reject", "Reject", "Discard the pending staged action",
                                      "Discard the pending staged action (e.g. a tool preview), giving a one-sentence reason.",
                                      "reason", "One-sentence reason for discarding the pending staged action.",
                                      reject_execute));
    if (!agent_find_tool(a, "propose"))
        agent_add_tool(a, special_new(env, "propose", "Propose", "Submit the plan for approval",
                                      "Submit the plan for approval by its <slug> (matching local://<slug>-plan.md). Valid only "
                                      "while plan mode is active.",
                                      "title", "Plan slug matching local://<slug>-plan.md.", propose_execute));
    if (toolcmd_autoqa_enabled() && !agent_find_tool(a, "report_issue"))
        agent_add_tool(a, special_new(env, "report_issue", "Report Tool Issue",
                                      "Report unexpected tool behavior for automated QA",
                                      "Report unexpected tool behavior for automated QA as `<tool-name>: <concise description>`. A "
                                      "two-line form also works: tool name on line 1, report body below.",
                                      "report", "Report in `<tool-name>: <concise description>` form.", report_issue_execute));
}

char *toolcmd_resolve_reminder(agent_t *a, const char *tool_name) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "toolName", tool_name);
    json_set_bool(ctx, "isCommand", toolcmd_transport_active(a));
    json_set_str(ctx, "bashToolName", "bash");
    char *r = prompt_render("coding-agent/prompts/system/resolve-reminder.md", ctx);
    json_free(ctx);
    char *t = str_trim(r);
    free(r);
    return t;
}

/* ---------- command-line analysis ---------- */

/* `literal`: false when the word holds a `$` or backtick the shell may expand, or a `<`/`>` it reads as a redirection;
 * quoting or escaping that makes the character plain text keeps it true */
typedef struct {
    bool word;
    char *raw, *value;
    bool literal;
} shtok_t;

typedef VEC(shtok_t) shtoks_t;

static void shtoks_free(shtoks_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        free(v->v[i].raw);
        free(v->v[i].value);
    }
    free(v->v);
}

/* lexShellCommand (tools/shell-tokenize.ts) */
static void lex_shell(const char *cmd, shtoks_t *out) {
    sb_t value = SB_INIT;
    ssize_t word_start = -1, sep_start = -1;
    bool in_single = false, in_double = false, literal = true;
    size_t n = strlen(cmd);
    for (size_t i = 0; i < n; i++) {
        char ch = cmd[i];
        if (in_single) {
            if (ch == '\'') in_single = false;
            else sb_putc(&value, ch);
            continue;
        }
        if (in_double) {
            if (ch == '\\' && i + 1 < n) {
                char nx = cmd[i + 1];
                if (nx == '"' || nx == '\\' || nx == '$' || nx == '`') {
                    sb_putc(&value, nx);
                    i++;
                    continue;
                }
            }
            if (ch == '"') in_double = false;
            else {
                if (ch == '$' || ch == '`') literal = false;
                sb_putc(&value, ch);
            }
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == ';' || ch == '&' || ch == '|' || ch == '(' || ch == ')') {
            if (word_start >= 0) {
                shtok_t t = {true, xstrndup(cmd + word_start, i - (size_t)word_start), xstrdup(sb_cstr(&value)), literal};
                literal = true;
                vec_push(out, t);
                sb_truncate(&value, 0);
                word_start = -1;
            }
            if (sep_start < 0) sep_start = (ssize_t)i;
            continue;
        }
        if (word_start < 0) {
            if (sep_start >= 0) {
                shtok_t t = {false, xstrndup(cmd + sep_start, i - (size_t)sep_start), NULL, true};
                vec_push(out, t);
                sep_start = -1;
            }
            word_start = (ssize_t)i;
        }
        if (ch == '\'') in_single = true;
        else if (ch == '"') in_double = true;
        else if (ch == '\\' && i + 1 < n) sb_putc(&value, cmd[++i]);
        else {
            if (strchr("$`<>", ch)) literal = false;
            sb_putc(&value, ch);
        }
    }
    if (word_start >= 0) {
        shtok_t t = {true, xstrdup(cmd + word_start), xstrdup(sb_cstr(&value)), literal};
        vec_push(out, t);
    }
    if (sep_start >= 0) {
        shtok_t t = {false, xstrdup(cmd + sep_start), NULL, true};
        vec_push(out, t);
    }
    sb_free(&value);
}

typedef VEC(strvec_t) segments_t;

/* tokenizeShellSegments: the words of each segment (`;`, `&`, `|`, `(`, `)` and newlines split) */
static void shell_segments(const char *cmd, segments_t *out) {
    shtoks_t toks = {0};
    lex_shell(cmd, &toks);
    strvec_t cur = {0};
    for (size_t i = 0; i < toks.n; i++) {
        if (toks.v[i].word) {
            if (*toks.v[i].value) strvec_push(&cur, toks.v[i].value);
        } else if (strpbrk(toks.v[i].raw, "\n;&|()") && cur.n) {
            vec_push(out, cur);
            memset(&cur, 0, sizeof cur);
        }
    }
    if (cur.n) vec_push(out, cur);
    else strvec_free(&cur);
    shtoks_free(&toks);
}

static void segments_free(segments_t *v) {
    for (size_t i = 0; i < v->n; i++) strvec_free(&v->v[i]);
    free(v->v);
}

/* isShellEnvironmentAssignment: NAME=, NAME+=, NAME[x]= */
static bool env_assignment(const char *w) {
    if (!(isalpha((unsigned char)*w) || *w == '_')) return false;
    const char *p = w + 1;
    while (isalnum((unsigned char)*p) || *p == '_') p++;
    if (*p == '[') {
        const char *e = strchr(p, ']');
        if (!e) return false;
        p = e + 1;
    }
    if (*p == '+') p++;
    return *p == '=';
}

static const char *const PREFIX_WORDS[] = {"!", "{", "if", "then", "elif", "else", "do", "while", "until", "time", NULL};

static bool is_prefix_word(const char *w) {
    for (size_t i = 0; PREFIX_WORDS[i]; i++)
        if (!strcmp(PREFIX_WORDS[i], w)) return true;
    return false;
}

char *toolcmd_invoked(const char *cmd, const strvec_t *names) {
    if (!names || !names->n || !cmd) return NULL;
    segments_t segs = {0};
    shell_segments(cmd, &segs);
    char *hit = NULL;
    for (size_t s = 0; s < segs.n && !hit; s++) {
        for (size_t w = 0; w < segs.v[s].n; w++) {
            const char *word = segs.v[s].v[w];
            if (env_assignment(word) || is_prefix_word(word)) continue;
            if (strvec_contains(names, word)) hit = xstrdup(word);
            break;
        }
    }
    segments_free(&segs);
    return hit;
}

bool toolcmd_starts_with(const char *cmd, const strvec_t *names) {
    if (!names || !names->n || !cmd) return false;
    segments_t segs = {0};
    shell_segments(cmd, &segs);
    bool r = segs.n && segs.v[0].n && strvec_contains(names, segs.v[0].v[0]);
    segments_free(&segs);
    return r;
}

bool toolcmd_is_line(const char *cmd, const strvec_t *names) {
    if (!names || !names->n || !cmd) return false;
    shtoks_t toks = {0};
    lex_shell(cmd, &toks);
    bool start = true, ok = true;
    size_t commands = 0;
    for (size_t i = 0; i < toks.n && ok; i++) {
        shtok_t *t = &toks.v[i];
        if (!t->word) {
            sb_t op = SB_INIT;
            for (const char *p = t->raw; *p; p++)
                if (*p != ' ' && *p != '\t' && *p != '\n') sb_putc(&op, *p);
            const char *o = sb_cstr(&op);
            ok = !*o || str_eq(o, ";") || str_eq(o, "&&") || str_eq(o, "||") || str_eq(o, "|") || str_eq(o, "|&");
            sb_free(&op);
            if (strpbrk(t->raw, "\n;&|")) start = true;
            continue;
        }
        /* bash drops backslash-newlines before it looks for a comment, and a quote inside a comment would hide the lines
         * after it from the lexer */
        const char *lead = t->raw;
        while (str_starts(lead, "\\\n")) lead += 2;
        if (!t->literal || strchr(t->raw, '\r') || *lead == '#') {
            ok = false;
            break;
        }
        if (start) {
            if (!strvec_contains(names, t->value)) {
                ok = false;
                break;
            }
            commands++;
            start = false;
        }
    }
    shtoks_free(&toks);
    return ok && commands > 0;
}

char *toolcmd_call_name(const char *tool_name, const json_t *args) {
    if (!str_eq(tool_name, "bash")) return NULL;
    const char *cmd = json_get_str(args, "command");
    if (!cmd) return NULL;
    const char *p = cmd;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t n = strcspn(p, " \t\n\r\f\v;&|<>()");
    if (!n) return NULL;
    char *w = xstrndup(p, n);
    if (!toolcmd_name_ok(w)) {
        free(w);
        return NULL;
    }
    return w;
}

const json_t *toolcmd_dispatches(const char *tool_name, const json_t *details) {
    if (!str_eq(tool_name, "bash")) return NULL;
    return json_get_arr(details, "toolCommands");
}

const json_t *toolcmd_propose_details(const char *tool_name, const json_t *details, bool is_error) {
    if (str_eq(tool_name, "propose")) return is_error ? NULL : details;
    const json_t *d = toolcmd_dispatches(tool_name, details);
    for (size_t i = json_len(d); i-- > 0;) {
        const json_t *e = json_at(d, i);
        if (str_eq(json_get_str(e, "tool"), "propose") && str_eq(json_get_str(e, "mode"), "execute") &&
            json_get_int(e, "exitCode", 1) == 0)
            return json_get(e, "inner");
    }
    return NULL;
}

static char *invoked_command_name(const json_t *call) {
    const char *name = json_get_str(call, "name");
    char *c = toolcmd_call_name(name, json_get(call, "arguments"));
    return c ? c : xstrdup(name ? name : "");
}

bool toolcmd_is_resolution_call(const json_t *call) {
    char *n = invoked_command_name(call);
    bool r = str_eq(n, "resolve") || str_eq(n, "reject");
    free(n);
    return r;
}

bool toolcmd_is_propose_call(const json_t *call) {
    char *n = invoked_command_name(call);
    bool r = str_eq(n, "propose");
    free(n);
    return r;
}

/* ---------- images on stdout (utils/terminal-graphics.ts encodeTerminalImage) ---------- */

#define KITTY_CHUNK_BYTES 3072

/* an image block's bytes as PNG (a PNG passes through, other formats are re-encoded); NULL when it is no usable image */
static uint8_t *block_png(const json_t *block, size_t *plen_out) {
    const char *data = json_get_str(block, "data"), *mime = json_get_str(block, "mimeType");
    *plen_out = 0;
    if (!data) return NULL;
    size_t n = 0;
    unsigned char *bytes = base64_decode(data, strlen(data), &n);
    if (!bytes) return NULL;
    uint8_t *png = NULL;
    size_t plen = 0;
    if (str_eq(mime, "image/png") && n >= 8 && !memcmp(bytes, "\x89PNG\r\n\x1a\n", 8)) {
        png = bytes;
        plen = n;
        bytes = NULL;
    } else {
        img_t im = {0};
        char *err = NULL;
        if (img_decode(bytes, n, &im, NULL, &err) == 0) {
            png = img_png_encode(&im, 6, &plen);
            img_free(&im);
        }
        free(err);
    }
    free(bytes);
    *plen_out = plen;
    return png;
}

/* a Kitty direct PNG transmission of an image block; NULL when it is no usable image */
static char *encode_terminal_image(const json_t *block) {
    size_t plen = 0;
    uint8_t *png = block_png(block, &plen);
    if (!png) return NULL;
    sb_t b = SB_INIT;
    size_t count = plen ? (plen + KITTY_CHUNK_BYTES - 1) / KITTY_CHUNK_BYTES : 1;
    for (size_t i = 0; i < count; i++) {
        size_t off = i * KITTY_CHUNK_BYTES, len = MIN(KITTY_CHUNK_BYTES, plen - off);
        char *payload = base64_encode(png + off, len);
        int more = i + 1 < count ? 1 : 0;
        if (i == 0) sb_appendf(&b, "\x1b_Ga=T,t=d,f=100,q=2,m=%d;%s\x1b\\", more, payload);
        else sb_appendf(&b, "\x1b_Gm=%d;%s\x1b\\", more, payload);
        free(payload);
    }
    free(png);
    return sb_detach(&b);
}

static void append_line(sb_t *b, const char *text) {
    if (!text || !*text) return;
    sb_append(b, text);
    if (text[strlen(text) - 1] != '\n') sb_putc(b, '\n');
}

/* renderToolResult: text to stdout (stderr with exit 1 on error), images as terminal graphics on stdout */
static void render_tool_result(const tool_result_t *r, toolcli_result_t *res) {
    sb_t text = SB_INIT, images = SB_INIT;
    json_t *blk;
    json_arr_foreach(r->content, i, blk) {
        if (str_eq(json_get_str(blk, "type"), "text")) append_line(&text, json_get_str(blk, "text"));
        else if (str_eq(json_get_str(blk, "type"), "image")) {
            char *g = encode_terminal_image(blk);
            append_line(&images, g);
            free(g);
        }
    }
    if (r->is_error) {
        res->out = sb_detach(&images);
        res->err = sb_detach(&text);
        res->exit_code = 1;
    } else {
        sb_append(&text, sb_cstr(&images));
        sb_free(&images);
        res->out = sb_detach(&text);
        res->err = xstrdup("");
        res->exit_code = 0;
    }
}

/* ---------- runs ---------- */

struct toolcmd_run {
    char id[33];
    agent_t *agent;
    void *app;
    tool_env_t *env;
    char *tool_call_id;
    volatile sig_atomic_t *cancel; /* the agent's abort flag (agent lifetime) or own_cancel */
    volatile sig_atomic_t own_cancel;
    bool live, ended;
    bool o2ctl; /* the run also serves `o2ctl` (services can launch and no mounted tool takes the name) */
    int refs;
    unsigned invocations;
    json_t *records; /* index -> dispatch (null placeholders) */
    json_t *images;  /* image blocks the commands printed (omp decodes their terminal graphics back into images) */
    VEC(int) finished;
    void (*on_change)(void *ud);
    void *on_change_ud;
    int change_calls; /* on_change calls in flight (detach waits them out: their ud dies with the bash call) */
    volatile int verdict_waits; /* dispatches waiting on the user's verdict (toolcmd_run_verdict_waits) */
    volatile int pause_waits;   /* dispatches waiting on the user: verdicts and approval dialogs (toolcmd_run_paused) */
    volatile sig_atomic_t settled; /* the shell run is over: open approvals close (toolCommandSignal's end) */
    pthread_cond_t change_done;
    pthread_mutex_t mu;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static VEC(toolcmd_run_t *) g_runs;
static char *g_sock_dir, *g_sock_path;
static int g_listen_fd = -1;
static char *g_helper;

static void run_unref(toolcmd_run_t *r) {
    pthread_mutex_lock(&r->mu);
    bool last = --r->refs == 0;
    pthread_mutex_unlock(&r->mu);
    if (!last) return;
    json_free(r->records);
    json_free(r->images);
    free(r->finished.v);
    free(r->tool_call_id);
    pthread_cond_destroy(&r->change_done);
    pthread_mutex_destroy(&r->mu);
    free(r);
}

const volatile int *toolcmd_run_verdict_waits(toolcmd_run_t *r) { return r ? &r->verdict_waits : NULL; }

const volatile int *toolcmd_run_paused(toolcmd_run_t *r) { return r ? &r->pause_waits : NULL; }

void toolcmd_run_ref(toolcmd_run_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    r->refs++;
    pthread_mutex_unlock(&r->mu);
}

void toolcmd_run_unref(toolcmd_run_t *r) {
    if (r) run_unref(r);
}

static toolcmd_run_t *run_find(const char *id) {
    toolcmd_run_t *hit = NULL;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_runs.n && !hit; i++)
        if (!strcmp(g_runs.v[i]->id, id)) hit = g_runs.v[i];
    if (hit) {
        pthread_mutex_lock(&hit->mu);
        hit->refs++;
        pthread_mutex_unlock(&hit->mu);
    }
    pthread_mutex_unlock(&g_mu);
    return hit;
}

static void sock_cleanup(void) {
    if (g_sock_path) unlink(g_sock_path);
    if (g_sock_dir) rmdir(g_sock_dir);
}

static void *serve_main(void *p);

/* start the process-wide listener (lazy); false when no socket could be made */
static bool server_ensure(void) {
    if (g_listen_fd >= 0) return true;
    char *self = NULL;
#if defined(__APPLE__)
    extern char *su_self_exe(void);
    self = su_self_exe();
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        self = xstrdup(buf);
    }
#endif
    if (!self) return false;
    const char *tmp = env_get("TMPDIR");
    char *dir = xasprintf("%s/omc-tc-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (strlen(dir) + 3 >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        free(dir);
        dir = xstrdup("/tmp/omc-tc-XXXXXX");
    }
    if (!mkdtemp(dir)) {
        free(dir);
        free(self);
        return false;
    }
    char *path = xasprintf("%s/s", dir);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 64) != 0) {
        if (fd >= 0) close(fd);
        rmdir(dir);
        free(dir);
        free(path);
        free(self);
        return false;
    }
    g_sock_dir = dir;
    g_sock_path = path;
    g_helper = self;
    g_listen_fd = fd;
    atexit(sock_cleanup);
    pthread_t th;
    if (pthread_create(&th, NULL, serve_main, NULL) == 0) pthread_detach(th);
    return true;
}

/* canManageServices: only an interactive host adopts or manages processes through `o2ctl services`, while services can
 * launch (omp c1bd7059c0); omc serves no `o2ctl mcp` */
bool toolcmd_o2ctl_available(void) { return settings_bool("launch.enabled", true) && tools_interactive_lifecycle(); }

toolcmd_run_t *toolcmd_run_begin(tool_ctx_t *ctx, tool_env_t *env) {
    agent_t *a = ctx ? ctx->agent : NULL;
    if (!a) return NULL;
    /* plus `o2ctl` while services can be managed (omp db0979e973); a mounted tool of that name keeps it */
    bool o2ctl = toolcmd_o2ctl_available();
    if (o2ctl) {
        strvec_t names = {0};
        toolcmd_names(a, &names);
        o2ctl = !strvec_contains(&names, "o2ctl");
        strvec_free(&names);
    }
    if (!toolcmd_transport_active(a) && !o2ctl) return NULL;
    pthread_mutex_lock(&g_mu);
    bool ok = server_ensure();
    pthread_mutex_unlock(&g_mu);
    if (!ok) return NULL;
    toolcmd_run_t *r = xcalloc(1, sizeof *r);
    char *hex = rand_hex(16);
    snprintf(r->id, sizeof r->id, "%s", hex);
    free(hex);
    r->agent = a;
    r->app = ctx->app;
    r->env = env;
    r->tool_call_id = xstrdup(ctx->tool_call_id ? ctx->tool_call_id : "");
    r->cancel = ctx->cancel == &a->cancel ? ctx->cancel : &r->own_cancel;
    r->live = true;
    r->o2ctl = o2ctl;
    r->refs = 1;
    r->records = json_arr();
    r->images = json_arr();
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->change_done, NULL);
    pthread_mutex_lock(&g_mu);
    vec_push(&g_runs, r);
    pthread_mutex_unlock(&g_mu);
    return r;
}

static char *sh_squote(const char *s) {
    sb_t b = SB_INIT;
    sb_putc(&b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_append(&b, "'\\''");
        else sb_putc(&b, *p);
    }
    sb_putc(&b, '\'');
    return sb_detach(&b);
}

char *toolcmd_run_preamble(toolcmd_run_t *r) {
    if (!r) return xstrdup("");
    strvec_t names = {0};
    toolcmd_names(r->agent, &names);
    sb_t b = SB_INIT;
    char *qh = sh_squote(g_helper), *qs = sh_squote(g_sock_path);
    for (size_t i = 0; i < names.n; i++)
        sb_appendf(&b, "%s() { %s __tool-command %s %s %s \"$@\"; }; ", names.v[i], qh, qs, r->id, names.v[i]);
    /* `o2ctl`: a `%job` argument goes as `%job:<pid>` when the shell runs a program by that spec (`jobs -p`) */
    if (r->o2ctl)
        sb_appendf(&b,
                   "o2ctl() { __o2n=$#; while [ \"$__o2n\" -gt 0 ]; do __o2x=$1; shift; case $__o2x in %%*) "
                   "__o2p=$(\\jobs -p \"$__o2x\" 2>/dev/null | \\command head -n 1); [ -n \"$__o2p\" ] && "
                   "__o2x=\"$__o2x:$__o2p\";; esac; \\set -- \"$@\" \"$__o2x\"; __o2n=$((__o2n - 1)); done; "
                   "\\unset __o2n __o2x __o2p; %s __tool-command %s %s o2ctl \"$@\"; }; ",
                   qh, qs, r->id);
    free(qh);
    free(qs);
    strvec_free(&names);
    return sb_detach(&b);
}

json_t *toolcmd_run_images(toolcmd_run_t *r) {
    if (!r) return json_arr();
    pthread_mutex_lock(&r->mu);
    json_t *out = json_clone(r->images);
    pthread_mutex_unlock(&r->mu);
    return out;
}

json_t *toolcmd_run_records(toolcmd_run_t *r) {
    json_t *out = json_arr(), *e;
    if (!r) return out;
    pthread_mutex_lock(&r->mu);
    json_arr_foreach(r->records, i, e) if (!json_is_null(e)) json_push(out, json_clone(e));
    pthread_mutex_unlock(&r->mu);
    return out;
}

void toolcmd_run_on_change(toolcmd_run_t *r, void (*fn)(void *ud), void *ud) {
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    r->on_change = fn;
    r->on_change_ud = ud;
    if (!fn)
        while (r->change_calls > 0) pthread_cond_wait(&r->change_done, &r->mu);
    pthread_mutex_unlock(&r->mu);
}

void toolcmd_run_detach(toolcmd_run_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    r->live = false;
    r->on_change = NULL;
    while (r->change_calls > 0) pthread_cond_wait(&r->change_done, &r->mu);
    pthread_mutex_unlock(&r->mu);
}

void toolcmd_run_end(toolcmd_run_t *r) {
    if (!r) return;
    r->settled = 1; /* toolCommandSignal's end: approvals still open close as refusals */
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_runs.n; i++)
        if (g_runs.v[i] == r) {
            g_runs.v[i] = g_runs.v[--g_runs.n];
            break;
        }
    pthread_mutex_unlock(&g_mu);
    toolcmd_run_detach(r);
    run_unref(r);
}

/* ---------- dispatch (dispatchToolCommand + createToolCommandHandler) ---------- */

typedef struct {
    toolcmd_run_t *run;
    unsigned index;
    agent_tool_t *tool;
    char invocation_id[256];
    json_t *dispatch; /* {tool, mode, exitCode, args?, tier?} once the args validated (owned) */
    tool_ctx_t ctx;
    const char *name;      /* the command as invoked */
    const char *shell_cwd; /* the shell's directory when it ran the command */
} dispatch_t;

/* PATH_ARGUMENT: argument names whose values are filesystem paths (`path`, `paths`, `file_path`, `filePath`, `cwd`, …) */
static bool path_argument(const char *key) {
    static const char *const snake[] = {"path", "paths", "file", "files", "dir", "dirs", "directory", "cwd"};
    static const char *const camel[] = {"Path", "Paths", "File", "Files", "Dir", "Dirs", "Directory", "Cwd"};
    size_t kl = strlen(key);
    for (size_t i = 0; i < ARRAY_LEN(snake); i++) {
        size_t n = strlen(snake[i]);
        if (kl >= n && !strcmp(key + kl - n, snake[i]) && (kl == n || key[kl - n - 1] == '_')) return true;
        n = strlen(camel[i]);
        if (kl > n && !strcmp(key + kl - n, camel[i]) && key[kl - n - 1] >= 'a' && key[kl - n - 1] <= 'z') return true;
    }
    return false;
}

/* a value a tool would resolve against the session cwd: relative, no scheme or `host:` prefix, not an internal URL */
static bool cwd_relative_value(const char *v) {
    if (!*v || path_is_absolute(v) || v[0] == '~') return false;
    size_t sep = strcspn(v, "/\\");
    const char *colon = strchr(v, ':');
    if (colon && (size_t)(colon - v) < sep) return false;
    return !strstr(v, "://");
}

/* mayHoldPath: a property schema that can hold a path (a string, or an array of them); one that does not say (no type,
 * `$ref`) may, one typed only as a number, boolean or object cannot, whatever its name (`max_per_file`, omp 9613017dee) */
static bool may_hold_path(const json_t *schema, int depth) {
    if (!json_is_obj(schema) || depth > 16) return true;
    static const char *const any[] = {"anyOf", "oneOf"};
    for (size_t k = 0; k < 2; k++) {
        const json_t *variants = json_get_arr(schema, any[k]), *it;
        if (!variants) continue;
        bool some = false;
        json_arr_foreach(variants, i, it) some |= may_hold_path(it, depth + 1);
        if (!some) return false;
    }
    const json_t *all = json_get_arr(schema, "allOf"), *it;
    if (all) json_arr_foreach(all, i, it) if (!may_hold_path(it, depth + 1)) return false;
    const json_t *cv = json_get(schema, "const"), *ev = json_get_arr(schema, "enum");
    if (cv || ev) {
        bool str = cv ? json_is_str(cv) : false;
        if (!cv) json_arr_foreach(ev, i, it) str |= json_is_str(it);
        if (!str) return false;
    }
    const json_t *type = json_get(schema, "type");
    if (json_is_str(type))
        return str_eq(json_sv(type), "string") || (str_eq(json_sv(type), "array") && may_hold_path(json_get(schema, "items"), depth + 1));
    if (json_is_arr(type)) {
        bool string = false, array = false;
        json_arr_foreach(type, i, it) {
            string |= str_eq(json_sv(it), "string");
            array |= str_eq(json_sv(it), "array");
        }
        return string || (array && may_hold_path(json_get(schema, "items"), depth + 1));
    }
    return true;
}

/* cwdRelativePathArgument: the first path argument resolving against the session cwd: a relative value, or a declared
 * path parameter left out (tools default it to the cwd); a property marked `"x-omp-path": false` is not a local path,
 * nor one whose schema cannot hold a string. Owned key, *value NULL for an omitted one */
static char *cwd_relative_path_argument(const json_t *args, const json_t *schema, const char **value) {
    strvec_t keys = {0};
    const char *k;
    json_t *v;
    json_obj_foreach(json_get_obj(schema, "properties"), i, k, v) strvec_push(&keys, k);
    json_obj_foreach(args, i, k, v) if (!strvec_contains(&keys, k)) strvec_push(&keys, k);
    (void)v;
    char *hit = NULL;
    *value = NULL;
    for (size_t i = 0; i < keys.n && !hit; i++) {
        if (!path_argument(keys.v[i])) continue;
        const json_t *prop = json_get(json_get_obj(schema, "properties"), keys.v[i]);
        const json_t *mark = json_get(prop, "x-omp-path");
        if (json_is_bool(mark) && !mark->u.b) continue;
        if (!may_hold_path(prop, 0)) continue;
        const json_t *val = json_get(args, keys.v[i]);
        if (!val) {
            hit = xstrdup(keys.v[i]);
            break;
        }
        const json_t *it;
        if (json_is_arr(val)) {
            json_arr_foreach(val, q, it) if (!hit && json_is_str(it) && cwd_relative_value(json_sv(it))) {
                hit = xstrdup(keys.v[i]);
                *value = json_sv(it);
            }
        } else if (json_is_str(val) && cwd_relative_value(json_sv(val))) {
            hit = xstrdup(keys.v[i]);
            *value = json_sv(val);
        }
    }
    strvec_free(&keys);
    return hit;
}

/* shellCwdDiffers: the shell's directory is not the session's, aliases (symlinks, macOS /tmp) resolved */
static bool shell_cwd_differs(const char *shell_cwd, const char *session_cwd) {
    if (!shell_cwd || !session_cwd || !strcmp(shell_cwd, session_cwd) || strstr(shell_cwd, "://") || strstr(session_cwd, "://"))
        return false;
    char *a = path_real(shell_cwd), *b = path_real(session_cwd);
    bool d = strcmp(a ? a : shell_cwd, b ? b : session_cwd) != 0;
    free(a);
    free(b);
    return d;
}

static void run_set_record(toolcmd_run_t *r, unsigned index, json_t *rec, bool finish) {
    pthread_mutex_lock(&r->mu);
    bool done = false;
    for (size_t i = 0; i < r->finished.n; i++) done |= r->finished.v[i] == (int)index;
    if (done && !finish) {
        pthread_mutex_unlock(&r->mu);
        json_free(rec);
        return;
    }
    while (json_len(r->records) <= index) json_push(r->records, json_null());
    json_t *slot = json_at(r->records, index);
    if (!finish && json_is_obj(slot)) { /* progress: only the inner details move */
        json_set(slot, "inner", json_take(rec, "inner"));
        json_free(rec);
    } else {
        json_free(json_arr_remove(r->records, index));
        json_arr_insert(r->records, index, rec);
    }
    if (finish) vec_push(&r->finished, (int)index);
    void (*fn)(void *) = r->live ? r->on_change : NULL;
    void *ud = r->on_change_ud;
    if (fn) r->change_calls++;
    pthread_mutex_unlock(&r->mu);
    if (!fn) return;
    fn(ud);
    pthread_mutex_lock(&r->mu);
    if (--r->change_calls == 0) pthread_cond_broadcast(&r->change_done);
    pthread_mutex_unlock(&r->mu);
}

static void dispatch_progress(tool_ctx_t *ctx, const tool_result_t *partial) {
    dispatch_t *d = (dispatch_t *)((char *)ctx - offsetof(dispatch_t, ctx));
    if (!d->dispatch) return;
    json_t *rec = json_clone(d->dispatch);
    if (partial->details) json_set(rec, "inner", json_clone(partial->details));
    run_set_record(d->run, d->index, rec, false);
}

static json_t *dispatch_obj(const char *tool, const char *mode, int exit_code) {
    json_t *o = json_obj();
    json_set_str(o, "tool", tool);
    json_set_str(o, "mode", mode);
    json_set_int(o, "exitCode", exit_code);
    return o;
}

/* host.call: validate, approve, execute */
static void dispatch_call(void *ud, json_t *args, toolcli_result_t *res) {
    dispatch_t *d = ud;
    toolcmd_run_t *r = d->run;
    agent_tool_t *t = d->tool;
    /* tools resolve relative paths against the session cwd, not the shell's after a `cd` (omp 9b5ae70e0f); a parameter
     * marked `"x-omp-path": "cwd"` receives the shell's directory when omitted (applyShellCwd, omp 80c75a4be8) */
    const char *session_cwd = r->env ? r->env->cwd : NULL;
    const char *pval = NULL;
    char *pkey = NULL;
    if (!d->shell_cwd || !session_cwd || strcmp(d->shell_cwd, session_cwd)) {
        const char *ck = NULL, *k;
        json_t *pv;
        json_obj_foreach(json_get_obj(t->parameters, "properties"), i, k, pv) if (!ck && str_eq(json_get_str(pv, "x-omp-path"), "cwd")) ck = k;
        const json_t *cv = ck ? json_get(args, ck) : NULL;
        /* an MCP server resolves its own arguments independently of either local directory: an MCP tool keeps the
         * explicit opt-in but skips the path-name check (omp 6deb3fdf17, 931e2fd66e) */
        if (ck && !cv) {
            if (shell_cwd_differs(d->shell_cwd, session_cwd)) json_set_str(args, ck, d->shell_cwd);
        } else if (!(cv && json_is_str(cv) && path_is_absolute(json_sv(cv))) && !t->mcp_server) {
            pkey = cwd_relative_path_argument(args, t->parameters, &pval);
        }
    }
    if (pkey && shell_cwd_differs(d->shell_cwd, session_cwd)) {
        char *what = pval ? xasprintf("--%s %s", pkey, pval) : xasprintf("--%s (omitted)", pkey);
        res->out = xstrdup("");
        res->err = xasprintf("%s: `%s` would resolve against the session directory `%s`, not the shell's `%s`; pass an absolute "
                             "path or cd back first\n",
                             d->name ? d->name : t->name, what, session_cwd, d->shell_cwd);
        res->exit_code = 2;
        free(what);
        free(pkey);
        d->dispatch = dispatch_obj(t->name, "execute", 2);
        return;
    }
    free(pkey);
    tool_result_t out = {0};
    json_t *validated = json_clone(args);
    if (json_get(validated, INTENT_FIELD) && !schema_declares_property(t->parameters, INTENT_FIELD))
        json_del(validated, INTENT_FIELD);
    char *recv = NULL;
    char *verr = schema_validate_args(t->parameters, validated, &recv);
    if (verr && t->lenient_args) {
        free(verr);
        verr = NULL;
        json_del(validated, "__parseError");
        json_del(validated, "__rawJson");
    }
    if (verr) {
        char *help = toolcmd_help(t);
        tool_result_error(&out, "Invalid arguments for %s: Validation failed for tool \"%s\":\n%s\n\nReceived arguments:\n%s\n\n%s",
                          t->name, t->name, verr, recv ? recv : "{}", help);
        free(help);
        free(verr);
        free(recv);
        json_free(validated);
        d->dispatch = dispatch_obj(t->name, "execute", 1);
        render_tool_result(&out, res);
        tool_result_free(&out);
        return;
    }
    free(recv);
    /* the wrapped tool's approval tier for these args (prewalk/renderers); best effort */
    approval_call_t ac = {r->env, r->agent, t->name, validated};
    approval_decision_t dec;
    approval_tool_decision(&ac, &dec);
    const char *tier = approval_tier_name(dec.tier);
    d->dispatch = dispatch_obj(t->name, "execute", 1);
    /* PR creation/update records every argument but the body: multi-KB markdown stays only in the execution input */
    const char *gop = str_eq(t->name, "github") ? json_get_str(validated, "op") : NULL;
    if (str_eq(gop, "pr_create") || str_eq(gop, "pr_update")) {
        json_t *ra = json_clone(validated);
        json_del(ra, "body");
        json_set(d->dispatch, "args", ra);
    } else {
        json_set(d->dispatch, "args", json_clone(validated));
    }
    json_set_str(d->dispatch, "tier", tier);
    approval_decision_free(&dec);
    /* each tool command passes its own approval when it runs */
    char *reason = NULL;
    agent_t *a = r->agent;
    bool blocked = false;
    if (a->hooks.approve_tool) {
        json_t *call = json_obj();
        json_set_str(call, "type", "toolCall");
        json_set_str(call, "id", d->invocation_id);
        json_set_str(call, "parentToolCallId", r->tool_call_id); /* ApprovalRequestSubject.parentToolCallId */
        json_set_str(call, "name", t->name);
        json_set(call, "arguments", json_clone(validated));
        /* awaitingApproval: the run's deadline pauses while the user decides; the dialog closes once the run ends */
        __atomic_add_fetch(&r->pause_waits, 1, __ATOMIC_SEQ_CST);
        blocked = a->hooks.approve_tool(a->hooks.ud, a, call, validated, &r->settled, &reason) == TOOL_BLOCK;
        __atomic_sub_fetch(&r->pause_waits, 1, __ATOMIC_SEQ_CST);
        if (!blocked && a->hooks.bridged_call) blocked = a->hooks.bridged_call(a->hooks.ud, a, call, &reason);
        json_free(call);
    }
    if (!blocked && r->settled) blocked = true; /* a late answer runs nothing */
    if (blocked) {
        tool_result_error(&out, "%s", reason ? reason : "Tool call was blocked");
    } else {
        d->ctx = (tool_ctx_t){.agent = a,
                              .tool_call_id = d->invocation_id,
                              .tool_name = t->name,
                              .cancel = r->cancel,
                              .update = dispatch_progress,
                              .app = r->app,
                              /* stdout feeds pipes and redirects: a program reads it (omp 54b46c28f9) */
                              .programmatic = true};
        /* `propose` waits on the user's verdict (omp awaitingVerdict): the bash run's deadline and its foreground wait
         * hold until it returns */
        bool verdict = str_eq(t->name, "propose");
        if (verdict) __atomic_add_fetch(&r->verdict_waits, 1, __ATOMIC_SEQ_CST), __atomic_add_fetch(&r->pause_waits, 1, __ATOMIC_SEQ_CST);
        t->execute(t, &d->ctx, validated, &out);
        if (verdict) __atomic_sub_fetch(&r->verdict_waits, 1, __ATOMIC_SEQ_CST), __atomic_sub_fetch(&r->pause_waits, 1, __ATOMIC_SEQ_CST);
        /* the command's stdout may be parsed: a reminder joins what the model reads after the bash result instead */
        char *beside = a->hooks.bridged_result ? a->hooks.bridged_result(a->hooks.ud, a, d->invocation_id) : NULL;
        if (beside) agent_add_tool_context(a, r->tool_call_id, beside);
        free(beside);
        if (!out.content) out.content = json_arr();
        json_set_int(d->dispatch, "exitCode", out.is_error ? 1 : 0);
        if (out.details) json_set(d->dispatch, "inner", json_clone(out.details));
    }
    free(reason);
    json_free(validated);
    /* the images the command prints as terminal graphics reach the bash result as image blocks */
    json_t *blk;
    pthread_mutex_lock(&r->mu);
    json_arr_foreach(out.content, i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "image")) continue;
        /* omp's TerminalGraphicsDecoder hands back PNG (normalizePng); a frame that does not decode is omitted */
        size_t plen = 0;
        uint8_t *png = block_png(blk, &plen);
        if (!png) continue;
        json_t *im = json_obj();
        json_set_str(im, "type", "image");
        json_set(im, "data", json_str_own(base64_encode(png, plen)));
        json_set_str(im, "mimeType", "image/png");
        json_push(r->images, im);
        free(png);
    }
    pthread_mutex_unlock(&r->mu);
    render_tool_result(&out, res);
    tool_result_free(&out);
}

/* one invocation: name, argv, cwd, stdin -> stdout/stderr/exit */
static void handle_request(toolcmd_run_t *r, const char *name, const strvec_t *argv, const char *cwd, const char *stdin_text,
                           size_t stdin_len, toolcli_result_t *res) {
    if (r->o2ctl && str_eq(name, "o2ctl")) { /* served outside the tool handler: no dispatch record */
        services_o2ctl(r->env ? r->env->jobs : NULL, r->env ? r->env->cwd : cwd, argv, &res->out, &res->err, &res->exit_code);
        return;
    }
    pthread_mutex_lock(&r->mu);
    unsigned index = r->invocations++;
    pthread_mutex_unlock(&r->mu);
    bool help_only = toolcli_requests_help(argv);
    agent_t *a = r->agent;
    agent_tool_t *tool = NULL;
    if (toolcmd_transport_active(a)) tool = special_tool(a, name);
    if (!tool) {
        agent_tool_t *t = agent_find_tool(a, name);
        if (t && t->mounted) tool = t;
    }
    /* an `mcp-<base>` command maps its subcommand words onto one member tool, which runs under its command path */
    char *path = NULL;
    strvec_t sub = {0};
    if (!tool && !(r->cancel && *r->cancel)) {
        mcmds_t cmds = {0};
        mcp_commands(a, &cmds);
        const mcmd_t *c = NULL;
        for (size_t i = 0; i < cmds.n && !c; i++)
            if (str_eq(cmds.v[i].name, name)) c = &cmds.v[i];
        if (c) {
            size_t from = 0;
            tool = mcp_resolve(c, argv, &path, &from, res);
            if (tool)
                for (size_t i = from; i < argv->n; i++) strvec_push(&sub, argv->v[i]);
            else {
                mcmds_free(&cmds);
                run_set_record(r, index, dispatch_obj(name, "help", res->exit_code), true);
                return;
            }
        }
        mcmds_free(&cmds);
    }
    if (!tool || (r->cancel && *r->cancel)) {
        free(path);
        strvec_free(&sub);
        run_set_record(r, index, dispatch_obj(name, help_only ? "help" : "execute", 1), true);
        res->out = xstrdup("");
        res->err = xasprintf("%s: command is no longer available\n", name);
        res->exit_code = 1;
        return;
    }
    if (path) argv = &sub, help_only = toolcli_requests_help(argv);
    dispatch_t d = {.run = r, .index = index, .tool = tool, .name = path ? path : name, .shell_cwd = cwd};
    snprintf(d.invocation_id, sizeof d.invocation_id, "%s:cmd:%u", r->tool_call_id, index);
    toolcli_host_t host = {.description = tool->description, .schema = tool->parameters, .ud = &d, .call = dispatch_call};
    toolcli_opts_t o = {.cwd = cwd, .stdin_text = stdin_text, .stdin_len = stdin_len};
    toolcli_run(path ? path : tool->name, argv, &o, &host, res);
    free(path);
    strvec_free(&sub);
    json_t *rec = d.dispatch ? d.dispatch : dispatch_obj(tool->name, help_only ? "help" : "execute", 1);
    json_set_int(rec, "exitCode", res->exit_code);
    /* key order of the spread {...dispatch, exitCode}: exitCode keeps its place */
    run_set_record(r, index, rec, true);
}

/* ---------- socket protocol ---------- */

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

#define MAX_REQUEST (64u << 20)

static char *read_until_eof(int fd, size_t cap, size_t *len) {
    sb_t b = SB_INIT;
    char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sb_appendn(&b, buf, (size_t)n);
        if (b.len > cap) break;
    }
    *len = b.len;
    return b.s ? sb_detach(&b) : xstrdup("");
}

static void *conn_main(void *p) {
    int fd = (int)(intptr_t)p;
    size_t len = 0;
    /* the client half-closes after its request */
    char *req = read_until_eof(fd, MAX_REQUEST, &len);
    json_t *j = len <= MAX_REQUEST ? json_parse(req, len, NULL) : NULL;
    free(req);
    toolcli_result_t res = {0};
    const char *name = json_get_str(j, "name");
    toolcmd_run_t *r = j ? run_find(json_get_str(j, "run") ? json_get_str(j, "run") : "") : NULL;
    if (!j || !name) {
        res.out = xstrdup("");
        res.err = xstrdup("tool command: malformed request\n");
        res.exit_code = 2;
    } else if (!r) {
        res.out = xstrdup("");
        res.err = xasprintf("%s: command is no longer available\n", name);
        res.exit_code = 1;
    } else {
        strvec_t argv = {0};
        json_t *e;
        json_arr_foreach(json_get_arr(j, "argv"), i, e) strvec_push(&argv, json_sv(e) ? json_sv(e) : "");
        json_t *si = json_get(j, "stdin");
        handle_request(r, name, &argv, json_get_str(j, "cwd"), json_sv(si), json_is_str(si) ? si->u.str.len : 0, &res);
        strvec_free(&argv);
        run_unref(r);
    }
    json_t *resp = json_obj();
    json_set_str(resp, "stdout", res.out ? res.out : "");
    json_set_str(resp, "stderr", res.err ? res.err : "");
    json_set_int(resp, "exit", res.exit_code);
    char *s = json_dump(resp, 0);
    write_all(fd, s, strlen(s));
    free(s);
    json_free(resp);
    toolcli_result_free(&res);
    json_free(j);
    close(fd);
    return NULL;
}

static void *serve_main(void *p) {
    UNUSED(p);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    for (;;) {
        int c = accept(g_listen_fd, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            usleep(10000);
            continue;
        }
        fcntl(c, F_SETFD, FD_CLOEXEC);
        pthread_t th;
        if (pthread_create(&th, NULL, conn_main, (void *)(intptr_t)c) == 0) pthread_detach(th);
        else close(c);
    }
    return NULL;
}

/* ---------- client ---------- */

int toolcmd_client_main(int argc, char **argv) {
    /* argv: omc __tool-command <socket> <run> <name> [args...] */
    if (argc < 5) {
        fprintf(stderr, "omc __tool-command: missing arguments\n");
        return 2;
    }
    const char *sock = argv[2], *run = argv[3], *name = argv[4];
    bool want_stdin = false;
    for (int i = 5; i < argc; i++) want_stdin |= !strcmp(argv[i], "-");
    json_t *req = json_obj();
    json_set_str(req, "run", run);
    json_set_str(req, "name", name);
    json_t *av = json_arr();
    for (int i = 5; i < argc; i++) json_push(av, json_str_own(utf8_sanitize(argv[i], strlen(argv[i]))));
    json_set(req, "argv", av);
    char cwd[4096];
    json_set_str(req, "cwd", getcwd(cwd, sizeof cwd) ? cwd : ".");
    if (want_stdin) {
        size_t n = 0;
        char *in = read_until_eof(0, TOOLCLI_INPUT_LIMIT + 1, &n);
        json_set(req, "stdin", json_str_own(utf8_sanitize(in, n)));
        free(in);
    }
    char *msg = json_dump(req, 0);
    json_free(req);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || write_all(fd, msg, strlen(msg)) != 0) {
        free(msg);
        fprintf(stderr, "%s: command is no longer available\n", name);
        return 1;
    }
    free(msg);
    shutdown(fd, SHUT_WR);
    size_t n = 0;
    char *resp = read_until_eof(fd, (size_t)-1, &n);
    close(fd);
    json_t *j = json_parse(resp, n, NULL);
    free(resp);
    if (!j) {
        fprintf(stderr, "%s: command is no longer available\n", name);
        return 1;
    }
    json_t *o = json_get(j, "stdout"), *e = json_get(j, "stderr");
    if (json_is_str(o)) write_all(1, json_sv(o), o->u.str.len);
    if (json_is_str(e)) write_all(2, json_sv(e), e->u.str.len);
    int code = (int)json_get_int(j, "exit", 1);
    json_free(j);
    return code & 0xff;
}
