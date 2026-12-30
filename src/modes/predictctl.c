/* predictctl.c - composer predictions (port of omp modes/controllers/composer-prediction-controller.ts, v19.1.0).
 *
 * Once a turn completes, an ephemeral side turn on the session's model and context (the same prompt prefix, so it
 * reads the prompt cache) asks for the user's likely next message (system/composer-prediction-user.md), or with
 * `composer.predictionAlternatives` up to four of them; the composer offers them as ghost text while it is empty
 * (tui_editor_set_predictions: Tab or Right inserts one, Tab again lists the alternatives). Nothing is sent. A new
 * message, a turn start, a compaction or another session retires the prediction. The request is booked as
 * `composer-prediction` usage. Not ported: the OpenTelemetry prediction metrics (no observable behaviour), and
 * `minimizeEffort` lowers nothing because omc has no mid-conversation effort controls. */
#include "modes/interactive.h"

#include "config/settings.h"
#include "prompt/template.h"

#include <ctype.h>
#include <limits.h>

#define SKIP_REPLY "NO_PREDICTION"
#define MAX_PREDICTION_LENGTH 500 /* UTF-16 code units, as JS `length` */
#define MAX_PREDICTION_CHOICES 4
#define PREDICTION_MAX_TOKENS 4096
/* composer.predictionTimeoutMs: how long a prediction may take before it is no longer worth paying for or showing,
 * read live at each request; below this (or not a number) the default applies */
#define PREDICTION_TIMEOUT_MIN_MS 1000
#define PREDICTION_TIMEOUT_DEFAULT_MS 15000
#define USAGE_PURPOSE "composer-prediction"

/* predictionAnchor: the last message that reaches the model. omp keys on the message object, which a compaction's
 * kept tail carries over; omc's rebuilt history holds copies, so the message is matched by role and timestamp (the
 * pointer and the count only when it has no timestamp) */
typedef struct {
    const json_t *ptr;
    size_t count;
    int64_t ts;
    char role[16];
} anchor_t;

typedef struct job {
    ui_t *u;
    pthread_t th;
    volatile sig_atomic_t cancel;
    bool alternatives;
    bool deadline;      /* the composer.predictionTimeoutMs deadline aborted it */
    int timer;          /* deadline timer id */
    char *reply, *err;
    json_t *assistant;
    json_t *pending;              /* the finished reply's usage, journaled once the offer is decided */
    app_usage_owner_t owner;      /* the session/leaf the request started from */
    /* the conversation point it was made for */
    anchor_t anchor;
    app_t *view;
    bool joined;        /* pred_shutdown waited for the thread */
} job_t;

static struct {
    VEC(job_t *) running; /* every thread not yet joined, cancelled ones too */
    job_t *job;         /* in flight (owned until its done callback runs) */
    strvec_t choices;   /* the offered prediction, most likely first */
    anchor_t anchor;
    app_t *view;
    bool live;          /* choices are offered */
} P;

/* ---------- reply parsing (parseComposerPrediction / parseComposerPredictions) ---------- */

static size_t utf16_len(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0) == 0x80) continue;
        n += *p >= 0xF0 ? 2 : 1;
    }
    return n;
}

/* sanitizeText (ANSI and control characters other than \t \n dropped), then \s+ -> " " and trimmed */
static char *normalize(const char *reply) {
    char *plain = tui_strip_ansi(reply ? reply : "");
    sb_t b = SB_INIT;
    bool space = false;
    for (const unsigned char *p = (const unsigned char *)plain; *p; p++) {
        unsigned char c = *p;
        if (c == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) { /* C1 controls */
            p++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n') {
            space = true;
            continue;
        }
        if (c < 0x20 || c == 0x7F) continue;
        if (space && b.len) sb_putc(&b, ' ');
        space = false;
        sb_putc(&b, (char)c);
    }
    free(plain);
    return sb_detach(&b);
}

/* one pair of "…", “…” or `…` around the whole text */
static char *unquote(char *text) {
    size_t n = strlen(text);
    const char *open = NULL, *close = NULL;
    if (n >= 2 && text[0] == '"' && text[n - 1] == '"') open = close = "\"";
    else if (n >= 2 && text[0] == '`' && text[n - 1] == '`') open = close = "`";
    else if (n >= 6 && !strncmp(text, "\xe2\x80\x9c", 3) && !strcmp(text + n - 3, "\xe2\x80\x9d")) {
        open = "\xe2\x80\x9c";
        close = "\xe2\x80\x9d";
    }
    if (!open) return text;
    size_t ol = strlen(open), cl = strlen(close);
    char *inner = xstrndup(text + ol, n - ol - cl);
    /* the inner text holds no quote of its kind (“ and ” both for the curly pair) */
    bool ok = !strstr(inner, open) && !strstr(inner, close);
    if (ok && ol == 3 && strstr(inner, "\xe2\x80\x9c")) ok = false;
    if (!ok) {
        free(inner);
        return text;
    }
    free(text);
    char *t = str_trim(inner);
    free(inner);
    return t;
}

char *pred_parse_one(const char *reply) {
    char *text = unquote(normalize(reply));
    if (!*text || strstr(text, SKIP_REPLY) || utf16_len(text) > MAX_PREDICTION_LENGTH) {
        free(text);
        return NULL;
    }
    return text;
}

/* LIST_MARKER: ^\s*(?:[-*•]|\d{1,2}[.)])\s+ */
static const char *strip_marker(const char *line) {
    const char *p = line;
    while (isspace((unsigned char)*p)) p++;
    const char *q = NULL;
    if (*p == '-' || *p == '*') q = p + 1;
    else if (!strncmp(p, "\xe2\x80\xa2", 3)) q = p + 3;
    else if (isdigit((unsigned char)*p)) {
        const char *d = p + 1;
        if (isdigit((unsigned char)*d)) d++;
        if (*d == '.' || *d == ')') q = d + 1;
    }
    if (!q || !isspace((unsigned char)*q)) return line;
    while (isspace((unsigned char)*q)) q++;
    return q;
}

/* text.toLowerCase().replace(/[^\p{L}\p{N}]+/gu, " ").trim() || text (non-ASCII bytes count as letters) */
static char *fold_key(const char *text) {
    sb_t b = SB_INIT;
    bool gap = false;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (isalnum(*p) || *p >= 0x80) {
            if (gap && b.len) sb_putc(&b, ' ');
            gap = false;
            sb_putc(&b, (char)tolower(*p));
        } else gap = true;
    }
    if (!b.len) {
        sb_free(&b);
        return xstrdup(text);
    }
    return sb_detach(&b);
}

bool pred_parse_many(const char *reply, int max, strvec_t *out) {
    strvec_t raw = str_split(reply ? reply : "", "\n");
    strvec_t lines = {0};
    for (size_t i = 0; i < raw.n; i++) {
        size_t n = strlen(raw.v[i]);
        if (n && raw.v[i][n - 1] == '\r') raw.v[i][n - 1] = 0;
        const char *l = strip_marker(raw.v[i]);
        char *t = str_trim(l);
        bool blank = !*t;
        free(t);
        if (!blank) strvec_push(&lines, l);
    }
    strvec_free(&raw);
    strvec_t seen = {0};
    bool declined = false;
    for (size_t i = 0; i < lines.n && (int)out->n < max; i++) {
        if (!out->n && strstr(lines.v[i], SKIP_REPLY)) {
            declined = true;
            break;
        }
        char *text = pred_parse_one(lines.v[i]);
        if (!text) continue;
        size_t tl = strlen(text);
        if (i == 0 && i < lines.n - 1 && tl && text[tl - 1] == ':') { /* "Here are some options:" */
            free(text);
            continue;
        }
        char *key = fold_key(text);
        bool dup = false;
        for (size_t k = 0; k < seen.n && !dup; k++) dup = !strcmp(seen.v[k], key);
        if (dup) {
            free(key);
            free(text);
            continue;
        }
        strvec_push_own(&seen, key);
        strvec_push_own(out, text);
    }
    strvec_free(&seen);
    strvec_free(&lines);
    if (declined) strvec_free(out);
    return out->n > 0;
}

/* ---------- conversation point ---------- */

/* predictionAnchor: the last message that reaches the model and is no advisor card (borrowed pointer; compared only) */
static anchor_t anchor_of(app_t *a) {
    anchor_t an = {0};
    pthread_mutex_lock(&a->agent->mu);
    const json_t *msgs = a->agent->messages;
    an.count = json_len(msgs);
    for (size_t i = json_len(msgs); i-- > 0;) {
        const json_t *m = json_at(msgs, i);
        if (json_get_bool(m, "excludeFromContext", false)) continue;
        if (str_eq(json_get_str(m, "role"), "custom") && (str_eq(json_get_str(m, "customType"), "advisor") ||
                                                          str_eq(json_get_str(m, "customType"), "eval-state-context")))
            continue; /* the eval runtime snapshot a resume appends is no conversation point either (omp 7f59ffe5dc) */
        an.ptr = m;
        an.ts = json_get_int(m, "timestamp", 0);
        snprintf(an.role, sizeof an.role, "%s", json_get_str(m, "role") ? json_get_str(m, "role") : "");
        break;
    }
    pthread_mutex_unlock(&a->agent->mu);
    return an;
}

static bool anchor_holds(app_t *a, const anchor_t *an) {
    anchor_t now = anchor_of(a);
    if (!an->ptr) return !now.ptr && now.count == an->count;
    if (!now.ptr) return false;
    if (an->ts) return now.ts == an->ts && !strcmp(now.role, an->role);
    return now.ptr == an->ptr && now.count >= an->count;
}

static bool is_current(ui_t *u, const anchor_t *an, app_t *view) { return u->view == view && anchor_holds(ui_view_app(u), an); }

/* ---------- the side turn ---------- */

/* capFits (omp fcc33ccabd): the cap goes out only where it cannot starve the reply: it reaches the provider without
 * changing the request and reasoning does not run (omc has no per-message effort control, so a reasoning model keeps
 * the session's effort and gets no cap) */
static bool cap_fits(app_t *a) {
    const ai_model_t *m = a->model;
    if (!m || !app_ephemeral_max_tokens_preserves_request(a)) return false;
    return !m->reasoning || a->thinking == EFFORT_OFF;
}

int pred_timeout_ms(void) {
    int64_t timeout = settings_int("composer.predictionTimeoutMs", PREDICTION_TIMEOUT_DEFAULT_MS);
    return timeout < PREDICTION_TIMEOUT_MIN_MS || timeout > INT_MAX ? PREDICTION_TIMEOUT_DEFAULT_MS : (int)timeout;
}

/* RPC predict_prompt: one prediction for a host's own composer, on the caller's thread, with the TUI's prompt, parser and
 * usage record. NULL with *err unset: the model made no guess, or the conversation moved on meanwhile. */
char *pred_ask(app_t *a, volatile sig_atomic_t *cancel, char **err) {
    *err = NULL;
    anchor_t anchor = anchor_of(a);
    json_t *ctx = json_obj();
    json_set_str(ctx, "skip", SKIP_REPLY);
    char *prompt = prompt_render("coding-agent/prompts/system/composer-prediction-user.md", ctx);
    json_free(ctx);
    json_t *pending = NULL;
    app_usage_owner_t owner = {0};
    app_ephemeral_t e = {.prompt_text = prompt ? prompt : "",
                         .cancel = cancel,
                         .usage_purpose = USAGE_PURPOSE,
                         .reads_conversation = true,
                         .pending_usage = &pending,
                         .pending_owner = &owner,
                         .max_tokens = cap_fits(a) ? PREDICTION_MAX_TOKENS : 0,
                         .minimize_effort = true};
    char *reply = NULL;
    json_t *assistant = app_ephemeral_turn(a, &e, &reply, err);
    free(prompt);
    char *text = assistant && !*cancel && anchor_holds(a, &anchor) ? pred_parse_one(reply) : NULL;
    if (pending) app_note_offered_usage(a, USAGE_PURPOSE, pending, &owner, text ? reply : NULL);
    json_free(pending);
    app_usage_owner_free(&owner);
    json_free(assistant);
    free(reply);
    return text;
}

static void *job_main(void *p) {
    job_t *j = p;
    app_t *a = j->u->app;
    json_t *ctx = json_obj();
    json_set_str(ctx, "skip", SKIP_REPLY);
    if (j->alternatives) json_set_int(ctx, "choices", MAX_PREDICTION_CHOICES);
    char *prompt = prompt_render("coding-agent/prompts/system/composer-prediction-user.md", ctx);
    json_free(ctx);
    app_ephemeral_t e = {.prompt_text = prompt ? prompt : "",
                         .cancel = &j->cancel,
                         .usage_purpose = USAGE_PURPOSE,
                         .reads_conversation = true,
                         .pending_usage = &j->pending,
                         .pending_owner = &j->owner,
                         .max_tokens = cap_fits(a) ? PREDICTION_MAX_TOKENS : 0,
                         .minimize_effort = true};
    j->assistant = app_ephemeral_turn(a, &e, &j->reply, &j->err);
    free(prompt);
    tui_post(j->u->tui, pred_job_done, j);
    return NULL;
}

static void job_free(job_t *j) {
    json_free(j->pending);
    app_usage_owner_free(&j->owner);
    free(j->reply);
    free(j->err);
    json_free(j->assistant);
    free(j);
}

static void deadline_cb(void *ud) {
    job_t *j = ud;
    if (P.job != j) return;
    j->timer = 0;
    j->deadline = true;
    j->cancel = 1;
}

void pred_job_done(void *ud) {
    job_t *j = ud;
    if (!j->joined) pthread_join(j->th, NULL);
    for (size_t i = 0; i < P.running.n; i++)
        if (P.running.v[i] == j) {
            P.running.v[i] = P.running.v[--P.running.n];
            break;
        }
    ui_t *u = j->u;
    bool offered = false;
    if (P.job == j) {
        P.job = NULL;
        if (j->timer) tui_remove_timer(u->tui, j->timer);
        /* #offer: still wanted, still the same conversation point, and the model guessed */
        if (!j->cancel && j->assistant && is_current(u, &j->anchor, j->view)) {
            strvec_t choices = {0};
            bool ok;
            if (j->alternatives) ok = pred_parse_many(j->reply, MAX_PREDICTION_CHOICES, &choices);
            else {
                char *one = pred_parse_one(j->reply);
                ok = one != NULL;
                if (one) strvec_push_own(&choices, one);
            }
            if (ok) {
                strvec_free(&P.choices);
                P.choices = choices;
                P.anchor = j->anchor;
                P.view = j->view;
                P.live = true;
                offered = true;
                tui_request_render(u->tui);
            } else strvec_free(&choices);
        }
    }
    /* #recordUsage: a finished reply records whether it was offered (the only kind restore revives) and the offered
     * text (omp a64df6ce64) */
    if (j->pending) app_note_offered_usage(u->app, USAGE_PURPOSE, j->pending, &j->owner, offered ? j->reply : NULL);
    job_free(j);
}

void pred_cancel(ui_t *u) {
    if (P.job) {
        P.job->cancel = 1;
        if (P.job->timer) tui_remove_timer(u->tui, P.job->timer);
        P.job->timer = 0;
        P.job = NULL; /* its done callback frees it */
    }
    if (!P.live) return;
    P.live = false;
    strvec_free(&P.choices);
    tui_request_render(u->tui);
}

void pred_request(ui_t *u) {
    pred_cancel(u);
    if (!settings_bool("composer.predictions", true)) return;
    /* a focused subagent's "user" is the parent agent, not the person at the composer */
    if (u->focus_id || u->view) return;
    app_t *a = u->app;
    /* any draft, even whitespace, keeps the ghost hidden; a compaction would rewrite the history it reads */
    char *draft = tui_editor_get_text(u->editor);
    bool typed = draft && *draft;
    free(draft);
    if (!a->model || u->worker_running || u->bg_kind || typed) return;
    job_t *j = xcalloc(1, sizeof *j);
    j->u = u;
    j->alternatives = settings_bool("composer.predictionAlternatives", false);
    j->anchor = anchor_of(a);
    j->view = u->view;
    if (pthread_create(&j->th, NULL, job_main, j) != 0) {
        free(j);
        return;
    }
    P.job = j;
    vec_push(&P.running, j);
    j->timer = tui_add_timer(u->tui, pred_timeout_ms(), false, deadline_cb, j);
}

/* restore (omp a64df6ce64, 7f59ffe5dc): on resume, an already-journaled reply on the active branch comes back as the
 * prediction, without a side turn. Walking back from the leaf, rows that are no conversation point (advisor cards,
 * excluded rows, the eval runtime snapshot) are passed over; any other message, a compaction, a branch summary or a
 * reset ends the search; the newest prediction record counts only when it finished, was offered and has a reply. */
void pred_restore(ui_t *u) {
    pred_cancel(u);
    if (!settings_bool("composer.predictions", true) || u->focus_id || u->view) return;
    app_t *a = u->app;
    if (u->worker_running || a->compacting || !a->session) return;
    char *draft = tui_editor_get_text(u->editor);
    bool typed = draft && *draft;
    free(draft);
    if (typed) return;
    json_t *path = session_current_path(a->session);
    for (size_t i = json_len(path); i-- > 0;) {
        const json_t *e = json_at(path, i);
        const char *t = json_get_str(e, "type");
        if (str_eq(t, "message")) {
            const json_t *m = json_get(e, "message");
            const char *ct = str_eq(json_get_str(m, "role"), "custom") ? json_get_str(m, "customType") : NULL;
            if (!str_eq(ct, "advisor") && !str_eq(ct, "eval-state-context") && !json_get_bool(m, "excludeFromContext", false)) break;
        } else if (str_eq(t, "custom_message")) {
            const char *ct = json_get_str(e, "customType");
            if (!str_eq(ct, "advisor") && !str_eq(ct, "eval-state-context") && !json_get_bool(e, "excludeFromContext", false)) break;
        } else if (str_eq(t, "compaction") || str_eq(t, "branch_summary") || str_eq(t, "reset_boundary")) {
            break;
        } else if (str_eq(t, "model_usage") && str_eq(json_get_str(e, "purpose"), USAGE_PURPOSE)) {
            const json_t *c = json_get(e, "completion");
            const char *reply = json_get_str(c, "reply");
            if (!str_eq(json_get_str(e, "stopReason"), "stop") || json_get(e, "activeLeafId") || !reply || !*reply ||
                (json_is_bool(json_get(c, "offered")) && !json_get_bool(c, "offered", true)))
                break;
            bool alternatives = settings_bool("composer.predictionAlternatives", false);
            char *tr = str_trim(reply);
            bool multiline = strpbrk(tr, "\r\n") != NULL;
            free(tr);
            /* legacy records do not say whether newlines separated alternatives or wrapped one reply */
            if (!alternatives && multiline) break;
            strvec_t choices = {0};
            bool ok;
            if (alternatives) ok = pred_parse_many(reply, MAX_PREDICTION_CHOICES, &choices);
            else {
                char *one = pred_parse_one(reply);
                ok = one != NULL;
                if (one) strvec_push_own(&choices, one);
            }
            if (ok) {
                strvec_free(&P.choices);
                P.choices = choices;
                P.anchor = anchor_of(a);
                P.view = NULL;
                P.live = true;
                tui_request_render(u->tui);
            } else strvec_free(&choices);
            break;
        }
    }
    json_free(path);
}

/* the editor's predictions: the offered alternatives while they still fit the conversation */
static const strvec_t *pred_choices(void *ud) {
    ui_t *u = ud;
    if (!P.live || !P.choices.n) return NULL;
    if (!settings_bool("composer.predictions", true)) return NULL;
    /* alternatives already offered keep their list only while the setting stays on */
    if (P.choices.n > 1 && !settings_bool("composer.predictionAlternatives", false)) return NULL;
    if (!is_current(u, &P.anchor, P.view)) return NULL;
    return &P.choices;
}

static void pred_accepted(void *ud, int index) { (void)ud, (void)index; /* telemetry only */ }

static char *tab_hint(void) { return ui_editor_key("tui.input.tab"); }

void pred_attach(ui_t *u) {
    tui_editor_set_predictions(u->editor, pred_choices, pred_accepted, u);
    u->editor->prediction_tab_hint = tab_hint;
}

void pred_shutdown(ui_t *u) {
    pred_cancel(u);
    /* the posted done callbacks never run after teardown: wait for the threads here */
    for (size_t i = 0; i < P.running.n; i++) {
        P.running.v[i]->cancel = 1;
        pthread_join(P.running.v[i]->th, NULL);
        P.running.v[i]->joined = true;
    }
    P.running.n = 0;
}
