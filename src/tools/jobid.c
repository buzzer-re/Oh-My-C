/* jobid.c - readable background job ids (port of omp coding-agent async/job-id.ts): a 1-to-2 token lowercase kebab
 * slug from a shell command (`cargo-build`, `bun-test`, `sleep`) or a short title; the job manager adds -2/-3 on
 * collision. */
#include "jobid.h"

#include <ctype.h>

#define MAX_TOKENS 2
#define MAX_TOKEN_CHARS 14
#define MAX_UNWRAP_DEPTH 2

typedef struct {
    char *value;
    bool quoted;
} stok_t;
typedef VEC(stok_t) stoks_t;
typedef VEC(stoks_t) segs_t;

static bool in_list(const char *s, const char *const *list) {
    for (; *list; list++)
        if (!strcmp(s, *list)) return true;
    return false;
}

static const char *const SHELL_PREAMBLE[] = {"cd", "pushd", "popd", "export", "unset", "set", "shopt", "ulimit", "umask",
                                             "source", ".", "true", ":", NULL};
static const char *const SHELL_KEYWORDS[] = {"for", "while", "until", "if", "case", "select", "function", "{", "[", "[[", NULL};
static const char *const SHELL_INTERPRETERS[] = {"sh", "bash", "zsh", "dash", "ksh", NULL};
static const char *const RUN_SUBCOMMAND_SKIP[] = {"bun", "npm", "pnpm", "yarn", "uv", "deno", "just", "mise",
                                                  "pixi", "poetry", "pdm", "rye", NULL};
static const char *const VALUE_FLAGS[] = {"-C", "-f", "-F", "-p", "-P", "-d", "-c", "-H", "-n", "-w", "-r", "-o", "-i", "-e",
                                          "--cwd", "--dir", "--directory", "--prefix", "--manifest-path", "--project",
                                          "--file", "--config", "--namespace", "--context", "--profile", "--package",
                                          "--filter", "--workspace-dir", NULL};
static const char *const ENV_VALUE_FLAGS[] = {"-u", "-C", "-S", NULL};
static const char *const SUDO_VALUE_FLAGS[] = {"-u", "-g", "-C", "-p", "-h", "-r", "-t", NULL};
static const char *const TIMEOUT_VALUE_FLAGS[] = {"-k", "-s", NULL};
static const char *const IONICE_VALUE_FLAGS[] = {"-c", "-n", NULL};
static const char *const STDBUF_VALUE_FLAGS[] = {"-i", "-o", "-e", NULL};
static const char *const TITLE_STOP_WORDS[] = {"a", "an", "the", "of", "in", "on", "to", "for", "and", "or", "with",
                                               "from", "by", "at", "is", "be", NULL};

static void stoks_free(stoks_t *t) {
    for (size_t i = 0; i < t->n; i++) free(t->v[i].value);
    vec_free(t);
}

static void segs_free(segs_t *s) {
    for (size_t i = 0; i < s->n; i++) stoks_free(&s->v[i]);
    vec_free(s);
}

static bool ieq(const char *a, const char *b) { return !strcasecmp(a, b); }

/* [cm]?[jt]sx? */
static bool js_ext(const char *e) {
    const char *q = e;
    if (*q == 'c' || *q == 'm' || *q == 'C' || *q == 'M') q++;
    if (!(*q == 'j' || *q == 't' || *q == 'J' || *q == 'T') || !(q[1] == 's' || q[1] == 'S')) return false;
    return !q[2] || ((q[2] == 'x' || q[2] == 'X') && !q[3]);
}

/* SCRIPT_EXTENSIONS: the length of a known script/data extension ending `s` (case-insensitive, `.test.ts` and
 * `.spec.ts` whole), 0 when none */
static size_t script_ext_len(const char *s) {
    static const char *const EXT[] = {"py", "rs", "go", "sh", "bash", "zsh", "rb", "pl", "exe", "cmd", "bat", "c", "cc",
                                      "cpp", "h", "json", "yml", "yaml", "toml", "md", "txt", "log", "sql", "html",
                                      "css", NULL};
    const char *dot = strrchr(s, '.');
    if (!dot) return 0;
    const char *e = dot + 1;
    if (js_ext(e)) {
        if (dot - s >= 5 && dot[-5] == '.' && (!strncasecmp(dot - 4, "test", 4) || !strncasecmp(dot - 4, "spec", 4)))
            return strlen(dot) + 5;
        return strlen(dot);
    }
    for (size_t i = 0; EXT[i]; i++)
        if (ieq(e, EXT[i])) return strlen(dot);
    return 0;
}

/* splitShellSegments: simple-command token arrays split on unquoted control operators */
static void split_segments(const char *command, segs_t *out) {
    stoks_t cur = {0};
    sb_t buf = SB_INIT;
    bool has = false, quoted = false;
    char quote = 0;
#define FLUSH_TOKEN()                                         \
    do {                                                      \
        if (has) {                                            \
            stok_t t = {xstrdup(sb_cstr(&buf)), quoted};      \
            vec_push(&cur, t);                                \
            sb_truncate(&buf, 0);                             \
            has = false;                                      \
            quoted = false;                                   \
        }                                                     \
    } while (0)
#define FLUSH_SEGMENT()                                       \
    do {                                                      \
        FLUSH_TOKEN();                                        \
        if (cur.n) {                                          \
            vec_push(out, cur);                               \
            memset(&cur, 0, sizeof cur);                      \
        }                                                     \
    } while (0)
    size_t n = strlen(command);
    for (size_t i = 0; i < n; i++) {
        char ch = command[i], next = command[i + 1];
        if (quote == '\'') {
            if (ch == '\'') quote = 0;
            else sb_putc(&buf, ch);
            continue;
        }
        if (quote == '"') {
            if (ch == '\\' && next) {
                sb_putc(&buf, next);
                i++;
            } else if (ch == '"') {
                quote = 0;
            } else {
                sb_putc(&buf, ch);
            }
            continue;
        }
        if (ch == '\\' && next == '\n') {
            i++;
            FLUSH_TOKEN();
            continue;
        }
        if (ch == '\\' && next) {
            sb_putc(&buf, next);
            has = true;
            i++;
            continue;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
            has = true;
            quoted = true;
            continue;
        }
        if (ch == '#' && !has) {
            while (i < n && command[i] != '\n') i++;
            FLUSH_SEGMENT();
            continue;
        }
        if (ch == '\n' || ch == ';') {
            FLUSH_SEGMENT();
            continue;
        }
        if (ch == '&' || ch == '|') {
            const char *bs = sb_cstr(&buf);
            size_t bl = buf.len;
            if (ch == '&' && ((bl && (bs[bl - 1] == '>' || bs[bl - 1] == '<')) || next == '>')) {
                sb_putc(&buf, ch);
                has = true;
                continue;
            }
            FLUSH_SEGMENT();
            if (next == ch) i++;
            continue;
        }
        if ((ch == '(' || ch == ')') && !has) continue;
        if (isspace((unsigned char)ch)) {
            FLUSH_TOKEN();
            continue;
        }
        sb_putc(&buf, ch);
        has = true;
    }
    FLUSH_SEGMENT();
    stoks_free(&cur);
    sb_free(&buf);
#undef FLUSH_TOKEN
#undef FLUSH_SEGMENT
}

/* REDIR_OPERATOR ^(?:\d*&?>{1,2}|\d*<{1,3})$ ; INLINE_REDIR the same followed by a non-space */
static size_t redir_len(const char *s) {
    const char *p = s;
    while (isdigit((unsigned char)*p)) p++;
    const char *q = p;
    if (*q == '&') q++;
    if (*q == '>') {
        q++;
        if (*q == '>') q++;
        return (size_t)(q - s);
    }
    q = p;
    int lt = 0;
    while (*q == '<' && lt < 3) q++, lt++;
    return lt ? (size_t)(q - s) : 0;
}

static void strip_redirections(const stoks_t *in, stoks_t *out) {
    for (size_t i = 0; i < in->n; i++) {
        const stok_t *t = &in->v[i];
        size_t rl = t->quoted ? 0 : redir_len(t->value);
        if (rl && !t->value[rl]) {
            i++;
            continue;
        }
        if (rl && !isspace((unsigned char)t->value[rl])) continue;
        stok_t c = {xstrdup(t->value), t->quoted};
        vec_push(out, c);
    }
}

/* splitSlugTokens: lowercase ASCII alphanumeric runs, each cut to 14 chars */
static void slug_tokens(const char *text, strvec_t *out) {
    sb_t cur = SB_INIT;
    for (const char *p = text;; p++) {
        unsigned char c = (unsigned char)*p;
        if (c && isalnum(c) && c < 0x80) {
            if (cur.len < MAX_TOKEN_CHARS) sb_putc(&cur, (char)tolower(c));
            continue;
        }
        /* a run longer than 14 keeps its first 14 chars; the rest of the run is skipped above */
        if (cur.len) {
            strvec_push(out, sb_cstr(&cur));
            sb_truncate(&cur, 0);
        }
        if (!c) break;
    }
    sb_free(&cur);
}

/* basenameStem: the last path component, its script extension dropped (owned) */
static char *basename_stem(const char *raw) {
    size_t n = strlen(raw);
    while (n && raw[n - 1] == '/') n--;
    char *t = xstrndup(raw, n);
    const char *slash = strrchr(t, '/');
    char *base = xstrdup(slash ? slash + 1 : t);
    free(t);
    size_t el = script_ext_len(base);
    if (el && el <= strlen(base)) base[strlen(base) - el] = 0;
    return base;
}

static bool env_assignment(const char *s) {
    if (!(isalpha((unsigned char)*s) || *s == '_')) return false;
    const char *p = s + 1;
    while (isalnum((unsigned char)*p) || *p == '_') p++;
    return *p == '=';
}

static bool simple_preamble(const stoks_t *t) {
    size_t i = 0;
    while (i < t->n && !t->v[i].quoted && env_assignment(t->v[i].value)) i++;
    if (i >= t->n) return true;
    return in_list(t->v[i].value, SHELL_PREAMBLE);
}

static void first_command_tokens(const char *command, int depth, stoks_t *out);

static void skip_flags(const stoks_t *t, size_t *i, const char *const *value_flags) {
    while (*i < t->n && t->v[*i].value[0] == '-') {
        if (value_flags && in_list(t->v[*i].value, value_flags)) *i += 2;
        else *i += 1;
    }
}

/* unwrapCommand: drop leading env assignments and transparent wrappers (`env`, `timeout`, `sudo`, `bash -c`, ...) */
static void unwrap_command(const stoks_t *t, int depth, stoks_t *out) {
    size_t i = 0;
    while (i < t->n) {
        const stok_t *tok = &t->v[i];
        if (!tok->quoted && (env_assignment(tok->value) || !strcmp(tok->value, "!"))) {
            i++;
            continue;
        }
        char *name = basename_stem(tok->value);
        bool cont = true;
        if (!strcmp(name, "env")) {
            i++;
            while (i < t->n) {
                const stok_t *a = &t->v[i];
                if (!a->quoted && env_assignment(a->value)) i++;
                else if (in_list(a->value, ENV_VALUE_FLAGS)) i += 2;
                else if (a->value[0] == '-') i++;
                else break;
            }
        } else if (!strcmp(name, "timeout")) {
            i++;
            skip_flags(t, &i, TIMEOUT_VALUE_FLAGS);
            if (i < t->n) i++;
        } else if (!strcmp(name, "nice")) {
            i++;
            static const char *const NF[] = {"-n", NULL};
            skip_flags(t, &i, NF);
        } else if (!strcmp(name, "ionice")) {
            i++;
            skip_flags(t, &i, IONICE_VALUE_FLAGS);
        } else if (!strcmp(name, "stdbuf")) {
            i++;
            skip_flags(t, &i, STDBUF_VALUE_FLAGS);
        } else if (!strcmp(name, "sudo")) {
            i++;
            skip_flags(t, &i, SUDO_VALUE_FLAGS);
        } else if (!strcmp(name, "nohup") || !strcmp(name, "setsid") || !strcmp(name, "time") || !strcmp(name, "command") || !strcmp(name, "exec") ||
                   !strcmp(name, "unbuffer") || !strcmp(name, "caffeinate")) {
            i++;
            skip_flags(t, &i, NULL);
        } else {
            cont = false;
            if (depth < MAX_UNWRAP_DEPTH && in_list(name, SHELL_INTERPRETERS)) {
                size_t k = i + 1;
                const char *inline_script = NULL;
                bool found = false;
                while (k < t->n && t->v[k].value[0] == '-') {
                    const char *f = t->v[k].value;
                    size_t fl = strlen(f);
                    bool letters = fl >= 2;
                    for (size_t q = 1; q + 1 < fl && letters; q++) letters = isalpha((unsigned char)f[q]);
                    if (letters && f[fl - 1] == 'c') {
                        inline_script = k + 1 < t->n ? t->v[k + 1].value : NULL;
                        found = true;
                        break;
                    }
                    k++;
                }
                if (found && inline_script) {
                    stoks_t inner = {0};
                    first_command_tokens(inline_script, depth + 1, &inner);
                    if (inner.n) {
                        free(name);
                        *out = inner;
                        return;
                    }
                    stoks_free(&inner);
                }
            }
        }
        free(name);
        if (!cont) break;
    }
    for (size_t k = i; k < t->n; k++) {
        stok_t c = {xstrdup(t->v[k].value), t->v[k].quoted};
        vec_push(out, c);
    }
}

static void first_command_tokens(const char *command, int depth, stoks_t *out) {
    segs_t segs = {0};
    split_segments(command, &segs);
    for (size_t s = 0; s < segs.n; s++) {
        stoks_t seg = {0};
        strip_redirections(&segs.v[s], &seg);
        if (!seg.n || simple_preamble(&seg)) {
            stoks_free(&seg);
            continue;
        }
        stoks_t un = {0};
        unwrap_command(&seg, depth, &un);
        stoks_free(&seg);
        if (un.n) {
            *out = un;
            segs_free(&segs);
            return;
        }
        stoks_free(&un);
    }
    segs_free(&segs);
}

/* PURE_NUMBER_OR_DURATION ^\d+(?:\.\d+)?(?:ms|[smhd])?$ */
static bool number_or_duration(const char *s) {
    const char *p = s;
    if (!isdigit((unsigned char)*p)) return false;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (!*p) return true;
    if (!strcasecmp(p, "ms")) return true;
    return strchr("smhdSMHD", *p) && !p[1];
}

static char *secondary_token(const char *cmd, const stoks_t *args, size_t from, const char *primary) {
    size_t i = from;
    bool skipped_run = false;
    while (i < args->n) {
        const stok_t *t = &args->v[i];
        const char *raw = t->value;
        if (!strcmp(raw, "--")) {
            i++;
            continue;
        }
        if (!t->quoted && raw[0] == '+' && raw[1]) {
            i++;
            continue;
        }
        if (raw[0] == '-') {
            i += in_list(raw, VALUE_FLAGS) ? 2 : 1;
            continue;
        }
        if (!skipped_run && !strcmp(raw, "run") && in_list(cmd, RUN_SUBCOMMAND_SKIP) && i + 1 < args->n) {
            skipped_run = true;
            i++;
            continue;
        }
        if (!*raw || strstr(raw, "://") || strchr(raw, '=') || strpbrk(raw, " \t\n\r\f\v${}[]()*?|;&<>`'\"\\^") ||
            number_or_duration(raw) || (raw[0] == 's' && raw[1] == '/' && raw[2] && strchr(raw + 3, '/')))
            return NULL;
        char *source = strchr(raw, '/') || script_ext_len(raw) ? basename_stem(raw) : xstrdup(raw);
        strvec_t parts = {0};
        slug_tokens(source, &parts);
        free(source);
        char *cand = parts.n ? xstrdup(parts.v[0]) : NULL;
        strvec_free(&parts);
        if (!cand || number_or_duration(cand) || !strcmp(cand, primary)) {
            free(cand);
            return NULL;
        }
        return cand;
    }
    return NULL;
}

char *job_slug_bash(const char *command) {
    stoks_t t = {0};
    first_command_tokens(command ? command : "", 0, &t);
    if (!t.n) return xstrdup("bash");
    if (!t.v[0].quoted && in_list(t.v[0].value, SHELL_KEYWORDS)) {
        stoks_free(&t);
        return xstrdup("sh");
    }
    char *stem = basename_stem(t.v[0].value);
    strvec_t parts = {0};
    slug_tokens(stem, &parts);
    free(stem);
    char *r;
    if (!parts.n) r = xstrdup("sh");
    else if (parts.n >= MAX_TOKENS) r = xasprintf("%s-%s", parts.v[0], parts.v[1]);
    else {
        char *sec = secondary_token(parts.v[0], &t, 1, parts.v[0]);
        r = sec ? xasprintf("%s-%s", parts.v[0], sec) : xstrdup(parts.v[0]);
        free(sec);
    }
    strvec_free(&parts);
    stoks_free(&t);
    return r;
}

char *job_slug_text(const char *text) {
    strvec_t raw = {0}, filtered = {0}, chosen = {0};
    slug_tokens(text ? text : "", &raw);
    for (size_t i = 0; i < raw.n; i++)
        if (!in_list(raw.v[i], TITLE_STOP_WORDS)) strvec_push(&filtered, raw.v[i]);
    const strvec_t *words = filtered.n ? &filtered : &raw;
    for (size_t i = 0; i < words->n && chosen.n < MAX_TOKENS; i++)
        if (!strvec_contains(&chosen, words->v[i])) strvec_push(&chosen, words->v[i]);
    char *r = strvec_join(&chosen, "-");
    strvec_free(&raw);
    strvec_free(&filtered);
    strvec_free(&chosen);
    return r;
}

char *job_slug_sanitize(const char *slug) {
    if (!slug || !*slug) return NULL;
    strvec_t parts = {0};
    slug_tokens(slug, &parts);
    char *r = !parts.n ? NULL : parts.n == 1 ? xstrdup(parts.v[0]) : xasprintf("%s-%s", parts.v[0], parts.v[1]);
    strvec_free(&parts);
    return r;
}

char *job_slug_for(const char *type, const char *label, const char *command) {
    if (!strcmp(type, "bash")) return job_slug_bash(command ? command : label);
    char *t = job_slug_text(label);
    if (*t) return t;
    free(t);
    return xstrdup(!strcmp(type, "eval") ? "eval" : "task");
}
