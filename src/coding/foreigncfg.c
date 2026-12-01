/* foreigncfg.c - one-time offer to keep inherited foreign `~/` config (port of omp modes/foreign-config-migration.ts) */
#include "coding/foreigncfg.h"

#include "core/fs.h"
#include "mcp/mcp.h"
#include "tui/ansi.h"

#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#define MARKER_FILE "foreign-config-reviewed"
#define CLAUDE_JSON "\x01claude.json" /* layout sentinel: Claude Code's config file, wherever CLAUDE_CONFIG_DIR puts it */
#define MAX_LISTED 8

/* provider ids whose `~/` config `enabledProviders` opted into; `*` and `all` meant every one */
static const char *const FOREIGN_PROVIDERS[] = {"claude", "claude-plugins", "codex", "opencode", "cursor", "windsurf", "github"};
/* legacy toggles that admitted one capability of one tool's `~/` config on their own */
static const char *const LEGACY_TOGGLES[] = {"skills.enableClaudeUser", "skills.enableCodexUser", "commands.enableClaudeUser",
                                             "commands.enableOpencodeUser"};

/* ---------- layouts ---------- */

typedef struct {
    fc_kind_t kind;
    const char *rel;      /* under the tool root (CLAUDE_JSON: the Claude config file); NULL ends the list */
    const char *provider; /* when it differs from the tool's */
    const char *toggles[2];
} layout_src_t;

typedef struct {
    const char *label, *provider;
    layout_src_t src[6];
} layout_t;

static const layout_t LAYOUTS[] = {
    {"Claude Code",
     "claude",
     {{FC_CONTEXT, "CLAUDE.md", NULL, {NULL}},
      {FC_SKILL, "skills", NULL, {"skills.enableClaudeUser"}},
      {FC_COMMAND, "commands", NULL, {"commands.enableClaudeUser"}},
      {FC_MCP, CLAUDE_JSON, NULL, {NULL}},
      {FC_MCP, "mcp.json", NULL, {NULL}},
      {FC_CLAUDE_PLUGINS, "plugins/installed_plugins.json", "claude-plugins", {"claude"}}}},
    {"Codex",
     "codex",
     {{FC_CONTEXT, "AGENTS.md", NULL, {NULL}},
      {FC_SKILL, "skills", NULL, {"skills.enableCodexUser"}},
      {FC_PROMPT, "prompts", NULL, {NULL}},
      {FC_CODEX_MCP, "config.toml", NULL, {NULL}}}},
    {"OpenCode",
     "opencode",
     {{FC_CONTEXT, "AGENTS.md", NULL, {NULL}},
      {FC_SKILL, "skills", NULL, {NULL}},
      {FC_COMMAND, "commands", NULL, {"commands.enableOpencodeUser"}},
      {FC_OPENCODE_MCP, "opencode.json", NULL, {NULL}},
      {FC_OPENCODE_MCP, "opencode.jsonc", NULL, {NULL}}}},
    {"Cursor", "cursor", {{FC_RULE, "rules", NULL, {NULL}}, {FC_MCP, "mcp.json", NULL, {NULL}}}},
    {"Windsurf", "windsurf", {{FC_RULE, "memories/global_rules.md", NULL, {NULL}}, {FC_MCP, "mcp_config.json", NULL, {NULL}}}},
    {"GitHub Copilot", "github", {{FC_CONTEXT, "copilot-instructions.md", NULL, {NULL}}}},
};

static char *env_trim(const char *name) {
    const char *e = getenv(name);
    if (!e) return NULL;
    char *t = str_trim(e);
    if (!*t) {
        free(t);
        return NULL;
    }
    return t;
}

/* the tool root of each layout (owned); Claude also yields its config file */
static char *layout_root(size_t i, const char *home, char **claude_json) {
    switch (i) {
    case 0: {
        char *o = env_trim("CLAUDE_CONFIG_DIR");
        if (o) {
            char *cwd = get_cwd();
            char *dir = path_abs(o, cwd);
            free(cwd);
            free(o);
            *claude_json = path_join(dir, ".claude.json");
            return dir;
        }
        *claude_json = path_join(home, ".claude.json");
        return path_join(home, ".claude");
    }
    case 1: return path_join(home, ".codex");
    case 2: return path_join3(home, ".config", "opencode");
    case 3: return path_join(home, ".cursor");
    case 4: return path_join3(home, ".codeium", "windsurf");
    default: {
        char *o = env_trim("COPILOT_HOME");
        return o ? o : path_join(home, ".copilot");
    }
    }
}

/* rawSetting: a raw setting by dotted id, flat (`"skills.enableClaudeUser"`) or nested */
static const json_t *raw_setting(const json_t *layer, const char *id) {
    const json_t *flat = json_get(layer, id);
    if (flat) return flat;
    strvec_t seg = str_split(id, ".");
    const json_t *v = layer;
    for (size_t i = 0; i < seg.n && v; i++) v = json_is_obj(v) ? json_get(v, seg.v[i]) : NULL;
    strvec_free(&seg);
    return v;
}

/* providerIds: the ids a (path-scoped) provider list names */
static void provider_ids(const json_t *value, strvec_t *out) {
    const json_t *e;
    json_arr_foreach(value, i, e) {
        if (json_is_str(e)) strvec_push(out, json_sv(e));
        else if (json_is_obj(e)) {
            const json_t *p;
            json_arr_foreach(json_get_arr(e, "providers"), k, p) if (json_is_str(p)) strvec_push(out, json_sv(p));
        }
    }
}

static void add_unique(strvec_t *v, const char *s) {
    if (!strvec_contains(v, s)) strvec_push(v, s);
}

void fc_pending(const json_t *const *layers, size_t nlayers, const char *home, const char *agent_dir, fc_tools_t *out) {
    memset(out, 0, sizeof *out);
    strvec_t opt = {0}, disabled = {0};
    for (size_t l = 0; l < nlayers; l++) {
        const json_t *layer = layers[l];
        if (!json_is_obj(layer)) continue;
        strvec_t ids = {0};
        provider_ids(json_get(layer, "enabledProviders"), &ids);
        for (size_t i = 0; i < ids.n; i++) {
            if (str_eq(ids.v[i], "*") || str_eq(ids.v[i], "all"))
                for (size_t k = 0; k < ARRAY_LEN(FOREIGN_PROVIDERS); k++) add_unique(&opt, FOREIGN_PROVIDERS[k]);
            else add_unique(&opt, ids.v[i]);
        }
        strvec_free(&ids);
        provider_ids(json_get(layer, "disabledProviders"), &ids);
        for (size_t i = 0; i < ids.n; i++) add_unique(&disabled, ids.v[i]);
        strvec_free(&ids);
        for (size_t k = 0; k < ARRAY_LEN(LEGACY_TOGGLES); k++) {
            const json_t *v = raw_setting(layer, LEGACY_TOGGLES[k]);
            if (json_is_bool(v) && v->u.b) add_unique(&opt, LEGACY_TOGGLES[k]);
        }
    }
    char *ccd = env_trim("CLAUDE_CONFIG_DIR");
    if (ccd) add_unique(&opt, "claude");
    free(ccd);
    /* a disabled provider read nothing, and its opt-in admitted nothing else (Claude Code plugins) */
    for (size_t i = 0; i < disabled.n; i++)
        for (size_t k = opt.n; k > 0; k--)
            if (str_eq(opt.v[k - 1], disabled.v[i])) {
                free(opt.v[k - 1]);
                memmove(&opt.v[k - 1], &opt.v[k], (opt.n - k) * sizeof(char *));
                opt.n--;
            }
    for (size_t t = 0; t < ARRAY_LEN(LAYOUTS); t++) {
        const layout_t *lay = &LAYOUTS[t];
        char *claude_json = NULL;
        char *root = layout_root(t, home, &claude_json);
        fc_tool_t tool = {0};
        for (size_t s = 0; s < ARRAY_LEN(lay->src) && lay->src[s].rel; s++) {
            const layout_src_t *src = &lay->src[s];
            const char *provider = src->provider ? src->provider : lay->provider;
            if (strvec_contains(&disabled, provider)) continue;
            bool ok = strvec_contains(&opt, provider);
            for (size_t g = 0; !ok && g < ARRAY_LEN(src->toggles) && src->toggles[g]; g++)
                ok = strvec_contains(&opt, src->toggles[g]);
            if (!ok) continue;
            fc_source_t fs = {src->kind, str_eq(src->rel, CLAUDE_JSON) ? xstrdup(claude_json) : path_join(root, src->rel)};
            vec_push(&tool.sources, fs);
        }
        if (tool.sources.n) {
            tool.label = xstrdup(lay->label);
            tool.root = root;
            root = NULL;
            vec_push(out, tool);
        }
        free(root);
        free(claude_json);
    }
    strvec_free(&opt);
    strvec_free(&disabled);
    if (out->n == 0) return;
    char *marker = path_join(agent_dir, MARKER_FILE);
    bool reviewed = fs_exists(marker);
    free(marker);
    if (reviewed) fc_tools_free(out);
}

void fc_tools_free(fc_tools_t *t) {
    for (size_t i = 0; i < t->n; i++) {
        for (size_t k = 0; k < t->v[i].sources.n; k++) free(t->v[i].sources.v[k].path);
        vec_free(&t->v[i].sources);
        free(t->v[i].label);
        free(t->v[i].root);
    }
    vec_free(t);
}

/* ---------- scanning ---------- */

static char *home_short(const char *p) {
    const char *home = home_dir();
    size_t hl = home ? strlen(home) : 0;
    if (hl > 1 && !strncmp(p, home, hl) && (p[hl] == '/' || p[hl] == 0)) return xasprintf("~%s", p + hl);
    return xstrdup(p);
}

/* isFile: a regular file (following links); 0 no, 1 yes, -1 a stat failure other than ENOENT (*err set) */
static int is_file(const char *p, char **err) {
    struct stat st;
    if (stat(p, &st) == 0) return S_ISREG(st.st_mode) ? 1 : 0;
    if (errno == ENOENT || errno == ENOTDIR) return 0;
    *err = fs_node_error(errno, "stat", p);
    return -1;
}

typedef enum { G_SKILL, G_DEEP_MD, G_MD, G_RULE } glob_kind_t;

static bool glob_name_ok(glob_kind_t g, const char *name) {
    if (g == G_RULE) return str_ends(name, ".md") || str_ends(name, ".mdc");
    return str_ends(name, ".md");
}

static void list_into(const char *dir, const char *rel, glob_kind_t g, int depth, strvec_t *out) {
    if (depth > 32) return;
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return;
    for (size_t i = 0; i < dl.n; i++) {
        const char *name = dl.v[i].name;
        if (name[0] == '.') continue; /* glob scans skip dot entries */
        char *p = path_join(dir, name);
        char *r = rel ? xasprintf("%s/%s", rel, name) : xstrdup(name);
        struct stat st;
        bool isdir = stat(p, &st) == 0 && S_ISDIR(st.st_mode), isreg = !isdir && stat(p, &st) == 0 && S_ISREG(st.st_mode);
        if (g == G_SKILL) {
            if (isdir) {
                char *m = path_join(p, "SKILL.md");
                struct stat ms;
                if (stat(m, &ms) == 0 && S_ISREG(ms.st_mode)) strvec_push_own(out, xasprintf("%s/SKILL.md", r));
                free(m);
            }
        } else if (isreg && glob_name_ok(g, name)) {
            strvec_push(out, r);
        } else if (isdir && g == G_DEEP_MD) {
            list_into(p, r, g, depth + 1, out);
        }
        free(r);
        free(p);
    }
    dirlist_free(&dl);
}

/* listFiles: relative paths of the files under `dir` matching the kind's pattern, sorted; none when dir is missing.
 * Returns -1 with *err when dir cannot be stat'ed for another reason. */
static int list_files(const char *dir, glob_kind_t g, strvec_t *out, char **err) {
    struct stat st;
    if (stat(dir, &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) return 0;
        *err = fs_node_error(errno, "stat", dir);
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) return 0;
    list_into(dir, NULL, g, 0, out);
    strvec_sort(out);
    return 0;
}

static void push_item(fc_found_t *f, fc_kind_t kind, char *name, char *source, char *target, json_t *config) {
    fc_item_t it = {kind, name, source, target, config};
    vec_push(&f->items, it);
}

/* mcpNote: MCP servers whose format does not map onto mcp.json */
static void mcp_note(fc_found_t *f, const strvec_t *names, const char *file) {
    if (!names->n) return;
    char *joined = strvec_join(names, ", ");
    char *sh = home_short(file);
    strvec_push_own(&f->notes, xasprintf("MCP servers in %s are not copied: %s. Add them again with /mcp add.", sh, joined));
    free(sh);
    free(joined);
}

/* one TOML key segment at *pp (bare or quoted); owned, NULL when malformed */
static char *toml_key(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    sb_t b = SB_INIT;
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        while (*p && *p != q) {
            if (q == '"' && *p == '\\' && p[1]) p++;
            sb_putc(&b, *p++);
        }
        if (*p != q) {
            sb_free(&b);
            return NULL;
        }
        p++;
    } else {
        while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) sb_putc(&b, *p++);
        if (!b.len) {
            sb_free(&b);
            return NULL;
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    *pp = p;
    return sb_detach(&b);
}

/* a dotted key path; stops at `stop` (']' or '='). Returns false when malformed. */
static bool toml_path(const char **pp, char stop, strvec_t *out) {
    for (;;) {
        char *k = toml_key(pp);
        if (!k) return false;
        strvec_push_own(out, k);
        if (**pp == '.') {
            (*pp)++;
            continue;
        }
        return **pp == stop;
    }
}

/* the keys of the TOML table `mcp_servers` (from [mcp_servers.<name>...] headers and mcp_servers.<name> / [mcp_servers]
 * <name> keys), in document order */
static void toml_server_names(const char *text, strvec_t *out) {
    strvec_t lines = str_split_lines(text, strlen(text));
    strvec_t table = {0};
    for (size_t i = 0; i < lines.n; i++) {
        const char *p = lines.v[i];
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        strvec_t path = {0};
        if (*p == '[') {
            bool arr = p[1] == '[';
            p += arr ? 2 : 1;
            strvec_free(&table);
            if (toml_path(&p, ']', &path)) table = path, path = (strvec_t){0};
        } else if (toml_path(&p, '=', &path)) {
            strvec_t full = {0};
            for (size_t k = 0; k < table.n; k++) strvec_push(&full, table.v[k]);
            for (size_t k = 0; k < path.n; k++) strvec_push(&full, path.v[k]);
            if (full.n >= 2 && str_eq(full.v[0], "mcp_servers")) add_unique(out, full.v[1]);
            strvec_free(&full);
        }
        if (table.n >= 2 && str_eq(table.v[0], "mcp_servers")) add_unique(out, table.v[1]);
        strvec_free(&path);
    }
    strvec_free(&table);
    strvec_free(&lines);
}

/* openCodeServerNames: the servers a config keeps under `mcp` (OpenCode v2 nests them under `mcp.servers`) */
static void opencode_server_names(const json_t *cfg, strvec_t *out) {
    const json_t *mcp = json_get_obj(cfg, "mcp");
    if (!mcp) return;
    const json_t *servers = json_get(mcp, "servers");
    bool nested = json_is_obj(servers) && !json_get(servers, "command") && !json_get(servers, "url");
    const char *k;
    json_t *v;
    json_obj_foreach(nested ? servers : mcp, i, k, v) strvec_push(out, k);
}

static int scan_source(const fc_source_t *src, const char *agent_dir, fc_found_t *f, char **err) {
    strvec_t files = {0};
    int rc = 0;
    switch (src->kind) {
    case FC_CONTEXT: {
        int r = is_file(src->path, err);
        if (r < 0) return -1;
        if (r) push_item(f, FC_CONTEXT, xstrdup(path_basename(src->path)), xstrdup(src->path), path_join(agent_dir, "AGENTS.md"), NULL);
        return 0;
    }
    case FC_SKILL:
        if (list_files(src->path, G_SKILL, &files, err) != 0) return -1;
        for (size_t i = 0; i < files.n; i++) {
            char *name = path_dirname(files.v[i]);
            push_item(f, FC_SKILL, name, path_join(src->path, name), path_join3(agent_dir, "skills", name), NULL);
        }
        break;
    case FC_COMMAND:
        if (list_files(src->path, G_DEEP_MD, &files, err) != 0) return -1;
        for (size_t i = 0; i < files.n; i++) {
            /* nested commands were namespaced (`ns/review.md` -> `/ns:review`); the agent dir reads one level */
            char *name = xstrndup(files.v[i], strlen(files.v[i]) - 3);
            for (char *c = name; *c; c++)
                if (*c == '/') *c = ':';
#ifdef _WIN32
            if (strchr(name, ':')) {
                strvec_push_own(&f->notes, xasprintf("Namespaced command %s is not copied: Windows file names cannot hold \":\".", files.v[i]));
                free(name);
                continue;
            }
#endif
            char *file = xasprintf("%s.md", name);
            push_item(f, FC_COMMAND, name, path_join(src->path, files.v[i]), path_join3(agent_dir, "commands", file), NULL);
            free(file);
        }
        break;
    case FC_PROMPT:
        if (list_files(src->path, G_MD, &files, err) != 0) return -1;
        for (size_t i = 0; i < files.n; i++)
            push_item(f, FC_PROMPT, xstrdup(files.v[i]), path_join(src->path, files.v[i]),
                      path_join3(agent_dir, "prompts", files.v[i]), NULL);
        break;
    case FC_RULE: {
        int single = is_file(src->path, err);
        if (single < 0) return -1;
        char *dir;
        if (single) {
            strvec_push(&files, path_basename(src->path));
            dir = path_dirname(src->path);
        } else {
            if (list_files(src->path, G_RULE, &files, err) != 0) return -1;
            dir = xstrdup(src->path);
        }
        for (size_t i = 0; i < files.n; i++)
            push_item(f, FC_RULE, xstrdup(files.v[i]), path_join(dir, files.v[i]), path_join3(agent_dir, "rules", files.v[i]), NULL);
        free(dir);
        break;
    }
    case FC_MCP: {
        json_t *cfg = mcp_config_read(src->path, err);
        if (!cfg) return -1;
        const char *k;
        json_t *v;
        json_obj_foreach(json_get_obj(cfg, "mcpServers"), i, k, v) {
            bool taken = false;
            for (size_t m = 0; m < f->items.n && !taken; m++) taken = f->items.v[m].kind == FC_MCP && str_eq(f->items.v[m].name, k);
            if (!taken) push_item(f, FC_MCP, xstrdup(k), xstrdup(src->path), NULL, json_clone(v));
        }
        json_free(cfg);
        break;
    }
    case FC_CODEX_MCP:
    case FC_OPENCODE_MCP: {
        int r = is_file(src->path, err);
        if (r <= 0) return r;
        size_t n;
        char *text = fs_read(src->path, &n);
        if (!text) {
            *err = fs_node_error(errno, "open", src->path);
            return -1;
        }
        if (src->kind == FC_CODEX_MCP) {
            toml_server_names(text, &files);
        } else {
            char *clean = json_strip_jsonc(text, n);
            char *perr = NULL;
            json_t *cfg = json_parse(clean, strlen(clean), &perr);
            free(clean);
            if (!cfg) {
                *err = xasprintf("JSON Parse error: %s", perr ? perr : "invalid JSONC");
                free(perr);
                free(text);
                return -1;
            }
            opencode_server_names(cfg, &files);
            json_free(cfg);
        }
        free(text);
        mcp_note(f, &files, src->path);
        break;
    }
    case FC_CLAUDE_PLUGINS: {
        int r = is_file(src->path, err);
        if (r <= 0) return r;
        size_t n;
        char *text = fs_read(src->path, &n);
        char *perr = NULL;
        json_t *reg = text ? json_parse(text, n, &perr) : NULL;
        free(text);
        if (!reg) {
            *err = perr ? xasprintf("JSON Parse error: %s", perr) : fs_node_error(errno, "open", src->path);
            free(perr);
            return -1;
        }
        const char *k;
        json_t *v;
        json_obj_foreach(json_get_obj(reg, "plugins"), i, k, v) strvec_push(&files, k);
        if (files.n) {
            char *joined = strvec_join(&files, ", ");
            strvec_push_own(&f->notes, xasprintf("Claude Code plugins are not loaded anymore: %s. Install them again with /marketplace install.", joined));
            free(joined);
        }
        json_free(reg);
        break;
    }
    }
    strvec_free(&files);
    return rc;
}

void fc_find(const fc_tools_t *tools, const char *agent_dir, fc_found_list_t *out) {
    memset(out, 0, sizeof *out);
    for (size_t t = 0; t < tools->n; t++) {
        fc_found_t f = {&tools->v[t], {0}, {0}};
        for (size_t s = 0; s < tools->v[t].sources.n; s++) {
            char *err = NULL;
            if (scan_source(&tools->v[t].sources.v[s], agent_dir, &f, &err) != 0) {
                char *sh = home_short(tools->v[t].sources.v[s].path);
                strvec_push_own(&f.notes, xasprintf("Could not read %s: %s", sh, err ? err : "unknown error"));
                free(sh);
            }
            free(err);
        }
        if (f.items.n || f.notes.n) vec_push(out, f);
        else vec_free(&f.items);
    }
}

void fc_found_free(fc_found_list_t *l) {
    for (size_t i = 0; i < l->n; i++) {
        fc_found_t *f = &l->v[i];
        for (size_t k = 0; k < f->items.n; k++) {
            free(f->items.v[k].name);
            free(f->items.v[k].source);
            free(f->items.v[k].target);
            json_free(f->items.v[k].config);
        }
        vec_free(&f->items);
        strvec_free(&f->notes);
    }
    vec_free(l);
}

/* ---------- keeping ---------- */

/* fs.cp(recursive, dereference, errorOnExist): -1 with errno on failure */
static int copy_deref(const char *src, const char *dst, int depth) {
    struct stat st;
    if (depth > 32) {
        errno = ELOOP;
        return -1;
    }
    if (stat(src, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        if (fs_mkdir_p(dst, 0755) != 0) return -1;
        dirlist_t dl;
        if (fs_list_dir(src, &dl) != 0) return -1;
        int rc = 0;
        for (size_t i = 0; i < dl.n && rc == 0; i++) {
            char *s2 = path_join(src, dl.v[i].name), *d2 = path_join(dst, dl.v[i].name);
            rc = copy_deref(s2, d2, depth + 1);
            free(s2);
            free(d2);
        }
        dirlist_free(&dl);
        return rc;
    }
    struct stat dt;
    if (lstat(dst, &dt) == 0) {
        errno = EEXIST;
        return -1;
    }
    size_t n = 0;
    char *data = fs_read_limit(src, (size_t)1 << 30, &n, NULL);
    if (!data) return -1;
    int rc = fs_write(dst, data, n);
    free(data);
    if (rc != 0) {
        errno = rc < 0 ? -rc : EIO;
        return -1;
    }
    chmod(dst, st.st_mode & 0777);
    return 0;
}

int fc_keep(const fc_found_t *found, bool copy, const char *mcp_config_path, strvec_t *skipped) {
    int kept = 0;
    for (size_t i = 0; i < found->items.n; i++) {
        const fc_item_t *it = &found->items.v[i];
        if (it->kind == FC_MCP) {
            char *err = NULL;
            if (mcp_config_add(mcp_config_path, it->name, it->config, &err) != 0) {
                strvec_push_own(skipped, xasprintf("MCP server %s: %s", it->name, err ? err : "unknown error"));
                free(err);
                continue;
            }
            kept++;
            continue;
        }
        struct stat st;
        if (lstat(it->target, &st) == 0) {
            char *sh = home_short(it->target);
            strvec_push_own(skipped, xasprintf("%s already exists", sh));
            free(sh);
            continue;
        }
        char *dir = path_dirname(it->target);
        int rc = fs_mkdir_p(dir, 0755);
        free(dir);
        const char *syscall = "mkdir";
        if (rc == 0) {
            syscall = copy ? "cp" : "symlink";
            rc = copy ? copy_deref(it->source, it->target, 0) : symlink(it->source, it->target);
        }
        if (rc != 0) {
            int e = errno;
            char *sh = home_short(it->source), *msg = fs_node_error(e, syscall, it->source);
            strvec_push_own(skipped, xasprintf("%s: %s", sh, msg));
            free(msg);
            free(sh);
            continue;
        }
        kept++;
    }
    return kept;
}

/* ---------- the offer ---------- */

char *fc_display(const char *text) {
    char *plain = tui_strip_ansi(text ? text : "");
    sb_t b = SB_INIT;
    for (const unsigned char *p = (const unsigned char *)plain; *p; p++) {
        if ((*p < 0x20 && *p != '\t' && *p != '\n') || *p == 0x7f) continue;
        if (*p == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) { /* C1 controls */
            p++;
            continue;
        }
        sb_putc(&b, (char)*p);
    }
    free(plain);
    char *s = sb_detach(&b);
    char *r = tui_replace_tabs(s);
    free(s);
    return r;
}

char *fc_describe(const fc_found_t *f, const char *agent_dir) {
    static const struct {
        fc_kind_t kind;
        const char *heading;
    } KINDS[] = {{FC_CONTEXT, "Context"}, {FC_SKILL, "Skills"}, {FC_COMMAND, "Commands"},
                 {FC_PROMPT, "Prompts"},  {FC_RULE, "Rules"},   {FC_MCP, "MCP servers"}};
    sb_t b = SB_INIT;
    char *root = home_short(f->tool->root);
    sb_appendf(&b, "omc no longer reads %s config from %s.", f->tool->label, root);
    free(root);
    if (f->items.n) {
        sb_append(&b, "\nYou were inheriting:");
        for (size_t k = 0; k < ARRAY_LEN(KINDS); k++) {
            size_t count = 0;
            sb_t line = SB_INIT;
            for (size_t i = 0; i < f->items.n; i++) {
                if (f->items.v[i].kind != KINDS[k].kind) continue;
                if (count < MAX_LISTED) {
                    char *d = fc_display(f->items.v[i].name);
                    sb_appendf(&line, "%s%s", count ? ", " : "", d);
                    free(d);
                }
                count++;
            }
            if (count) {
                sb_appendf(&b, "\n\xe2\x80\xa2 %s: %s", KINDS[k].heading, line.s);
                if (count > MAX_LISTED) sb_appendf(&b, ", \xe2\x80\xa6 and %zu more", count - MAX_LISTED);
            }
            sb_free(&line);
        }
    }
    for (size_t i = 0; i < f->notes.n; i++) {
        char *d = fc_display(f->notes.v[i]);
        sb_appendf(&b, "\n%s", d);
        free(d);
    }
    if (f->items.n) {
        char *ad = home_short(agent_dir);
        sb_appendf(&b, "\nKeep them in %s?", ad);
        free(ad);
    }
    return sb_detach(&b);
}

void fc_mark_reviewed(const char *agent_dir) {
    fs_mkdir_p(agent_dir, 0700);
    char *marker = path_join(agent_dir, MARKER_FILE);
    char *ts = iso8601_now();
    char *line = xasprintf("%s\n", ts);
    fs_write(marker, line, strlen(line));
    free(line);
    free(ts);
    free(marker);
}
