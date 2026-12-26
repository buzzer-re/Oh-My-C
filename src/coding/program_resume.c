/* program_resume.c - see program_resume.h */
#include "coding/program_resume.h"

#include "ai/aws.h"
#include "cli/args.h"
#include "coding/selfupdate.h"
#include "core/fs.h"
#include "core/json.h"

#include <unistd.h>

#define TOKEN_ENV "OSC7577_TOKEN"
#define MAX_BYTES 2048 /* the protocol's least limits: a whole sequence, and the words of a command */
#define MAX_WORDS 64

static char *g_token;

void program_resume_capture_token(void) {
    const char *raw = getenv(TOKEN_ENV);
    if (!raw) return;
    size_t n = strlen(raw);
    bool valid = n >= 22 && n <= 64;
    for (const char *p = raw; *p; p++) valid &= (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-';
    free(g_token);
    g_token = valid ? xstrdup(raw) : NULL;
    unsetenv(TOKEN_ENV);
}

const char *program_resume_token(void) { return g_token; }

/* ---------- the sequences ---------- */

/* U+0000-U+001F, U+007F-U+009F */
static bool has_control(const char *s) {
    for (size_t i = 0, n = strlen(s); i < n;) {
        uint32_t cp;
        i += (size_t)utf8_decode(s + i, n - i, &cp);
        if (cp <= 0x1f || (cp >= 0x7f && cp <= 0x9f)) return true;
    }
    return false;
}

/* a command name or an absolute path, nothing relative to a directory */
static bool valid_program(const char *arg0) {
    if (!*arg0 || has_control(arg0)) return false;
    if (path_is_absolute(arg0)) return true;
#ifdef _WIN32
    if (strpbrk(arg0, "/\\:")) return false;
#else
    if (strchr(arg0, '/')) return false;
#endif
    return *arg0 != '-' && strcmp(arg0, ".") != 0 && strcmp(arg0, "..") != 0;
}

static char *sign(char *body, const char *token) {
    char *signed_ = xasprintf("%s:%s", body, token), *mac = aws_sha256_hex(signed_, strlen(signed_));
    char *seq = xasprintf("\x1b]7577;%s:mac=%s\x1b\\", body, mac);
    free(signed_), free(mac), free(body);
    return seq;
}

char *program_resume_format(const strvec_t *argv, const char *cwd, const char *token, int64_t pid, int64_t time) {
    if (!argv->n || argv->n > MAX_WORDS || !valid_program(argv->v[0]) || pid <= 0 || time <= 0) return NULL;
    if (!cwd || !path_is_absolute(cwd) || has_control(cwd)) return NULL;
    for (size_t i = 0; i < argv->n; i++)
        if (has_control(argv->v[i])) return NULL;
    sb_t b = SB_INIT;
    sb_appendf(&b, "pid=%lld:time=%lld:argv=", (long long)pid, (long long)time);
    for (size_t i = 0; i < argv->n; i++) {
        char *word = base64_encode(argv->v[i], strlen(argv->v[i]));
        sb_appendf(&b, "%s%s", i ? "," : "", word);
        free(word);
    }
    char *dir = base64_encode(cwd, strlen(cwd));
    sb_appendf(&b, ":cwd=%s", dir);
    free(dir);
    char *seq = sign(sb_detach(&b), token);
    if (strlen(seq) <= MAX_BYTES) return seq;
    free(seq);
    return NULL;
}

char *program_resume_format_clear(const char *token, int64_t pid, int64_t time) {
    return sign(xasprintf("pid=%lld:time=%lld:clear=1", (long long)pid, (long long)time), token);
}

strvec_t program_resume_prefix(const char *raw) {
    strvec_t words = {0};
    json_t *v = raw ? json_parse_str(raw) : NULL, *w;
    bool valid = json_is_arr(v) && json_len(v);
    json_arr_foreach(v, i, w) {
        valid &= json_is_str(w) && !has_control(json_sv(w));
        if (valid) strvec_push(&words, json_sv(w));
    }
    if (!valid || !valid_program(words.v[0])) strvec_free(&words);
    json_free(v);
    return words;
}

/* ---------- reporting ---------- */

static struct {
    program_resume_source_t source;
    bool on, active, prefix_warned;
    char *key; /* the command and directory last reported */
} R;

/* resolveRestartCmd: as the program was called, where that is a full path or found on PATH (a link stays the link), else this binary */
static char *own_command(void) {
    const char *argv0 = launch_argv0();
    if (argv0 && *argv0) {
        char *path = strpbrk(argv0, "/\\") ? path_is_absolute(argv0) ? xstrdup(argv0) : NULL : which(argv0);
        if (path && path_is_absolute(path) && access(path, X_OK) == 0) return path;
        free(path);
    }
    return su_self_exe();
}

static strvec_t resume_argv(const char *file, const char *cwd) {
    const char *raw = NULL;
    strvec_t flags = launch_resume_argv(file, cwd, &raw), argv = program_resume_prefix(raw);
    if (raw && !argv.n && !R.prefix_warned) { /* without its value: that may carry the launcher's private arguments */
        R.prefix_warned = true;
        LOGW("Ignoring invalid --resume-prefix; the terminal will restore omc without its launcher");
    }
    char *own = own_command();
    strvec_push(&argv, own ? own : "omc");
    free(own);
    for (size_t i = 0; i < flags.n; i++) strvec_push(&argv, flags.v[i]);
    strvec_free(&flags);
    return argv;
}

static void forget(void) {
    free(R.key);
    R.key = NULL;
}

static void clear_now(void) {
    if (!R.active || !g_token) return;
    char *seq = program_resume_format_clear(g_token, getpid(), now_ms() / 1000);
    if (R.source.write(R.source.ud, seq)) R.active = false;
    forget();
    free(seq);
}

void program_resume_init(const program_resume_source_t *source) {
    forget();
    R.source = *source;
    R.on = true;
    R.active = false;
    program_resume_report();
}

void program_resume_report(void) {
    if (!R.on || !g_token) return;
    char *file = R.source.session_file(R.source.ud), *dir = R.source.cwd(R.source.ud), *cwd = path_abs(dir, NULL);
    char *full = file ? path_abs(file, NULL) : NULL;
    strvec_t argv = resume_argv(full, cwd);
    char *words = strvec_join(&argv, "\x1f"), *key = xasprintf("%s\x1e%s", words, cwd);
    if (!R.key || strcmp(R.key, key) != 0) {
        char *seq = program_resume_format(&argv, cwd, g_token, getpid(), now_ms() / 1000);
        if (!seq) clear_now(); /* no stale record may stay */
        else if (R.source.write(R.source.ud, seq)) {
            forget();
            R.key = key;
            key = NULL;
            R.active = true;
        }
        free(seq);
    }
    free(key), free(words), free(full), free(cwd), free(dir), free(file);
    strvec_free(&argv);
}

void program_resume_resend(void) {
    forget();
    program_resume_report();
}

bool program_resume_active(void) { return R.on && R.active; }

void program_resume_clear(void) {
    if (R.on) clear_now();
    program_resume_dispose();
}

void program_resume_dispose(void) {
    R.on = false;
    forget();
}
