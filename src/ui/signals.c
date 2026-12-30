/* signals.c - terminal title run state, OSC 7501 program status and turn notifications (see signals.h). */
#include "session/session.h"
#include "ui/overlays.h"
#include "tui/motion.h"
#include "ui/signals.h"
#include "text/htmlform.h"

#include "coding/program_resume.h"
#include "config/settings.h"
#include "tui/ansi.h"
#include "tui/native/backend.h"
#include "tools/jobs.h"
#include "tools/jobtext.h"
#include "tui/notify.h"
#include "ui/dock/dock.h"
#include "ui/ui.h"

#include <ctype.h>

/* Plain π, not the nerd-font glyph: window/tab titles render in the OS UI font */
#define DEFAULT_TITLE "\xcf\x80"
/* the protocol's decoded limits */
#define MSG_MAX_BYTES 2048
#define TITLE_MAX_BYTES 192
#define JOBS_ID "jobs" /* parent of the job records */
#define MAX_JOB_RECORDS 32 /* a terminal past its cap drops the least recently updated record, which could be the root */

static const char *const BRAILLE[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
/* tui.titleSpinner `centered` (the default since omp 67f933919b): a three-dot snake around the full 8-dot cell */
static const char *const CENTERED[] = {"⠙", "⠸", "⢰", "⣠", "⣄", "⡆", "⠇", "⠋"};
static const char *const PULSE[] = {"○", "◔", "◑", "◕", "●", "◕", "◑", "◔"};
static const char *const DOTS[] = {"⠁", "⠂", "⠄", "⠠", "⠐", "⠈"};
static const char *const LINE[] = {"-", "\\", "|", "/"};

size_t ui_title_spinner_frames(const char *style, const char *const **frames) {
    if (str_eq(style, "pulse")) return *frames = PULSE, ARRAY_LEN(PULSE);
    if (str_eq(style, "dots")) return *frames = DOTS, ARRAY_LEN(DOTS);
    if (str_eq(style, "line")) return *frames = LINE, ARRAY_LEN(LINE);
    if (str_eq(style, "braille")) return *frames = BRAILLE, ARRAY_LEN(BRAILLE);
    return *frames = CENTERED, ARRAY_LEN(CENTERED);
}

/* unknown styles fall back to `centered` */
static const char *norm_style(const char *s) {
    return str_eq(s, "pulse") || str_eq(s, "dots") || str_eq(s, "line") || str_eq(s, "braille") ? s : "centered";
}

/* JS String.prototype.trim whitespace (ASCII + the common Unicode spaces) */
static size_t ws_len(const char *p) {
    unsigned char c = (unsigned char)*p;
    if (c == ' ' || (c >= 0x09 && c <= 0x0d)) return 1;
    if (c == 0xc2 && (unsigned char)p[1] == 0xa0) return 2;
    if (c == 0xef && (unsigned char)p[1] == 0xbb && (unsigned char)p[2] == 0xbf) return 3;
    if (c == 0xe2 && (unsigned char)p[1] == 0x80 &&
        (((unsigned char)p[2] >= 0x80 && (unsigned char)p[2] <= 0x8a) || (unsigned char)p[2] == 0xa8 ||
         (unsigned char)p[2] == 0xa9 || (unsigned char)p[2] == 0xaf))
        return 3;
    if (c == 0xe3 && (unsigned char)p[1] == 0x80 && (unsigned char)p[2] == 0x80) return 3;
    return 0;
}

static char *js_trim(const char *s) {
    while (*s) {
        size_t n = ws_len(s);
        if (!n) break;
        s += n;
    }
    size_t end = 0, i = 0, len = strlen(s);
    while (i < len) {
        size_t n = ws_len(s + i);
        if (n) i += n;
        else {
            int k = utf8_decode(s + i, len - i, &(uint32_t){0});
            i += k;
            end = i;
        }
    }
    return xstrndup(s, end);
}

/* sanitizeTerminalTitlePart: drop U+0000–U+001F and U+007F–U+009F, trim; NULL when nothing remains */
char *ui_title_sanitize(const char *s) {
    if (!s) return NULL;
    sb_t b = SB_INIT;
    size_t len = strlen(s);
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        if (!(cp < 0x20 || (cp >= 0x7f && cp <= 0x9f))) sb_appendn(&b, s + i, (size_t)k);
        i += (size_t)k;
    }
    char *raw = sb_detach(&b);
    char *t = js_trim(raw);
    free(raw);
    if (!*t) {
        free(t);
        return NULL;
    }
    return t;
}

/* buildTerminalTitleWithState */
char *ui_title_compose(const char *label, run_state_t state, int frame, bool enabled, const char *style, bool static_host) {
    if (!enabled) return label ? xasprintf(DEFAULT_TITLE ": %s", label) : xstrdup(DEFAULT_TITLE);
    const char *const *frames;
    size_t n = ui_title_spinner_frames(style, &frames);
    const char *sep = state == RUN_WORKING ? (static_host ? ":" : frames[(size_t)frame % n])
                      : state == RUN_BLOCKED ? "!"
                                             : ">";
    return label ? xasprintf(DEFAULT_TITLE " %s %s", sep, label) : xasprintf(DEFAULT_TITLE " %s", sep);
}

/* sanitizeText (control characters but \t \n, ANSI sequences) + whitespace runs collapsed + trim, capped at `max` bytes
 * (truncateLineBytes: head + "…"), base64; NULL when nothing printable remains */
static char *encode_text(const char *text, size_t max) {
    if (!text || !*text) return NULL;
    char *plain = strchr(text, '\x1b') ? tui_strip_ansi(text) : xstrdup(text);
    sb_t b = SB_INIT;
    bool space = false;
    size_t len = strlen(plain);
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(plain + i, len - i, &cp);
        bool ctrl = (cp <= 0x08) || (cp >= 0x0b && cp <= 0x1f) || (cp >= 0x7f && cp <= 0x9f);
        size_t w = ws_len(plain + i);
        if (ctrl) {
            i += (size_t)k;
            continue;
        }
        if (w) {
            space = true;
            i += w;
            continue;
        }
        if (space && b.len) sb_putc(&b, ' ');
        space = false;
        sb_appendn(&b, plain + i, (size_t)k);
        i += (size_t)k;
    }
    free(plain);
    char *line = sb_detach(&b);
    if (!*line) {
        free(line);
        return NULL;
    }
    if (strlen(line) > max) {
        size_t cut = max - 3;
        while (cut > 0 && ((unsigned char)line[cut] & 0xc0) == 0x80) cut--;
        char *t = xasprintf("%.*s…", (int)cut, line);
        free(line);
        line = t;
    }
    char *r = base64_encode(line, strlen(line));
    free(line);
    return r;
}

static const char *state_name(run_state_t s) {
    switch (s) {
    case RUN_WORKING: return "working";
    case RUN_BLOCKED: return "blocked";
    case RUN_DONE: return "done";
    case RUN_ERROR: return "error";
    default: return "idle";
    }
}

/* run-status.ts formatReport */
char *ui_program_status_report(run_state_t state, const char *kind, const char *msg) {
    sb_t b = SB_INIT;
    sb_appendf(&b, "\x1b]7501;state=%s", state_name(state));
    if (state == RUN_BLOCKED) sb_appendf(&b, ":kind=%s", kind ? kind : "question");
    sb_append(&b, ":app=" TUI_NOTIFY_APP_NAME);
    char *m = state == RUN_BLOCKED || state == RUN_ERROR || state == RUN_WORKING ? encode_text(msg, MSG_MAX_BYTES) : NULL;
    if (m) sb_appendf(&b, ":msg=%s", m);
    free(m);
    sb_append(&b, "\x1b\\");
    return sb_detach(&b);
}

/* jobSegment: a job id as one id segment (1-32 of [A-Za-z0-9_.+-]); another id gets a stable hashed form */
static char *job_segment(const char *id) {
    size_t n = strlen(id);
#define SEGMENT_CHAR(c) (isalnum((unsigned char)(c)) || ((c) && strchr("_.+-", (c))))
    bool ok = n >= 1 && n <= 32;
    for (size_t i = 0; i < n && ok; i++) ok = SEGMENT_CHAR(id[i]);
    if (ok) return xstrdup(id);
    char prefix[23], hash[16];
    size_t k = 0;
    for (size_t i = 0; i < n && k < 22;) { /* a character, however many bytes, is one `-` */
        uint32_t cp;
        int len = utf8_decode(id + i, n - i, &cp);
        prefix[k++] = SEGMENT_CHAR(id[i]) ? id[i] : '-';
        i += (size_t)len;
    }
#undef SEGMENT_CHAR
    prefix[k] = 0;
    dock_stable_key(id, hash);
    return xasprintf("%s.%.9s", prefix, hash);
}

/* formatJobReport */
char *ui_program_status_job(const char *id, const char *title) {
    char *segment = job_segment(id), *t = encode_text(title, TITLE_MAX_BYTES);
    char *r = xasprintf("\x1b]7501;state=working:id=" JOBS_ID "/%s:app=" TUI_NOTIFY_APP_NAME "%s%s\x1b\\", segment, t ? ":title=" : "", t ? t : "");
    free(segment);
    free(t);
    return r;
}

/* #probeProgramStatus: `ESC]7501;?[:states=a,b][:...]`; a terminal that names no states takes them all */
bool ui_program_status_supported(const char *seq, size_t n, bool *supported) {
    static const char HEAD[] = "\x1b]7501;";
    if (n < sizeof HEAD - 1 || memcmp(seq, HEAD, sizeof HEAD - 1)) return false;
    seq += sizeof HEAD - 1, n -= sizeof HEAD - 1;
    if (n && seq[n - 1] == '\x07') n--;
    else if (n > 1 && seq[n - 2] == '\x1b' && seq[n - 1] == '\\') n -= 2;
    else return true;
    if (!n || seq[0] != '?' || (n > 1 && seq[1] != ':')) return true;
    char *fields = xstrndup(seq + 1, n - 1), *save = NULL;
    *supported = true;
    for (char *f = strtok_r(fields, ":", &save); f; f = strtok_r(NULL, ":", &save)) {
        char *eq = strchr(f, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = str_trim(f), *inner = NULL;
        if (!strcmp(key, "states")) {
            bool working = false, blocked = false;
            for (char *s = strtok_r(eq + 1, ",", &inner); s; s = strtok_r(NULL, ",", &inner)) {
                char *state = str_trim(s);
                working |= !strcmp(state, "working");
                blocked |= !strcmp(state, "blocked");
                free(state);
            }
            *supported = working && blocked;
        }
        free(key);
    }
    free(fields);
    return true;
}

/* ---------- runtime ---------- */

static char *g_warp_prompt; /* Warp bridge activePrompt */

/* holdBlockedStatus: a dialog waiting on the user */
typedef struct {
    int id;
    char *msg;
    const char *kind; /* "question" | "permission" */
} hold_t;

typedef struct {
    char *id, *text;
} named_t;
typedef VEC(named_t) named_list_t;

static struct {
    ui_t *u;
    bool claimed, disposed;
    /* title */
    char *label;
    char *session; /* the session's name alone, NULL without one */
    bool handoff;  /* another program has the terminal */
    run_state_t title_state;
    int frame;
    int timer;
    int interval; /* the title spinner's period (setTerminalTitleSpinnerInterval) */
    char *last_title;
    const char *style;
    char *prefix; /* tui.titlePrefix, control characters dropped and trimmed; NULL for none */
    /* program status: the event flow's status (setRunStatus), shown unless a dialog holds `blocked` */
    run_state_t status;
    char *kind, *msg;
    char *reported;
    bool supported;         /* the terminal keeps these records and shows the states */
    named_list_t calls;     /* #mainToolIntents: intents of the main run's executing calls, the newest started last */
    char *intent, *call;    /* #mainIntent and the call it names, NULL for a thinking title */
    char *wait;             /* #mainWait */
    named_list_t jobs;      /* reportedJobs: the job records the terminal holds, by record id */
    VEC(hold_t) holds; /* open dialogs, newest last */
    int next_hold;
    json_t *ended; /* the last agent_end's messages, not yet settled */
    bool startup_run;  /* set before init: a command-line prompt runs once startup ends */
    bool startup_hold; /* the boot `working` that prompt holds until its run reports (run-status.ts startup) */
} S = {.style = "centered"};

static tui_term_t *term(void) {
    if (!S.u || !S.u->tui) return NULL;
    tui_term_t *t = tui_term(S.u->tui);
    return t && t->is_tty ? t : NULL;
}

static void write_seq(const char *seq) {
    tui_term_t *t = term();
    if (!t) return;
    tui_term_puts(t, seq);
    tui_term_flush(t);
}

static bool program_status_enabled(void) { return settings_bool("terminal.programStatus", true); }
/* titleShowsState: a confirmed receiver of omc's record shows the run state, so the title leaves it out */
static bool title_state_enabled(void) { return settings_bool("tui.titleState", true) && !(S.supported && program_status_enabled()); }
/* isStaticTitleHost: WSL (ConPTY cost) and VS Code (each title change redraws its tab list, dropping close clicks)
 * keep the working title static (`:`) */
static bool static_host(void) {
#ifdef __linux__
    if (env_get("WSL_DISTRO_NAME") || env_get("WSL_INTEROP")) return true;
#endif
    return str_eq(tui_terminal_id_detect(false), "vscode");
}

/* writeTerminalTitle: the sink every title write funnels through (teardown latch, TTY gate, dedupe) */
static void write_title(const char *title) {
    if (S.disposed || !S.claimed || !term()) return;
    char *next = ui_title_sanitize(title);
    if (!next) next = xstrdup(DEFAULT_TITLE);
    if (S.last_title && !strcmp(next, S.last_title)) {
        free(next);
        return;
    }
    char *seq = xasprintf("\x1b]0;%s\x07", next);
    write_seq(seq);
    free(seq);
    free(S.last_title);
    S.last_title = next;
}

/* setTerminalTitlePrefix (omp 1eac58bdcd, #20839): control characters (BEL, ESC) could end the OSC title early */
static void load_prefix(void) {
    free(S.prefix);
    S.prefix = ui_title_sanitize(settings_str("tui.titlePrefix", ""));
}

/* a Tern terminal draws the UI: it shows the run state itself */
static bool native_title(void) { return tui_native_rendering() && !S.handoff; }

static void emit_title(void) {
    /* buildNativeTerminalTitle (omc knows no pull request to add); else tui.spinnerInterval 0 pins the working separator too */
    char *t = native_title() ? xstrdup(S.session ? S.session : "omp") : ui_title_compose(S.label, S.title_state, S.frame, title_state_enabled(), S.style, static_host() || tui_title_spinner_interval() == TUI_SPINNER_INTERVAL_STATIC);
    if (S.prefix) { /* prefixTerminalTitle: `🔵 π > label` */
        char *p = xasprintf("%s %s", S.prefix, t);
        free(t);
        t = p;
    }
    write_title(t);
    free(t);
}

static void spinner_tick(void *ud) {
    (void)ud;
    const char *const *frames;
    size_t n = ui_title_spinner_frames(S.style, &frames);
    S.frame = (int)((size_t)(S.frame + 1) % n);
    emit_title();
}

static void stop_spinner(void) {
    if (S.timer && S.u) tui_remove_timer(S.u->tui, S.timer);
    S.timer = 0;
}

static void start_spinner(void) {
    if (tui_native_rendering() || static_host() || S.disposed || S.timer || !term() || tui_title_spinner_interval() == TUI_SPINNER_INTERVAL_STATIC) return;
    S.interval = tui_title_spinner_interval();
    S.timer = tui_add_timer(S.u->tui, S.interval, true, spinner_tick, NULL);
}

/* setTerminalTitleState */
static void set_title_state(run_state_t st) {
    S.title_state = st;
    if (st == RUN_WORKING && title_state_enabled()) start_spinner();
    else stop_spinner();
    emit_title();
}

/* shownStatus: the newest open dialog, else the event flow's status */
static run_state_t shown_state(const char **kind, const char **msg) {
    if (S.holds.n) {
        *kind = S.holds.v[S.holds.n - 1].kind;
        *msg = S.holds.v[S.holds.n - 1].msg;
        return RUN_BLOCKED;
    }
    *kind = S.kind;
    *msg = S.status == RUN_WORKING ? (S.wait ? S.wait : S.intent) : S.msg;
    return S.status;
}

static void named_free(named_list_t *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i].id), free(l->v[i].text);
    vec_free(l);
}

static ssize_t named_find(const named_list_t *l, const char *id) {
    for (size_t i = 0; i < l->n; i++)
        if (!strcmp(l->v[i].id, id)) return (ssize_t)i;
    return -1;
}

/* reportJobs: the job records that changed, and `clear` for those whose job ended */
static void report_jobs(void) {
    named_list_t next = {0};
    jobs_t *jobs = S.u && S.u->app && S.u->app->env ? S.u->app->env->jobs : NULL;
    json_t *snap = jobs_running(jobs) ? jobs_snapshot(jobs) : NULL, *j;
    json_arr_foreach(snap, i, j) {
        if (!str_eq(json_get_str(j, "status"), "running")) continue;
        if (next.n == MAX_JOB_RECORDS) break;
        const char *id = json_get_str(j, "id"), *stated = json_get_str(j, "intent");
        char *title = stated && *stated ? tool_intent_label(stated) : xstrdup(json_get_str(j, "label"));
        char *segment = job_segment(id);
        vec_push(&next, ((named_t){xasprintf(JOBS_ID "/%s", segment), ui_program_status_job(id, title)}));
        free(segment);
        free(title);
    }
    json_free(snap);
    for (size_t i = 0; i < S.jobs.n; i++) {
        if (named_find(&next, S.jobs.v[i].id) >= 0) continue;
        char *seq = xasprintf("\x1b]7501;state=clear:id=%s\x1b\\", S.jobs.v[i].id);
        write_seq(seq);
        free(seq);
    }
    for (size_t i = 0; i < next.n; i++) {
        ssize_t at = named_find(&S.jobs, next.v[i].id);
        if (at < 0 || strcmp(S.jobs.v[at].text, next.v[i].text)) write_seq(next.v[i].text);
    }
    named_free(&S.jobs);
    S.jobs = next;
}

/* run-status.ts report / clear */
static void report(void) {
    if (S.disposed || !program_status_enabled() || !term()) return;
    const char *kind, *msg;
    run_state_t st = shown_state(&kind, &msg);
    char *next = ui_program_status_report(st, kind, msg);
    if (S.reported && !strcmp(next, S.reported)) {
        free(next);
    } else {
        write_seq(next);
        free(S.reported);
        S.reported = next;
    }
    report_jobs();
}

void ui_signals_jobs(void) {
    if (!S.u || S.disposed || !program_status_enabled() || !term()) return;
    if (S.jobs.n || (S.u->app && S.u->app->env && jobs_running(S.u->app->env->jobs))) report_jobs();
}

static void clear_report(void) {
    if (!S.reported && !S.jobs.n) return;
    named_free(&S.jobs);
    free(S.reported);
    S.reported = NULL;
    write_seq("\x1b]7501;state=clear\x1b\\");
}

/* publish: the title separator and the OSC 7501 record follow the shown status */
static void publish(void) {
    const char *kind, *msg;
    run_state_t st = shown_state(&kind, &msg);
    set_title_state(st == RUN_WORKING ? RUN_WORKING : st == RUN_BLOCKED ? RUN_BLOCKED : RUN_IDLE);
    report();
}

/* ---------- what the main run is doing (setRunActivity) ---------- */

static void drop_activity(void) {
    named_free(&S.calls);
    free(S.intent), free(S.call), free(S.wait);
    S.intent = S.call = S.wait = NULL;
}

/* #setMainIntent */
static void set_intent(const char *call, const char *intent) {
    char *c = call ? xstrdup(call) : NULL, *t = intent ? xstrdup(intent) : NULL;
    free(S.call), free(S.intent);
    S.call = c, S.intent = t;
    report();
}

void ui_signals_activity_call(const char *id, const char *intent) {
    if (S.status != RUN_WORKING || !id || !intent) return;
    ssize_t at = named_find(&S.calls, id);
    if (at >= 0) {
        free(S.calls.v[at].id), free(S.calls.v[at].text);
        memmove(&S.calls.v[at], &S.calls.v[at + 1], (S.calls.n - (size_t)at - 1) * sizeof S.calls.v[0]);
        S.calls.n--;
    }
    vec_push(&S.calls, ((named_t){xstrdup(id), xstrdup(intent)}));
    set_intent(id, intent);
}

void ui_signals_activity_call_end(const char *id) {
    ssize_t at = id ? named_find(&S.calls, id) : -1;
    if (at < 0) return;
    bool named = str_eq(S.call, id);
    free(S.calls.v[at].id), free(S.calls.v[at].text);
    memmove(&S.calls.v[at], &S.calls.v[at + 1], (S.calls.n - (size_t)at - 1) * sizeof S.calls.v[0]);
    S.calls.n--;
    if (named && S.calls.n) set_intent(vec_last(&S.calls).id, vec_last(&S.calls).text);
}

void ui_signals_activity_title(const char *title) {
    if (S.status == RUN_WORKING && title) set_intent(NULL, title);
}

void ui_signals_activity_reply(bool calls) {
    if (!calls && !S.calls.n && S.intent) set_intent(NULL, NULL);
}

void ui_signals_activity_wait(const char *label) {
    if ((label && S.status != RUN_WORKING) || str_eq(label, S.wait) || (!label && !S.wait)) return;
    char *l = label ? xstrdup(label) : NULL;
    free(S.wait);
    S.wait = l;
    report();
}

bool ui_signals_response(const char *seq, size_t n) {
    bool supported = S.supported;
    if (!ui_program_status_supported(seq, n, &supported)) return false;
    if (S.u && !S.disposed && supported != S.supported) {
        S.supported = supported;
        set_title_state(S.title_state);
    }
    return true;
}

void ui_signals_run_status(run_state_t state, const char *kind, const char *msg) {
    S.startup_hold = false;
    if (state != RUN_WORKING) drop_activity();
    S.status = state;
    free(S.kind);
    free(S.msg);
    S.kind = kind ? xstrdup(kind) : NULL;
    S.msg = msg ? xstrdup(msg) : NULL;
    publish();
}

int ui_signals_hold_blocked(const char *kind, const char *msg) {
    hold_t h = {++S.next_hold, msg ? xstrdup(msg) : NULL, str_eq(kind, "permission") ? "permission" : "question"};
    vec_push(&S.holds, h);
    publish();
    return h.id;
}

void ui_signals_release_blocked(int id) {
    for (size_t i = 0; i < S.holds.n; i++) {
        if (S.holds.v[i].id != id) continue;
        free(S.holds.v[i].msg);
        memmove(&S.holds.v[i], &S.holds.v[i + 1], (S.holds.n - i - 1) * sizeof S.holds.v[0]);
        S.holds.n--;
        publish();
        return;
    }
}

static void drop_holds(void) {
    for (size_t i = 0; i < S.holds.n; i++) free(S.holds.v[i].msg);
    S.holds.n = 0;
}

/* getFallbackTerminalTitle: the resolved cwd's basename (none for the root) */
static char *cwd_label(const char *cwd) {
    if (!cwd || !*cwd) return NULL;
    char *r = realpath(cwd, NULL);
    char *p = r ? r : xstrdup(cwd);
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    const char *base = strrchr(p, '/');
    base = base ? base + 1 : p;
    char *out = *base ? ui_title_sanitize(base) : NULL;
    free(p);
    return out;
}

void ui_signals_session_title(void) {
    if (!S.u) return;
    app_t *a = S.u->app;
    char *name = ui_title_sanitize(ui_session_title(S.u));
    free(S.label);
    free(S.session);
    S.session = name ? xstrdup(name) : NULL;
    S.label = name ? name : cwd_label(a ? a->cwd : NULL);
    emit_title();
    ui_title_session_changed();
}

/* omp reports `idle` in every terminal here; outside Tern omc's output stays what it was, unless a paused run was open */
void ui_signals_session_replaced(void) {
    if (!S.u || (!tui_tern_pane() && !S.ended)) return;
    json_free(S.ended);
    S.ended = NULL;
    ui_signals_run_status(RUN_IDLE, NULL, NULL);
    ui_title_idle(S.u);
}

void ui_signals_session_new(void) {
    ui_title_session_changed(); /* newSession's change callback runs before the retitle */
    ui_signals_session_title();
    ui_signals_session_replaced();
}

void ui_signals_renderer_changed(void) {
    if (!S.u || S.disposed) return;
    if (tui_native_rendering()) stop_spinner();
    else if (S.title_state == RUN_WORKING && title_state_enabled()) start_spinner();
    emit_title();
}

void ui_signals_handoff(bool on) {
    if (!S.u || S.handoff == on) return;
    S.handoff = on;
    emit_title();
}

/* resendProgramStatus: `done` and `error` survive a shell prompt, so only the others are reported again */
void ui_signals_resumed(void) {
    const char *kind, *msg;
    run_state_t st = shown_state(&kind, &msg);
    if (st != RUN_DONE && st != RUN_ERROR) {
        free(S.reported);
        S.reported = NULL;
    }
    named_free(&S.jobs);
    report();
    program_resume_resend();
}

void ui_signals_settings_changed(void) {
    if (!S.u || S.disposed) return;
    const char *style = norm_style(settings_str("tui.titleSpinner", "centered"));
    bool restyled = strcmp(style, S.style) != 0;
    if (restyled) {
        S.style = style;
        S.frame = 0;
        stop_spinner();
    }
    if (S.title_state == RUN_WORKING && title_state_enabled()) start_spinner();
    else stop_spinner();
    load_prefix();
    emit_title();
    if (program_status_enabled()) report();
    else clear_report();
}

bool ui_signals_blocked(void) { return S.holds.n > 0; }

static void settings_changed_cb(void *ud) {
    (void)ud;
    ui_apply_motion();
    /* setTerminalTitleSpinnerInterval: re-arm a live spinner so the new cadence applies immediately */
    if (tui_title_spinner_interval() != S.interval) {
        S.interval = tui_title_spinner_interval();
        S.frame = 0;
        if (S.timer && S.interval == TUI_SPINNER_INTERVAL_STATIC) stop_spinner();
        else if (S.timer) {
            stop_spinner();
            start_spinner();
        } else if (S.title_state == RUN_WORKING && title_state_enabled()) start_spinner();
        emit_title();
    }
    ui_signals_settings_changed();
    ui_recap_refresh();
}

/* settings listener: may run on any thread, hop to the UI thread */
static void on_settings_change(void *ud) {
    ui_t *u = ud;
    if (u && u->tui) tui_post(u->tui, settings_changed_cb, NULL);
}

void ui_signals_init(ui_t *u) {
    S.u = u;
    settings_on_change(on_settings_change, u);
    if (term()) write_seq("\x1b[22;2t"); /* pushTerminalTitle */
    S.claimed = true;
    S.disposed = false;
    S.style = norm_style(settings_str("tui.titleSpinner", "centered"));
    S.interval = tui_title_spinner_interval();
    load_prefix();
    /* setTerminalTitleStateEnabled: emits before the session label is known (`π >`) */
    if (S.title_state == RUN_WORKING && title_state_enabled()) start_spinner();
    emit_title();
    /* initProgramStatus({startupRun}): the first report is `working`, not the `idle` a supervisor waiting on
     * this terminal would take as finished before the prompt even starts; the title turns to the spinner right
     * after its idle first write (omp: `π >`, `π *`, then the report) */
    drop_holds(); /* a UI starts with no dialog open */
    S.startup_hold = S.startup_run;
    S.startup_run = false;
    if (S.startup_hold) {
        S.status = S.title_state = RUN_WORKING;
        if (title_state_enabled()) start_spinner();
        emit_title();
    }
    report(); /* setProgramStatusEnabled */
    if (!tui_inside_multiplexer()) write_seq("\x1b]7501;?\x1b\\"); /* a multiplexer leaks replies */
    ui_title_session_init(u);
    ui_signals_session_title();
    ui_recap_init(u);
    ui_signals_session_start();
}

void ui_signals_dispose(ui_end_t how) {
    if (!S.u || S.disposed) return;
    ui_title_session_end(how);
    settings_off_change(on_settings_change, S.u);
    ui_recap_dispose();
    stop_spinner();
    S.disposed = true;
    free(S.last_title);
    S.last_title = NULL;
    if (how != UI_END_KILLED || !tui_tern_pane()) { /* a killed omp leaves its tab as it is, for the session that comes back */
        clear_report();
        if (term()) write_seq("\x1b]0;\x07\x1b[23;2t"); /* popTerminalTitle */
    }
    free(S.reported);
    S.reported = NULL;
    free(S.label);
    free(S.kind);
    free(S.msg);
    free(S.prefix);
    free(S.session);
    S.label = S.session = S.kind = S.msg = S.prefix = NULL;
    drop_activity();
    named_free(&S.jobs);
    S.supported = false;
    drop_holds();
    free(S.holds.v);
    memset(&S.holds, 0, sizeof S.holds);
    json_free(S.ended);
    S.ended = NULL;
    S.u = NULL; /* its ui lives on run_interactive_mode's stack; omc_main can run again in this process */
    free(g_warp_prompt);
    g_warp_prompt = NULL;
}

/* ---------- Warp CLI-agent events (modes/warp-events.ts) ---------- */

/* Warp negotiated its structured CLI-agent OSC protocol; it then drives native completion UX itself */
static bool warp_protocol_active(void) {
    const char *v = env_get("WARP_CLI_AGENT_PROTOCOL_VERSION");
    return v && atof(v) >= 1;
}


/* truncateEventText: the first 200 code points */
static char *event_text(const char *s) {
    size_t i = 0, n = 0, len = strlen(s ? s : "");
    while (i < len && n < 200) {
        uint32_t cp;
        i += (size_t)utf8_decode(s + i, len - i, &cp);
        n++;
    }
    return xstrndup(s ? s : "", i);
}

/* `\x1b]777;notify;warp://cli-agent;<json>\x07`, the envelope after the event's own fields; DCS-wrapped under
 * tmux, with an outer BEL for the attention-worthy events */
static void warp_emit(json_t *ev) {
    if (!warp_protocol_active() || !S.u || S.disposed) {
        json_free(ev);
        return;
    }
    app_t *a = S.u->app;
    const char *cwd = a && a->cwd ? a->cwd : "";
    json_set_int(ev, "v", 1);
    json_set_str(ev, "agent", "omp"); /* Warp resolves the agent through CLIAgent.command_prefix() */
    json_set_str(ev, "session_id", a && a->session ? session_id(a->session) : "");
    json_set_str(ev, "cwd", cwd);
    const char *base = strrchr(cwd, '/');
    json_set_str(ev, "project", base ? base + 1 : cwd);
    json_set_str(ev, "plugin_version", OMC_VERSION);
    char *body = json_dump(ev, 0);
    char *osc = xasprintf("\x1b]777;notify;warp://cli-agent;%s\x07", body);
    if (!tui_inside_tmux()) write_seq(osc);
    else {
        const char *name = json_get_str(ev, "event");
        bool ring = str_eq(name, "stop") || str_eq(name, "stop_failure") || str_eq(name, "permission_request") ||
                    str_eq(name, "question_asked");
        char *w = tui_wrap_tmux_passthrough(osc);
        if (ring) {
            char *r = xasprintf("%s\x07", w);
            free(w);
            w = r;
        }
        write_seq(w);
        free(w);
    }
    free(osc);
    free(body);
    json_free(ev);
}

static json_t *warp_event(const char *name) {
    json_t *e = json_obj();
    json_set_str(e, "event", name);
    return e;
}

void ui_signals_session_start(void) {
    session_pins_sync(); /* #syncSessionPinned: at startup and on session switch, picking up other instances' pins */
    free(g_warp_prompt);
    g_warp_prompt = NULL;
    warp_emit(warp_event("session_start"));
}

void ui_signals_user_message(const json_t *msg) {
    if (!str_eq(json_get_str(msg, "role"), "user") || json_get_bool(msg, "synthetic", false) ||
        str_eq(json_get_str(msg, "attribution"), "agent"))
        return;
    const json_t *c = json_get(msg, "content");
    sb_t b = SB_INIT;
    if (json_is_str(c)) sb_append(&b, json_sv(c));
    json_t *blk;
    json_arr_foreach(json_is_arr(c) ? c : NULL, i, blk) if (str_eq(json_get_str(blk, "type"), "text")) sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
    free(g_warp_prompt);
    g_warp_prompt = event_text(sb_cstr(&b));
    sb_free(&b);
    json_t *e = warp_event("prompt_submit");
    json_set_str(e, "query", g_warp_prompt);
    warp_emit(e);
}

static bool silent_abort(const json_t *m) { return str_eq(json_get_str(m, "errorMessage"), "__omp.silent_abort__"); }
static bool user_interrupt(const json_t *m) { /* isInterruptReason */
    return str_eq(json_get_str(m, "errorMessage"), "Interrupted by user") || str_eq(json_get_str(m, "errorMessage"), "Stopped by parent agent");
}

/* lastAssistantStop */
static void warp_stop(const json_t *msgs) {
    json_t *e = NULL;
    for (size_t i = json_len(msgs); i-- > 0 && !e;) {
        const json_t *m = json_at(msgs, i);
        if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
        sb_t t = SB_INIT;
        json_t *blk;
        json_arr_foreach(json_get_arr(m, "content"), k, blk) if (str_eq(json_get_str(blk, "type"), "text")) sb_append(&t, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
        const char *stop = json_get_str(m, "stopReason"), *err = json_get_str(m, "errorMessage");
        char *response = t.len ? xstrdup(sb_cstr(&t)) : NULL;
        sb_free(&t);
        if (!response && err && *err && !silent_abort(m) &&
            (str_eq(stop, "error") || (str_eq(stop, "aborted") && !user_interrupt(m))))
            response = xstrdup(err);
        const char *ev = "stop", *etype = NULL;
        if (str_eq(stop, "error")) ev = "stop_failure", etype = "error";
        else if (str_eq(stop, "aborted") && !silent_abort(m) && !user_interrupt(m) && err && *err)
            ev = "stop_failure", etype = "aborted";
        e = warp_event(ev);
        if (g_warp_prompt) json_set_str(e, "query", g_warp_prompt);
        char *r = event_text(response ? response : "");
        json_set_str(e, "response", r);
        free(r);
        free(response);
        if (etype) json_set_str(e, "error_type", etype);
    }
    if (!e) {
        e = warp_event("stop");
        if (g_warp_prompt) json_set_str(e, "query", g_warp_prompt);
        json_set_str(e, "response", "");
    }
    warp_emit(e);
}

/* ---------- agent events ---------- */

void ui_signals_agent_start(void) {
    ui_recap_invalidate();
    json_free(S.ended);
    S.ended = NULL;
    drop_activity();
    ui_signals_run_status(RUN_WORKING, NULL, NULL);
    if (S.u) ui_title_busy(S.u, UI_BUSY_RUN, true);
}

void ui_signals_tool_start(const char *tool_call_id, const char *tool_name, const json_t *args) {
    if (!str_eq(tool_name, "ask") || !tool_call_id) return;
    /* AskTool.execute sends its notification before the UI handles the call's tool_execution_start */
    ui_signals_ask_waiting();
    json_t *qa = warp_event("question_asked");
    json_set_str(qa, "summary", "Waiting for your answer");
    warp_emit(qa);
}

void ui_signals_approval_requested(const char *tool_call_id, const char *tool_name, const char *msg) {
    json_t *e = warp_event("permission_request");
    json_set_str(e, "tool_name", tool_name ? tool_name : "");
    char *summary = xasprintf("omp wants to run %s", tool_name ? tool_name : "");
    json_set_str(e, "summary", summary);
    free(summary);
    warp_emit(e);
}

void ui_signals_approval_resolved(void) { warp_emit(warp_event("permission_replied")); }

void ui_signals_tool_end(const char *tool_call_id, const char *tool_name) {
    json_t *tc = warp_event("tool_complete");
    json_set_str(tc, "tool_name", tool_name ? tool_name : "");
    warp_emit(tc);
}

static const json_t *sig_last_assistant(const json_t *msgs) {
    for (size_t i = json_len(msgs); i-- > 0;) {
        const json_t *m = json_at(msgs, i);
        if (str_eq(json_get_str(m, "role"), "assistant")) return m;
    }
    return NULL;
}


static void notify(const char *title, const char *body, const char *type, const char *urgency) {
    tui_term_t *t = S.u && S.u->tui ? tui_term(S.u->tui) : NULL;
    tui_notification_t n = {title, body, type, urgency};
    tui_notify_send(t, &n);
}

static const char *session_title(void) {
    const char *t = ui_session_title(S.u);
    return t && *t ? t : TUI_NOTIFY_APP_NAME;
}

void ui_signals_run_settled(const json_t *run_messages, bool interrupted) {
    /* #settledRunStatus (a dialog still open shows over it) */
    const json_t *last = sig_last_assistant(run_messages);
    const char *stop = last ? json_get_str(last, "stopReason") : NULL;
    if (interrupted) ui_signals_run_status(RUN_IDLE, NULL, NULL);
    else if (str_eq(stop, "error")) ui_signals_run_status(RUN_ERROR, NULL, json_get_str(last, "errorMessage"));
    else if (!last || str_eq(stop, "aborted")) ui_signals_run_status(RUN_IDLE, NULL, NULL);
    else ui_signals_run_status(RUN_DONE, NULL, NULL);
    if (S.u) ui_title_busy(S.u, UI_BUSY_RUN, false);
    if (interrupted) return;
    /* sendErrorNotification */
    if (!warp_protocol_active() && str_eq(settings_str("error.notify", "off"), "on") && str_eq(stop, "error"))
        notify(session_title(), "Stopped with error", "error", NULL);
    /* sendCompletionNotification */
    if (!str_eq(settings_str("completion.notify", "on"), "off") && !warp_protocol_active() && !str_eq(stop, "aborted") &&
        !str_eq(stop, "error"))
        notify(session_title(), "Complete", "completion", NULL);
}

/* the plan review opened: a plan awaits approval (omp 24705e1a07; completion.notify, like the completion toast) */
void ui_signals_plan_ready(void) {
    if (str_eq(settings_str("completion.notify", "on"), "off")) return;
    notify(session_title(), "Plan ready for approval", "completion", NULL);
}

void ui_signals_agent_end(const json_t *run_messages) {
    json_free(S.ended);
    S.ended = run_messages ? json_clone(run_messages) : json_arr();
}

void ui_signals_set_startup_run(bool on) { S.startup_run = on; }

void ui_signals_hold_accepted(void) {
    if (S.status == RUN_WORKING) return; /* left to whatever reported it */
    ui_signals_run_status(RUN_WORKING, NULL, NULL);
    S.startup_hold = true; /* a later transition replaces the hold (ui_signals_run_status clears it) */
}

void ui_signals_settle_startup(void) {
    if (!S.startup_hold) return;
    S.startup_hold = false;
    ui_signals_run_status(RUN_IDLE, NULL, NULL);
}

bool ui_signals_settle(void) {
    if (!S.ended) return false;
    json_t *m = S.ended;
    S.ended = NULL;
    const json_t *last = sig_last_assistant(m);
    const char *stop = last ? json_get_str(last, "stopReason") : NULL;
    bool done = last && !str_eq(stop, "error") && !str_eq(stop, "aborted");
    ui_signals_run_settled(m, false);
    warp_stop(m);
    ui_recap_settled(m);
    json_free(m);
    return done;
}

void ui_signals_stopped_waiting(void) {
    if (!S.ended) return;
    json_free(S.ended);
    S.ended = NULL;
    ui_signals_run_settled(NULL, true);
}

void ui_signals_ask_waiting(void) {
    if (str_eq(settings_str("ask.notify", "on"), "off")) return;
    notify(TUI_NOTIFY_APP_NAME, "Waiting for input", "ask", "normal");
}
