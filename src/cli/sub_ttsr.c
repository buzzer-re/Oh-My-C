/* sub_ttsr.c - `omc ttsr [list|test|scan]` (port of omp cli/ttsr-cli.ts, commands/ttsr.ts): show the stream rules the
 * current project loads, run a snippet through them, or look for what they match in a directory's files. */
#include "cli/cli_int.h"

#include "coding/ttsr.h"
#include "config/settings.h"
#include "core/fs.h"
#include "text/htmlform.h"
#include "text/walker.h"
#include "tools/astpat.h"

#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_MAX_SCAN_BYTES (5 * 1024 * 1024)
#define BINARY_PROBE_BYTES 8192

/* ---------- output helpers ---------- */

/* `text` through a cli_* color, appended; frees nothing of the caller's */
static void put(sb_t *b, char *(*color)(const char *), const char *text) {
    char *c = color(text);
    sb_append(b, c);
    free(c);
}

static void putf(sb_t *b, char *(*color)(const char *), const char *fmt, ...) PRINTF_LIKE(3, 4);
static void putf(sb_t *b, char *(*color)(const char *), const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    put(b, color, s);
    free(s);
}

static char *bold_green(const char *s) {
    char *b = cli_bold(s), *g = cli_green(b);
    free(b);
    return g;
}

static char *bold_red(const char *s) {
    char *b = cli_bold(s), *g = cli_red(b);
    free(b);
    return g;
}

static void flush(sb_t *b) {
    fputs(sb_cstr(b), stdout);
    sb_free(b);
}

static void print_json(json_t *j) {
    char *s = json_dump(j, 0);
    printf("%s\n", s);
    free(s);
    json_free(j);
}

/* exitWithTtsrError: a JSON `error` record, or the text in yellow on stderr */
static int fail(const char *message, bool json) {
    if (json) {
        json_t *o = json_obj();
        json_set_str(o, "error", message);
        print_json(o);
    } else {
        char *y = cli_yellow(message);
        fprintf(stderr, "%s\n", y);
        free(y);
    }
    return 1;
}

static json_t *strs(const strvec_t *v) {
    json_t *a = json_arr();
    for (size_t i = 0; i < v->n; i++) json_push_str(a, v->v[i]);
    return a;
}

/* ---------- rules ---------- */

/* a rule file on its own, whether or not its frontmatter disables it; false with a message printed */
static bool read_rule(const char *path, rule_t *out) {
    char *cwd = get_cwd(), *abs = path_abs(path, cwd), *text = fs_read(abs, NULL);
    free(cwd);
    bool ok = text != NULL;
    if (!ok) cli_errf("Error: Rule file not found: %s", abs);
    else {
        char *name = xstrdup(path_basename(abs));
        size_t n = strlen(name);
        if (str_ends(name, ".md")) name[n - 3] = 0;
        else if (str_ends(name, ".mdc")) name[n - 4] = 0;
        ok = rule_from_markdown(name, text, abs, out);
        if (!ok) cli_errf("Error: Rule \"%s\" is disabled by its frontmatter (enabled: false).", name);
        out->provider = "ttsr-cli";
        free(name);
    }
    free(text);
    free(abs);
    return ok;
}

/* the project's registered rules as `agent` sees them (NULL: whatever agent they are scoped to) */
static ttsr_t *load_rules(discovery_t *d, const char *agent) {
    char *cwd = get_cwd();
    discover_all(cwd, d, true, true, false);
    free(cwd);
    discovery_scope_rules(d, agent);
    if (!settings_bool("ttsr.enabled", true)) return ttsr_new(NULL);
    return ttsr_new(d);
}

/* ---------- details (RuleMatchDetail) ---------- */

typedef struct {
    strvec_t regex, ast; /* the conditions that matched */
} matched_t;

static void matched_free(matched_t *m) {
    strvec_free(&m->regex);
    strvec_free(&m->ast);
}

static void match_details(const rule_t *r, const char *text, size_t len, const char *lang, matched_t *m) {
    memset(m, 0, sizeof *m);
    for (size_t i = 0; i < r->condition.n; i++) {
        ttsr_cond_t *c = ttsr_cond_new(r->condition.v[i], NULL);
        if (c && ttsr_cond_matches(c, text, len)) strvec_push(&m->regex, r->condition.v[i]);
        ttsr_cond_free(c);
    }
    for (size_t i = 0; *lang && i < r->ast_condition.n; i++) {
        astpat_t *p = astpat_compile(r->ast_condition.v[i], NULL);
        if (p && astpat_matches(p, text, len, lang)) strvec_push(&m->ast, r->ast_condition.v[i]);
        astpat_free(p);
    }
}

#define SKIPPED_AST "astCondition requires --source tool and a --path with a file extension"

static json_t *conditions_json(const strvec_t *regex, const strvec_t *ast) {
    json_t *o = json_obj();
    json_set(o, "regex", strs(regex));
    json_set(o, "ast", strs(ast));
    return o;
}

static json_t *detail_json(const rule_t *r, const matched_t *m, bool skipped_ast) {
    json_t *o = json_obj();
    json_set_str(o, "name", r->name);
    json_set_str(o, "path", r->path);
    json_set_str(o, "sourceProvider", r->provider);
    json_set(o, "matched", conditions_json(&m->regex, &m->ast));
    json_set(o, "defined", conditions_json(&r->condition, &r->ast_condition));
    if (r->question) json_set_str(o, "question", r->question);
    if (r->agents.n) json_set(o, "agents", strs(&r->agents));
    if (skipped_ast) json_set_str(o, "skippedAst", SKIPPED_AST);
    return o;
}

static void list_part(sb_t *b, const char *label, const strvec_t *v, const char *fmt, char *(*color)(const char *)) {
    if (!v->n) return;
    sb_appendf(b, "%s%s: ", b->len ? "  " : "", label);
    for (size_t i = 0; i < v->n; i++) {
        if (i) sb_append(b, ", ");
        char *s = str_replace(fmt, "*", v->v[i]);
        if (color) put(b, color, s);
        else sb_append(b, s);
        free(s);
    }
}

/* renderRuleDetail: a hit names the conditions that fired, another rule everything that could */
static void render_detail(sb_t *out, const rule_t *r, const matched_t *m, bool hit, bool skipped_ast) {
    sb_t parts = SB_INIT;
    list_part(&parts, "condition", hit ? &m->regex : &r->condition, "/*/", cli_yellow);
    list_part(&parts, "astCondition", hit ? &m->ast : &r->ast_condition, "*", cli_magenta);
    list_part(&parts, "agents", &r->agents, "*", NULL);
    if (skipped_ast) {
        if (parts.len) sb_append(&parts, "  ");
        put(&parts, cli_dim, "astCondition: " SKIPPED_AST);
    }
    if (r->question) {
        if (parts.len) sb_append(&parts, "  ");
        putf(&parts, cli_dim, "question (judged at runtime, not tested): %s", r->question);
    }
    if (!parts.len) put(&parts, cli_dim, "no active conditions");
    sb_append(out, "  ");
    put(out, hit ? cli_green : cli_red, hit ? "✓" : "✗");
    sb_append(out, " ");
    put(out, cli_bold, r->name);
    sb_appendf(out, "  %s", sb_cstr(&parts));
    putf(out, cli_dim, " [%s]", r->provider);
    sb_append(out, "\n");
    sb_free(&parts);
}

/* ---------- list ---------- */

static int run_list(bool json) {
    discovery_t d = {0};
    ttsr_t *t = load_rules(&d, NULL);
    size_t n = ttsr_rule_count(t);
    json_t *rows = json_arr();
    sb_t out = SB_INIT;
    if (!n) {
        put(&out, cli_yellow, "No TTSR rules registered for this project.");
        sb_append(&out, "\n");
    } else {
        putf(&out, cli_bold, "TTSR rules (%zu)", n);
        sb_append(&out, "\n");
    }
    for (size_t i = 0; i < n; i++) {
        const rule_t *r = ttsr_rule(t, i);
        if (json) {
            json_t *o = json_obj();
            json_set_str(o, "name", r->name);
            json_set_str(o, "path", r->path);
            json_set_str(o, "provider", r->provider);
            json_set(o, "condition", strs(&r->condition));
            json_set(o, "astCondition", strs(&r->ast_condition));
            if (r->question) json_set_str(o, "question", r->question);
            json_set(o, "scope", strs(&r->scope));
            json_set(o, "globs", strs(&r->globs));
            json_set(o, "agents", strs(&r->agents));
            if (*r->description) json_set_str(o, "description", r->description);
            json_push(rows, o);
            continue;
        }
        sb_t parts = SB_INIT;
        list_part(&parts, "condition", &r->condition, "*", NULL);
        list_part(&parts, "astCondition", &r->ast_condition, "*", NULL);
        if (r->question) sb_appendf(&parts, "%squestion: %s", parts.len ? "  " : "", r->question);
        list_part(&parts, "scope", &r->scope, "*", NULL);
        list_part(&parts, "globs", &r->globs, "*", NULL);
        list_part(&parts, "agents", &r->agents, "*", NULL);
        sb_append(&out, "  ");
        put(&out, cli_bold, r->name);
        putf(&out, cli_dim, " [%s]", r->provider);
        sb_append(&out, " ");
        put(&out, cli_dim, sb_cstr(&parts));
        sb_append(&out, "\n");
        sb_free(&parts);
        if (*r->description) {
            putf(&out, cli_dim, "    %s", r->description);
            sb_append(&out, "\n");
        }
    }
    if (json) {
        print_json(rows);
        sb_free(&out);
    } else {
        json_free(rows);
        flush(&out);
    }
    ttsr_free(t);
    discovery_free(&d);
    return 0;
}

/* ---------- test ---------- */

/* extensions read as source files, so a snippet file is tested as an edit of it (SOURCE_FILE_EXT) */
static bool source_file(const char *path) {
    static const char *const EXTS[] = {".ts",   ".tsx",  ".js",   ".jsx", ".mjs",  ".cjs", ".rs",    ".py",  ".go",    ".java",   ".kt",  ".swift",
                                       ".c",    ".cc",   ".cpp",  ".h",   ".hpp",  ".rb",  ".php",   ".lua", ".css",   ".scss",   ".html", ".json",
                                       ".yaml", ".yml",  ".toml", ".md",  ".mdc",  ".cs",  ".razor", ".cshtml", ".fs", ".fsx",    ".vb",  ".sh",
                                       ".bash", ".sql",  ".zig",  ".dart", ".scala", ".ex", ".exs",  ".proto", ".tf"};
    const char *e = path_ext(path);
    for (size_t i = 0; i < ARRAY_LEN(EXTS); i++)
        if (!strcasecmp(e, EXTS[i])) return true;
    return false;
}

static char *read_stdin(void) {
    sb_t b = SB_INIT;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_appendn(&b, buf, n);
    return sb_detach(&b);
}

/* readSnippet: inline text, a file, or stdin (owned); NULL with a message printed */
static char *read_snippet(const char *snippet, const char *file) {
    if (file && !strcmp(file, "-")) return read_stdin();
    if (file) {
        char *text = fs_read(file, NULL);
        if (!text) cli_errf("Error: Snippet file not found: %s", file);
        return text;
    }
    if (snippet) return xstrdup(snippet);
    if (!isatty(0)) return read_stdin();
    cli_err_line("Error: No snippet provided. Pass inline text, --file <path>, or pipe via --file -.");
    return NULL;
}

/* previewSnippet: one line of at most 78 characters */
static char *preview(const char *text) {
    sb_t b = SB_INIT;
    bool space = false;
    for (const char *p = text; *p; p++) {
        if (isspace((unsigned char)*p)) {
            space = true;
            continue;
        }
        if (space && b.len) sb_putc(&b, ' ');
        space = false;
        sb_putc(&b, *p);
    }
    if (hf_utf16_len(sb_cstr(&b)) > 80) {
        size_t at = 0, units = 0;
        while (units < 77) {
            uint32_t cp;
            int k = utf8_decode(b.s + at, b.len - at, &cp);
            units += cp > 0xFFFF ? 2 : 1;
            at += (size_t)k;
        }
        b.len = at;
        b.s[at] = 0;
        sb_append(&b, "…");
    }
    return sb_detach(&b);
}

/* the rules to test with: `rule_path` alone, else the project's. NULL with *rc set and the reason printed */
static ttsr_t *test_rules(discovery_t *d, const char *rule_path, const char *agent, bool json, int *rc) {
    *rc = 1;
    if (!rule_path) {
        ttsr_t *t = load_rules(d, agent);
        if (ttsr_rule_count(t)) return t;
        char *msg = xasprintf("No TTSR rules registered for this project as agent \"%s\". Rules scoped to other agents via `agents` are excluded — "
                              "run `" CLI_BIN " ttsr list` to see every rule, or pass --agent <name>.",
                              agent);
        fail(msg, json);
        free(msg);
        ttsr_free(t);
        return NULL;
    }
    rule_t r;
    if (!read_rule(rule_path, &r)) return NULL;
    ttsr_t *t = ttsr_new(NULL);
    char *err = NULL;
    bool ok = false;
    if (!rule_applies_to_agent(&r, agent)) {
        char *scoped = strvec_join(&r.agents, ", ");
        char *msg = xasprintf("Rule \"%s\" is scoped to agents [%s] and does not apply to agent \"%s\". Re-run with --agent <one of those names>.",
                              r.name, scoped, agent);
        fail(msg, json);
        free(msg);
        free(scoped);
    } else if (!rule_has_trigger(&r)) {
        cli_errf("Error: Rule \"%s\" has no usable TTSR condition. Add a `condition` (regex), `astCondition` (ast-grep pattern), or `question` "
                 "(judged) to its frontmatter.", r.name);
    } else if (!ttsr_add_rule(t, &r, &err)) {
        cli_errf("Error: Rule \"%s\" has no usable TTSR condition: %s", r.name, err);
    } else {
        ok = true;
    }
    free(err);
    rule_clear(&r);
    if (ok) return t;
    ttsr_free(t);
    return NULL;
}

static int run_test(cparse_t *p, bool json) {
    const char *snippet = cp_arg(p, "snippet"), *file_flag = cp_str(p, "file"), *source_flag = cp_str(p, "source");
    char *cwd = get_cwd(), *file = NULL, *path = NULL;
    /* a positional that names an existing file is that file, not inline text; --file wins */
    if (file_flag) file = strcmp(file_flag, "-") ? path_abs(file_flag, cwd) : xstrdup("-");
    else if (snippet && *snippet) {
        file = path_abs(snippet, cwd);
        if (!fs_exists(file)) free(file), file = NULL;
    }
    free(cwd);
    char *text = read_snippet(snippet, file);
    if (!text) {
        free(file);
        return 1;
    }
    /* a source file is tested as an edit of it unless --source says otherwise, so tool-scoped rules match as they would live */
    if (cp_str(p, "path")) path = xstrdup(cp_str(p, "path"));
    else if (file && strcmp(file, "-") != 0) path = xstrdup(file);
    const char *source = source_flag ? source_flag : path && source_file(path) ? "tool" : "text";
    const char *tool = cp_str(p, "tool") ? cp_str(p, "tool") : !strcmp(source, "tool") ? "edit" : NULL;
    char *note = NULL;
    if (!source_flag && path && !strcmp(source, "text"))
        note = xasprintf("inferred --source text from '%s' (not in the source-file extension set); pass --source tool --tool edit to evaluate "
                         "tool-scoped rules", *path_ext(path) ? path_ext(path) : path);
    char *agent = str_trim(cp_str(p, "agent") ? cp_str(p, "agent") : "");
    for (char *c = agent; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (!*agent) {
        free(agent);
        agent = xstrdup("main");
    }

    ttsr_output_t o = {.source = !strcmp(source, "tool") ? TTSR_TOOL : !strcmp(source, "thinking") ? TTSR_THINKING : TTSR_TEXT,
                       .tool_name = (char *)tool, .content = text};
    if (path) strvec_push(&o.paths, path);
    const char *lang = o.source == TTSR_TOOL ? ttsr_path_lang(&o.paths) : "";
    discovery_t d = {0};
    int rc = 1;
    ttsr_t *t = test_rules(&d, cp_str(p, "rule"), agent, json, &rc);
    if (!t) goto done;

    size_t n = ttsr_rule_count(t), nhit = 0;
    bool *hit = xcalloc(n, sizeof *hit), verbose = cp_bool(p, "verbose");
    json_t *triggered = json_arr(), *rest = json_arr();
    sb_t hits = SB_INIT, misses = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        const rule_t *r = ttsr_rule(t, i);
        nhit += hit[i] = ttsr_rule_matches(t, i, &o);
        bool skipped = !*lang && r->ast_condition.n;
        matched_t m;
        match_details(r, text, strlen(text), lang, &m);
        json_push(hit[i] ? triggered : rest, detail_json(r, &m, skipped));
        render_detail(hit[i] ? &hits : &misses, r, &m, hit[i], skipped);
        matched_free(&m);
    }
    size_t bytes = hf_utf16_len(text);
    char *shown = preview(text);
    rc = 0;
    if (json) {
        json_t *rep = json_obj();
        json_set_str(rep, "source", source);
        if (tool) json_set_str(rep, "tool", tool);
        if (path) json_set_str(rep, "filePath", path);
        json_set_str(rep, "snippetPreview", shown);
        json_set_int(rep, "snippetBytes", (int64_t)bytes);
        json_set_int(rep, "evaluated", (int64_t)n);
        json_set(rep, "triggered", triggered);
        json_set(rep, "notTriggered", rest);
        if (note) json_set_str(rep, "inferenceNote", note);
        json_set_str(rep, "agent", agent);
        print_json(rep);
    } else {
        json_free(triggered);
        json_free(rest);
        sb_t out = SB_INIT;
        put(&out, cli_bold, "TTSR test");
        sb_append(&out, " — source=");
        putf(&out, cli_cyan, "%s%s%s", source, o.source == TTSR_TOOL ? ":" : "", o.source == TTSR_TOOL ? tool : "");
        if (path) sb_appendf(&out, " path=%s", path);
        sb_append(&out, " agent=");
        put(&out, cli_cyan, agent);
        sb_append(&out, " snippet=");
        putf(&out, cli_dim, "%zub", bytes);
        sb_append(&out, "\n");
        putf(&out, cli_dim, "  \"%s\"", shown);
        sb_append(&out, "\n\n");
        if (note) {
            putf(&out, cli_yellow, "note: %s", note);
            sb_append(&out, "\n\n");
        }
        if (!nhit) {
            put(&out, cli_red, "No rules triggered.");
            sb_appendf(&out, " (evaluated %zu)\n", n);
        } else {
            putf(&out, bold_green, "Triggered (%zu)", nhit);
            sb_appendf(&out, "\n%s", sb_cstr(&hits));
        }
        if (verbose && nhit < n) {
            sb_append(&out, "\n");
            putf(&out, cli_dim, "Not triggered (%zu)", n - nhit);
            sb_appendf(&out, "\n%s", sb_cstr(&misses));
        }
        flush(&out);
        if (cp_str(p, "rule") && !nhit) rc = 1;
    }
    free(shown);
    sb_free(&hits);
    sb_free(&misses);
    free(hit);
    ttsr_free(t);
done:
    discovery_free(&d);
    strvec_free(&o.paths);
    free(text);
    free(file);
    free(path);
    free(note);
    free(agent);
    return rc;
}

/* ---------- scan ---------- */

typedef struct {
    size_t scanned, matched_files, matches;
    size_t binary, large, unreadable, no_rules;
} scan_t;

/* readScanFileText: the file's text, or NULL with the reason counted */
static char *scan_read(const char *path, int64_t size, int64_t max_bytes, scan_t *s, size_t *len) {
    if (max_bytes > 0 && size > max_bytes) {
        s->large++;
        return NULL;
    }
    char *text = fs_read(path, len);
    if (!text) s->unreadable++;
    else if (memchr(text, 0, MIN(*len, (size_t)BINARY_PROBE_BYTES))) {
        s->binary++;
        free(text);
        text = NULL;
    }
    return text;
}

static int run_scan(cparse_t *p, bool json) {
    char *cwd = get_cwd(), *dir = cp_arg(p, "snippet") ? path_abs(cp_arg(p, "snippet"), cwd) : xstrdup(cwd);
    long long max_arg = DEFAULT_MAX_SCAN_BYTES;
    cp_int(p, "max-bytes", &max_arg);
    int64_t max_bytes = max_arg > 0 ? max_arg : 0;
    bool gitignore = !cp_bool(p, "no-gitignore"), details = json || cp_bool(p, "verbose");
    discovery_t d = {0};
    ttsr_t *t = NULL;
    int rc = 1;
    if (!fs_exists(dir)) {
        char *msg = xasprintf("Directory not found: %s", dir);
        if (json) fail(msg, true);
        else cli_errf("error: scan directory not found: %s", dir);
        free(msg);
        goto done;
    }
    const char *rule_path = cp_str(p, "rule");
    if (rule_path) {
        rule_t r;
        if (!read_rule(rule_path, &r)) goto done;
        t = ttsr_new(NULL);
        char *err = NULL;
        bool ok = !r.question && ttsr_add_rule(t, &r, &err);
        if (!ok) {
            char *msg = err && rule_has_trigger(&r) ? xasprintf("Rule registered but produced no usable TTSR condition: %s", err)
                                                    : xstrdup("Rule registered but produced no TTSR entry.");
            fail(msg, json);
            free(msg);
        }
        free(err);
        rule_clear(&r);
        if (!ok) goto done;
    } else {
        t = load_rules(&d, NULL);
    }
    /* a judged rule's conditions only gate its question: matching one is no violation */
    size_t nrules = 0;
    for (size_t i = 0; i < ttsr_rule_count(t); i++) nrules += !ttsr_rule(t, i)->question;
    if (!nrules) {
        fail("No TTSR rules registered for this project.", json);
        goto done;
    }
    rc = 0;
    walk_opts_t wo = {.include_hidden = true, .no_ignore = !gitignore, .types = WALK_FILE, .want_stat = true};
    walk_list_t files = {0};
    if (walk_collect(dir, &wo, &files) != 0) files.n = 0;
    scan_t s = {0};
    json_t *results = json_arr();
    sb_t listing = SB_INIT;
    for (size_t f = 0; f < files.n; f++) {
        char *abs = path_join(dir, files.v[f].path), *rel = path_relative(cwd, abs);
        strvec_t paths = {0};
        strvec_push(&paths, abs);
        strvec_push(&paths, rel);
        strvec_push(&paths, path_basename(abs));
        bool relevant = false;
        for (size_t i = 0; i < ttsr_rule_count(t) && !relevant; i++)
            relevant = !ttsr_rule(t, i)->question && ttsr_rule_covers_file(ttsr_rule(t, i), &paths);
        size_t len = 0, nmatch = 0;
        char *text = NULL;
        if (!relevant) s.no_rules++;
        else text = scan_read(abs, files.v[f].size, max_bytes, &s, &len);
        s.scanned += text != NULL;
        json_t *rows = json_arr();
        sb_t lines = SB_INIT;
        for (size_t i = 0; text && i < ttsr_rule_count(t); i++) {
            const rule_t *r = ttsr_rule(t, i);
            if (r->question || !ttsr_rule_covers_file(r, &paths)) continue;
            matched_t m;
            match_details(r, text, len, ttsr_path_lang(&paths), &m);
            if (m.regex.n || m.ast.n) {
                nmatch++;
                json_t *o = json_obj();
                json_set_str(o, "name", r->name);
                json_set_str(o, "path", r->path);
                json_set(o, "matched", conditions_json(&m.regex, &m.ast));
                json_push(rows, o);
                render_detail(&lines, r, &m, true, false);
            }
            matched_free(&m);
        }
        if (nmatch) {
            s.matched_files++;
            s.matches += nmatch;
            json_t *o = json_obj();
            json_set_str(o, "filePath", rel);
            json_set(o, "matches", rows);
            json_push(results, o);
            rows = NULL;
            char *u = cli_underline(rel);
            put(&listing, cli_bold, u);
            sb_appendf(&listing, "\n%s\n", sb_cstr(&lines));
            free(u);
        }
        json_free(rows);
        sb_free(&lines);
        free(text);
        strvec_free(&paths);
        free(abs);
        free(rel);
    }
    size_t skipped = s.binary + s.large + s.unreadable + s.no_rules;
    if (json) {
        json_t *o = json_obj(), *sum = json_obj(), *sk = json_obj();
        json_set(o, "files", results);
        json_set_int(sum, "totalFiles", (int64_t)files.n);
        json_set_int(sum, "scannedFiles", (int64_t)s.scanned);
        json_set_int(sum, "matchedFiles", (int64_t)s.matched_files);
        json_set_int(sum, "totalMatches", (int64_t)s.matches);
        json_set_int(sum, "evaluatedRules", (int64_t)nrules);
        json_set_int(sum, "skippedFiles", (int64_t)skipped);
        json_set_int(sk, "binary", (int64_t)s.binary);
        json_set_int(sk, "large", (int64_t)s.large);
        json_set_int(sk, "unreadable", (int64_t)s.unreadable);
        json_set_int(sk, "noRelevantRules", (int64_t)s.no_rules);
        json_set(sum, "skipped", sk);
        json_set_bool(sum, "gitignore", gitignore);
        json_set_int(sum, "maxBytes", max_bytes);
        json_set(o, "summary", sum);
        print_json(o);
    } else {
        json_free(results);
        sb_t out = SB_INIT;
        if (!files.n) {
            putf(&out, cli_yellow, "No files found to scan in %s", dir);
            sb_append(&out, "\n");
        } else {
            put(&out, cli_bold, "TTSR scan");
            sb_append(&out, " — directory=");
            put(&out, cli_cyan, dir);
            sb_append(&out, " files=");
            putf(&out, cli_dim, "%zu", files.n);
            sb_append(&out, " scanned=");
            putf(&out, cli_dim, "%zu", s.scanned);
            sb_append(&out, " rules=");
            putf(&out, cli_dim, "%zu", nrules);
            sb_append(&out, " gitignore=");
            put(&out, cli_dim, gitignore ? "on" : "off");
            sb_append(&out, " max-bytes=");
            if (max_bytes) putf(&out, cli_dim, "%lld", (long long)max_bytes);
            else put(&out, cli_dim, "off");
            sb_append(&out, "\n");
            if (skipped) {
                putf(&out, cli_dim, "  skipped: binary=%zu large=%zu unreadable=%zu no-relevant-rules=%zu", s.binary, s.large, s.unreadable, s.no_rules);
                sb_append(&out, "\n");
            }
            if (!s.matched_files) {
                put(&out, bold_green, "No rule matches found.");
                sb_appendf(&out, " (evaluated %zu rules on %zu/%zu files)\n", nrules, s.scanned, files.n);
            } else {
                put(&out, bold_red, "Found violations/matches:");
                sb_appendf(&out, " (%zu matches across %zu files)\n", s.matches, s.matched_files);
                if (details) sb_appendf(&out, "\n%s", sb_cstr(&listing));
                else {
                    put(&out, cli_dim, "  rerun with --verbose to list matched files and conditions");
                    sb_append(&out, "\n");
                }
            }
        }
        flush(&out);
    }
    sb_free(&listing);
    walk_list_free(&files);
done:
    ttsr_free(t);
    discovery_free(&d);
    free(dir);
    free(cwd);
    return rc;
}

int cmd_ttsr(cparse_t *p) {
    const char *action = cp_arg(p, "action");
    bool json = cp_bool(p, "json");
    cli_init_runtime(NULL);
    if (str_eq(action, "test")) return run_test(p, json);
    if (str_eq(action, "scan")) return run_scan(p, json);
    return run_list(json);
}
