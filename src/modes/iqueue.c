/* iqueue.c - input that arrives while the agent (or a maintenance pass) is busy, ported from omp's
 * InputController (handleFollowUp, handleDequeue, restoreQueuedMessagesToEditor, #queueForYield),
 * CommandController (handleBashCommand, handleCompactCommand / executeCompaction, handleHandoffCommand)
 * and ui-helpers (queueCompactionMessage, flushCompactionQueue, flushPendingBashComponents).
 *
 * Enter while a run streams steers it; the follow-up key queues for when it yields. Both show in the
 * queued-messages band (ui/queue.c) until the agent delivers them, when their user message_start draws
 * them in the transcript. `!cmd`, /compact and /handoff run on their own threads so the UI keeps
 * painting and Esc cancels them; input typed meanwhile queues behind the compaction. */
#include "coding/agents.h"
#include "coding/compaction.h"
#include "coding/goal.h"
#include "coding/slashcmd.h"
#include "modes/interactive.h"

#include "config/settings.h"
#include "prompt/template.h"
#include "text/regex.h"

#include <pthread.h>

/* ---------- editor restore (InputController#restoreEntriesToEditor) ---------- */

/* #restoreEntriesToEditor's `queued` (omp 1d31aec67c): the entries return as one `=>` queue message ahead of an
 * empty draft, or as the first item of a draft already in that form; any other draft keeps the plain merge */
static bool restore_queued_to_editor(ui_t *u, const char *queued) {
    char *cur = tui_editor_get_text(u->editor);
    char *trimmed = str_trim(cur ? cur : "");
    const char *body = *trimmed ? ui_queue_shorthand(cur) : "";
    bool done = false;
    if (body) {
        strvec_t msgs = {0};
        strvec_push(&msgs, queued);
        char *b = str_trim(body);
        if (*b) ui_split_queued_messages(b, &msgs);
        free(b);
        char *text = ui_format_queue_shorthand(&msgs);
        tui_editor_set_text(u->editor, text);
        free(text);
        strvec_free(&msgs);
        done = true;
    }
    free(trimmed);
    free(cur);
    if (done) ui_queue_refresh(u);
    return done;
}

/* #restoresAsQueued: a follow-up left in the main view returns as `=>` shorthand, so Enter queues it behind the turn
 * again; a builtin command (a queued /compact) or a skill invocation returns as typed */
static bool restores_as_queued(ui_t *u, const char *text, bool follow_up) {
    if (!follow_up || u->view) return false;
    slash_parsed_t p;
    if (text[0] == '/' && slash_parse(text, &p)) {
        const slash_cmd_t *c = slash_lookup(p.name);
        bool builtin = c && (c->allow_args || !p.args || !*p.args);
        slash_parsed_free(&p);
        if (builtin) return false;
    }
    return !ix_is_skill_command(u, text);
}

static void restore_to_editor(ui_t *u, const strvec_t *texts) {
    if (!texts->n) {
        ui_queue_refresh(u);
        return;
    }
    sb_t q = SB_INIT;
    for (size_t i = 0; i < texts->n; i++) {
        if (i) sb_append(&q, "\n\n");
        sb_append(&q, texts->v[i]);
    }
    char *cur = tui_editor_get_text(u->editor);
    sb_t b = SB_INIT;
    const char *parts[2] = {sb_cstr(&q), cur ? cur : ""};
    for (int i = 0; i < 2; i++) {
        char *t = str_trim(parts[i]);
        if (*t) {
            if (b.len) sb_append(&b, "\n\n");
            sb_append(&b, parts[i]);
        }
        free(t);
    }
    tui_editor_set_text(u->editor, sb_cstr(&b));
    sb_free(&b);
    sb_free(&q);
    free(cur);
    ui_queue_refresh(u);
}

/* ---------- compaction queue (ui-helpers queueCompactionMessage / flushCompactionQueue) ---------- */

static void cq_push(ui_t *u, const char *text, const char *mode) {
    if (!u->compaction_queue) u->compaction_queue = json_arr();
    json_t *e = json_obj();
    json_set_str(e, "text", text);
    json_set_str(e, "mode", mode);
    json_push(u->compaction_queue, e);
}

static void queue_compaction_message(ui_t *u, const char *text, const char *mode) {
    cq_push(u, text, mode);
    ui_queue_refresh(u);
    add_notice(u, "state", "Queued message for after compaction");
}

/* isContinueShortcut: submitting exactly one of input.continueShortcuts resumes the agent without a visible user
 * message. While the agent is answering questions (a /guided-goal interview) a letter or digit is a plausible
 * reply, so only punctuation shortcuts apply there. */
static bool iq_is_continue_shortcut(ui_t *u, const char *t) {
    bool answering = app_goal_interview_active(u->app);
    for (size_t i = 0, n = strlen(t); answering && i < n;) {
        uint32_t cp;
        i += (size_t)utf8_decode(t + i, n - i, &cp);
        if (rx_unicode_is(cp, RX_UC_LETTER | RX_UC_DIGIT)) return false;
    }
    const json_t *list = settings_get("input.continueShortcuts"), *v;
    if (!json_is_arr(list)) return str_eq(t, ".") || str_eq(t, "c");
    json_arr_foreach(list, i, v) if (str_eq(json_sv(v), t)) return true;
    return false;
}

static void flush_compaction_queue(ui_t *u) {
    if (u->yield_compaction || !json_len(u->compaction_queue)) return;
    json_t *q = u->compaction_queue;
    u->compaction_queue = NULL;
    ui_queue_refresh(u);
    json_t *e;
    json_arr_foreach(q, i, e) {
        const char *text = json_get_str(e, "text");
        if (!text || !*text) continue;
        if (text[0] == '/' && ix_handle_command(u, text)) continue;
        if (iq_is_continue_shortcut(u, text) && !u->bg_kind) {
            ix_resume(u);
            continue;
        }
        if (!u->worker_running && !u->bg_kind) ix_start_prompt(u, text);
        else if (str_eq(json_get_str(e, "mode"), "followUp")) agent_follow_up(u->app->agent, msg_user_text(text));
        else agent_steer(u->app->agent, msg_user_text(text));
    }
    json_free(q);
    ui_queue_refresh(u);
}

/* a background compaction (/handoff) holds neither the session nor its follow-ups */
bool iq_busy(ui_t *u) { return u->bg_kind != 0 && u->bg_kind != 2; }

void iq_hold(ui_t *u, bool on) {
    u->bg_kind = on ? 3 : 0;
    if (!on) flush_compaction_queue(u);
}

/* ---------- /compact and /handoff off the UI thread ---------- */

enum { BG_COMPACT = 1, BG_HANDOFF = 2 };

typedef struct {
    ui_t *u;
    int kind;
    bool resume; /* the compaction interrupted a live turn: resume it afterwards */
    bool in_place; /* `/compact shake`: the branch was rewritten in place, no compaction entry redraws it */
    char *instructions;
    int rc;
    char *err;
} bg_t;

static void bg_done(void *p) {
    bg_t *b = p;
    ui_t *u = b->u;
    pthread_join(u->bg_thread, NULL);
    u->bg_kind = 0;
    if (b->kind == BG_HANDOFF) ui_bg_compaction_stop(u); /* the live turn keeps its working row */
    else ui_working_stop(u);
    /* ManualCompactionNoOpError (omp 858d055d2b): nothing to compact is a warning and counts as "ok" (the transcript is
     * compact either way), so a plan approval goes on to its model switch and an interrupted turn resumes */
    bool noop = cmp_noop_error(b->err);
    if (b->rc != 0 && noop) add_notice(u, "warning", b->err);
    else if (b->rc != 0) { /* executeCompaction: a background run reports like any manual compaction */
        const char *e = b->err ? b->err : "Compaction failed";
        if (!strcmp(e, "Compaction cancelled")) add_notice(u, "error", "Compaction cancelled");
        else {
            char *m = xasprintf("Compaction failed: %s", e);
            add_notice(u, "error", m);
            free(m);
        }
    } else if (b->kind != BG_COMPACT || b->in_place) {
        ui_chat_rebuild_in_place(u); /* rebuildChatFromMessages: the summary landed behind the kept tail */
        if (b->kind != BG_COMPACT) add_notice(u, "state", "Compaction complete");
    }
    if (b->kind == BG_COMPACT && u->after_compact) {
        void (*then)(ui_t *, bool, void *) = u->after_compact;
        void *ud = u->after_compact_ud;
        u->after_compact = NULL;
        u->after_compact_ud = NULL;
        then(u, b->rc == 0 || noop, ud);
    }
    if (b->resume && (b->rc == 0 || noop) && settings_bool("compaction.autoContinue", true) && !u->worker_running) {
        char *cont = prompt_load("coding-agent/prompts/system/auto-continue.md");
        if (cont) ix_start_hidden(u, cont, "auto-continue");
        free(cont);
    }
    if (b->resume && !u->worker_running) ui_chrome_turn(u, false);
    free(b->instructions);
    free(b->err);
    free(b);
    tui_request_render(u->tui);
    flush_compaction_queue(u);
    if (!u->worker_running && !u->bg_kind && !u->compaction_queue) iq_run_end(u);
    /* results that settled during the compaction go into the compacted context */
    if (!u->worker_running && !u->bg_kind) ix_job_wake(u);
}

/* the background compaction's idle hook: the UI thread applies it while no turn runs (a turn starts there) */
static void idle_commit_cb(void *p) {
    ui_t *u = p;
    u->bg_commit_posted = false;
    if (!u->worker_running && !agent_is_running(u->app->agent)) cmp_bg_apply(u->app);
}

static bool ui_idle_commit(app_t *a, void *ud) {
    UNUSED(a);
    ui_t *u = ud;
    if (!__atomic_exchange_n(&u->bg_commit_posted, true, __ATOMIC_ACQ_REL)) tui_post(u->tui, idle_commit_cb, u);
    return false; /* the wait loop sees the commit */
}

static void *bg_main(void *p) {
    bg_t *b = p;
    app_t *a = b->u->app;
    if (b->kind == BG_COMPACT) {
        /* `/compact [mode] [focus]` (already validated by the slash handler) */
        const char *mode = NULL;
        char *focus = NULL, *perr = NULL;
        if (!slash_parse_compact_args(b->instructions, &mode, &focus, &perr)) {
            b->err = perr;
            b->rc = -1;
        } else {
            b->in_place = str_eq(mode, "shake");
            b->rc = app_compact_mode(a, mode, focus, &b->err);
        }
        free(focus);
    } else {
        /* compact(focus, {mode: "handoff"}): applies at a turn boundary or, through the UI thread, once idle */
        b->rc = app_handoff_background(a, b->instructions, ui_idle_commit, b->u, &b->err);
    }
    tui_post(b->u->tui, bg_done, b);
    return NULL;
}

static void bg_start(ui_t *u, int kind, const char *instructions, bool resume) {
    bg_t *b = xcalloc(1, sizeof *b);
    b->u = u;
    b->kind = kind;
    b->resume = resume;
    b->instructions = instructions && *instructions ? xstrdup(instructions) : NULL;
    u->bg_kind = kind;
    if (kind == BG_HANDOFF) ui_bg_compaction_start(u, "Compacting context in the background", "handoff");
    else {
        const char *mode = NULL;
        char *focus = NULL, *perr = NULL;
        slash_parse_compact_args(b->instructions, &mode, &focus, &perr); /* the slash handler refused a bad one */
        ui_working_compaction(u, "Compacting context...", NULL, mode);
        free(focus);
        free(perr);
    }
    if (pthread_create(&u->bg_thread, NULL, bg_main, b) != 0) {
        u->bg_kind = 0;
        if (kind == BG_HANDOFF) ui_bg_compaction_stop(u);
        else ui_working_stop(u);
        add_notice(u, "error", "failed to start compaction thread");
        free(b->instructions);
        free(b);
    }
}

static size_t message_entries(ui_t *u) {
    size_t n = 0;
    json_t *e;
    if (u->app->session) json_arr_foreach(u->app->session->entries, i, e) if (str_eq(json_get_str(e, "type"), "message")) n++;
    return n;
}

static void compact_now(ui_t *u, const char *instructions, bool resume) {
    if (u->bg_kind) {
        add_notice(u, "error", "Compaction failed: Compaction already in progress");
        return;
    }
    if (message_entries(u) < 2) {
        add_notice(u, "warning", "Nothing to compact (no messages yet)");
        return;
    }
    bg_start(u, BG_COMPACT, instructions, resume);
}

void iq_compact(ui_t *u, const char *arg) {
    if (u->worker_running) {
        /* a manual compaction interrupts the live turn and summarizes once it has unwound */
        free(u->compact_pending);
        u->compact_pending = xstrdup(arg ? arg : "");
        agent_abort_silently(u->app->agent); /* the UI is disconnected from the turn it interrupts: no aborted line */
        app_abort(u->app);
        return;
    }
    compact_now(u, arg, false);
}

void iq_compact_then(ui_t *u, void (*then)(ui_t *u, bool ok, void *ud), void *ud) {
    if (u->bg_kind || u->after_compact) {
        add_notice(u, "error", "Compaction failed: Compaction already in progress");
        then(u, false, ud);
        return;
    }
    u->after_compact = then;
    u->after_compact_ud = ud;
    iq_compact(u, NULL);
    if (!u->bg_kind && !u->compact_pending && u->after_compact) { /* nothing to compact: switch right away */
        u->after_compact = NULL;
        u->after_compact_ud = NULL;
        then(u, true, ud);
    }
}

/* `/compact handoff [focus]`: a background mode starts right away instead of waiting for the yield */
static bool compact_is_background(const char *args) {
    const char *mode;
    char *focus = NULL, *err = NULL;
    bool bg = slash_parse_compact_args(args, &mode, &focus, &err) && str_eq(mode, "handoff");
    free(focus);
    free(err);
    return bg;
}

/* follow-up key while streaming: run the compaction once the agent yields (InteractiveMode.yieldCompaction) */
static void compact_on_yield(ui_t *u, const char *text) {
    free(u->yield_compaction);
    u->yield_compaction = xstrdup(text);
    ui_queue_refresh(u);
    add_notice(u, "state", "Queued compaction for when the agent yields");
}

/* `/handoff [focus]` = `/compact handoff [focus]`: a background compaction that neither interrupts the live turn
 * nor holds follow-ups (handleCompactTui -> handleCompactCommand -> executeCompaction) */
void iq_handoff(ui_t *u, const char *arg) {
    char *trimmed = str_trim(arg ? arg : "");
    bool local = str_eq(trimmed, "--local");
    free(trimmed);
    if (local) { /* the viewed session's brief, without a model call */
        char *m = app_local_handoff(ui_view_app(u));
        add_notice(u, "info", m);
        free(m);
        return;
    }
    if (message_entries(u) < 2) {
        add_notice(u, "warning", "Nothing to compact (no messages yet)");
        return;
    }
    if (u->bg_kind || u->app->compacting) {
        add_notice(u, "warning", "Context compaction is already in progress");
        return;
    }
    bg_start(u, BG_HANDOFF, arg, false);
}

/* ---------- `!cmd` off the UI thread (CommandController.handleBashCommand) ---------- */

#define BASH_LIVE_CAP (256u * 1024)

struct ui_bash {
    ui_t *u;
    char *cmd;
    bool exclude, python;
    msgview_t *view;
    volatile sig_atomic_t cancel;
    pthread_t th;
    pthread_mutex_t mu;
    sb_t live; /* merged output so far (tail-capped) */
    bool live_dirty;
    int timer;
    json_t *result;
};

static void bash_output(void *ud, int stream, const char *data, size_t len) {
    UNUSED(stream);
    struct ui_bash *b = ud;
    pthread_mutex_lock(&b->mu);
    sb_appendn(&b->live, data, len);
    if (b->live.len > BASH_LIVE_CAP) {
        size_t drop = b->live.len - BASH_LIVE_CAP / 2;
        const char *nl = memchr(b->live.s + drop, '\n', b->live.len - drop);
        if (nl) drop = (size_t)(nl - b->live.s) + 1;
        memmove(b->live.s, b->live.s + drop, b->live.len - drop);
        b->live.len -= drop;
        b->live.s[b->live.len] = 0;
    }
    b->live_dirty = true;
    pthread_mutex_unlock(&b->mu);
}

/* Loader cadence (80 ms): pick up streamed output (the block's painter advances the spinner) */
static void bash_tick(void *ud) {
    struct ui_bash *b = ud;
    pthread_mutex_lock(&b->mu);
    if (b->live_dirty) {
        free(b->view->output);
        b->view->output = xstrdup(sb_cstr(&b->live));
        b->live_dirty = false;
        b->view->dirty = true;
    }
    pthread_mutex_unlock(&b->mu);
    tui_request_render(b->u->tui);
}

static void bash_done(void *p) {
    struct ui_bash *b = p;
    ui_t *u = b->u;
    pthread_join(b->th, NULL);
    if (b->timer) tui_remove_timer(u->tui, b->timer);
    msgview_t *v = b->view;
    json_t *m = b->result;
    free(v->output);
    if (m) {
        v->output = xstrdup(json_get_str(m, "output") ? json_get_str(m, "output") : "");
        bool cancelled = json_get_bool(m, "cancelled", false);
        int64_t code = json_get_int(m, "exitCode", 0);
        v->is_error = cancelled || code != 0;
        json_set_int(v->args, "exitCode", code);
        if (cancelled) json_set_bool(v->args, "cancelled", true);
        /* a run in flight owns the context: the result joins it once the run ends */
        if (u->worker_running) {
            if (!u->deferred_bash) u->deferred_bash = json_arr();
            json_push(u->deferred_bash, json_clone(m));
        } else if (b->python) {
            app_record_python(u->app, m);
        } else {
            app_record_bash(u->app, m);
        }
    } else {
        v->output = xstrdup("");
        v->is_error = true;
        add_notice(u, "error", b->python ? "Python execution failed: the eval tool is unavailable" : "Bash command failed: Unknown error");
    }
    v->done = true;
    v->dirty = true;
    json_set_int(v->args, "endMs", mono_ms());
    ui_statusline_refresh_vcs(u); /* a user `!` / `$` command may have changed the checkout */
    json_free(m);
    pthread_mutex_destroy(&b->mu);
    sb_free(&b->live);
    if (u->bash == b) u->bash = NULL;
    if (u->python == b) u->python = NULL;
    free(b->cmd);
    free(b);
    tui_request_render(u->tui);
}

static void *bash_main(void *p) {
    struct ui_bash *b = p;
    b->result = b->python ? app_user_python_run(b->u->app, b->cmd, b->exclude, &b->cancel)
                          : app_user_bash_run(b->u->app, b->cmd, b->exclude, bash_output, b, &b->cancel);
    tui_post(b->u->tui, bash_done, b);
    return NULL;
}

static void run_bang(ui_t *u, const char *cmd, bool exclude, bool python) {
    struct ui_bash *b = xcalloc(1, sizeof *b);
    b->u = u;
    b->cmd = xstrdup(cmd);
    b->exclude = exclude;
    b->python = python;
    pthread_mutex_init(&b->mu, NULL);
    msgview_t *v = mv_new(MV_BASH);
    v->tool_name = xstrdup("$");
    v->args = json_obj();
    json_set_str(v->args, "command", cmd);
    json_set_int(v->args, "startMs", mono_ms());
    if (exclude) json_set_bool(v->args, "exclude", true);
    if (python) json_set_bool(v->args, "python", true);
    b->view = v;
    /* while a run streams, the block waits below the transcript until the next prompt (pendingShellContainer) */
    if (u->worker_running) tui_container_add(u->pending_shell, &v->base);
    else add_view(u, v);
    if (python) u->python = b;
    else u->bash = b;
    b->timer = tui_add_clock_timer(u->tui, NULL, bash_tick, b);
    if (pthread_create(&b->th, NULL, bash_main, b) != 0) {
        b->th = pthread_self(); /* never joined below: finish inline */
        b->result = NULL;
        tui_remove_timer(u->tui, b->timer);
        b->timer = 0;
        v->done = true;
        add_notice(u, "error", "Bash command failed: cannot start thread");
        pthread_mutex_destroy(&b->mu);
        free(b->cmd);
        free(b);
        if (python) u->python = NULL;
        else u->bash = NULL;
    }
    tui_request_render(u->tui);
}

/* move `!` blocks that ran during a turn into the transcript (flushPendingBashComponents) */
static void flush_pending_shell(ui_t *u) {
    while (u->pending_shell->children.n) {
        tui_component_t *c = u->pending_shell->children.v[0];
        tui_container_remove(u->pending_shell, c);
        tui_container_add(u->chat, c);
    }
}

static void bang(ui_t *u, const char *text) {
    bool exclude = text[1] == '!';
    char *cmd = str_trim(text + (exclude ? 2 : 1));
    if (*cmd) {
        if (u->bash) {
            char *k = ui_editor_key("app.interrupt");
            char *m = xasprintf("A bash command is already running. Press %s to cancel it first.", k);
            add_notice(u, "warning", m);
            free(m);
            free(k);
            tui_editor_set_text(u->editor, text);
        } else {
            run_bang(u, cmd, exclude, false);
        }
    }
    free(cmd);
}

static bool python_mode(const char *t) {
    size_t n = t[0] == '$' ? (t[1] == '$' ? 2 : 1) : 0;
    return n && (t[n] == ' ' || t[n] == '\t' || t[n] == '\n' || t[n] == '\r');
}

/* `$ code` / `$$ code` (CommandController.handlePythonCommand); true when the text was Python input */
static bool python(ui_t *u, const char *text) {
    if (!python_mode(text)) return false;
    bool exclude = text[1] == '$';
    char *code = str_trim(text + (exclude ? 2 : 1));
    if (!*code) {
        free(code);
        return false;
    }
    if (u->python) {
        char *k = ui_editor_key("app.interrupt");
        char *m = xasprintf("A Python execution is already running. Press %s to cancel it first.", k);
        add_notice(u, "warning", m);
        free(m);
        free(k);
        tui_editor_set_text(u->editor, text);
    } else {
        run_bang(u, code, exclude, true);
    }
    free(code);
    return true;
}

/* ---------- /queue and `->` / `=>` (InputController#queueForYield) ---------- */

void iq_queue_command(ui_t *u, const char *text) {
    strvec_t msgs = {0};
    ui_split_queued_messages(text ? text : "", &msgs);
    if (!msgs.n) {
        add_notice(u, "warning", "Usage: /queue <message> (or start a prompt with -> / =>)");
        return;
    }
    char *m;
    if (u->bg_kind == BG_COMPACT || u->yield_compaction) {
        for (size_t i = 0; i < msgs.n; i++) cq_push(u, msgs.v[i], "followUp");
        ui_queue_refresh(u);
        m = msgs.n == 1 ? xstrdup("Queued message for after compaction") : xasprintf("Queued %zu messages for after compaction", msgs.n);
        add_notice(u, "state", m);
        free(m);
        strvec_free(&msgs);
        return;
    }
    bool now = !u->worker_running && !agent_queued_count(u->app->agent);
    size_t i = 0;
    if (now) {
        ix_start_prompt(u, msgs.v[0]);
        i = 1;
        if (!u->worker_running && msgs.n > 1) {
            /* the first never reached the agent (refused at preflight): the whole list goes back as one `=>` list,
             * nothing runs ahead of it (omp e0eba274da) */
            char *cur = tui_editor_get_expanded_text(u->editor);
            if (!*cur || str_eq(cur, msgs.v[0])) {
                char *list = ui_format_queue_shorthand(&msgs);
                tui_editor_set_text(u->editor, list);
                free(list);
            }
            free(cur);
            i = msgs.n;
        }
    }
    for (; i < msgs.n; i++) agent_follow_up(u->app->agent, msg_user_text(msgs.v[i]));
    ui_queue_refresh(u);
    /* a message sent right away shows in the transcript; only the ones left waiting need a status */
    size_t waiting = now ? msgs.n - 1 : msgs.n;
    if (waiting) {
        m = now           ? xasprintf("Sent first message; queued %zu for later yields", waiting)
            : waiting == 1 ? xstrdup("Queued message for when the agent yields")
                           : xasprintf("Queued %zu messages for when the agent yields", waiting);
        add_notice(u, "state", m);
        free(m);
    }
    strvec_free(&msgs);
}

/* ---------- Enter ---------- */

/* a slash command sees the draft's staged images while it runs: whole-draft commands (/btw) take them (omp
 * wholeDraftHandler); the rest leave them, and they are dropped */
static bool command_with(ui_t *u, const char *t, json_t **attachments) {
    u->cmd_attachments = *attachments;
    bool ran = ix_handle_command(u, t);
    *attachments = u->cmd_attachments;
    u->cmd_attachments = NULL;
    return ran;
}

void iq_submit(ui_t *u, const char *t, json_t *attachments) { iq_submit_mode(u, t, attachments, false, false); }

bool iq_command_draft(const char *t, bool paste_led) { return (t[0] == '!' || python_mode(t)) && !paste_led; }

void iq_submit_mode(ui_t *u, const char *t, json_t *attachments, bool loop_body, bool paste_led) {
    app_sync_queue_modes(u->app);
    if (!*t && !json_len(attachments)) {
        json_free(attachments);
        /* empty submit while streaming with queued input: interrupt the turn; the queue is delivered next */
        if (u->worker_running && agent_has_interruptible_input(u->app->agent)) {
            agent_abort_deliver_queued(u->app->agent);
            app_abort(u->app);
        }
        return;
    }
    if (!loop_body && !json_len(attachments) && iq_is_continue_shortcut(u, t)) {
        json_free(attachments);
        if (iq_busy(u)) queue_compaction_message(u, t, "steer");
        else ix_resume(u);
        return;
    }
    /* `->` / `=>`, slash commands and `!` / `$` runs are handled locally (staged images are dropped) */
    const char *body = ui_queue_shorthand(t);
    bool local = true;
    if (body) iq_queue_command(u, body);
    else if (t[0] == '/' && command_with(u, t, &attachments)) {
    } else if (ix_side_file_command(u, t)) {
    } else if (ix_is_skill_command(u, t)) {
        /* /skill:<name>: Enter steers like free text; behind a compaction it queues as typed */
        if (loop_body) lp_set_prompt(u, t);
        else lp_capture(u, t);
        if (iq_busy(u)) {
            queue_compaction_message(u, t, "steer");
            json_free(attachments);
        } else ix_invoke_skill(u, t, attachments, false);
        return;
    } else if (paste_led) local = false; /* a pasted sigil goes out as a message, as the composer showed it */
    else if (t[0] == '!') bang(u, t);
    else if (!python(u, t)) local = false;
    if (!local && iq_busy(u)) {
        queue_compaction_message(u, t, "steer"); /* text-only behind a compaction */
        if (loop_body) lp_set_prompt(u, t);
    }
    if (local || iq_busy(u)) {
        json_free(attachments);
        return;
    }
    if (u->worker_running) {
        /* session.prompt(..., steer): custom / file / template commands expand before queueing */
        char *x = app_expand_input(u->app, t, true);
        if (!x) json_free(attachments);
        else if (json_len(attachments)) app_steer_attachments(u->app, x, attachments);
        else {
            json_free(attachments);
            agent_steer(u->app->agent, msg_user_text(x));
        }
        if (x && loop_body) lp_set_prompt(u, t);
        free(x);
        ui_queue_refresh(u);
        return;
    }
    /* while loop mode is on, an idle prompt becomes the loop prompt (armed before the run starts) */
    if (loop_body) lp_set_prompt(u, t);
    else lp_capture(u, t);
    flush_pending_shell(u);
    ix_start_prompt_with(u, t, attachments);
}

/* /btw inject (session.prompt with expandPromptTemplates off, streamingBehavior steer): a steer while the agent
 * runs, else a new turn, the text never run as a command or template. Returns whether it was admitted; *reason
 * (owned) says why not when it was refused. */
bool iq_inject(ui_t *u, const char *text, char **reason) {
    *reason = NULL;
    if (iq_busy(u)) return false; /* a compaction holds the session: the inject key retries */
    app_sync_queue_modes(u->app);
    if (!u->worker_running && !u->app->model) {
        *reason = xstrdup("No model selected.");
        return false;
    }
    /* BTW_INJECT_MESSAGE_TYPE: the user's words a side answer passed on, attributed like their own steer and drawn as
     * `btw → main` rather than a user bubble; the model reads it as a user message */
    json_t *m = msg_user_text(text);
    json_set_str(m, "customType", "btw-inject");
    json_set_bool(m, "display", true);
    json_set_str(m, "attribution", "user");
    if (u->worker_running) {
        agent_steer(u->app->agent, m);
        ui_queue_refresh(u);
        return true;
    }
    flush_pending_shell(u);
    ix_start_prompt_message(u, m);
    return true;
}

/* ---------- follow-up key (InputController.handleFollowUp) ---------- */

void iq_follow_up(ui_t *u) {
    app_sync_queue_modes(u->app);
    char *raw = tui_editor_get_expanded_text(u->editor);
    char *t = str_trim(raw);
    free(raw);
    if (!*t) {
        free(t);
        return;
    }
    tui_editor_clear(u->editor);
    ix_history_add(u, t);
    if (u->bg_kind == BG_COMPACT || u->yield_compaction) {
        queue_compaction_message(u, t, "followUp");
    } else if (!strncmp(t, "/compact", 8) && (!t[8] || t[8] == ' ') && u->worker_running && !compact_is_background(t + 8)) {
        compact_on_yield(u, t);
    } else if (t[0] == '/' && ix_handle_command(u, t)) {
        /* handled */
    } else if (ix_is_skill_command(u, t)) {
        ix_invoke_skill(u, t, NULL, true);
    } else if (u->worker_running) {
        char *x = app_expand_input(u->app, t, true);
        if (x) agent_follow_up(u->app->agent, msg_user_text(x));
        free(x);
        ui_queue_refresh(u);
    } else {
        ix_start_prompt(u, t);
    }
    free(t);
    tui_request_render(u->tui);
}

/* ---------- dequeue key (InputController.handleDequeue / #popLastQueuedMessage) ---------- */

void iq_dequeue(ui_t *u) {
    char *text = NULL;
    strvec_t st = {0};
    if (u->yield_compaction) agent_queue_texts(u->app->agent, &st, NULL);
    /* steering pops first; behind a yield compaction the follow-ups it holds go next, then the request */
    bool follow_up = false;
    if (!u->yield_compaction || st.n) {
        json_t *m = agent_pop_last_queued_ex(u->app->agent, &follow_up);
        if (m) text = agent_queued_text(m);
        json_free(m);
    }
    strvec_free(&st);
    if (!text && json_len(u->compaction_queue)) {
        json_t *last = json_arr_remove(u->compaction_queue, json_len(u->compaction_queue) - 1);
        text = xstrdup(json_get_str(last, "text") ? json_get_str(last, "text") : "");
        follow_up = !str_eq(json_get_str(last, "mode"), "steer");
        json_free(last);
    }
    if (!text && u->yield_compaction) {
        text = u->yield_compaction;
        u->yield_compaction = NULL;
        follow_up = true;
    }
    if (!text) {
        add_notice(u, "info", "No queued messages to restore");
        return;
    }
    if (restores_as_queued(u, text, follow_up) && restore_queued_to_editor(u, text)) {
        free(text);
        add_notice(u, "state", "Restored last queued message to editor");
        return;
    }
    strvec_t one = {0};
    strvec_push_own(&one, text);
    restore_to_editor(u, &one);
    strvec_free(&one);
    add_notice(u, "state", "Restored last queued message to editor");
}

/* every queued message back to the editor (Esc while working): steering, compaction steering, follow-ups,
 * the queued /compact, compaction follow-ups */
static void restore_all(ui_t *u) {
    json_t *taken = agent_take_user_queued(u->app->agent);
    strvec_t texts = {0};
    json_t *m;
    json_arr_foreach(json_get_arr(taken, "steering"), i, m) strvec_push_own(&texts, agent_queued_text(m));
    json_arr_foreach(u->compaction_queue, i, m) if (str_eq(json_get_str(m, "mode"), "steer")) strvec_push(&texts, json_get_str(m, "text"));
    json_arr_foreach(json_get_arr(taken, "followUp"), i, m) strvec_push_own(&texts, agent_queued_text(m));
    if (u->yield_compaction) strvec_push(&texts, u->yield_compaction);
    json_arr_foreach(u->compaction_queue, i, m) if (!str_eq(json_get_str(m, "mode"), "steer")) strvec_push(&texts, json_get_str(m, "text"));
    json_free(taken);
    json_free(u->compaction_queue);
    u->compaction_queue = NULL;
    free(u->yield_compaction);
    u->yield_compaction = NULL;
    restore_to_editor(u, &texts);
    strvec_free(&texts);
}

void ui_stop_agent(ui_t *u, const char *id) {
    app_t *a = agents_pin(id);
    if (!a) return;
    /* before the abort: a steer left queued would start the agent again */
    json_t *taken = agent_take_user_queued(a->agent), *m;
    agents_stop_turn(id);
    strvec_t texts = {0};
    json_arr_foreach(json_get_arr(taken, "steering"), i, m) strvec_push_own(&texts, agent_queued_text(m));
    json_arr_foreach(json_get_arr(taken, "followUp"), i, m) strvec_push_own(&texts, agent_queued_text(m));
    json_free(taken);
    if (str_eq(u->focus_id, id)) {
        restore_to_editor(u, &texts);
    } else if (texts.n) { /* this view's editor would send it elsewhere */
        for (size_t i = 0; i < texts.n; i++) tui_editor_add_history(u->editor, texts.v[i]);
        char *w = xasprintf("A message to %s was not sent. Press Up in an empty editor to recall it.", id);
        add_notice(u, "warning", w);
        free(w);
    }
    strvec_free(&texts);
    agents_unpin(a);
}

/* ---------- Esc (app.interrupt) ---------- */

/* ---------- input.confirmInterrupt (#confirmTurnStop) ---------- */

static tui_component_t *g_stop_dialog; /* the open "Stop current turn?" dialog */
static void (*g_stop_fn)(ui_t *u);

static void stop_answered(void *ud, bool yes) {
    ui_t *u = ud;
    void (*stop)(ui_t *) = g_stop_fn;
    g_stop_dialog = NULL;
    g_stop_fn = NULL;
    if (yes && u->worker_running && stop) stop(u);
}

bool iq_stop_confirmed;

void iq_confirm_turn_stop(ui_t *u, void (*stop)(ui_t *u)) {
    if (iq_stop_confirmed || !settings_bool("input.confirmInterrupt", false)) {
        stop(u);
        return;
    }
    if (g_stop_dialog && ui_selector_top(u) == g_stop_dialog) return; /* already asking */
    g_stop_fn = stop;
    g_stop_dialog = ui_hook_confirm(u, "Stop current turn?", "This interrupts the agent's running turn.", stop_answered, u);
}

void iq_turn_ended(ui_t *u) {
    if (g_stop_dialog) ui_hook_confirm_dismiss(u, g_stop_dialog);
}

/* whether a message's content holds output: text or reasoning that is not blank, a tool call, an image (a fallback
 * marker is none) */
static bool has_output(const json_t *msg) {
    const json_t *b;
    json_arr_foreach(json_get_arr(msg, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        const char *text = str_eq(t, "text") ? json_get_str(b, "text") : str_eq(t, "thinking") ? json_get_str(b, "thinking") : NULL;
        if (text) {
            if (text[strspn(text, " \t\r\n\f\v")]) return true;
        } else if (!str_eq(t, "fallback")) return true;
    }
    return false;
}

/* isUserAuthoredMessage: a prompt the user wrote, a user-invoked /skill: prompt or a /btw request passed to main (omc's
 * hidden custom turns are synthetic or carry another customType) */
static bool user_authored(const json_t *m) {
    if (!str_eq(json_get_str(m, "role"), "user") || json_get_bool(m, "synthetic", false)) return false;
    const char *ct = json_get_str(m, "customType");
    return !ct || ((str_eq(ct, "skill-prompt") || str_eq(ct, "btw-inject")) && str_eq(json_get_str(m, "attribution"), "user"));
}

/* #awaitingFirstOutput: the running turn answers a user prompt and emitted no assistant content yet. Any assistant
 * message or tool result after the last user prompt, even an empty one (a plan proposal's silent abort), closed that
 * prompt's turn: a plan approval or a continue shortcut has no prompt to withdraw (omp d1520c7622) */
static bool awaiting_first_output(ui_t *u) {
    pthread_mutex_lock(&u->mu);
    bool out = u->pending_partial && has_output(u->pending_partial);
    pthread_mutex_unlock(&u->mu);
    if (out || (u->cur_assistant && u->cur_assistant->msg && has_output(u->cur_assistant->msg))) return false;
    agent_t *ag = u->app->agent;
    bool awaiting = false;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = json_len(ag->messages); i > 0; i--) {
        const json_t *m = json_at(ag->messages, i - 1);
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "assistant") || str_eq(role, "toolResult")) break;
        if (user_authored(m)) {
            awaiting = true;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    return awaiting;
}

/* Esc on a running turn: queued input returns to the editor, then the turn aborts. A turn the model has not answered
 * yet (not even a reasoning token) is withdrawn instead of left as an empty reply: its prompt returns to the editor
 * (restoreUnstartedTurn); the queue comes back first so the rewind's queue clear cannot drop it */
static void stop_turn(ui_t *u) {
    if (!u->view && awaiting_first_output(u)) {
        restore_all(u);
        tc_withdraw_turn(u);
        return;
    }
    /* Esc that returns queued input to the editor backgrounds running bash instead of killing it (omp d514f0660c) */
    if (agent_has_interruptible_input(u->app->agent)) agent_detach_tools(u->app->agent);
    restore_all(u);
    app_abort_user(u->app);
}

/* session.abortRetry: the failed turn stays and the saga ends with "Retry cancelled"; a retried request that already runs is
 * aborted with it */
static void cancel_retry(ui_t *u) {
    if (u->app->retry_waiting) app_abort(u->app);
    else app_abort_user(u->app);
}

bool iq_escape(ui_t *u) {
    if (u->bg_kind == BG_HANDOFF) { /* abortCompaction: cancels the background pass, never the live response */
        cmp_bg_abort(u->app);
        return true;
    }
    if (u->bg_kind) { /* abortCompaction */
        agent_abort(u->app->agent);
        return true;
    }
    if (u->worker_running && u->app->retry_saga > 0) {
        /* a retry still waiting to send cancels at once; one whose request runs is the turn, so it asks first */
        if (u->app->retry_waiting) cancel_retry(u);
        else iq_confirm_turn_stop(u, cancel_retry);
        return true;
    }
    if (lp_escape(u)) return true; /* loop mode: Esc suspends the loop (and aborts the live turn) */
    if (u->worker_running) {
        iq_confirm_turn_stop(u, stop_turn);
        return true;
    }
    if (u->bash) {
        u->bash->cancel = 1;
        return true;
    }
    if (ui_ask_current(u)) { /* cancelAsk: no turn whose interrupt would cancel the ask waiting above (#21272) */
        ui_ask_close(u, NULL);
        return true;
    }
    char *txt = tui_editor_get_text(u->editor);
    const char *p = txt ? txt : "";
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    bool bash_mode = *p == '!', py_mode = python_mode(p), btw_mode = *p == '?' && p[1] != '?';
    free(txt);
    if (!bash_mode && u->python) {
        u->python->cancel = 1;
        return true;
    }
    if (bash_mode || py_mode || btw_mode) { /* leave bash / python / btw mode */
        tui_editor_set_text(u->editor, "");
        tui_request_render(u->tui);
        return true;
    }
    return false;
}

/* ---------- run boundaries ---------- */

void iq_user_message_start(ui_t *u, const json_t *msg) {
    msgview_t *irc = str_eq(json_get_str(msg, "role"), "user") ? ui_parent_irc_view(msg) : NULL;
    if (irc) { /* a parent steer: its sender and body, not the model-facing envelope (omp db90c0d96e) */
        toolcard_break_group(u);
        toolcard_wait_close(u);
        add_view(u, irc);
        ui_queue_refresh(u);
        return;
    }
    if (!agent_msg_user_authored(msg)) return;
    toolcard_wait_resolve(u); /* a user prompt closes the displacement window */
    if (str_eq(json_get_str(msg, "customType"), "btw-inject")) { /* BtwToMain */
        toolcard_break_group(u);
        msgview_t *v = mv_new(MV_CUSTOM);
        v->msg = json_clone(msg);
        add_view(u, v);
        ui_queue_refresh(u);
        return;
    }
    if (str_eq(json_get_str(msg, "customType"), "skill-prompt")) { /* SkillMessageComponent */
        toolcard_break_group(u);
        msgview_t *v = mv_new(MV_SKILL);
        v->msg = json_clone(msg);
        add_view(u, v);
        ui_queue_refresh(u);
        return;
    }
    char *text = agent_queued_text(msg);
    bool drawn = false;
    for (size_t i = 0; i < u->optimistic.n; i++) {
        if (!strcmp(u->optimistic.v[i], text)) {
            free(u->optimistic.v[i]);
            memmove(&u->optimistic.v[i], &u->optimistic.v[i + 1], (u->optimistic.n - i - 1) * sizeof(char *));
            u->optimistic.n--;
            drawn = true;
            break;
        }
    }
    int64_t at = json_d2i(json_get_num(msg, "timestamp", 0));
    if (drawn) ui_prompt_sent(u, text, at);
    if (!drawn) {
        toolcard_break_group(u);
        msgview_t *v = mv_new(MV_USER);
        v->text = text;
        v->images = ui_user_images(json_get_arr(msg, "content"));
        v->at = at;
        text = NULL;
        add_view(u, v);
    }
    free(text);
    ui_queue_refresh(u);
}

void iq_flush_deferred(ui_t *u) {
    json_t *m;
    json_arr_foreach(u->deferred_bash, i, m) {
        if (str_eq(json_get_str(m, "role"), "pythonExecution")) app_record_python(u->app, m);
        else app_record_bash(u->app, m);
    }
    json_free(u->deferred_bash);
    u->deferred_bash = NULL;
}

bool iq_run_end(ui_t *u) {
    strvec_free(&u->optimistic);
    iq_flush_deferred(u);
    if (iq_busy(u) || u->worker_running) return true; /* e.g. an approved plan's execution turn already started */
    if (u->compact_pending) {
        char *instr = u->compact_pending;
        u->compact_pending = NULL;
        compact_now(u, instr, true);
        free(instr);
        if (iq_busy(u)) return true;
        ui_chrome_turn(u, false);
    }
    if (u->resume_pending) { /* `.`/`c` interrupted the turn: continue from where it stopped */
        u->resume_pending = false;
        ix_resume(u);
        if (u->worker_running) return true;
    }
    bool forced = agent_take_forced_delivery(u->app->agent);
    strvec_t st = {0}, fu = {0};
    agent_queue_texts(u->app->agent, &st, &fu);
    bool queued = st.n || fu.n;
    strvec_free(&st);
    strvec_free(&fu);
    if (queued) {
        ix_start_queued_run(u);
        ui_queue_refresh(u);
        return true;
    }
    /* the forcing Enter raced the turn boundary: the loop took the message into the turn it aborted before any output */
    if (forced && app_has_unanswered_prompt(u->app)) {
        ix_resume(u);
        ui_queue_refresh(u);
        if (u->worker_running) return true;
    }
    if (u->yield_compaction) {
        const char *arg = u->yield_compaction + strlen("/compact");
        while (*arg == ' ') arg++;
        char *instr = xstrdup(arg);
        free(u->yield_compaction);
        u->yield_compaction = NULL;
        ui_queue_refresh(u);
        compact_now(u, instr, false);
        free(instr);
        if (iq_busy(u)) return true;
        flush_compaction_queue(u);
        return u->worker_running;
    }
    ui_queue_refresh(u);
    return false;
}

void iq_shutdown(ui_t *u) {
    struct ui_bash *runs[2] = {u->bash, u->python};
    for (int i = 0; i < 2; i++) {
        if (!runs[i]) continue;
        runs[i]->cancel = 1;
        pthread_join(runs[i]->th, NULL);
        json_free(runs[i]->result);
        runs[i]->result = NULL; /* bash_done is still queued on the (stopped) loop; the view is owned by the transcript */
    }
    u->bash = u->python = NULL;
    if (u->bg_kind) {
        cmp_bg_abort(u->app);
        agent_abort(u->app->agent);
        pthread_join(u->bg_thread, NULL);
        u->bg_kind = 0;
    }
    json_free(u->compaction_queue);
    u->compaction_queue = NULL;
    json_free(u->deferred_bash);
    u->deferred_bash = NULL;
    free(u->yield_compaction);
    u->yield_compaction = NULL;
    free(u->compact_pending);
    u->compact_pending = NULL;
    if (u->after_compact) {
        void (*then)(ui_t *, bool, void *) = u->after_compact;
        u->after_compact = NULL;
        then(u, false, u->after_compact_ud);
        u->after_compact_ud = NULL;
    }
    strvec_free(&u->optimistic);
    strvec_free(&u->q_steer);
    strvec_free(&u->q_follow);
}
