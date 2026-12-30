/* lang.c - a file path's highlight language (omp text/lang.ts languageFromPath) and a language's icon symbol key
 * (theme/symbols.ts languageKey over symbols.json `languages`) */
#include "tui/lang.h"

#include <strings.h>

static const struct {
    const char *ext, *lang;
} EXT_LANG[] = {
    {"ts", "typescript"}, {"cts", "typescript"}, {"mts", "typescript"}, {"tsx", "tsx"}, {"js", "javascript"},
    {"jsx", "javascript"}, {"mjs", "javascript"}, {"cjs", "javascript"}, {"rs", "rust"}, {"go", "go"}, {"c", "c"},
    {"h", "c"}, {"cpp", "cpp"}, {"cc", "cpp"}, {"cxx", "cpp"}, {"hh", "cpp"}, {"hpp", "cpp"}, {"hxx", "cpp"},
    {"inl", "cpp"}, {"ipp", "cpp"}, {"tpp", "cpp"}, {"cppm", "cpp"}, {"ixx", "cpp"}, {"cu", "cpp"}, {"cuh", "cpp"}, {"ino", "cpp"}, {"zig", "zig"}, {"py", "python"}, {"pyi", "python"},
    {"glsl", "glsl"}, {"comp", "glsl"}, {"vert", "glsl"}, {"frag", "glsl"}, {"geom", "glsl"}, {"tesc", "glsl"}, {"tese", "glsl"}, {"mesh", "glsl"},
    {"task", "glsl"}, {"rgen", "glsl"}, {"rchit", "glsl"}, {"rahit", "glsl"}, {"rmiss", "glsl"}, {"rint", "glsl"}, {"rcall", "glsl"}, {"vsh", "glsl"}, {"fsh", "glsl"},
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

const char *tui_lang_from_path(const char *path) {
    if (!path || !*path) return NULL;
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    if (!strncasecmp(base, ".env.", 5)) return "env";
    if (!strcasecmp(base, "dockerfile") || !strncasecmp(base, "dockerfile.", 11) || !strcasecmp(base, "containerfile"))
        return "dockerfile";
    if (!strcasecmp(base, ".emacs")) return "emacs-lisp";
    if (!strcasecmp(base, "cmakelists.txt")) return "cmake";
    if (!strcasecmp(base, "gnumakefile")) return "make";
    const char *dot = strrchr(base, '.');
    const char *key = dot ? dot + 1 : base;
    for (size_t i = 0; i < ARRAY_LEN(EXT_LANG); i++)
        if (!strcasecmp(EXT_LANG[i].ext, key)) return EXT_LANG[i].lang;
    return NULL;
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

const char *tui_lang_icon_key(const char *lang) {
    if (!lang) return NULL;
    for (size_t i = 0; i < ARRAY_LEN(LANG_ICON); i++)
        if (!strcasecmp(LANG_ICON[i].k, lang)) return LANG_ICON[i].sym;
    return NULL;
}
