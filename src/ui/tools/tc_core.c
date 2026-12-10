/* tc_core.c - rendering primitives shared by the tool cards (port of omp packages/tui/src/render:
 * output-block.ts, status-line.ts, tree-list.ts, output-pane.ts, render-utils.ts; term/painters/json.ts). */
#include "ui/tools/tc.h"

#include <ctype.h>

#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/markdown.h"
#include "tui/symbols.h"

/* ---------- theme ---------- */

char *tc_fg(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s ? s : ""); }
void tc_fg_sb(sb_t *b, tui_tc_t slot, const char *s) { tui_fg(b, NULL, slot, s ? s : ""); }
char *tc_bold(const char *s) { return xasprintf("\x1b[1m%s\x1b[22m", s ? s : ""); }
const char *tc_sym(const char *key) { return tui_sym(key); }
char *tc_styled_sym(const char *key, tui_tc_t slot) { return tc_fg(slot, tui_sym(key)); }

const char *tc_spinner_frame(int frame) {
    const tui_theme_t *th = tui_theme();
    if (th && th->spinner_custom) return th->spinner[(frame < 0 ? 0 : frame) % th->nspinner];
    const char *const *frames;
    size_t n = tui_sym_spinner("status", &frames);
    return n ? frames[(size_t)(frame < 0 ? 0 : frame) % n] : "";
}

char *tc_status_icon(tc_status_t st, int spinner) {
    switch (st) {
    case TC_ST_SUCCESS: return tc_styled_sym("status.success", TUI_TC_SUCCESS);
    case TC_ST_ERROR: return tc_styled_sym("status.error", TUI_TC_ERROR);
    case TC_ST_WARNING: return tc_styled_sym("status.warning", TUI_TC_WARNING);
    case TC_ST_INFO: return tc_styled_sym("status.info", TUI_TC_ACCENT);
    case TC_ST_PENDING: return tc_styled_sym("status.pending", TUI_TC_MUTED);
    case TC_ST_RUNNING:
        if (spinner >= 0) return xstrdup(tc_spinner_frame(spinner));
        return tc_styled_sym("status.running", TUI_TC_ACCENT);
    case TC_ST_ABORTED: return tc_styled_sym("status.aborted", TUI_TC_ERROR);
    default: return xstrdup("");
    }
}

static char *flatten_nl(const char *s) {
    sb_t b = SB_INIT;
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == '\r') {
            if (p[1] == '\n') p++;
            sb_putc(&b, ' ');
        } else if (*p == '\n') sb_putc(&b, ' ');
        else sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

char *tc_status_line(const tc_status_line_t *o) {
    sb_t b = SB_INIT;
    char *icon = o->icon_override ? xstrdup(o->icon_override) : tc_status_icon(o->icon, o->spinner);
    char *title = flatten_nl(o->title);
    if (*icon) {
        sb_append(&b, icon);
        sb_putc(&b, ' ');
    }
    tc_fg_sb(&b, o->title_slot < 0 ? TUI_TC_ACCENT : (tui_tc_t)o->title_slot, title);
    if (o->description && *o->description) {
        char *d = flatten_nl(o->description);
        sb_append(&b, ": ");
        tc_fg_sb(&b, TUI_TC_MUTED, d);
        free(d);
    }
    if (o->badge) {
        char *bl = flatten_nl(o->badge);
        char *t = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), bl, tc_sym("format.bracketRight"));
        sb_putc(&b, ' ');
        tc_fg_sb(&b, o->badge_slot, t);
        free(t);
        free(bl);
    }
    sb_t m = SB_INIT;
    /* the search (grep/glob/find), lsp and goal looks join their facts with a literal ` · ` whatever the symbol preset
     * (search.ts searchHeadText, lsp.ts, goal.ts); the others take the preset's sep.dot */
    const char *t0 = o->title ? o->title : "";
    bool literal = !strcmp(t0, "Grep") || !strcmp(t0, "Glob") || !strcmp(t0, "Find") || !strcmp(t0, "LSP") || !strcmp(t0, "Goal");
    const char *sep = literal ? " \xc2\xb7 " : tc_sym("sep.dot");
    for (size_t i = 0; i < o->nmeta; i++) {
        char *f = flatten_nl(o->meta[i]);
        char *plain = tui_strip_ansi(f);
        bool blank = strspn(plain, " \t") == strlen(plain);
        free(plain);
        if (!blank) {
            if (m.len) sb_append(&m, sep);
            sb_append(&m, f);
        }
        free(f);
    }
    if (m.len) {
        sb_putc(&b, ' ');
        tc_fg_sb(&b, TUI_TC_DIM, sb_cstr(&m));
    }
    sb_free(&m);
    free(title);
    free(icon);
    return sb_detach(&b);
}

/* formatStyledPath: a path in a tool body, the directory (with its trailing separator) dim and the final
 * segment in FILE_NAME_COLOR; a trailing-slash directory keeps its slash on the name */
char *tc_styled_path(const char *path) {
    const char *p = path ? path : "";
    size_t end = strlen(p);
    while (end && (p[end - 1] == '/' || p[end - 1] == '\\')) end--;
    size_t cut = end;
    while (cut && p[cut - 1] != '/' && p[cut - 1] != '\\') cut--;
    char *name = tc_fg(TC_FILE_NAME_COLOR, p + cut);
    if (!cut) return name;
    char *d0 = xstrndup(p, cut);
    char *dir = tc_fg(TUI_TC_DIM, d0);
    char *r = xasprintf("%s%s", dir, name);
    free(dir);
    free(d0);
    free(name);
    return r;
}

/* ---------- output block ---------- */

static int norm_pad(int v) { return v < 0 ? 1 : v; }

int tc_block_content_width(int width, int pad_left, int pad_right) {
    int l = norm_pad(pad_left), r = pad_right < 0 ? l : pad_right;
    return MAX(1, width - 2 - l - r);
}

static tui_tc_t state_bg(tc_state_t st) {
    return st == TC_STATE_SUCCESS ? TUI_TC_TOOL_SUCCESS_BG : st == TC_STATE_ERROR ? TUI_TC_TOOL_ERROR_BG : TUI_TC_TOOL_PENDING_BG;
}

/* bg wrapper that survives nested resets (\e[0m, \e[m, \e[49m) */
static char *apply_bg(const char *text, const char *bg) {
    sb_t b = SB_INIT;
    sb_append(&b, bg);
    for (const char *p = text; *p;) {
        if (str_starts(p, "\x1b[0m") || str_starts(p, "\x1b[m") || str_starts(p, "\x1b[49m")) {
            size_t n = p[2] == 'm' ? 3 : p[2] == '0' ? 4 : 5;
            sb_appendn(&b, p, n);
            sb_append(&b, bg);
            p += n;
            continue;
        }
        sb_putc(&b, *p++);
    }
    sb_append(&b, "\x1b[49m");
    return sb_detach(&b);
}

static char *trim_end_ws(const char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    return xstrndup(s, n);
}

char *tc_trim_end(const char *s) { return trim_end_ws(s ? s : ""); }

static char *rep(const char *s, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) sb_append(&b, s);
    return sb_detach(&b);
}

static char *pad_to(const char *text, int width) {
    int w = tui_visible_width(text);
    if (w == width) return xstrdup(text);
    char *fitted = w < width ? NULL : tui_truncate_to_width(text, width, NULL);
    sb_t b = SB_INIT;
    sb_append(&b, fitted ? fitted : text);
    int drift = width - tui_visible_width(sb_cstr(&b));
    if (drift > 0) tui_sb_spaces(&b, drift);
    free(fitted);
    return sb_detach(&b);
}

typedef struct {
    int kind; /* 0 bar, 1 bottom, 2 content */
    const char *lc, *rc;
    const char *label, *meta;
    char *inner;
} brow_t;

void tc_output_block(const tc_block_t *o, strvec_t *out) {
    const char *h = tc_sym("boxRound.horizontal"), *v = tc_sym("boxRound.vertical");
    int line_width = MAX(0, o->width);
    tui_tc_t border_slot = o->border_slot >= 0 ? (tui_tc_t)o->border_slot
                           : o->state == TC_STATE_ERROR                     ? TUI_TC_ERROR
                           : o->state == TC_STATE_WARNING                   ? TUI_TC_WARNING
                           : o->state == TC_STATE_RUNNING || o->state == TC_STATE_PENDING ? TUI_TC_ACCENT
                                                                                           : TUI_TC_DIM;
    const char *bg = NULL;
    if (o->state != TC_STATE_NONE && !o->no_bg) bg = tui_bg_seq(NULL, state_bg(o->state));
    int pl = norm_pad(o->pad_left), pr = o->pad_right < 0 ? pl : o->pad_right;
    int vw = tui_visible_width(v);
    int content_width = MAX(0, line_width - vw - pl - pr - vw);
    char *cap = rep(h, 3);

    VEC(brow_t) rows = {0};
    vec_push(&rows, ((brow_t){0, tc_sym("boxRound.topLeft"), tc_sym("boxRound.topRight"), o->header, o->header_meta, NULL}));
    tc_section_t empty = {0};
    size_t nsec = o->nsections ? o->nsections : 1;
    for (size_t si = 0; si < nsec; si++) {
        const tc_section_t *s = o->nsections ? &o->sections[si] : &empty;
        if (s->label && *s->label)
            vec_push(&rows, ((brow_t){0, tc_sym("boxSharp.teeRight"), tc_sym("boxSharp.teeLeft"), s->label, NULL, NULL}));
        else if (s->separator && si > 0)
            vec_push(&rows, ((brow_t){0, tc_sym("boxSharp.teeRight"), tc_sym("boxSharp.teeLeft"), NULL, NULL, NULL}));
        for (size_t li = 0; li < s->lines.n; li++) {
            strvec_t parts = str_split(s->lines.v[li], "\n");
            for (size_t pi = 0; pi < parts.n; pi++) {
                char *t = trim_end_ws(parts.v[pi]);
                strvec_t wl = {0};
                tui_wrap_text_with_ansi(t, MAX(1, content_width), &wl);
                for (size_t k = 0; k < wl.n; k++) {
                    sb_t ib = SB_INIT;
                    sb_append(&ib, wl.v[k]);
                    tui_sb_spaces(&ib, MAX(0, content_width - tui_visible_width(wl.v[k])));
                    vec_push(&rows, ((brow_t){2, NULL, NULL, NULL, NULL, sb_detach(&ib)}));
                }
                strvec_free(&wl);
                free(t);
            }
            strvec_free(&parts);
        }
    }
    const char *fm = o->footer_meta;
    bool fits = true;
    if (fm) {
        char *probe = xasprintf(" %s ", fm);
        char *corner = xasprintf("%s%s", tc_sym("boxRound.bottomLeft"), cap);
        fits = tui_visible_width(probe) <= line_width - tui_visible_width(corner) - tui_visible_width(tc_sym("boxRound.bottomRight"));
        free(corner);
        free(probe);
        if (!fits) {
            strvec_t wl = {0};
            tui_wrap_text_with_ansi(fm, MAX(1, content_width), &wl);
            for (size_t k = 0; k < wl.n; k++) {
                sb_t ib = SB_INIT;
                sb_append(&ib, wl.v[k]);
                tui_sb_spaces(&ib, MAX(0, content_width - tui_visible_width(wl.v[k])));
                vec_push(&rows, ((brow_t){2, NULL, NULL, NULL, NULL, sb_detach(&ib)}));
            }
            strvec_free(&wl);
        }
    }
    vec_push(&rows, ((brow_t){1, tc_sym("boxRound.bottomLeft"), tc_sym("boxRound.bottomRight"), NULL, fits ? fm : NULL, NULL}));

    bool clip = line_width < MAX(tui_visible_width(cap) + 2, pl + pr + 2);
    for (size_t r = 0; r < rows.n; r++) {
        brow_t *row = &rows.v[r];
        sb_t b = SB_INIT;
        if (row->kind == 2) {
            tc_fg_sb(&b, border_slot, v);
            tui_sb_spaces(&b, pl);
            sb_append(&b, row->inner);
            tui_sb_spaces(&b, pr);
            tc_fg_sb(&b, border_slot, v);
        } else {
            char *left = xasprintf("%s%s", row->lc, cap);
            sb_t lab = SB_INIT;
            if (row->label && *row->label) sb_append(&lab, row->label);
            if (row->meta && *row->meta) {
                if (lab.len) sb_append(&lab, tc_sym("sep.dot"));
                sb_append(&lab, row->meta);
            }
            if (line_width <= 0) {
                tc_fg_sb(&b, border_slot, left);
                tc_fg_sb(&b, border_slot, row->rc);
            } else if (!lab.len) {
                int fill = MAX(0, line_width - tui_visible_width(left) - tui_visible_width(row->rc));
                char *f = rep(h, fill);
                tc_fg_sb(&b, border_slot, left);
                tc_fg_sb(&b, border_slot, f);
                tc_fg_sb(&b, border_slot, row->rc);
                free(f);
            } else {
                char *raw = xasprintf(" %s ", sb_cstr(&lab));
                int lw = tui_visible_width(left), rw = tui_visible_width(row->rc);
                int maxl = MAX(0, line_width - lw - rw);
                char *trimmed = tui_truncate_to_width(raw, maxl, NULL);
                int fill = MAX(0, line_width - lw - tui_visible_width(trimmed) - rw);
                char *f = rep(h, fill);
                tc_fg_sb(&b, border_slot, left);
                sb_append(&b, trimmed);
                tc_fg_sb(&b, border_slot, f);
                tc_fg_sb(&b, border_slot, row->rc);
                free(f);
                free(trimmed);
                free(raw);
            }
            sb_free(&lab);
            free(left);
        }
        char *line = sb_detach(&b);
        if (clip) {
            char *t = tui_truncate_to_width(line, line_width, "");
            free(line);
            line = t;
        }
        char *padded = pad_to(line, line_width);
        free(line);
        if (bg) {
            char *wb = apply_bg(padded, bg);
            free(padded);
            padded = wb;
        }
        strvec_push_own(out, padded);
        free(row->inner);
    }
    vec_free(&rows);
    free(cap);
}

/* ---------- text helpers ---------- */

void tc_split_lines(const char *s, strvec_t *out) {
    strvec_t p = str_split(s ? s : "", "\n");
    for (size_t i = 0; i < p.n; i++) {
        size_t n = strlen(p.v[i]);
        if (n && p.v[i][n - 1] == '\r') p.v[i][n - 1] = 0;
        strvec_push_own(out, p.v[i]);
        p.v[i] = NULL;
    }
    vec_free(&p);
}

char *tc_replace_tabs(const char *s) { return tui_replace_tabs(s ? s : ""); }

char *tc_sanitize_line(const char *s) {
    const char *cr = strrchr(s, '\r');
    const char *start = cr ? cr + 1 : s;
    sb_t b = SB_INIT;
    for (const char *p = start; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\t') sb_append(&b, "   ");
        else if (c < 0x20 && c != 0x1b) continue;
        else sb_putc(&b, (char)c);
    }
    return sb_detach(&b);
}

char *tc_shorten_path(const char *p) {
    if (!p) return xstrdup("");
    const char *home = home_dir();
    size_t hl = home ? strlen(home) : 0;
    if (hl > 1 && !strncmp(p, home, hl) && (p[hl] == '/' || p[hl] == 0)) return xasprintf("~%s", p + hl);
    return xstrdup(p);
}

/* shortenEmbeddedPaths (approximation): the home directory inside free text, where it starts a path (at the start,
 * after whitespace or opening punctuation, and followed by a separator, the end, whitespace or closing punctuation),
 * shown as `~` */
char *tc_shorten_embedded_paths(const char *text) {
    const char *home = home_dir();
    size_t hl = home ? strlen(home) : 0;
    while (hl > 1 && home[hl - 1] == '/') hl--;
    if (!text || hl <= 1) return xstrdup(text ? text : "");
    sb_t b = SB_INIT;
    for (const char *p = text; *p;) {
        bool lead = p == text || isspace((unsigned char)p[-1]) || strchr("(\"'`[=", p[-1]);
        if (lead && !strncmp(p, home, hl) && (!p[hl] || p[hl] == '/' || isspace((unsigned char)p[hl]) || strchr(")\"'`,.;:]", p[hl]))) {
            sb_putc(&b, '~');
            p += hl;
            continue;
        }
        sb_putc(&b, *p++);
    }
    return sb_detach(&b);
}

char *tc_rel_path(const char *p, const char *cwd) {
    if (!p) return xstrdup("");
    if (cwd && path_is_absolute(p)) {
        size_t cl = strlen(cwd);
        if (!strncmp(p, cwd, cl) && p[cl] == '/') return xstrdup(p + cl + 1);
        if (!strcmp(p, cwd)) return xstrdup(".");
    }
    return tc_shorten_path(p);
}

static const struct {
    const char *ext, *lang;
} EXT_LANG[] = {
    {"ts", "typescript"}, {"cts", "typescript"}, {"mts", "typescript"}, {"tsx", "tsx"}, {"js", "javascript"},
    {"jsx", "javascript"}, {"mjs", "javascript"}, {"cjs", "javascript"}, {"rs", "rust"}, {"go", "go"}, {"c", "c"},
    {"h", "c"}, {"cpp", "cpp"}, {"cc", "cpp"}, {"cxx", "cpp"}, {"hh", "cpp"}, {"hpp", "cpp"}, {"hxx", "cpp"},
    {"cu", "cpp"}, {"cuh", "cpp"}, {"ino", "cpp"}, {"zig", "zig"}, {"py", "python"}, {"pyi", "python"},
    {"rb", "ruby"}, {"rbw", "ruby"}, {"gemspec", "ruby"}, {"erb", "erb"}, {"lua", "lua"}, {"sh", "bash"}, {"bash", "bash"},
    {"zsh", "bash"}, {"ksh", "bash"}, {"bats", "bash"}, {"tmux", "bash"}, {"cgi", "bash"}, {"fcgi", "bash"},
    {"command", "bash"}, {"tool", "bash"}, {"fish", "fish"}, {"pl", "perl"}, {"pm", "perl"}, {"perl", "perl"},
    {"php", "php"}, {"java", "java"}, {"kt", "kotlin"}, {"ktm", "kotlin"}, {"kts", "kotlin"}, {"scala", "scala"},
    {"sc", "scala"}, {"sbt", "scala"}, {"groovy", "groovy"}, {"clj", "clojure"}, {"cljc", "clojure"},
    {"cljs", "clojure"}, {"edn", "clojure"}, {"el", "emacs-lisp"}, {"cs", "csharp"}, {"fs", "fsharp"}, {"vb", "vb"},
    {"html", "html"}, {"htm", "html"}, {"xhtml", "html"}, {"css", "css"}, {"scss", "scss"}, {"sass", "sass"},
    {"less", "less"}, {"vue", "vue"}, {"svelte", "svelte"}, {"astro", "astro"}, {"json", "json"},
    {"jsonc", "jsonc"}, {"yaml", "yaml"}, {"yml", "yaml"}, {"toml", "toml"}, {"xml", "xml"}, {"xsl", "xml"},
    {"xslt", "xml"}, {"svg", "xml"}, {"plist", "xml"}, {"ini", "ini"}, {"md", "markdown"}, {"markdown", "markdown"},
    {"mdx", "markdown"}, {"mdc", "markdown"}, {"mkd", "markdown"}, {"mdown", "markdown"},
    {"rst", "restructuredtext"}, {"adoc", "asciidoc"}, {"tex", "latex"}, {"sql", "sql"}, {"graphql", "graphql"},
    {"gql", "graphql"}, {"proto", "protobuf"}, {"dockerfile", "dockerfile"}, {"containerfile", "dockerfile"},
    {"tf", "hcl"}, {"hcl", "hcl"}, {"tfvars", "hcl"}, {"nix", "nix"}, {"ex", "elixir"}, {"exs", "elixir"},
    {"erl", "erlang"}, {"hrl", "erlang"}, {"hs", "haskell"}, {"ml", "ocaml"}, {"mli", "ocaml"}, {"swift", "swift"},
    {"r", "r"}, {"jl", "julia"}, {"dart", "dart"}, {"elm", "elm"}, {"v", "verilog"}, {"nim", "nim"},
    {"cr", "crystal"}, {"d", "d"}, {"pas", "pascal"}, {"pp", "pascal"}, {"lisp", "lisp"}, {"lsp", "lisp"},
    {"rkt", "racket"}, {"scm", "scheme"}, {"ps1", "powershell"}, {"psm1", "powershell"}, {"bat", "bat"},
    {"cmd", "bat"}, {"tla", "tlaplus"}, {"tlaplus", "tlaplus"}, {"m", "objc"}, {"mm", "objc"}, {"sol", "solidity"},
    {"odin", "odin"}, {"star", "starlark"}, {"bzl", "starlark"}, {"sv", "verilog"}, {"svh", "verilog"},
    {"vh", "verilog"}, {"vim", "vim"}, {"ipynb", "ipynb"}, {"hbs", "handlebars"}, {"hsb", "handlebars"},
    {"handlebars", "handlebars"}, {"diff", "diff"}, {"patch", "diff"}, {"makefile", "make"}, {"mk", "make"},
    {"mak", "make"}, {"cmake", "cmake"}, {"justfile", "just"}, {"txt", "text"}, {"text", "text"}, {"log", "log"},
    {"csv", "csv"}, {"tsv", "tsv"}, {"cfg", "conf"}, {"conf", "conf"}, {"config", "conf"}, {"properties", "conf"},
    {"env", "env"}, {"gitignore", "conf"}, {"gitattributes", "conf"}, {"gitmodules", "conf"},
    {"editorconfig", "conf"}, {"npmrc", "conf"}, {"prettierrc", "conf"}, {"eslintrc", "conf"},
    {"prettierignore", "conf"}, {"eslintignore", "conf"},
};

const char *tc_lang_from_path(const char *p) {
    if (!p || !*p) return NULL;
    const char *slash = strrchr(p, '/');
    const char *base = slash ? slash + 1 : p;
    char *lb = str_lower(base);
    const char *special = NULL;
    if (str_starts(lb, ".env.")) special = "env";
    else if (!strcmp(lb, "dockerfile") || str_starts(lb, "dockerfile.") || !strcmp(lb, "containerfile")) special = "dockerfile";
    else if (!strcmp(lb, ".emacs")) special = "emacs-lisp";
    else if (!strcmp(lb, "justfile")) special = "just";
    else if (!strcmp(lb, "cmakelists.txt")) special = "cmake";
    free(lb);
    if (special) return special;
    const char *dot = strrchr(p, '.');
    char *key = str_lower(dot ? dot + 1 : p);
    const char *res = NULL;
    for (size_t i = 0; i < ARRAY_LEN(EXT_LANG); i++)
        if (!strcmp(EXT_LANG[i].ext, key)) {
            res = EXT_LANG[i].lang;
            break;
        }
    free(key);
    return res;
}

static const struct {
    const char *k, *sym;
} LANG_ICON[] = {
    {"typescript", "lang.typescript"}, {"ts", "lang.typescript"}, {"tsx", "lang.typescript"},
    {"javascript", "lang.javascript"}, {"js", "lang.javascript"}, {"jsx", "lang.javascript"},
    {"mjs", "lang.javascript"}, {"cjs", "lang.javascript"}, {"python", "lang.python"}, {"py", "lang.python"},
    {"rust", "lang.rust"}, {"rs", "lang.rust"}, {"go", "lang.go"}, {"java", "lang.java"}, {"c", "lang.c"},
    {"cpp", "lang.cpp"}, {"c++", "lang.cpp"}, {"cc", "lang.cpp"}, {"cxx", "lang.cpp"}, {"csharp", "lang.csharp"},
    {"cs", "lang.csharp"}, {"ruby", "lang.ruby"}, {"rb", "lang.ruby"}, {"julia", "lang.julia"}, {"jl", "lang.julia"},
    {"php", "lang.php"}, {"swift", "lang.swift"}, {"kotlin", "lang.kotlin"}, {"kt", "lang.kotlin"},
    {"bash", "lang.shell"}, {"sh", "lang.shell"}, {"zsh", "lang.shell"}, {"fish", "lang.shell"},
    {"powershell", "lang.shell"}, {"just", "lang.shell"}, {"shell", "lang.shell"}, {"html", "lang.html"},
    {"htm", "lang.html"}, {"astro", "lang.html"}, {"vue", "lang.html"}, {"svelte", "lang.html"}, {"css", "lang.css"},
    {"scss", "lang.css"}, {"sass", "lang.css"}, {"less", "lang.css"}, {"json", "lang.json"}, {"yaml", "lang.yaml"},
    {"yml", "lang.yaml"}, {"markdown", "lang.markdown"}, {"md", "lang.markdown"}, {"sql", "lang.sql"},
    {"dockerfile", "lang.docker"}, {"docker", "lang.docker"}, {"lua", "lang.lua"}, {"text", "lang.text"},
    {"txt", "lang.text"}, {"plain", "lang.text"}, {"log", "lang.log"}, {"env", "lang.env"}, {"dotenv", "lang.env"},
    {"toml", "lang.toml"}, {"xml", "lang.xml"}, {"ini", "lang.ini"}, {"conf", "lang.conf"}, {"cfg", "lang.conf"},
    {"config", "lang.conf"}, {"properties", "lang.conf"}, {"csv", "lang.csv"}, {"tsv", "lang.tsv"},
    {"image", "lang.image"}, {"img", "lang.image"}, {"png", "lang.image"}, {"jpg", "lang.image"},
    {"jpeg", "lang.image"}, {"gif", "lang.image"}, {"webp", "lang.image"}, {"svg", "lang.image"},
    {"ico", "lang.image"}, {"bmp", "lang.image"}, {"tiff", "lang.image"}, {"pdf", "lang.pdf"},
    {"zip", "lang.archive"}, {"tar", "lang.archive"}, {"gz", "lang.archive"}, {"tgz", "lang.archive"},
    {"bz2", "lang.archive"}, {"xz", "lang.archive"}, {"7z", "lang.archive"}, {"exe", "lang.binary"},
    {"dll", "lang.binary"}, {"so", "lang.binary"}, {"dylib", "lang.binary"}, {"wasm", "lang.binary"},
    {"bin", "lang.binary"},
};

const char *tc_lang_icon(const char *lang) {
    if (!lang) return tc_sym("lang.default");
    char *l = str_lower(lang);
    const char *res = NULL;
    for (size_t i = 0; i < ARRAY_LEN(LANG_ICON); i++)
        if (!strcmp(LANG_ICON[i].k, l)) {
            res = tc_sym(LANG_ICON[i].sym);
            break;
        }
    free(l);
    return res ? res : tc_sym("lang.default");
}

void tc_highlight(const char *code, const char *lang, strvec_t *out) {
    if (lang && strcmp(lang, "text") && strcmp(lang, "diff") && tui_highlight_supported(lang)) {
        size_t before = out->n, want = 1;
        for (const char *p = code ? code : ""; *p; p++) want += *p == '\n';
        tui_highlight_code(code, lang, NULL, out);
        while (out->n - before < want) strvec_push(out, ""); /* a trailing newline keeps its empty last line */
        return;
    }
    tc_split_lines(code, out);
}

char *tc_pluralize(const char *label, int64_t n) {
    if (n == 1) return xstrdup(label);
    size_t l = strlen(label);
    if ((l >= 2 && (!strcmp(label + l - 2, "ch") || !strcmp(label + l - 2, "sh"))) ||
        (l >= 1 && strchr("sxzSXZ", label[l - 1])))
        return xasprintf("%ses", label);
    if (l >= 2 && (label[l - 1] == 'y' || label[l - 1] == 'Y') && !strchr("aeiouAEIOU", label[l - 2]))
        return xasprintf("%.*sies", (int)(l - 1), label);
    return xasprintf("%ss", label);
}

char *tc_format_count(const char *label, int64_t n) {
    char *p = tc_pluralize(label, n);
    char *r = xasprintf("%lld %s", (long long)n, p);
    free(p);
    return r;
}

static char *trim1(double v) {
    char *s = xasprintf("%.1f", v);
    size_t n = strlen(s);
    if (n > 2 && !strcmp(s + n - 2, ".0")) s[n - 2] = 0;
    return s;
}

char *tc_format_number(double n) {
    const char *suf;
    double d;
    if (n < 1e3) {
        if (n == (double)(int64_t)n) return xasprintf("%lld", (long long)n);
        return xasprintf("%g", n);
    }
    if (n < 1e6) d = 1e3, suf = "K";
    else if (n < 1e9) d = 1e6, suf = "M";
    else d = 1e9, suf = "B";
    if (n < d * 10) {
        char *t = trim1(n / d);
        char *r = xasprintf("%s%s", t, suf);
        free(t);
        return r;
    }
    return xasprintf("%.0f%s", (double)(int64_t)(n / d + 0.5), suf);
}

char *tc_italic(const char *s) { return xasprintf("%s%s%s", tui_em_on(), s ? s : "", tui_em_off()); }

char *tc_format_duration(int64_t ms) {
    const int64_t SEC = 1000, MIN = 60 * SEC, HOUR = 60 * MIN, DAY = 24 * HOUR;
    if (ms <= 0) return xstrdup("0ms");
    if (ms < SEC) return xasprintf("%lldms", (long long)ms);
    if (ms < MIN) {
        int64_t tenths = (ms + 50) / 100;
        return tenths < 600 ? xasprintf("%lld.%llds", (long long)(tenths / 10), (long long)(tenths % 10)) : xstrdup("1m");
    }
    if (ms < HOUR) {
        int64_t m = ms / MIN, s = (ms % MIN) / SEC;
        return s > 0 ? xasprintf("%lldm%llds", (long long)m, (long long)s) : xasprintf("%lldm", (long long)m);
    }
    if (ms < DAY) {
        int64_t hh = ms / HOUR, m = (ms % HOUR) / MIN;
        return m > 0 ? xasprintf("%lldh%lldm", (long long)hh, (long long)m) : xasprintf("%lldh", (long long)hh);
    }
    int64_t d = ms / DAY, hh = (ms % DAY) / HOUR;
    return hh > 0 ? xasprintf("%lldd%lldh", (long long)d, (long long)hh) : xasprintf("%lldd", (long long)d);
}

char *(*tc_expand_key_fn)(void);

/* expandKeyLabel: the key bound to app.tools.expand in the symbol preset (the host sets tc_expand_key_fn) */
char *tc_expand_key(void) { return tc_expand_key_fn ? tc_expand_key_fn() : xstrdup("Ctrl+O"); }

char *tc_expand_hint(void) {
    char *k = tc_expand_key();
    char *t = xasprintf("%s%s: Expand%s", tc_sym("format.bracketLeft"), k, tc_sym("format.bracketRight"));
    free(k);
    char *r = tc_fg(TUI_TC_DIM, t);
    free(t);
    return r;
}

char *tc_more_items(int64_t n, const char *item) {
    char *p = tc_pluralize(item, n);
    char *r = xasprintf("\xe2\x80\xa6 %lld more %s", (long long)n, p);
    free(p);
    return r;
}

int tc_preview_window_rows(int term_rows) {
    int rows = term_rows > 0 ? term_rows : 30;
    return MAX(6, rows - 20);
}

void tc_cap_preview(strvec_t *lines, bool expanded, int max) {
    if (expanded || (int)lines->n <= max) return;
    size_t keep = max <= 1 ? 0 : (size_t)(max - 1);
    size_t hidden = lines->n - keep;
    char *pl = tc_pluralize("line", (int64_t)hidden);
    char *hint = tc_expand_hint();
    char *marker = xasprintf("\xe2\x80\xa6 %zu earlier %s %s", hidden, pl, hint);
    /* the hint is already styled: dim the label part only, as omp wraps both in dim */
    char *label = xasprintf("\xe2\x80\xa6 %zu earlier %s ", hidden, pl);
    char *lab_dim = tc_fg(TUI_TC_DIM, label);
    strvec_t nv = {0};
    strvec_push_own(&nv, xasprintf("%s%s", lab_dim, hint));
    for (size_t i = hidden; i < lines->n; i++) {
        strvec_push_own(&nv, lines->v[i]);
        lines->v[i] = NULL;
    }
    strvec_free(lines);
    *lines = nv;
    free(lab_dim);
    free(label);
    free(marker);
    free(hint);
    free(pl);
}

void tc_output_pane(const tc_pane_t *p, strvec_t *out) {
    strvec_t styled = {0};
    for (size_t i = 0; i < p->lines->n; i++)
        strvec_push_own(&styled, p->style_plain ? xstrdup(p->lines->v[i]) : tc_fg(p->style, p->lines->v[i]));
    int limit = p->expanded ? (p->expanded_max > 0 ? p->expanded_max : -1) : p->collapsed_max;
    strvec_t visible = {0};
    size_t hidden = 0;
    if (limit >= 0) {
        if (limit == 0) {
            hidden = styled.n;
        } else if (p->visual) {
            strvec_t vis = {0};
            for (size_t i = 0; i < styled.n; i++) tui_wrap_text_with_ansi(styled.v[i], MAX(1, p->width), &vis);
            if (styled.n == 0) vis.n = 0;
            if ((int)vis.n > limit) {
                size_t start = p->tail ? vis.n - (size_t)limit : 0;
                for (size_t i = start; i < start + (size_t)limit; i++) strvec_push(&visible, vis.v[i]);
                hidden = vis.n - (size_t)limit;
            } else {
                for (size_t i = 0; i < vis.n; i++) strvec_push(&visible, vis.v[i]);
            }
            strvec_free(&vis);
        } else if ((int)styled.n > limit) {
            hidden = styled.n - (size_t)limit;
            size_t start = p->tail ? hidden : 0;
            for (size_t i = start; i < start + (size_t)limit; i++) strvec_push(&visible, styled.v[i]);
        } else {
            for (size_t i = 0; i < styled.n; i++) strvec_push(&visible, styled.v[i]);
        }
    } else {
        for (size_t i = 0; i < styled.n; i++) strvec_push(&visible, styled.v[i]);
    }
    if (hidden > 0) {
        char *label = p->tail ? xasprintf("\xe2\x80\xa6 (%zu earlier lines, showing %zu of %zu)", hidden, visible.n, hidden + visible.n)
                              : xasprintf("\xe2\x80\xa6 %zu more line%s", hidden, hidden == 1 ? "" : "s");
        sb_t m = SB_INIT;
        sb_append(&m, label);
        if (!p->expanded) {
            char *k = tc_expand_key();
            char *t = xasprintf(" %s%s: Expand%s", tc_sym("format.bracketLeft"), k, tc_sym("format.bracketRight"));
            sb_append(&m, t);
            free(t);
            free(k);
        }
        char *marker = tc_fg(TUI_TC_DIM, sb_cstr(&m));
        sb_free(&m);
        free(label);
        if (p->tail) strvec_push_own(out, marker);
        for (size_t i = 0; i < visible.n; i++) strvec_push(out, visible.v[i]);
        if (!p->tail) strvec_push_own(out, marker);
    } else {
        for (size_t i = 0; i < visible.n; i++) strvec_push(out, visible.v[i]);
        if (!p->expanded && p->hint_when_uncapped) strvec_push_own(out, tc_expand_hint());
    }
    strvec_free(&visible);
    strvec_free(&styled);
}

static size_t count_rows(const char *s) {
    size_t n = 1;
    for (; *s; s++) n += *s == '\n';
    return n;
}

void tc_tree_list(const strvec_t *items, bool expanded, int max_collapsed, const char *item_type, strvec_t *out) {
    tc_tree_list_ex(items, expanded, max_collapsed, -1, item_type, out);
}

void tc_tree_list_ex(const strvec_t *items, bool expanded, int max_collapsed, int max_lines, const char *item_type, strvec_t *out) {
    size_t shown = expanded ? items->n : MIN(items->n, (size_t)MAX(0, max_collapsed));
    size_t fitted = 0;
    if (!expanded && max_lines >= 0) {
        size_t fit = 0;
        for (size_t i = 0; i < shown; i++) {
            size_t cnt = count_rows(items->v[i]);
            size_t reserve = items->n - (i + 1) > 0 ? 1 : 0;
            if (fitted + cnt + reserve > (size_t)max_lines) break;
            fitted += cnt;
            fit = i + 1;
        }
        shown = fit;
    }
    size_t remaining = items->n - shown;
    bool summary = !expanded && remaining > 0 && (max_lines < 0 || fitted < (size_t)max_lines);
    char *vert = tc_fg(TUI_TC_DIM, tc_sym("tree.vertical"));
    for (size_t i = 0; i < shown; i++) {
        bool last = !summary && i + 1 == shown;
        char *conn = tc_fg(TUI_TC_DIM, last ? tc_sym("tree.last") : tc_sym("tree.branch"));
        strvec_t body = {0};
        tc_split_lines(items->v[i], &body);
        for (size_t k = 0; k < body.n; k++) {
            char *t = tc_replace_tabs(body.v[k]);
            if (k == 0) strvec_push_own(out, xasprintf("%s %s", conn, t));
            else strvec_push_own(out, xasprintf("%s%s", last ? "   " : vert, last ? t : ""));
            if (k > 0 && !last) {
                char *prev = out->v[out->n - 1];
                out->v[out->n - 1] = xasprintf("%s  %s", prev, t);
                free(prev);
            }
            free(t);
        }
        strvec_free(&body);
        free(conn);
    }
    if (summary) {
        char *conn = tc_fg(TUI_TC_DIM, tc_sym("tree.last"));
        char *m = tc_more_items((int64_t)remaining, item_type);
        char *mm = tc_fg(TUI_TC_MUTED, m);
        strvec_push_own(out, xasprintf("%s %s", conn, mm));
        free(mm);
        free(m);
        free(conn);
    }
    free(vert);
}

void tc_tree_list_summary(const strvec_t *items, const char *summary, strvec_t *out) {
    strvec_t rows = {0};
    tc_tree_list(items, true, 0, "item", &rows);
    if (summary) {
        /* the last item keeps a branch: it isn't last any more */
        strvec_free(&rows);
        strvec_t all = {0};
        for (size_t i = 0; i < items->n; i++) strvec_push(&all, items->v[i]);
        strvec_push_own(&all, tc_fg(TUI_TC_MUTED, summary));
        tc_tree_list(&all, true, 0, "item", out);
        strvec_free(&all);
        return;
    }
    for (size_t i = 0; i < rows.n; i++) strvec_push(out, rows.v[i]);
    strvec_free(&rows);
}

void tc_fit_headered(const char *header, strvec_t *rows, int width, strvec_t *out) {
    tui_wrap_text_with_ansi(header, MAX(1, width), out);
    for (size_t i = 0; i < rows->n; i++) strvec_push_own(out, tui_truncate_to_width(rows->v[i], width, ""));
}

static char *sanitize_error_text(const char *msg) {
    const char *m = msg ? msg : "";
    if (str_starts(m, "Error:")) {
        m += 6;
        while (*m == ' ' || *m == '\t' || *m == '\n') m++;
    }
    char *t = str_trim(m);
    if (!*t) {
        free(t);
        return xstrdup("Unknown error");
    }
    char *tr = tui_truncate_to_width(t, 110, NULL);
    char *r = tc_replace_tabs(tr);
    free(tr);
    free(t);
    return r;
}

/* standaloneErrorRows (find, glob): exactly one `Error:` prefix, the whole message (the rows wrap) */
char *tc_error_message(const char *msg) {
    char *plain = tui_strip_ansi(msg ? msg : ""); /* sanitizeText: escapes and controls go, line breaks stay */
    sb_t sb = SB_INIT;
    for (const char *p = plain; *p; p++)
        if ((unsigned char)*p >= 0x20 || *p == '\n' || *p == '\t') sb_putc(&sb, *p);
    free(plain);
    char *san = sb_detach(&sb);
    char *rt = tc_replace_tabs(san);
    char *tr = str_trim(rt);
    const char *m = tr;
    while (str_starts(m, "Error:")) {
        m += 6;
        while (isspace((unsigned char)*m)) m++;
    }
    char *s = xstrdup(*m ? m : "Unknown error");
    free(tr);
    free(rt);
    free(san);
    char *icon = tc_styled_sym("status.error", TUI_TC_ERROR);
    char *t = xasprintf("Error: %s", s);
    char *e = tc_fg(TUI_TC_ERROR, t);
    char *r = xasprintf("%s %s", icon, e);
    free(e);
    free(t);
    free(icon);
    free(s);
    return r;
}

char *tc_error_detail(const char *msg) {
    char *s = sanitize_error_text(msg);
    char *e = tc_fg(TUI_TC_ERROR, s);
    char *r = xasprintf("  %s", e);
    free(e);
    free(s);
    return r;
}

char *tc_empty_message(const char *msg) {
    char *icon = tc_styled_sym("status.warning", TUI_TC_WARNING);
    char *m = tc_fg(TUI_TC_MUTED, msg);
    char *r = xasprintf("%s %s", icon, m);
    free(m);
    free(icon);
    return r;
}

char *tc_text_of(const json_t *content) {
    json_t *blk;
    if (!json_is_arr(content)) return xstrdup("");
    json_arr_foreach(content, i, blk) {
        if (str_eq(json_get_str(blk, "type"), "text")) return xstrdup(json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
    }
    return xstrdup("");
}

void tc_push_wrapped(strvec_t *out, const char *s, int width) { tui_wrap_text_with_ansi(s, MAX(1, width), out); }

/* ---------- JSON args (formatArgsInline) ---------- */

static bool is_meta_key(const char *k) { return !strcmp(k, "i") || !strcmp(k, "__partialJson"); }

/* formatScalar: quoted/escaped strings, `[N items]`, `{N keys}` */
static char *format_scalar(const json_t *v, int max) {
    if (!v || json_is_null(v)) return xstrdup("null");
    if (json_is_bool(v) || json_is_num(v)) return json_dump(v, 0);
    if (json_is_str(v)) {
        char *a = str_replace(json_sv(v), "\n", "\\n");
        char *b2 = str_replace(a, "\t", "\\t");
        char *t = tui_truncate_to_width(b2, MAX(0, max), NULL);
        char *r = xasprintf("\"%s\"", t);
        free(t);
        free(b2);
        free(a);
        return r;
    }
    if (json_is_arr(v)) return xasprintf("[%zu items]", json_len(v));
    return xasprintf("{%zu keys}", json_len(v));
}

char *tc_json_inline(const json_t *args, int max_width) {
    if (!json_is_obj(args)) return xstrdup("");
    strvec_t keys = {0};
    const char *k;
    json_t *v;
    json_obj_foreach(args, i, k, v) {
        if (!is_meta_key(k)) strvec_push(&keys, k);
    }
    sb_t res = SB_INIT;
    int width = 0;
    for (size_t ki = 0; ki < keys.n; ki++) {
        const char *key = keys.v[ki];
        const char *sep = width > 0 ? ", " : "";
        int sepw = width > 0 ? 2 : 0;
        int current = width + sepw;
        int cap = max_width - current - 1;
        if (cap <= 0) {
            sb_append(&res, "\xe2\x80\xa6");
            break;
        }
        int tail = 0;
        for (size_t j = ki + 1; j < keys.n; j++) tail += 2 + tui_visible_width(keys.v[j]) + 1 + 4;
        int piece_budget = MIN(cap, max_width - current - tail);
        int vmax = MAX(1, piece_budget - tui_visible_width(key) - 3);
        char *vs = format_scalar(json_get(args, key), vmax);
        char *piece = xasprintf("%s=%s", key, vs);
        int pw = tui_visible_width(piece);
        if (pw > piece_budget) {
            char *t = tui_truncate_to_width(piece, cap, NULL);
            sb_append(&res, sep);
            sb_append(&res, t);
            free(t);
            free(piece);
            free(vs);
            break;
        }
        sb_append(&res, sep);
        sb_append(&res, piece);
        width = current + pw;
        free(piece);
        free(vs);
    }
    strvec_free(&keys);
    return sb_detach(&res);
}

/* ---------- JSON trees (packages/tui/src/term/painters/json.ts jsonLines / jsonRows, omp 49a85ef0f8) ----------
 * The root's entries are bullets (`└ • key: value`, then `  • key: value`); a scalar root is one hooked row. A container
 * whose one-line form fits 60 characters stays on its entry's row; a larger one within `open` levels opens a subtree of
 * `├─`/`└─` rows under its `key [n]`/`key {n}` row, deeper it folds to a preview (`(30) [{…}, {…}, …]`,
 * `{name: "batch", args: {…}}`). A multi-line string continues under its opening quote. Past 10 items an array's
 * scalars pack ten to a row (five when wider than 6 cells, numbers right-aligned) and booleans strip as ■/□ in groups
 * of 10; a level of more than 50 rows lists at most 10 index ranges of a power of ten instead, each previewed. */

#define JS_INLINE 60        /* characters a container's one-line form may take to stay on its entry's row */
#define JS_PREVIEW 100      /* characters of a folded container's or a range's preview before `…` */
#define JS_NESTED 20        /* characters a container nested in a preview may take before it reads `{…}` */
#define JS_PREVIEW_STRING 40 /* cells of a string kept in a preview */
#define JS_LIST 10          /* items an array lists one per row before its scalars pack or strip */
#define JS_SPLIT 50         /* rows a level lists before it groups them into index ranges */
#define JS_FAN 10           /* index ranges a level groups into, at most */
#define JS_STRIP 50         /* booleans per strip row */
#define JS_GROUP 10         /* booleans per group of a strip row */
#define JS_NARROW 6         /* widest scalar, in cells, that packs ten to a row */
#define JS_WIDE 14          /* widest scalar that packs (five to a row) */
#define JS_PLAIN (-1)       /* a run without a color */

static bool bare_key(const char *k) {
    if (!*k) return false;
    for (const char *p = k; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '$' || *p == '-')) return false;
    return true;
}

static char *js_number(const json_t *v) { return json_dump(v, 0); }

static size_t u16len(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) n += (*p >= 0xF0) ? 2 : 1;
    return n;
}

static char *jt_quote(const char *s) {
    json_t *t = json_str(s);
    char *r = json_dump(t, 0);
    json_free(t);
    return r;
}

static bool js_container(const json_t *v) { return json_is_arr(v) || json_is_obj(v); }

/* scalar: a scalar as JSON text and its color */
static char *js_scalar(const json_t *v, int *slot) {
    if (json_is_str(v)) {
        *slot = TUI_TC_SYNTAX_STRING;
        return jt_quote(json_sv(v));
    }
    if (json_is_num(v)) {
        *slot = TUI_TC_SYNTAX_NUMBER;
        return js_number(v);
    }
    *slot = TUI_TC_SYNTAX_KEYWORD;
    return json_is_bool(v) ? xstrdup(v->u.b ? "true" : "false") : xstrdup("null");
}

/* inlineKey: bare when ASCII word characters, `$` or `-`, else quoted */
static char *js_inline_key(const char *k) { return bare_key(k) ? xstrdup(k) : jt_quote(k); }

/* a row's text runs: [text, color] */
typedef struct {
    sb_t text;
    int slot;
} jrun_t;
typedef VEC(jrun_t) jruns_t;

static void jruns_add(jruns_t *r, const char *text, int slot) {
    jrun_t x = {SB_INIT, slot};
    sb_append(&x.text, text);
    vec_push(r, x);
}

/* `src`'s runs moved after `dst`'s, unmerged */
static void jruns_cat(jruns_t *dst, jruns_t *src) {
    for (size_t i = 0; i < src->n; i++) vec_push(dst, src->v[i]);
    vec_free(src);
}

static void jruns_free(jruns_t *r) {
    for (size_t i = 0; i < r->n; i++) sb_free(&r->v[i].text);
    vec_free(r);
}

/* Line: a one-line form being built, runs merged by color within a `max`-character budget */
typedef struct {
    jruns_t runs;
    size_t len, max;
} jline_t;

static void jl_push(jline_t *l, const char *text, int slot) {
    if (!*text) return;
    l->len += u16len(text);
    if (l->runs.n && l->runs.v[l->runs.n - 1].slot == slot) sb_append(&l->runs.v[l->runs.n - 1].text, text);
    else jruns_add(&l->runs, text, slot);
}

static void jl_pushf(jline_t *l, int slot, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void jl_pushf(jline_t *l, int slot, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *t = xvasprintf(fmt, ap);
    va_end(ap);
    jl_push(l, t, slot);
    free(t);
}

static void jl_spaces(jline_t *l, int n) {
    if (n <= 0) return;
    char *s = xasprintf("%*s", n, "");
    jl_push(l, s, JS_PLAIN);
    free(s);
}

/* whole: `v` appended whole; false once the line passes its budget (the line is then spoilt) */
static bool jl_whole(jline_t *l, const json_t *v) {
    if (json_is_arr(v)) {
        jl_push(l, "[", TUI_TC_MUTED);
        for (size_t i = 0; i < json_len(v); i++) {
            if (i) jl_push(l, ", ", TUI_TC_MUTED);
            if (!jl_whole(l, json_at(v, i))) return false;
        }
        jl_push(l, "]", TUI_TC_MUTED);
    } else if (json_is_obj(v)) {
        jl_push(l, "{", TUI_TC_MUTED);
        for (size_t i = 0; i < json_len(v); i++) {
            char *k = js_inline_key(v->u.obj.keys[i]);
            jl_pushf(l, TUI_TC_MUTED, "%s%s: ", i ? ", " : "", k);
            free(k);
            if (!jl_whole(l, v->u.obj.vals[i])) return false;
        }
        jl_push(l, "}", TUI_TC_MUTED);
    } else {
        int slot;
        char *t = js_scalar(v, &slot);
        jl_push(l, t, slot);
        free(t);
    }
    return l->len <= l->max;
}

/* more: before a preview's entry `i`: its separator, or `…` and false once past the budget */
static bool jl_more(jline_t *l, size_t i) {
    if (i > 0) jl_push(l, ", ", TUI_TC_MUTED);
    if (l->len <= l->max) return true;
    jl_push(l, "\xe2\x80\xa6", TUI_TC_MUTED);
    return false;
}

/* nested: a value nested in a preview: whole when short, `{…}`/`[…]` for a longer container, a long string cut */
static void jl_nested(jline_t *l, const json_t *v) {
    if (js_container(v)) {
        jline_t in = {.max = JS_NESTED};
        if (jl_whole(&in, v))
            for (size_t i = 0; i < in.runs.n; i++) jl_push(l, sb_cstr(&in.runs.v[i].text), in.runs.v[i].slot);
        else jl_push(l, json_is_arr(v) ? "[\xe2\x80\xa6]" : "{\xe2\x80\xa6}", TUI_TC_MUTED);
        jruns_free(&in.runs);
    } else if (json_is_str(v)) {
        char *t = tui_truncate_to_width(json_sv(v), JS_PREVIEW_STRING, NULL), *q = jt_quote(t);
        jl_push(l, q, TUI_TC_SYNTAX_STRING);
        free(t), free(q);
    } else {
        int slot;
        char *t = js_scalar(v, &slot);
        jl_push(l, t, slot);
        free(t);
    }
}

/* list: `items[lo..hi]` as a preview's list, `[a, b, …]` */
static void jl_list(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    jl_push(l, "[", TUI_TC_MUTED);
    for (size_t i = lo; i < hi; i++) {
        if (!jl_more(l, i - lo)) break;
        jl_nested(l, json_at(items, i));
    }
    jl_push(l, "]", TUI_TC_MUTED);
}

static bool js_true(const json_t *v) { return json_is_bool(v) && v->u.b; }

/* bools: the counts of the booleans `items[lo..hi]`, then the runs of the rarer value (`34 true, 35 false · true at
 * 0‥12 14‥27 29`), ` …` once the summary passes the preview budget */
static void jl_bools(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    size_t start = l->len, trues = 0;
    for (size_t i = lo; i < hi; i++) trues += js_true(json_at(items, i));
    size_t falses = hi - lo - trues;
    if (trues) {
        jl_pushf(l, TUI_TC_DIM, "%zu ", trues);
        jl_push(l, "true", TUI_TC_SYNTAX_KEYWORD);
    }
    if (trues && falses) jl_push(l, ", ", TUI_TC_MUTED);
    if (falses) {
        jl_pushf(l, TUI_TC_DIM, "%zu ", falses);
        jl_push(l, "false", TUI_TC_SYNTAX_KEYWORD);
    }
    if (!trues || !falses) return;
    bool rare = trues <= falses;
    jl_push(l, " \xc2\xb7 ", TUI_TC_MUTED);
    jl_push(l, rare ? "true" : "false", TUI_TC_SYNTAX_KEYWORD);
    jl_push(l, " at", TUI_TC_DIM);
    for (size_t i = lo; i < hi;) {
        if (js_true(json_at(items, i)) != rare) {
            i++;
            continue;
        }
        size_t end = i + 1;
        while (end < hi && js_true(json_at(items, end)) == rare) end++;
        if (l->len - start > JS_PREVIEW) {
            jl_push(l, " \xe2\x80\xa6", TUI_TC_MUTED);
            return;
        }
        if (end - i > 1) jl_pushf(l, TUI_TC_DIM, " %zu\xe2\x80\xa5%zu", i, end - 1);
        else jl_pushf(l, TUI_TC_DIM, " %zu", i);
        i = end;
    }
}

/* whether `items` draw as a strip: more than 10, all booleans */
static bool js_strips(const json_t *items) {
    if (json_len(items) <= JS_LIST) return false;
    for (size_t i = 0; i < json_len(items); i++)
        if (!json_is_bool(json_at(items, i))) return false;
    return true;
}

/* preview: a folded container's preview; arrays lead with their length, a strip's continuing with its counts */
static void jl_preview(jline_t *l, const json_t *v) {
    if (json_is_arr(v)) {
        jl_pushf(l, TUI_TC_DIM, "(%zu) ", json_len(v));
        if (js_strips(v)) jl_bools(l, v, 0, json_len(v));
        else jl_list(l, v, 0, json_len(v));
        return;
    }
    jl_push(l, "{", TUI_TC_MUTED);
    for (size_t i = 0; i < json_len(v); i++) {
        if (!jl_more(l, i)) break;
        char *k = js_inline_key(v->u.obj.keys[i]);
        jl_pushf(l, TUI_TC_MUTED, "%s: ", k);
        free(k);
        jl_nested(l, v->u.obj.vals[i]);
    }
    jl_push(l, "}", TUI_TC_MUTED);
}

/* a packed scalar: its text, color and width in cells */
typedef struct {
    char *text;
    int slot, width;
} jcell_t;

/* how an array's items lay out in rows: one per row, packed scalars, or a strip of booleans */
typedef struct {
    enum { JL_ITEMS, JL_PACKED, JL_STRIP } kind;
    VEC(jcell_t) cells;
    int width, per;
} jlayout_t;

static void jlayout_free(jlayout_t *o) {
    for (size_t i = 0; i < o->cells.n; i++) free(o->cells.v[i].text);
    vec_free(&o->cells);
}

/* cells: `cells[lo..hi]`, numbers right-aligned and the rest left-aligned to `width` */
static void jl_cells(jline_t *l, const jlayout_t *o, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; i++) {
        const jcell_t *c = &o->cells.v[i];
        int pad = o->width - c->width;
        if (i > lo) jl_push(l, " ", JS_PLAIN);
        if (c->slot == TUI_TC_SYNTAX_NUMBER) {
            jl_spaces(l, pad);
            jl_push(l, c->text, c->slot);
        } else {
            jl_push(l, c->text, c->slot);
            if (i < hi - 1) jl_spaces(l, pad);
        }
    }
}

/* strip: `■` per `true` and `□` per `false` of `items[lo..hi]`, in groups of 10 */
static void jl_strip(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; i++) {
        if (i > lo && (i - lo) % JS_GROUP == 0) jl_push(l, " ", JS_PLAIN);
        if (js_true(json_at(items, i))) jl_push(l, "\xe2\x96\xa0", TUI_TC_SYNTAX_KEYWORD);
        else jl_push(l, "\xe2\x96\xa1", TUI_TC_DIM);
    }
}

/* layoutOf: one per row up to 10, a strip of booleans, or packed scalars up to 14 cells */
static void js_layout_of(const json_t *items, jlayout_t *o) {
    memset(o, 0, sizeof *o);
    if (json_len(items) <= JS_LIST) return;
    if (js_strips(items)) {
        o->kind = JL_STRIP;
        return;
    }
    int widest = 0;
    for (size_t i = 0; i < json_len(items); i++) {
        const json_t *it = json_at(items, i);
        if (js_container(it) || (json_is_str(it) && strchr(json_sv(it), '\n'))) goto items;
        jcell_t c;
        c.text = js_scalar(it, &c.slot);
        c.width = tui_visible_width(c.text);
        vec_push(&o->cells, c);
        if (c.width > JS_WIDE) goto items;
        widest = MAX(widest, c.width);
    }
    o->kind = JL_PACKED;
    o->width = widest;
    o->per = widest <= JS_NARROW ? 10 : 5;
    return;
items:
    jlayout_free(o);
    o->kind = JL_ITEMS;
}

/* a tree entry: its row, the raw lines of a multi-line string continued under it, the entries of an open container */
typedef struct jentry jentry_t;
typedef VEC(jentry_t *) jentries_t;
struct jentry {
    jruns_t runs;
    strvec_t text; /* a multi-line string's lines (the first already on the row) */
    int indent;    /* cells past the gutter the string's later lines start */
    bool has_text, has_kids;
    jentries_t kids;
};

static void jentries_free(jentries_t *es);

static void jentry_free(jentry_t *e) {
    jruns_free(&e->runs);
    strvec_free(&e->text);
    jentries_free(&e->kids);
    free(e);
}

static void jentries_free(jentries_t *es) {
    for (size_t i = 0; i < es->n; i++) jentry_free(es->v[i]);
    vec_free(es);
}

typedef struct {
    int open, scalar;
} jbounds_t;

/* textLine: one line of a multi-line string as a row shows it: tabs expanded, `\r` dropped, cut to `max` cells */
static char *js_text_line(const char *line, int max) {
    size_t n = strlen(line);
    char *raw = xstrndup(line, n && line[n - 1] == '\r' ? n - 1 : n), *t = tc_replace_tabs(raw),
         *r = tui_truncate_to_width(t, max, NULL);
    free(raw), free(t);
    return r;
}

static jentries_t js_entries(const json_t *v, int level, const jbounds_t *b, bool hide_meta);

/* entry: `key: value` with a container whole or (past `open` levels) previewed, `key [n]` above the entries of a
 * container that opens, or a multi-line string's first line */
static jentry_t *js_entry(const char *key, int key_slot, const json_t *item, int level, const jbounds_t *b) {
    jentry_t *e = xcalloc(1, sizeof *e);
    jruns_add(&e->runs, key, key_slot);
    if (js_container(item)) {
        jline_t whole = {.max = JS_INLINE};
        if (jl_whole(&whole, item)) {
            jruns_add(&e->runs, ": ", JS_PLAIN);
            jruns_cat(&e->runs, &whole.runs);
            return e;
        }
        jruns_free(&whole.runs);
        if (level < b->open) {
            e->kids = js_entries(item, level + 1, b, false);
            e->has_kids = true;
            char *size = json_is_arr(item) ? xasprintf("[%zu]", json_len(item)) : xasprintf("{%zu}", e->kids.n);
            jruns_add(&e->runs, " ", JS_PLAIN);
            jruns_add(&e->runs, size, TUI_TC_DIM);
            free(size);
            return e;
        }
        jline_t preview = {.max = JS_PREVIEW};
        jl_preview(&preview, item);
        jruns_add(&e->runs, ": ", JS_PLAIN);
        jruns_cat(&e->runs, &preview.runs);
        return e;
    }
    jruns_add(&e->runs, ": ", JS_PLAIN);
    if (json_is_str(item) && strchr(json_sv(item), '\n')) {
        e->text = str_split(json_sv(item), "\n");
        e->has_text = true;
        e->indent = tui_visible_width(key) + 3;
        char *first = js_text_line(e->text.v[0], b->scalar), *q = xasprintf("\"%s", first);
        jruns_add(&e->runs, q, TUI_TC_SYNTAX_STRING);
        free(first), free(q);
        return e;
    }
    int slot;
    char *t = js_scalar(item, &slot), *cut = tui_truncate_to_width(t, b->scalar, NULL);
    jruns_add(&e->runs, cut, slot);
    free(t), free(cut);
    return e;
}

static int js_digits(size_t n) { return snprintf(NULL, 0, "%zu", n); }

/* bucket: the smallest power of ten that splits `n` items into at most 10 ranges */
static size_t js_bucket(size_t n) {
    size_t size = 1;
    while ((n + size - 1) / size > JS_FAN) size *= 10;
    return size;
}

/* ranges: at most 10 index ranges over an array, a power of ten of items each, previewed */
static void js_ranges(const json_t *items, const jlayout_t *o, jentries_t *out) {
    size_t n = json_len(items), size = js_bucket(n);
    int from = js_digits((n - 1) / size * size), to = js_digits(n - 1);
    for (size_t start = 0; start < n; start += size) {
        size_t end = MIN(start + size, n);
        jline_t preview = {.max = JS_PREVIEW};
        if (o->kind == JL_STRIP) jl_bools(&preview, items, start, end);
        else jl_list(&preview, items, start, end);
        jentry_t *e = xcalloc(1, sizeof *e);
        char *label = xasprintf("%*zu\xe2\x80\xa5%-*zu  ", from, start, to, end - 1);
        jruns_add(&e->runs, label, TUI_TC_DIM);
        free(label);
        jruns_cat(&e->runs, &preview.runs);
        vec_push(out, e);
    }
}

/* arrayEntries: an array's entries as its layout rows them, or index ranges once past 50 rows */
static void js_array_entries(const json_t *items, int level, const jbounds_t *b, jentries_t *out) {
    size_t n = json_len(items);
    jlayout_t o;
    js_layout_of(items, &o);
    size_t unit = o.kind == JL_PACKED ? (size_t)o.per : o.kind == JL_STRIP ? JS_STRIP : 1;
    int digits = js_digits(n ? n - 1 : 0);
    if ((n + unit - 1) / unit > JS_SPLIT) js_ranges(items, &o, out);
    else
        for (size_t start = 0; start < n; start += unit) {
            char *index = xasprintf("%*zu", digits, start);
            if (o.kind == JL_ITEMS) vec_push(out, js_entry(index, TUI_TC_DIM, json_at(items, start), level, b));
            else {
                size_t end = MIN(start + unit, n);
                jline_t line = {.max = SIZE_MAX};
                jl_pushf(&line, TUI_TC_DIM, "%s  ", index);
                if (o.kind == JL_PACKED) jl_cells(&line, &o, start, end);
                else jl_strip(&line, items, start, end);
                jentry_t *e = xcalloc(1, sizeof *e);
                e->runs = line.runs;
                vec_push(out, e);
            }
            free(index);
        }
    jlayout_free(&o);
}

/* entries: a container's entries at `level` (0: the root's), the root's meta keys left out when `hide_meta` */
static jentries_t js_entries(const json_t *v, int level, const jbounds_t *b, bool hide_meta) {
    jentries_t out = {0};
    if (json_is_arr(v)) js_array_entries(v, level, b, &out);
    else
        for (size_t i = 0; i < json_len(v); i++)
            if (!(hide_meta && is_meta_key(v->u.obj.keys[i])))
                vec_push(&out, js_entry(v->u.obj.keys[i], TUI_TC_MUTED, v->u.obj.vals[i], level, b));
    return out;
}

static void js_row(strvec_t *out, const char *lead, const jruns_t *runs) {
    sb_t row = SB_INIT;
    sb_append(&row, lead);
    for (size_t i = 0; i < runs->n; i++) {
        if (runs->v[i].slot == JS_PLAIN) sb_append(&row, sb_cstr(&runs->v[i].text));
        else tc_fg_sb(&row, (tui_tc_t)runs->v[i].slot, sb_cstr(&runs->v[i].text));
    }
    strvec_push_own(out, sb_detach(&row));
}

typedef struct {
    strvec_t *out;
    size_t start;
    int max, scalar;
    bool cut;
    char *branch, *last, *rail, *gap;
} jdraw_t;

/* draw: `e`'s rows after `lead`, what continues it after `below` */
static void js_draw(jdraw_t *d, const jentry_t *e, const char *lead, const char *below) {
    if ((int)(d->out->n - d->start) >= d->max) {
        d->cut = true;
        return;
    }
    js_row(d->out, lead, &e->runs);
    if (e->has_text) {
        int rest = (int)e->text.n - 1, shown = MIN(rest, MAX(0, d->max - (int)(d->out->n - d->start) - 1));
        char *pad = xasprintf("%s%*s", below, e->indent, "");
        for (int i = 1; i <= shown; i++) {
            char *t = js_text_line(e->text.v[i], d->scalar), *s = tc_fg(TUI_TC_SYNTAX_STRING, t);
            strvec_push_own(d->out, xasprintf("%s%s", pad, s));
            free(t), free(s);
        }
        if (shown < rest) {
            d->cut = true;
            char *m = xasprintf("\xe2\x80\xa6(%d more lines)\"", rest - shown), *s = tc_fg(TUI_TC_DIM, m);
            strvec_push_own(d->out, xasprintf("%s%s", pad, s));
            free(m), free(s);
        } else {
            char *q = tc_fg(TUI_TC_SYNTAX_STRING, "\""), *row = d->out->v[d->out->n - 1];
            d->out->v[d->out->n - 1] = xasprintf("%s%s", row, q);
            free(row), free(q);
        }
        free(pad);
    }
    for (size_t i = 0; e->has_kids && i < e->kids.n; i++) {
        bool last = i + 1 == e->kids.n;
        char *kl = xasprintf("%s%s", below, last ? d->last : d->branch), *kb = xasprintf("%s%s", below, last ? d->gap : d->rail);
        js_draw(d, e->kids.v[i], kl, kb);
        free(kl), free(kb);
    }
}

void tc_json_rows(const json_t *v, const tc_json_limits_t *lim, bool hide_meta, strvec_t *out, bool *cut) {
    jbounds_t b = {.open = lim->open, .scalar = lim->scalar};
    const char *hook = tc_sym("tree.hook"), *bullet = tc_sym("format.bullet");
    char *hd = tc_fg(TUI_TC_DIM, hook), *bd = tc_fg(TUI_TC_DIM, bullet);
    char *g_hook = xasprintf("%s ", hd), *g_hook_pad = xasprintf("%*s", tui_visible_width(hook) + 1, ""),
         *g_bullet = xasprintf("%s ", bd), *g_bullet_pad = xasprintf("%*s", tui_visible_width(bullet) + 1, "");
    free(hd), free(bd);
    bool was_cut = false;
    if (!js_container(v)) {
        int slot;
        char *t = js_scalar(v, &slot), *s = tui_truncate_to_width(t, b.scalar, NULL), *c = tc_fg((tui_tc_t)slot, s);
        strvec_push_own(out, xasprintf("%s%s", g_hook, c));
        free(t), free(s), free(c);
    } else {
        char *br = tc_styled_sym("tree.branch", TUI_TC_DIM), *la = tc_styled_sym("tree.last", TUI_TC_DIM);
        jdraw_t d = {.out = out, .start = out->n, .max = lim->rows, .scalar = b.scalar, .branch = xasprintf("%s ", br),
                     .last = xasprintf("%s ", la), .rail = xasprintf("%s  ", tc_sym("tree.vertical")), .gap = xstrdup("   ")};
        free(br), free(la);
        jentries_t top = js_entries(v, 0, &b, hide_meta);
        if (!top.n && !hide_meta) {
            char *c = tc_fg(TUI_TC_MUTED, json_is_arr(v) ? "[]" : "{}");
            strvec_push_own(out, xasprintf("%s%s", g_hook, c));
            free(c);
        }
        char *below = xasprintf("%s%s", g_hook_pad, g_bullet_pad);
        for (size_t i = 0; i < top.n; i++) {
            char *lead = xasprintf("%s%s", i ? g_hook_pad : g_hook, g_bullet);
            js_draw(&d, top.v[i], lead, below);
            free(lead);
        }
        free(below);
        jentries_free(&top);
        was_cut = d.cut;
        free(d.branch), free(d.last), free(d.rail), free(d.gap);
    }
    free(g_hook), free(g_hook_pad), free(g_bullet), free(g_bullet_pad);
    if (cut) *cut = was_cut;
}
