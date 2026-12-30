/* interactive mode: TUI chat (port of omp's InteractiveMode, core feature set). */
#include "tools/toolcmd.h"
#include "modes.h"
#include "coding/loginexpiry.h"
#include "coding/texttools.h"
#include "coding/ternfork.h"
#include "modes/tray.h"
#include "ui/title.h"
#include "modes/interactive.h"
#include "tools/jobtext.h"
#include "coding/schedule.h"
#include "tui/termcaps.h"
#include "tui/notify.h"
#include "ui/ui.h"
#include "tui/mention.h"
#include "tui/fsview.h"
#include "coding/migrate.h"
#include "coding/foreigncfg.h"
#include "coding/goal.h"
#include "coding/memory.h"
#include "cli/cmd.h"
#include "coding/postmortem.h"
#include "coding/restore.h"
#include "mcp/mcp.h"
#include "tools/jobs.h"
#include "prompt/template.h"
#include "coding/reqtrace.h"
#include <unistd.h>

#include "cli/args.h"
#include "coding/selfupdate.h"
#include "coding/termlaunch.h"
#include "config/auth.h"
#include "config/keybindings.h"
#include "config/settings.h"
#include "core/fs.h"
#include "core/proc.h"
#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/editor.h"
#include "tui/markdown.h"
#include "tui/native/backend.h"
#include "tui/render.h"
#include "tui/theme.h"

#include <pthread.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>
#include <sys/wait.h>
#include "ui/composer/composer.h"
#include "ui/modelbrowser.h"
#include "ui/tools/tc.h"
#include "coding/title.h"
#include "coding/agents.h"
#include "coding/modelpreset.h"
#include "coding/media.h"
#include "coding/slashcmd.h"
#include "coding/modelctl.h"
#include "session/export_html.h"
#include "session/dump.h"
#include "session/transcript.h"
#include "coding/advisor.h"
#include "ui/signals.h"
#include "ui/usage.h"
#include "session/worktree.h"
#include "tools/outsink.h"
#include <sys/stat.h>

static void maybe_plan_approval(ui_t *u, const char *tool, const json_t *result, bool is_error);

/* ---------- agent events -> UI ---------- */

typedef struct {
    ui_t *u;
    agent_event_type_t type;
    json_t *msg;
    char *id, *name;
    json_t *args;
    char *out;
    json_t *result; /* tool result {content, details} */
    bool is_error;
} uiev_t;

static void uiev_free(uiev_t *e) {
    json_free(e->msg);
    free(e->id);
    free(e->name);
    json_free(e->args);
    free(e->out);
    json_free(e->result);
    free(e);
}

/* ---------- /schedule (omp f35dec6ead): due prompts go in as user turns, queued behind a running turn ---------- */

static sched_t g_sched = {.next_id = 1};
static int g_sched_timer;
static int64_t g_sched_retry_at;
static void start_prompt(ui_t *u, const char *text);

static void sched_arm(ui_t *u);

/* #fire: hand every due prompt to the session; a compaction defers them BUSY_RETRY_MS */
static void sched_fire(void *ud) {
    ui_t *u = ud;
    g_sched_timer = 0;
    while (g_sched.prompts.n && g_sched.prompts.v[0].due_at <= now_ms()) {
        if (u->app->compacting || iq_busy(u)) {
            g_sched_retry_at = now_ms() + SCHEDULE_BUSY_RETRY_MS;
            break;
        }
        g_sched_retry_at = 0;
        char *text = xstrdup(g_sched.prompts.v[0].text);
        sched_pop(&g_sched, u->app);
        if (u->worker_running) { /* streamingBehavior followUp */
            json_t *content = json_arr();
            json_push(content, text_block(text));
            agent_follow_up(u->app->agent, msg_user_content(content));
            ui_queue_refresh(u);
        } else start_prompt(u, text);
        free(text);
    }
    sched_arm(u);
    tui_request_render(u->tui);
}

/* #runScheduledPrompts' countdown on the status line (omp.schedule), refreshed when it reads differently */
static int g_sched_status_timer;
static void sched_status(void *ud) {
    ui_t *u = ud;
    g_sched_status_timer = 0;
    int64_t now = now_ms();
    char *t = sched_format_status(&g_sched, now);
    ui_set_hook_status(u, "omp.schedule", t);
    free(t);
    int64_t delay = sched_status_refresh_ms(&g_sched, now);
    if (delay > 0) g_sched_status_timer = tui_add_timer(u->tui, (int)MIN(delay, (int64_t)2147483647), false, sched_status, u);
}

static void sched_arm(ui_t *u) {
    if (g_sched_timer) tui_remove_timer(u->tui, g_sched_timer);
    g_sched_timer = 0;
    if (g_sched_status_timer) tui_remove_timer(u->tui, g_sched_status_timer);
    sched_status(u);
    if (!g_sched.prompts.n) return;
    int64_t now = now_ms(), delay = MAX(0, MAX(g_sched.prompts.v[0].due_at - now, g_sched_retry_at - now));
    g_sched_timer = tui_add_timer(u->tui, (int)MIN(delay, (int64_t)2147483647), false, sched_fire, u);
}

/* reload: the session's snapshot after a start, resume, /new or fork; overdue prompts go out at once */
static void sched_reload(ui_t *u) {
    sched_load(&g_sched, u->app);
    g_sched_retry_at = 0;
    sched_arm(u);
}

size_t ix_schedule_count(void) { return g_sched.prompts.n; }

/* handleScheduleTui: list, cancel, or schedule the prompt written after the time; a prompt that cannot be scheduled
 * stays in the editor so a long draft is never lost to a typo in the time */
static void schedule_command(ui_t *u, const char *arg, const char *line) {
    char *when = NULL, *rest = NULL;
    int kind = sched_parse(arg, &when, &rest);
    if (kind == 0) {
        char *t = sched_format_list(&g_sched, now_ms());
        if (!g_sched.prompts.n) add_notice(u, "info", t);
        else ui_show_text_report(u, "Scheduled prompts", t); /* reportTextView */
        free(t);
    } else if (kind == 1) {
        char *t = sched_cancel_reply(&g_sched, u->app, rest);
        add_notice(u, "info", t);
        free(t);
        sched_arm(u);
    } else {
        char *err = NULL;
        int64_t due = 0, reset = 0;
        if (!*rest) err = xstrdup("Write the prompt after the time, on the same or following lines. Usage: /schedule "
                                  "<2h30m|14:05|reset> <prompt>, /schedule [list] or /schedule cancel <id>|all");
        else {
            json_t *ls = app_usage_limit_state(u->app); /* getUsageLimitState: the block omc knows of */
            if (json_is_num(json_get(ls, "resetsAtSec"))) reset = (int64_t)json_get_num(ls, "resetsAtSec", 0) * 1000;
            json_free(ls);
            sched_resolve_when(when, now_ms(), reset, &due, &err);
        }
        if (err) {
            if (tui_editor_is_empty(u->editor)) tui_editor_set_text(u->editor, line);
            add_notice(u, "warning", err);
            free(err);
        } else {
            const sched_prompt_t *p = sched_add(&g_sched, u->app, rest, due);
            char *m = p ? sched_format_confirmation(p, now_ms()) : NULL;
            if (m) add_notice(u, "info", m);
            free(m);
            sched_arm(u);
        }
    }
    free(when);
    free(rest);
}

/* ---------- the working row names the running tool's intent (event-controller.ts #setWorkingToolIntent) ---------- */

typedef struct {
    char *id, *label;
    int order;
} wintent_t;
static VEC(wintent_t) g_wi;  /* #runningToolIntents */
static strvec_t g_wi_done;   /* #hasToolCompletion: calls whose result came in this loop */
static char *g_wi_call;      /* #workingIntentCallId */
static char *g_wi_label;     /* #workingIntent */
static int g_wi_order;

/* workingIntentLabel: toolIntentLabel, trimmed, trailing dots dropped; NULL when nothing is left */
static char *working_intent_label(const char *intent) {
    if (!intent) return NULL;
    char *l = tool_intent_label(intent), *t = str_trim(l);
    free(l);
    size_t n = strlen(t);
    while (n && t[n - 1] == '.') t[--n] = 0;
    char *r = str_trim(t);
    free(t);
    if (!*r) {
        free(r);
        return NULL;
    }
    return r;
}

/* a titles thinking block's latest title (its last line), normalizeIntent'd: trimmed, trailing dots dropped; NULL when
 * nothing is left */
static char *thinking_title(const char *titles) {
    if (!titles) return NULL;
    size_t n = strlen(titles);
    while (n && isspace((unsigned char)titles[n - 1])) n--;
    size_t s = n;
    while (s && titles[s - 1] != '\n') s--;
    char *l = xstrndup(titles + s, n - s), *t = str_trim(l);
    free(l);
    size_t k = strlen(t);
    while (k && t[k - 1] == '.') t[--k] = 0;
    char *r = str_trim(t);
    free(t);
    if (!*r) {
        free(r);
        return NULL;
    }
    return r;
}

static void set_working_intent(ui_t *u, const char *id, const char *intent) {
    free(g_wi_call);
    g_wi_call = id ? xstrdup(id) : NULL;
    if ((!intent && !g_wi_label) || (intent && g_wi_label && str_eq(intent, g_wi_label))) return;
    free(g_wi_label);
    g_wi_label = intent ? xstrdup(intent) : NULL;
    if (!u->async_wait) ui_working_set_message(u, intent);
}

/* #forgetToolIntent: on completion the row goes to the newest still-running call (by start order); with none left the
 * finished call's intent stays until another intent replaces it (omp b93f6d0d64) */
static void forget_tool_intent(ui_t *u, const char *id) {
    for (size_t i = 0; i < g_wi.n; i++)
        if (str_eq(g_wi.v[i].id, id)) {
            free(g_wi.v[i].id), free(g_wi.v[i].label);
            g_wi.v[i] = g_wi.v[--g_wi.n];
            break;
        }
    if (!g_wi_call || !str_eq(g_wi_call, id)) return;
    const wintent_t *next = NULL;
    for (size_t i = 0; i < g_wi.n; i++)
        if (!next || g_wi.v[i].order > next->order) next = &g_wi.v[i];
    if (!next) return;
    char *nid = xstrdup(next->id), *nl = xstrdup(next->label);
    set_working_intent(u, nid, nl);
    free(nid), free(nl);
}

static void reset_tool_intents(void) {
    for (size_t i = 0; i < g_wi.n; i++) free(g_wi.v[i].id), free(g_wi.v[i].label);
    g_wi.n = 0;
    g_wi_order = 0;
    free(g_wi_call), free(g_wi_label);
    g_wi_call = g_wi_label = NULL;
}

/* #releaseIntentAfterReply (omp 0819b8eb07): a reply without tool calls ends the work the last intent named, so the row
 * falls back to `Working…` for whatever follows instead of implying that work still runs */
static void release_intent_after_reply(ui_t *u, const json_t *msg) {
    const char *stop = json_get_str(msg, "stopReason");
    if (str_eq(stop, "aborted") || str_eq(stop, "error") || !g_wi_label || g_wi.n) return;
    const json_t *b;
    json_arr_foreach(json_get_arr(msg, "content"), i, b) if (str_eq(json_get_str(b, "type"), "toolCall")) return;
    reset_tool_intents();
    if (!u->async_wait) ui_working_set_message(u, NULL);
}

static void ui_apply_partial(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    json_t *p = u->pending_partial;
    u->pending_partial = NULL;
    u->partial_posted = false;
    pthread_mutex_unlock(&u->mu);
    if (!p) return;
    if (!u->cur_assistant) {
        u->cur_assistant = mv_new(MV_ASSISTANT);
        u->cur_assistant->msg = json_obj();
        u->cur_assistant->streaming = true;
        add_view(u, u->cur_assistant);
        toolcard_stream_begin();
    }
    toolcard_retract_abandoned(u, p); /* omp bfa62bcba1: a provider replay abandoned previewed tool calls */
    json_free(u->cur_assistant->msg);
    u->cur_assistant->msg = p;
    u->cur_assistant->dirty = true;
    ui_assistant_streamed(u, u->cur_assistant);
    toolcard_note_message(u, p, false);
    /* omp draws a tool call's card while its arguments stream */
    json_t *blk;
    json_arr_foreach(json_get_arr(p, "content"), i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "toolCall")) continue;
        toolcard_preview(u, json_get_str(blk, "id"), json_get_str(blk, "name"), json_get(blk, "arguments"));
    }
    /* the LAST intent-bearing streamed tool call that has not completed, or thinking title, names the row */
    const json_t *content = json_get_arr(p, "content");
    for (size_t i = json_len(content); i > 0; i--) {
        const json_t *b = json_at(content, i - 1);
        if (str_eq(json_get_str(b, "type"), "thinking") && json_get_bool(b, "titles", false)) {
            char *title = thinking_title(json_get_str(b, "thinking"));
            if (!title) continue;
            set_working_intent(u, NULL, title);
            free(title);
            break;
        }
        const char *bid = json_get_str(b, "id");
        if (!str_eq(json_get_str(b, "type"), "toolCall") || !bid || strvec_contains(&g_wi_done, bid)) continue;
        const json_t *args = json_get(b, "arguments");
        if (!json_is_obj(args) || !json_is_str(json_get(args, "i"))) continue;
        char *l = working_intent_label(json_get_str(args, "i"));
        if (!l) continue;
        set_working_intent(u, bid, l);
        free(l);
        break;
    }
    tui_request_render(u->tui);
}

static void async_wait_end(ui_t *u);
static void active_model_notice(ui_t *u);

static void ui_apply_event(void *ud) {
    uiev_t *e = ud;
    ui_t *u = e->u;
    switch (e->type) {
    case AGENT_EV_MESSAGE_START: /* steered / follow-up / drained user input reaches the transcript */
        ui_usage_observe(e->msg); /* a turn's prompt starts its clock */
        if (!agent_msg_user_authored(e->msg)) break;
        ui_signals_user_message(e->msg);
        iq_user_message_start(u, e->msg);
        break;
    case AGENT_EV_MESSAGE_END:
        if (str_eq(json_get_str(e->msg, "role"), "user")) ui_async_delivered(u, e->msg);
        if (str_eq(json_get_str(e->msg, "role"), "assistant")) {
            ui_apply_partial(u);
            release_intent_after_reply(u, e->msg);
            if (!u->cur_assistant) {
                u->cur_assistant = mv_new(MV_ASSISTANT);
                add_view(u, u->cur_assistant);
            }
            json_free(u->cur_assistant->msg);
            u->cur_assistant->msg = e->msg;
            e->msg = NULL;
            ui_request_settled(u->cur_assistant);
            ui_assistant_end(u, u->cur_assistant);
            toolcard_note_message(u, u->cur_assistant->msg, true);
            toolcard_args_complete(u, u->cur_assistant->msg);
            /* a stream rule stopped the reply: its calls never run, and the turn streams them again */
            if (agent_rule_abort(u->cur_assistant->msg)) toolcard_retract_abandoned(u, NULL);
            ui_usage_row_live(u, u->cur_assistant->msg);
            u->cur_assistant = NULL;
        }
        break;
    case AGENT_EV_TOOL_START: {
        if (!strvec_contains(&g_wi_done, e->id)) { /* #handleToolExecutionStart */
            const json_t *iv = json_get(e->args, "i");
            char *intent = json_is_str(iv) ? working_intent_label(json_sv(iv)) : NULL;
            if (!intent && g_wi_call && str_eq(g_wi_call, e->id) && g_wi_label) intent = xstrdup(g_wi_label);
            if (intent) {
                wintent_t *run = NULL;
                for (size_t i = 0; i < g_wi.n && !run; i++)
                    if (str_eq(g_wi.v[i].id, e->id)) run = &g_wi.v[i];
                if (run) {
                    free(run->label);
                    run->label = xstrdup(intent);
                } else vec_push(&g_wi, ((wintent_t){xstrdup(e->id), xstrdup(intent), g_wi_order++}));
                set_working_intent(u, e->id, intent);
                free(intent);
            }
        }
        ui_signals_tool_start(e->id, e->name, e->args);
        if (!hmap_get(&u->tools, e->id)) toolcard_prior_evict(u, e->id);
        msgview_t *v = toolcard_start(u, e->id, e->name, e->args ? e->args : json_obj());
        e->args = NULL;
        hmap_put(&u->tools, e->id, v);
        toolcard_run_track(e->id, v);
        ui_tool_started(u, e->id);
        break;
    }
    case AGENT_EV_TOOL_UPDATE:
    case AGENT_EV_TOOL_END: {
        msgview_t *v = hmap_get(&u->tools, e->id);
        if (!v) break;
        free(v->output);
        v->output = e->out;
        e->out = NULL;
        json_t *pres = e->type == AGENT_EV_TOOL_END && u->app->plan_review_ui ? json_clone(e->result) : NULL;
        if (e->type == AGENT_EV_TOOL_END) {
            const json_t *det = json_get_obj(e->result, "details");
            const char *src = json_get_str(det, "source");
            if (json_get_bool(det, "__synthetic", false) &&
                (str_eq(src, "assistant_stop_error") || str_eq(src, "assistant_stop_aborted")))
                vec_push(&u->synthetic_cards, v);
        }
        /* #handleToolExecutionEnd: a failed todo call warns, its text sanitized and flattened (previewLine, LINE) */
        char *todo_warning = NULL;
        if (e->type == AGENT_EV_TOOL_END && e->is_error && str_eq(e->name, "todo")) {
            const json_t *b;
            const char *txt = NULL;
            json_arr_foreach(json_get_arr(e->result, "content"), i, b) if (!txt && str_eq(json_get_str(b, "type"), "text")) txt = json_get_str(b, "text");
            char *detail = NULL;
            if (txt) {
                char *san = tc_sanitize_line(txt);
                sb_t f = SB_INIT; /* flattenLine: whitespace runs to one space, trimmed */
                for (const char *q = san; *q;) {
                    if (isspace((unsigned char)*q)) {
                        while (isspace((unsigned char)*q)) q++;
                        if (f.len && *q) sb_putc(&f, ' ');
                    } else sb_putc(&f, *q++);
                }
                detail = tui_truncate_to_width(sb_cstr(&f), 110, NULL);
                sb_free(&f);
                free(san);
            }
            todo_warning = detail && *detail ? xasprintf("Todo update failed: %s", detail)
                                             : xstrdup("Todo update failed. Progress may be stale until todo succeeds.");
            free(detail);
        }
        json_t *todo_phases = NULL; /* #handleToolExecutionEnd: a todo result's phases (not a view) feed the HUD */
        if (e->type == AGENT_EV_TOOL_END && !e->is_error && str_eq(e->name, "todo")) {
            const json_t *det = json_get_obj(e->result, "details");
            if (!str_eq(json_get_str(det, "op"), "view") && json_is_arr(json_get(det, "phases")))
                todo_phases = json_clone(json_get(det, "phases"));
        }
        toolcard_result(u, v, e->id, e->result, e->type != AGENT_EV_TOOL_END, e->is_error);
        e->result = NULL;
        if (e->type == AGENT_EV_TOOL_END) {
            hmap_del(&u->tools, e->id);
            strvec_push(&g_wi_done, e->id);
            forget_tool_intent(u, e->id);
        }
        if (e->type == AGENT_EV_TOOL_END) ui_signals_tool_end(e->id, e->name);
        if (todo_warning) {
            add_activity_warning(u, todo_warning);
            free(todo_warning);
        }
        if (todo_phases) ui_todo_hud_set(u, todo_phases);
        if (pres) maybe_plan_approval(u, e->name, pres, e->is_error);
        json_free(pres);
        break;
    }
    case AGENT_EV_AGENT_END:
        ui_usage_run_end();
        ui_statusline_vcs_settle(u); /* the run yielded: pay a VCS read owed as too soon */
        ui_retry_restore_hidden(u);
        /* the run status follows main's run (main_run_listener), not the viewed session's */
        ui_working_stop(u);
        iq_turn_ended(u); /* the turn's "Stop current turn?" dialog closes with it */
        ui_btw_run_ended(u);
        toolcard_run_end();
        toolcard_wait_resolve(u); /* nothing else lands this run: the open wait card is final history */
        /* a run that only waits on background jobs keeps its activity window (markActivityEnd runs at the settle) */
        if (u->view) ui_title_busy(u, UI_BUSY_VIEW, false);
        u->async_hold = !u->view && app_pending_async_work(u->app) &&
                        !str_eq(json_get_str(last_assistant(u->app->agent->messages), "stopReason"), "aborted");
        if (!u->compact_pending && !u->async_hold) ui_chrome_turn(u, false); /* a /compact that interrupted the turn resumes it */
        break;
    case AGENT_EV_TURN_START:
        /* a failed turn the run continues past (turn recovery: stream-stall continuation, a preserved tool turn, a
         * retry) stops pinning its error, as omp's agent.continue() agent_start does: it shows inline instead */
        if (u->pinned_error) {
            u->pinned_error->error_pinned = false;
            u->pinned_error->dirty = true;
            u->pinned_error = NULL;
            ui_error_banner_clear(u);
        }
        break;
    case AGENT_EV_TURN_END: ui_step_caption_turn_end(u, e->msg, e->args); break;
    case AGENT_EV_AGENT_START:
        ui_usage_run_start();
        ui_statusline_vcs_mark(); /* edits made while idle */
        pred_cancel(u);
        async_wait_end(u); /* a background result woke the run: the row follows this run again */
        /* a new loop must not inherit a tool intent or thinking title */
        if (g_wi_label) ui_working_set_message(u, NULL);
        reset_tool_intents();
        strvec_free(&g_wi_done);
        u->synthetic_cards.n = 0;
        toolcard_break_group(u);
        ui_chrome_turn(u, true);
        ui_agent_start(u);
        if (u->view) ui_title_busy(u, UI_BUSY_VIEW, true);
        active_model_notice(u); /* a session that started on a plan model has had no switch to announce it */
        break;
    default: break;
    }
    tui_request_render(u->tui);
    uiev_free(e);
}

static char *result_display(const char *tool, const tool_result_t *r) {
    if (r && r->details && (!strcmp(tool, "edit") || !strcmp(tool, "write"))) {
        const char *d = json_get_str(r->details, "diff");
        if (d && *d) return xstrdup(d);
    }
    return r ? tool_result_joined_text(r) : xstrdup("");
}

/* event-controller.ts #dispatchMainEvent (omp 955aaf7e29): the program's run status (terminal title state, OSC 7501)
 * follows the main session's run, whichever session the view shows, on a subscription that survives focus changes */
typedef struct {
    agent_event_type_t type;
    json_t *messages; /* agent_end's run messages (owned) */
    char *id, *tool;  /* a call's, for the tray */
    char *text;       /* a starting call's intent, or a thinking title */
    bool calls;       /* a finished reply asks for tools */
} main_run_ev_t;

static void main_run_apply(void *p) {
    main_run_ev_t *e = p;
    if (e->type == AGENT_EV_AGENT_START) ui_signals_agent_start();
    else if (e->type == AGENT_EV_AGENT_END) ui_signals_agent_end(e->messages); /* settled when the worker ends (worker_done) */
    else if (e->type == AGENT_EV_TOOL_START) ui_signals_activity_call(e->id, e->text);
    else if (e->type == AGENT_EV_TOOL_END) ui_signals_activity_call_end(e->id);
    else if (e->type == AGENT_EV_MESSAGE_UPDATE) ui_signals_activity_title(e->text);
    else ui_signals_activity_reply(e->calls);
    if (e->type == AGENT_EV_AGENT_START || e->type == AGENT_EV_AGENT_END) ui_title_session_changed(); /* the turn may have written the session */
    if (g_ui && e->type != AGENT_EV_MESSAGE_UPDATE && e->type != AGENT_EV_MESSAGE_END) tray_follow_main(g_ui, e->type, e->id, e->tool);
    json_free(e->messages);
    free(e->id);
    free(e->tool);
    free(e->text);
    free(e);
}

static void main_run_listener(void *ud, const agent_event_t *ev) {
    ui_t *u = ud;
    char *text = NULL;
    bool calls = false;
    switch (ev->type) {
    case AGENT_EV_AGENT_START:
    case AGENT_EV_AGENT_END:
    case AGENT_EV_TOOL_END: break;
    case AGENT_EV_TOOL_START: {
        const json_t *stated = json_get(ev->args, "i");
        text = working_intent_label(ev->intent ? ev->intent : json_is_str(stated) ? json_sv(stated) : NULL);
        break;
    }
    case AGENT_EV_MESSAGE_UPDATE: { /* blocks stream in order, so only the last one can carry a new title */
        const json_t *content = json_get_arr(ev->message, "content");
        const json_t *b = json_len(content) ? json_at(content, json_len(content) - 1) : NULL;
        if (!str_eq(json_get_str(b, "type"), "thinking") || !json_get_bool(b, "titles", false)) return;
        if (!(text = thinking_title(json_get_str(b, "thinking")))) return;
        break;
    }
    case AGENT_EV_MESSAGE_END: {
        const char *stop = json_get_str(ev->message, "stopReason");
        if (!str_eq(json_get_str(ev->message, "role"), "assistant") || str_eq(stop, "aborted") || str_eq(stop, "error")) return;
        const json_t *b;
        json_arr_foreach(json_get_arr(ev->message, "content"), i, b) calls |= str_eq(json_get_str(b, "type"), "toolCall");
        break;
    }
    default: return;
    }
    main_run_ev_t *e = xcalloc(1, sizeof *e);
    e->type = ev->type;
    e->text = text;
    e->calls = calls;
    if (ev->type == AGENT_EV_AGENT_END && ev->messages) e->messages = json_clone(ev->messages);
    if (ev->type == AGENT_EV_TOOL_START || ev->type == AGENT_EV_TOOL_END) {
        e->id = xstrdup(ev->tool_call_id ? ev->tool_call_id : "");
        e->tool = xstrdup(ev->tool_name ? ev->tool_name : "");
    }
    tui_post(u->tui, main_run_apply, e);
}

static void ui_listener(void *ud, const agent_event_t *ev) {
    ui_t *u = ud;
    /* meter generation per session (AgentSession tokenRate): message start / streamed deltas / billed end */
    if (ev->message && str_eq(json_get_str(ev->message, "role"), "assistant")) {
        if (ev->type == AGENT_EV_MESSAGE_START) {
            tokrate_begin(&u->tokrate, json_get_num(ev->message, "timestamp", (double)now_ms()));
        } else if (ev->type == AGENT_EV_MESSAGE_UPDATE && ev->ai &&
                   (ev->ai->type == AI_EV_TEXT_DELTA || ev->ai->type == AI_EV_THINKING_DELTA ||
                    ev->ai->type == AI_EV_TOOLCALL_DELTA) && ev->ai->delta) {
            tokrate_push(&u->tokrate, ev->ai->delta, ev->ai->delta_len, ev->ai->type == AI_EV_THINKING_DELTA, (double)now_ms());
        } else if (ev->type == AGENT_EV_MESSAGE_END) {
            const json_t *dur = json_get(ev->message, "duration");
            double end = json_is_num(dur) ? json_get_num(ev->message, "timestamp", 0) + json_get_num(ev->message, "duration", 0)
                                          : (double)now_ms();
            tokrate_end(&u->tokrate, json_get_num(json_get_obj(ev->message, "usage"), "output", 0), end);
        }
    }
    if (ev->type == AGENT_EV_MESSAGE_UPDATE) {
        json_t *c = json_clone(ev->message);
        pthread_mutex_lock(&u->mu);
        json_free(u->pending_partial);
        u->pending_partial = c;
        bool post = !u->partial_posted;
        u->partial_posted = true;
        pthread_mutex_unlock(&u->mu);
        if (post) tui_post(u->tui, ui_apply_partial, u);
        return;
    }
    if (ev->type == AGENT_EV_TURN_END) ui_statusline_vcs_mark(); /* what the turn's tools did (thread-safe) */
    /* a user prompt, or a synthetic developer message starting a fresh run (the turn usage clock) */
    bool user_start = ev->type == AGENT_EV_MESSAGE_START &&
                      (agent_msg_user_authored(ev->message) ||
                       (str_eq(json_get_str(ev->message, "role"), "developer") && json_get_bool(ev->message, "synthetic", false)));
    /* a turn_end reaches the UI only to caption its step (display.stepSummaries) */
    bool caption_end = ev->type == AGENT_EV_TURN_END && json_len(ev->tool_results) && settings_bool("display.stepSummaries", false);
    if (!user_start && !caption_end && ev->type != AGENT_EV_MESSAGE_END && ev->type != AGENT_EV_TOOL_START &&
        ev->type != AGENT_EV_TOOL_UPDATE && ev->type != AGENT_EV_TOOL_END && ev->type != AGENT_EV_AGENT_END &&
        ev->type != AGENT_EV_AGENT_START && ev->type != AGENT_EV_TURN_START)
        return;
    uiev_t *e = xcalloc(1, sizeof(*e));
    e->u = u;
    e->type = ev->type;
    if (ev->message) e->msg = json_clone(ev->message);
    if (ev->type == AGENT_EV_AGENT_END && ev->messages) e->msg = json_clone(ev->messages);
    if (ev->tool_call_id) e->id = xstrdup(ev->tool_call_id);
    if (ev->tool_name) e->name = xstrdup(ev->tool_name);
    if (ev->args) e->args = json_clone(ev->args);
    if (caption_end) e->args = json_clone(ev->tool_results);
    /* the card renders the call as the model wrote it: the intent the loop stripped before execution comes back as
     * `i` (omp's renderers read args[INTENT_FIELD], e.g. the bash card's intent header) */
    if (ev->type == AGENT_EV_TOOL_START && ev->intent && json_is_obj(e->args) && !json_get(e->args, "i"))
        json_set_str(e->args, "i", ev->intent);
    if (ev->result) {
        e->out = result_display(ev->tool_name ? ev->tool_name : "", ev->result);
        e->result = json_obj();
        json_set(e->result, "content", ev->result->content ? json_clone(ev->result->content) : json_arr());
        if (ev->result->details) json_set(e->result, "details", json_clone(ev->result->details));
    }
    e->is_error = ev->is_error;
    tui_post(u->tui, ui_apply_event, e);
}

static void post_notice(void *x);

/* watchRequests: each request of the viewed session mounts its reply view as it is sent, so the connection line can
 * show before the provider answers. Queued work can outlive a focus change: only the viewed session's requests mount. */
typedef struct {
    app_t *app; /* compared, never read */
    reqtrace_t *t;
} req_begin_t;

static void request_begin_apply(void *p) {
    req_begin_t *e = p;
    if (g_ui && ui_view_app(g_ui) == e->app) {
        ui_request_present(g_ui, e->t);
        tui_request_render(g_ui->tui);
    }
    reqtrace_unref(e->t);
    free(e);
}

static void request_begin(void *ud, reqtrace_t *t) {
    if (!g_ui || !g_ui->tui) return;
    req_begin_t *e = xcalloc(1, sizeof *e);
    e->app = ud;
    e->t = reqtrace_ref(t);
    tui_post(g_ui->tui, request_begin_apply, e);
}

void ix_view_subscribe(ui_t *u, app_t *a, bool on) {
    if (!a || !a->agent) return;
    if (on) agent_subscribe(a->agent, ui_listener, u);
    else agent_unsubscribe(a->agent, ui_listener, u);
    if (a->requests) {
        if (on) reqmon_subscribe(a->requests, request_begin, a);
        else reqmon_unsubscribe(a->requests, request_begin, a);
    }
}

static void ui_notice(void *ud, const char *level, const char *text) {
    ui_t *u = ud;
    if (str_starts(level, "cache_warming_")) return; /* event-controller.ts: cache_warming_start/end draw nothing */
    uiev_t *e = xcalloc(1, sizeof(*e));
    e->u = u;
    e->type = (agent_event_type_t)-1;
    e->name = xstrdup(level);
    e->out = xstrdup(text);
    tui_post(u->tui, post_notice, e);
}

/* ui-helpers.ts showActiveModelNotice: the line a provider declares for its models (`active-notice`, "Using your
 * Google AI Ultra plan · Gemini 4 Neon"), once per model the session switches to or first runs */
static char *g_active_notice_key;

static void active_model_notice(ui_t *u) {
    app_t *a = u->app;
    const ai_model_t *m = a ? a->model : NULL;
    const char *notice = m ? catalog_provider_auth_text(m->provider, "activeNotice") : NULL;
    char *key = notice ? xasprintf("%s\n%s/%s", a->session ? session_id(a->session) : "", m->provider, m->id) : NULL;
    if (str_eq(key, g_active_notice_key) || (!key && !g_active_notice_key)) {
        free(key);
        return;
    }
    free(g_active_notice_key);
    g_active_notice_key = key;
    if (!key) return;
    char *text = xasprintf("%s \xc2\xb7 %s", notice, m->name ? m->name : m->id);
    char *styled = tui_fgs(NULL, TUI_TC_DIM, text);
    add_styled_notice(u, styled);
    free(styled);
    free(text);
}

static void post_notice(void *x) {
    uiev_t *e = x;
    if (!strcmp(e->name, "model_changed")) {
        active_model_notice(e->u);
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "retry-recovered")) {
        ui_retry_recovered(e->u, e->out);
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "retry-failed")) {
        char *f1 = strchr(e->out, '\x1f'), *f2 = f1 ? strchr(f1 + 1, '\x1f') : NULL;
        if (f1 && f2) {
            *f1 = *f2 = 0;
            ui_retry_failed(e->u, atoi(e->out), f1 + 1, f2 + 1);
        }
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "retry-ended")) {
        char *f1 = strchr(e->out, '\x1f');
        if (f1) {
            *f1 = 0;
            ui_retry_ended(e->u, atoi(e->out), f1 + 1);
        }
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "session-persistence")) {
        char *d0 = tui_truncate_to_width(e->out, 110, "\xe2\x80\xa6"), *d = tui_strip_ansi(d0);
        free(d0);
        char *m = xasprintf("Session persistence failed: %s. Unsaved entries remain in memory; persistence will retry on the next "
                            "entry.", d);
        free(d);
        add_notice(e->u, "warning", m);
        free(m);
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "retry_fallback_applied")) {
        char *m = app_fallback_notice_text(e->out);
        add_notice(e->u, "warning", m);
        free(m);
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "retry_fallback_succeeded")) { /* the model switch already shows; no status */
        uiev_free(e);
        return;
    }
    if (!strcmp(e->name, "toolCommands")) { /* event-controller #handleNotice: `${source}: ${message}` as a status line */
        char *m = xasprintf("toolCommands: %s", e->out);
        add_notice(e->u, "info", m);
        free(m);
        tui_request_render(e->u->tui);
        uiev_free(e);
        return;
    }
    const char *lvl = !strcmp(e->name, "error")           ? "error"
                      : !strcmp(e->name, "warning")       ? "warning"
                      : !strcmp(e->name, "todo-reminder") ? "todo-reminder" /* TodoReminderComponent card */
                      : !strcmp(e->name, "auto_compaction_start") ? "auto_compaction_start" /* compaction.c events */
                      : !strcmp(e->name, "auto_compaction_end")   ? "auto_compaction_end"
                      : !strcmp(e->name, "advisor")               ? "advisor"
                      : !strcmp(e->name, "receipt")               ? "receipt"
                                                                  : "info";
    if (!strcmp(e->name, "auto_compaction_start")) pred_cancel(e->u);
    /* a generated session title only shows in the status band / working row, as in omp */
    if (strcmp(e->name, "title")) add_notice(e->u, lvl, e->out);
    else ui_signals_session_title();
    tui_request_render(e->u->tui);
    uiev_free(e);
}

/* ---------- worker ---------- */

typedef struct {
    ui_t *u;
    char *text;
    const char *hidden; /* custom type of a hidden prompt (goal continuation, advisor), NULL for user input */
    json_t *attachments; /* [{image, path?}] composer image attachments (owned, may be NULL) */
    bool queued;        /* deliver the agent's queued messages (no new prompt) */
    json_t *skill_msg;  /* a /skill: invocation's built message (owned), run instead of `text` */
    bool expand;        /* `text` names an MCP prompt command: expand it on the worker (prompts/get) */
    bool resume;        /* the `.`/`c` continue shortcut (AgentSession.resume) */
} job_t;

static void start_hidden(ui_t *u, const char *text, const char *ctype);
static bool g_closing; /* the session is closing (ix_shutdown) */

static bool g_closing; /* ix_shutdown began */

/* #composerHasDraft: automatic submissions clear the composer, so they hold while it has a draft. Image chips show in
 * the text; an attachment whose marker was deleted does not count. */
bool ix_composer_has_draft(ui_t *u) {
    char *t = tui_editor_get_text(u->editor), *trim = str_trim(t ? t : "");
    bool draft = *trim;
    free(t), free(trim);
    return draft;
}

static void goal_continue_cb(void *ud) {
    ui_t *u = ud;
    char *c = u->goal_cont;
    u->goal_cont = NULL;
    if (!c) return;
    if (g_closing) { /* a goal continuation never fires into a closing session (omp 098ff524c3) */
        free(c);
        return;
    }
    bool busy = u->worker_running || ix_composer_has_draft(u) || u->picker_kind;
    if (!busy) start_hidden(u, c, u->cont_type ? u->cont_type : "goal-continuation");
    else if (u->async_hold && !u->worker_running) {
        ui_chrome_turn(u, false);
        u->async_hold = false;
        ui_signals_settle();
    }
    free(c);
}

/* ---------- waiting on background work (event-controller.ts #showAsyncWait / stopAwaitingAsyncWork) ---------- */

/* formatAsyncWaitLabel: the job ids the working row lists before collapsing the rest to `+N` */
static char *async_wait_label(app_t *a) {
    json_t *snap = jobs_snapshot(a->env->jobs), *j;
    strvec_t ids = {0};
    json_arr_foreach(snap, i, j) if (str_eq(json_get_str(j, "status"), "running")) strvec_push(&ids, json_get_str(j, "id"));
    json_free(snap);
    char *s;
    if (!ids.n) s = xstrdup("Waiting for background work");
    else if (ids.n == 1) s = xasprintf("Waiting for background job %s", ids.v[0]);
    else {
        sb_t b = SB_INIT;
        for (size_t i = 0; i < ids.n && i < 3; i++) sb_appendf(&b, "%s%s", i ? ", " : "", ids.v[i]);
        if (ids.n > 3) sb_appendf(&b, " +%zu", ids.n - 3);
        s = xasprintf("Waiting for %zu background jobs: %s", ids.n, sb_cstr(&b));
        sb_free(&b);
    }
    strvec_free(&ids);
    return s;
}

void ix_async_wait_restore(ui_t *u) {
    char *l = async_wait_label(u->app);
    ui_working_set_message(u, l);
    free(l);
}

static void async_wait_end(ui_t *u) {
    if (!u->async_wait) return;
    u->async_wait = false;
    ui_signals_activity_wait(NULL);
    if (u->async_wait_timer) tui_remove_timer(u->tui, u->async_wait_timer);
    u->async_wait_timer = 0;
    ui_working_set_message(u, NULL);
    if (!u->worker_running) {
        ui_working_stop(u);
        if (u->async_hold) ui_chrome_turn(u, false);
        u->async_hold = false;
    }
}

/* the label is live: a job cancelled without a wake leaves the row at once; the settle watch tears it down */
static void async_wait_tick(void *ud) {
    ui_t *u = ud;
    if (!u->async_wait || u->worker_running) return;
    if (!app_pending_async_work(u->app)) {
        async_wait_end(u);
        ui_signals_settle(); /* nothing is left to wake the run: it ends here */
        return;
    }
    if (!ui_working_shown(u) && !ui_working_busy(u)) ui_working_start(u); /* restoreAsyncWait */
    char *l = async_wait_label(u->app);
    ui_working_set_message(u, l);
    ui_signals_activity_wait(l);
    free(l);
}

static void async_wait_begin(ui_t *u) {
    if (u->view || !app_pending_async_work(u->app)) return;
    const char *stop = json_get_str(last_assistant(u->app->agent->messages), "stopReason");
    if (str_eq(stop, "aborted")) return;
    u->async_wait = true;
    char *l = async_wait_label(u->app);
    ui_working_set_message(u, l);
    ui_signals_activity_wait(l);
    free(l);
    ui_working_start(u);
    if (!u->async_wait_timer) u->async_wait_timer = tui_add_timer(u->tui, 250, true, async_wait_tick, u);
}

/* Esc while only background work can resume the run: later results land in context for the next prompt instead of
 * starting a turn, and the jobs keep running */
static bool async_wait_stop(ui_t *u) {
    if (!u->async_wait || u->worker_running) return false;
    u->wake_suppressed = true;
    async_wait_end(u);
    ui_signals_stopped_waiting();
    size_t running = jobs_running(u->app->env->jobs);
    if (running > 0) {
        char *m = xasprintf("Stopped waiting \xc2\xb7 %zu background %s still running (/jobs)", running, running == 1 ? "job" : "jobs");
        add_notice(u, "info", m);
        free(m);
    }
    tui_request_render(u->tui);
    return true;
}

/* /fork: the session moves onto a new file holding the conversation so far */
static bool g_fork_pending; /* /fork aborted a running turn: fork once it settled */
static char *g_fork_entry;  /* the same for a turn's Fork from here */
static void fork_now(ui_t *u) {
    ui_side_requests_dispose(u);
    char *err = NULL;
    /* the session id before the fork is the one the hint offers to return to */
    session_t *s = u->app->session;
    char *prev = s && s->persist && s->file && fs_exists(s->file) ? xstrdup(session_id(s)) : NULL;
    if (app_fork_from(u->app, NULL, "fork", &err) != 0) add_notice(u, "error", "Fork failed (session not persisted or cancelled)");
    else {
        sched_reload(u);
        char *label = prev ? xasprintf("Session forked \xc2\xb7 return to original: omc --resume %s or /resume %s", prev, prev)
                           : xstrdup("Session forked");
        tui_container_add(u->chat, ui_gap_new(NULL));
        add_view(u, ui_notice_view("done", label, NULL));
        free(label);
        ui_title_session_changed();
    }
    free(prev);
    free(err);
}

/* #forkAt */
static void fork_entry(ui_t *u, const char *entry_id) {
    ui_side_requests_dispose(u);
    char *err = NULL;
    session_t *s = u->app->session;
    char *prev = s && s->persist && s->file && fs_exists(s->file) ? xstrdup(session_id(s)) : NULL;
    if (app_fork_from(u->app, entry_id, "fork", &err) != 0) {
        add_notice(u, "error", "Fork failed (session not persisted or cancelled)");
    } else {
        sched_reload(u);
        ui_chat_rebuild(u);
        char *m = prev ? xasprintf("Forked into a new session \xc2\xb7 /resume %s returns", prev) : xstrdup("Forked into a new session");
        add_notice(u, "info", m);
        free(m);
    }
    free(prev);
    free(err);
}

void ix_fork_at(ui_t *u, const char *entry_id) {
    if (!u->worker_running) {
        fork_entry(u, entry_id);
        return;
    }
    free(g_fork_entry);
    g_fork_entry = xstrdup(entry_id);
    app_abort(u->app);
}

/* /fork pane|window|tab (CommandController #handleForkTerminalCommand): `omc --fork <session file>` in a new pane or
 * window of the multiplexer this runs in; this session keeps running here */
typedef struct {
    ui_t *u;
    tl_placement_t placement;
    tl_placement_info_t info;
    strvec_t child_args;
} fork_term_t;

static void fork_term_free(fork_term_t *f) {
    strvec_free(&f->child_args);
    free(f);
}

static void fork_term_error(fork_term_t *f, const char *msg) {
    add_notice(f->u, "error", msg);
    fork_term_free(f);
}

#ifndef _WIN32 /* it has no `env` */
/* forkScopeEnvCommand: an `env` prefix pinning each scope variable for the child, since multiplexer servers keep
 * stale environment snapshots: set ones are assigned, absent ones unset with `-u` (before the assignments) */
static void fork_scope_env(strvec_t *cmd, const char *const (*scope)[2], size_t n) {
    strvec_push(cmd, "env");
    for (size_t i = 0; i < n; i++)
        if (!scope[i][1] || !*scope[i][1]) {
            strvec_push(cmd, "-u");
            strvec_push(cmd, scope[i][0]);
        }
    for (size_t i = 0; i < n; i++)
        if (scope[i][1] && *scope[i][1]) strvec_push_own(cmd, xasprintf("%s=%s", scope[i][0], scope[i][1]));
}
#endif

/* #saveForFork: the file the child reads as it starts, otherwise created only by the first reply; owned, NULL with *err (static) */
static char *fork_source(ui_t *u, const char **err) {
    session_t *s = u->app->session;
    if (s && session_ensure_on_disk(s) != 0) {
        LOGE("Failed to flush the session before opening a terminal fork: %s", s->file);
        *err = "failed to save the current session.";
        return NULL;
    }
    if (!s || !s->persist || !s->on_disk || !s->file) {
        *err = "the current session is no longer persisted.";
        return NULL;
    }
    char *source = path_abs(s->file, NULL);
    if (access(source, F_OK) == 0) return source;
    free(source);
    *err = "the persisted session transcript is unavailable.";
    return NULL;
}

/* The command of a fork in another terminal, which starts it without our environment: this binary, the flags it was started with
 * (`child_args`) and what of the live state decides its setup */
static strvec_t fork_command(ui_t *u, const strvec_t *child_args, const char *source) {
    app_t *a = u->app;
    strvec_t cmd = {0};
#ifndef _WIN32
    /* only non-secret scope variables, under omc's names; the `--config` overlays go on the command line */
    const char *const scope[][2] = {
        {"OMC_CODING_AGENT_DIR", omc_agent_dir()},
        {"OMC_CONFIG_DIR", omc_config_dir()},
        {"PI_CODING_AGENT_SESSION_DIR", env_get("PI_CODING_AGENT_SESSION_DIR")},
        {"XDG_DATA_HOME", env_get("XDG_DATA_HOME")},
        {"XDG_STATE_HOME", env_get("XDG_STATE_HOME")},
        {"XDG_CACHE_HOME", env_get("XDG_CACHE_HOME")},
    };
    fork_scope_env(&cmd, scope, sizeof scope / sizeof *scope);
#endif
    char *exe = su_self_exe(); /* resolveCliEntryCmd: this binary */
    strvec_push_own(&cmd, exe ? exe : xstrdup(CLI_BIN));
    for (size_t i = 0; i < child_args->n; i++) strvec_push(&cmd, child_args->v[i]);
    const strvec_t *overlays = settings_overlay_paths();
    for (size_t i = 0; i < overlays->n; i++) {
        strvec_push(&cmd, "--config");
        strvec_push(&cmd, overlays->v[i]);
    }
    if (a->model) {
        strvec_push(&cmd, "--model");
        strvec_push_own(&cmd, xasprintf("%s/%s", a->model->provider, a->model->id));
    }
    const char *thinking = a->auto_thinking ? "auto" : app_wire_thinking(a); /* configuredThinkingLevel() */
    if (thinking) {
        strvec_push(&cmd, "--thinking");
        strvec_push(&cmd, thinking);
    }
    strvec_push(&cmd, "--fork");
    strvec_push(&cmd, source);
    return cmd;
}

static void fork_term_launch(fork_term_t *f) {
    ui_t *u = f->u;
    app_t *a = u->app;
    const char *why;
    char *source = fork_source(u, &why);
    if (!source) {
        char *m = xasprintf("Cannot open a fork in another terminal: %s", why);
        fork_term_error(f, m);
        free(m);
        return;
    }
    session_t *s = a->session;
    strvec_t cmd = fork_command(u, &f->child_args, source);
    free(source);
    const char *cwd = session_cwd(s) ? session_cwd(s) : a->cwd;
    tl_request_t req = {.multiplexer = f->info.multiplexer, .placement = f->placement, .command = &cmd, .cwd = cwd,
                        .posix_grammar = f->info.posix_grammar};
    char *err = tl_validate(&req); /* createDefaultTerminalLaunchRequest */
    if (err) add_notice(u, "error", err);
    else {
        tl_result_t res;
        tl_status_t st = tl_launch(&req, &res, &err);
        char *m;
        if (st == TL_OK && res.warning)
            m = xasprintf("Opened a fork in %s, but %s This session continues here.", f->info.display_name, res.warning);
        else if (st == TL_OK)
            m = xasprintf("Opened a fork in %s (%s); this session continues here.", f->info.display_name,
                          f->info.placement_label);
        else if (st == TL_ERR_LAUNCH) m = xasprintf("Could not open a fork in %s: %s", f->info.display_name, err);
        else {
            LOGE("Failed to open a terminal fork (%s): %s", f->info.multiplexer, err ? err : "");
            m = xasprintf("Could not open a fork in %s. See logs for details.", f->info.display_name);
        }
        add_notice(u, st != TL_OK ? "error" : res.warning ? "warning" : "info", m);
        free(m);
        tl_result_free(&res);
    }
    free(err);
    strvec_free(&cmd);
    fork_term_free(f);
}

static void fork_term_posix_confirmed(void *ud, bool yes) {
    fork_term_t *f = ud;
    if (yes) fork_term_launch(f);
    else {
        add_notice(f->u, "warning", "Fork cancelled: POSIX shell compatibility was not confirmed for the destination.");
        fork_term_free(f);
    }
}

static void fork_term_continue(fork_term_t *f) {
    session_t *s = f->u->app->session;
    if (!s || !s->persist || !s->file) {
        fork_term_error(f, "Cannot open a fork in another terminal: the current session has not been persisted yet.");
        return;
    }
    f->child_args = launch_fork_argv();
    if (launch_argv_has_api_key(&f->child_args)) {
        fork_term_error(f, "Cannot open a fork in another terminal when --api-key was supplied at startup; the key cannot "
                           "be forwarded without exposing it in the multiplexer command. Configure provider credentials in "
                           "the auth store and retry.");
        return;
    }
    if (f->info.posix_grammar)
        ui_hook_confirm(f->u, "Confirm destination shell compatibility",
                        "This fork command uses POSIX shell syntax. Continue only if the destination's configured "
                        "interactive shell accepts POSIX syntax; this cannot be inferred from the current terminal.",
                        fork_term_posix_confirmed, f);
    else fork_term_launch(f);
}

static void fork_term_streaming_confirmed(void *ud, bool yes) {
    if (yes) fork_term_continue(ud);
    else fork_term_free(ud);
}

/* A detached thread that may outlive the loop hands its result over with post_late(); once the loop ended it is dropped with the process */
static pthread_mutex_t g_late_mu = PTHREAD_MUTEX_INITIALIZER;
static tui_t *g_late_tui; /* NULL once the loop ended */

static void post_late(void (*fn)(void *), void *arg) {
    pthread_mutex_lock(&g_late_mu);
    if (g_late_tui) tui_post(g_late_tui, fn, arg);
    pthread_mutex_unlock(&g_late_mu);
}

static void late_posts(tui_t *tui) {
    pthread_mutex_lock(&g_late_mu);
    g_late_tui = tui;
    pthread_mutex_unlock(&g_late_mu);
}

/* a fork `tern` was asked for: it answers on a thread of its own, the UI goes on */
typedef struct {
    ui_t *u;
    tl_placement_t placement;
    bool bare; /* `/fork` without a place */
    strvec_t cmd;
    char *cwd, *why;
    tern_fork_t got;
} tern_job_t;

/* bare /fork without a pane of its own: this process moves on to the fork. A running turn would finish on the new file and leave the
 * original cut mid-turn: abort it, then fork */
static void fork_in_place(ui_t *u) {
    if (u->worker_running) {
        g_fork_pending = true;
        app_abort(u->app);
    } else fork_now(u);
}

/* Tern does not take it */
static void tern_refused(ui_t *u, bool bare, const char *why) {
    if (bare) {
        fork_in_place(u);
        return;
    }
    char *m = xasprintf("Tern could not open the fork: %s", why);
    add_notice(u, "error", m);
    free(m);
}

static void tern_answered(void *ud) {
    tern_job_t *j = ud;
    ui_t *u = j->u;
    if (j->got == TERN_REFUSED) tern_refused(u, j->bare, j->why);
    else if (j->got == TERN_UNCONFIRMED) {
        char *m = xasprintf("Tern did not confirm the fork: %s", j->why);
        add_notice(u, "error", m);
        free(m);
    } else {
        char *m = xasprintf("Session forked into a new %s%s", j->placement == TL_WINDOW ? "tab" : "pane",
                            u->worker_running ? " \xc2\xb7 the running response continues here, not in the fork" : "");
        tui_container_add(u->chat, ui_gap_new(NULL));
        add_view(u, ui_notice_view("done", m, NULL));
        free(m);
    }
    strvec_free(&j->cmd);
    free(j->cwd), free(j->why), free(j);
    tui_request_render(u->tui);
}

static void *tern_main(void *arg) {
    tern_job_t *j = arg;
    j->got = tern_fork(&j->cmd, j->cwd, j->placement == TL_WINDOW, &j->why);
    post_late(tern_answered, j);
    return NULL;
}

/* #forkIntoTern */
static void fork_into_tern(ui_t *u, tl_placement_t placement, bool bare) {
    strvec_t args = launch_fork_argv();
    char *source = NULL, *refusal = NULL;
    const char *why;
    if (launch_argv_has_api_key(&args)) {
        refusal = xstrdup("--api-key was supplied at startup; the key cannot be forwarded without exposing it on a command line");
#ifdef _WIN32
    } else if (env_get("OMC_CODING_AGENT_DIR") || env_get("OMC_CONFIG_DIR") || env_get("PI_CODING_AGENT_SESSION_DIR")) {
        refusal = xstrdup("a new pane would not get this one's OMC_CODING_AGENT_DIR, OMC_CONFIG_DIR or PI_CODING_AGENT_SESSION_DIR");
#endif
    } else if (!(source = fork_source(u, &why))) {
        refusal = xstrdup(u->app->session && u->app->session->persist ? why : "the current session is not persisted");
    }
    if (refusal) tern_refused(u, bare, refusal);
    else {
        const char *dir = session_cwd(u->app->session);
        tern_job_t *j = xcalloc(1, sizeof *j);
        *j = (tern_job_t){.u = u, .placement = placement, .bare = bare, .cmd = fork_command(u, &args, source), .cwd = xstrdup(dir ? dir : u->app->cwd)};
        pthread_t th;
        if (pthread_create(&th, NULL, tern_main, j) == 0) pthread_detach(th);
        else tern_main(j);
    }
    free(refusal);
    free(source);
    strvec_free(&args);
}

/* bare /fork: in Tern a pane of its own, where this session goes on; else, or when Tern does not take it, this process moves on */
static void fork_command_bare(ui_t *u) {
    if (tern_pane()) {
        ui_side_requests_dispose(u);
        fork_into_tern(u, TL_PANE, true);
    } else fork_in_place(u);
}

static void fork_terminal(ui_t *u, tl_placement_t placement) {
    if (!tl_detect_multiplexer() && tern_pane()) { /* no multiplexer, but it has panes and tabs */
        fork_into_tern(u, placement, false);
        return;
    }
    fork_term_t *f = xcalloc(1, sizeof *f);
    f->u = u;
    f->placement = placement;
    char *err = tl_placement(tl_detect_multiplexer(), placement, &f->info);
    if (err) {
        fork_term_error(f, err);
        free(err);
        return;
    }
    if (u->worker_running)
        ui_hook_confirm(u, "Fork while a response is running?",
                        "The child may not include the partial response. Continue opening a fork? The current session "
                        "will keep running here.",
                        fork_term_streaming_confirmed, f);
    else fork_term_continue(f);
}
static void move_settled(ui_t *u);
static void reload_settled(ui_t *u);

static void plan_exec_resume(ui_t *u);
static void wt_hook_turn_end(ui_t *u);
static void worker_done(void *ud) {
    ui_t *u = ud;
    pthread_join(u->worker, NULL);
    u->worker_running = false;
    wt_hook_turn_end(u);
    u->wake_suppressed = false; /* a turn ended on its own since the interrupt */
    /* a run paused on background work is still open: it settles when nothing can wake it any more (async_wait_tick) */
    bool settled_done = !u->async_hold && ui_signals_settle();
    ui_signals_settle_startup(); /* a startup prompt whose run reported nothing goes back to idle */
    if (g_fork_pending) {
        g_fork_pending = false;
        fork_now(u);
    }
    if (g_fork_entry) {
        char *entry = g_fork_entry;
        g_fork_entry = NULL;
        fork_entry(u, entry);
        free(entry);
    }
    move_settled(u);
    reload_settled(u);
    tc_rewind_settled(u);
    iq_flush_deferred(u);
    plan_exec_resume(u);
    /* deferred `!cmd` results, a pending /compact, queued input left behind by an interrupted run */
    /* the input waiter re-arms: loop mode re-submits its prompt, else a goal continuation may follow */
    /* #isAutoSubmitBlocked: a run paused on background subagents / jobs is still open (isRunActive); its wake run's
     * end re-arms loop iterations and goal continuations (omp ad0db62554) */
    if (!iq_run_end(u) && !u->async_hold && !lp_run_end(u) && u->goal_cont) tui_add_timer(u->tui, 800, false, goal_continue_cb, u);
    else if (!u->worker_running && (!u->goal_cont || u->async_hold)) async_wait_begin(u);
    if (u->async_hold && !u->async_wait && !u->worker_running && !u->goal_cont) {
        ui_chrome_turn(u, false);
        u->async_hold = false;
        ui_signals_settle();
    } else if (!u->worker_running && !u->async_hold && !u->compact_pending) {
        ui_chrome_turn(u, false); /* a run can settle before its agent_end lands, or without one (omp b7aefb42b2) */
    }
    ui_sync_retry_hint(u); /* #finishAgentEnd: a turn that died on a tool call offers F5 */
    bool retried = u->retry_announced;
    u->retry_announced = false;
    /* skipped when the queue, a loop or a goal started the next run, and after a run that retried (#settledRunStatus
     * reads omp's still-pending retry as idle) */
    if (settled_done && !retried) pred_request(u);
    tui_request_render(u->tui);
}

static void *worker_main(void *p) {
    job_t *j = p;
    app_t *a = j->u->app;
    size_t before = json_len(a->agent->messages);
    if (j->queued) agent_run_queued(a->agent);
    else if (j->resume) {
        char *err = NULL;
        if (app_resume(a, &err) != 0 && err) ui_notice(j->u, "error", err);
        free(err);
    } else if (j->hidden) app_prompt_hidden(a, j->text, j->hidden);
    else if (j->skill_msg) app_prompt_skill(a, j->skill_msg);
    else if (j->expand) {
        char *x = app_expand_input(a, j->text, true);
        if (x) app_prompt_attachments(a, x, j->attachments);
        else json_free(j->attachments);
        free(x);
    } else app_prompt_attachments(a, j->text, j->attachments);
    json_t *run = json_arr();
    pthread_mutex_lock(&a->agent->mu);
    for (size_t i = before; i < json_len(a->agent->messages); i++) json_push(run, json_clone(json_at(a->agent->messages, i)));
    pthread_mutex_unlock(&a->agent->mu);
    const char *ctype = NULL;
    char *cont = app_after_run(a, run, j->hidden, "interactive", &ctype);
    json_free(run);
    free(j->u->goal_cont);
    j->u->goal_cont = cont;
    j->u->cont_type = ctype;
    tui_post(j->u->tui, worker_done, j->u);
    free(j->text);
    free(j);
    return NULL;
}

static void retry_key(ui_t *u);

static void *retry_main(void *p) {
    ui_t *u = p;
    agent_continue(u->app->agent); /* app_retry_prepare already readied the context */
    tui_post(u->tui, worker_done, u);
    return NULL;
}

/* a background job settled while idle: deliver its result as a hidden turn */
static void job_wake_cb(void *ud) {
    ui_t *u = ud;
    if (u->worker_running || u->picker_kind) return; /* worker_done delivers at the end of the run */
    if (iq_busy(u)) return; /* a manual compaction replaces history first; iq_job_wake delivers when it ends */
    char *draft = tui_editor_get_text(u->editor);
    bool typing = draft && *draft;
    free(draft);
    if (typing) return;
    if (u->wake_suppressed) { /* the user stopped waiting: fold the results in without a turn */
        json_t *m = app_fold_job_results(u->app);
        if (m) {
            ui_async_delivered(u, m);
            json_free(m);
            tui_request_render(u->tui);
        }
        return;
    }
    char *t = app_job_results_text(u->app);
    if (t) start_hidden(u, t, "async-result");
    free(t);
}

/* background job frame for a returned tool call (job thread -> UI thread) */
typedef struct {
    ui_t *u;
    char *id;
    json_t *details;
} frame_t;

static void frame_apply(void *p) {
    frame_t *f = p;
    toolcard_frame(f->u, f->id, f->details);
    free(f->id);
    free(f);
}

static void ui_tool_frame(void *ud, const char *tool_call_id, const char *tool_name, const json_t *args, const char *text,
                          json_t *details) {
    UNUSED(tool_name);
    UNUSED(args);
    UNUSED(text);
    ui_t *u = ud;
    frame_t *f = xcalloc(1, sizeof *f);
    f->u = u;
    f->id = xstrdup(tool_call_id ? tool_call_id : "");
    f->details = details;
    tui_post(u->tui, frame_apply, f);
}

/* IDLE_DELIVERY_WINDOW_MS (omp bd8fe16e08): results, notices and peer messages landing within a second of each other
 * start one turn; a prompt starting during the window takes them along (start_prompt_with) */
#define IDLE_DELIVERY_WINDOW_MS 1000
static int g_wake_timer;

static void job_wake_flush(void *ud) {
    g_wake_timer = 0;
    job_wake_cb(ud);
}

static void job_wake_schedule(void *ud) {
    ui_t *u = ud;
    tray_receipts(u);
    tray_schedule(u);
    if (!g_wake_timer) g_wake_timer = tui_add_timer(u->tui, IDLE_DELIVERY_WINDOW_MS, false, job_wake_flush, u);
}

static void ui_wake(void *ud) {
    ui_t *u = ud;
    tui_post(u->tui, job_wake_schedule, u);
}

static void start_hidden(ui_t *u, const char *text, const char *ctype) {
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = xstrdup(text);
    j->hidden = ctype;
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        free(j->text);
        free(j);
    }
}

static void start_prompt_with(ui_t *u, const char *text, json_t *attachments);
static void start_prompt(ui_t *u, const char *text) { start_prompt_with(u, text, NULL); }

/* #restoreDroppedPrompt: a prompt rejected before dispatch returns to the editor, never over a draft typed meanwhile */
static void restore_dropped_prompt(ui_t *u, const char *text, json_t *attachments) {
    if (tui_editor_is_empty(u->editor)) {
        tui_editor_set_text(u->editor, text);
        ui_attach_restore(u, attachments);
    } else {
        json_free(attachments);
    }
}

/* AgentSession.prompt's preflight: the error for a missing model or credential, NULL when the prompt may go (owned).
 * A configured fallback chain still gets its turn in the retry path. */
static char *prompt_preflight_error(ui_t *u) {
    const ai_model_t *model = u->app->model;
    char *agent_dir = omc_agent_path("");
    char *m = NULL;
    if (!model) {
        m = xasprintf("No model selected.\n\nUse /login, set an API key environment variable, or create %s/models.yml\n\n"
                      "Then use /model to select a model.",
                      agent_dir);
    } else if (!catalog_provider_keyless(model->provider)) {
        char *key = app_api_key_for(model);
        const json_t *chains = settings_get("retry.fallbackChains");
        bool fallback = settings_bool("retry.modelFallback", true) && json_is_obj(chains) && chains->u.obj.n > 0;
        if (!key && !fallback)
            m = xasprintf("No API key found for %s.\n\nUse /login, set an API key environment variable, or create %s/models.yml",
                          model->provider, agent_dir);
        free(key);
    }
    free(agent_dir);
    return m;
}

void ix_resume(ui_t *u) {
    if (u->worker_running) {
        /* AgentSession.resume on a running turn: interrupt it as Esc would; input queued behind it continues the run in
         * place of the directive, else the continuation starts once the turn unwinds (iq_run_end) */
        if (agent_has_interruptible_input(u->app->agent)) agent_abort_deliver_queued(u->app->agent);
        else u->resume_pending = true;
        app_abort_user(u->app);
        return;
    }
    char *m = prompt_preflight_error(u);
    if (m) {
        add_notice(u, "error", m);
        free(m);
        return;
    }
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = xstrdup("");
    j->resume = true;
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        add_notice(u, "error", "failed to start agent thread");
        free(j->text);
        free(j);
    }
}

static void start_prompt_with(ui_t *u, const char *text, json_t *attachments) {
    char *rejected = prompt_preflight_error(u);
    if (rejected) {
        add_notice(u, "error", rejected);
        free(rejected);
        restore_dropped_prompt(u, text, attachments);
        return;
    }
    /* #foldIdleDeliveriesIntoPrompt (omp 355d5521cb): what the idle delivery window holds rides this prompt's turn,
     * ahead of the message, instead of starting a turn of its own after it */
    json_t *held = app_fold_job_results(u->app);
    if (held) {
        ui_async_delivered(u, held);
        json_free(held);
    }
    /* session.prompt expands file commands and prompt templates (drawn expanded, like the transcript row
     * omp reconciles); an MCP prompt command expands on the worker (prompts/get) and draws on message_start */
    bool mcp = app_is_mcp_prompt_command(u->app, text);
    char *expanded = mcp ? xstrdup(text) : app_expand_input(u->app, text, false);
    text = expanded;
    if (!mcp) {
        msgview_t *v = mv_new(MV_USER);
        v->text = xstrdup(text);
        v->images = ui_user_images(attachments);
        v->at = now_ms();
        add_view(u, v);
        strvec_push(&u->optimistic, text); /* its message_start is already drawn */
    }
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = xstrdup(text);
    j->expand = mcp;
    free(expanded);
    j->attachments = attachments;
    u->worker_running = true;
    ui_signals_hold_accepted();
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        ui_signals_settle_startup();
        add_notice(u, "error", "failed to start agent thread");
        json_free(j->attachments);
        free(j->text);
        free(j);
    }
}

/* #runNewSessionFlow: reset the transcript (a new session presents no line of its own) */
static void ui_transcript_reset(ui_t *u) {
    tui_container_clear(u->chat);
    ui_report_clear(u);
    tui_request_full_render(u->tui);
}

/* `✔ <label>` in accent (Text padded 1,1), as #runNewSessionFlow / handleResetContextCommand present
 * it; `clear` resets the transcript first */
static void ui_success_line(ui_t *u, const char *label, bool clear) {
    if (clear) ui_transcript_reset(u);
    tui_container_add(u->chat, ui_gap_new(NULL));
    add_view(u, ui_notice_view("done", label, NULL));
    tui_request_full_render(u->tui);
}

static void ui_session_banner(ui_t *u, const char *label) { ui_success_line(u, label, true); }

/* #reconcileModeFromSession: re-enter plan mode recorded in the session (#enterPlanMode's status) */
static void ui_plan_restore(ui_t *u) {
    if (app_plan_restore_from_session(u->app) == 1) {
        char *m = xasprintf("Plan mode enabled. Plan file: %s", u->app->plan_file);
        add_notice(u, "state", m);
        free(m);
    }
}

/* CustomEditor #collapseSkillTokens: a completed `/skill:<name>` token for a registered skill becomes the
 * `✦ <name>` chip (skillChipStyle) that expands back to the token on submit */
static bool skill_chip_token(void *ud, const char *text, const char *line, size_t from, size_t *s, size_t *e, char **label,
                             char **expansion, char **style) {
    ui_t *u = ud;
    if (!strstr(line + from, "/skill:") || !skill_tokens_allowed(text) || !settings_bool("skills.enableSkillCommands", true))
        return false;
    char *name;
    while (skill_token_next(line, from, s, e, &name)) {
        if (discovery_find_skill(&u->app->disc, name)) {
            const tui_theme_t *th = tui_theme();
            *label = xasprintf("%s %s", tui_sym("icon.extensionSkill"), name);
            *expansion = xasprintf("/skill:%s", name);
            *style = xasprintf("%s%s", tui_bg_seq(th, TUI_TC_CUSTOM_MESSAGE_BG), tui_fg_seq(th, TUI_TC_CUSTOM_MESSAGE_LABEL));
            free(name);
            return true;
        }
        free(name);
        from = *e;
    }
    return false;
}

/* the atomizers of the draft (combineAtomizers: skills, then mention URLs; the first of overlapping tokens wins) */
static bool skill_chip_hook(void *ud, const char *text, const char *line, size_t from, size_t *s, size_t *e, char **label,
                            char **expansion, char **style) {
    size_t ss, se;
    char *sl = NULL, *sx = NULL, *st = NULL;
    bool skill = skill_chip_token(ud, text, line, from, &ss, &se, &sl, &sx, &st);
    mention_chips_t chips;
    memset(&chips, 0, sizeof chips);
    if (!mention_local_draft(text)) mention_url_chips(line, ui_mention_chip_host(), NULL, NULL, &chips);
    const mention_chip_t *m = NULL;
    for (size_t i = 0; i < chips.n && !m; i++)
        if (chips.v[i].from >= from) m = &chips.v[i];
    bool use_mention = m && (!skill || m->from < ss);
    if (use_mention) {
        *s = m->from;
        *e = m->to;
        *label = xstrdup(m->label);
        *expansion = xstrdup(m->url);
        /* mention chips: bold in their kind's color */
        strvec_t tok = str_split(m->style, " ");
        int slot = tok.n ? tui_theme_slot_from_name(tok.v[0]) : -1;
        strvec_free(&tok);
        *style = xasprintf("\x1b[1m%s", slot >= 0 ? tui_fg_seq(tui_theme(), (tui_tc_t)slot) : "");
        free(sl), free(sx), free(st);
    } else if (skill) {
        *s = ss, *e = se, *label = sl, *expansion = sx, *style = st;
    }
    mention_chips_free(&chips);
    return use_mention || skill;
}

static bool slash_args_cb(void *ud, const char *line_before, bool first_line) {
    return tui_ac_default_in_slash_args(ud, line_before, first_line);
}

/* prompt-actions.ts modelArgumentOf: the argument of a `modelArgument` command (/model, /switch) at the caret on the
 * prompt's first line, unless it holds whitespace or is an `@` role alias (those keep the command's own completions) */
static char *model_arg_cb(void *ud, const char *line_before, bool first_line) {
    if (!first_line) return NULL;
    while (isspace((unsigned char)*line_before)) line_before++;
    if (*line_before != '/') return NULL;
    const char *sp = strchr(line_before, ' ');
    if (!sp) return NULL;
    char *name = xstrndup(line_before + 1, (size_t)(sp - line_before - 1));
    const slash_cmd_t *c = slash_lookup(name);
    free(name);
    if (!c || (!str_eq(c->name, "model") && !str_eq(c->name, "switch"))) return NULL;
    const char *arg = sp + 1;
    for (const char *p = arg; *p; p++)
        if (isspace((unsigned char)*p)) return NULL;
    return *arg == '@' ? NULL : xstrdup(arg);
}

bool ix_side_file_command(ui_t *u, const char *text) {
    char *name, *args;
    if (!commands_parse_invocation(text, &name, &args)) return false;
    const file_cmd_t *f = commands_find(&u->app->file_cmds, name);
    bool side = f && f->side && !app_is_mcp_prompt_command(u->app, text) && !ix_is_skill_command(u, text);
    if (side) {
        char *q = commands_render(f->content, args);
        char *a = str_trim(args);
        char *title = *a ? xasprintf("/%s %s", f->name, a) : xasprintf("/%s", f->name);
        ui_btw_command(u, q, NULL, title);
        free(title);
        free(a);
        free(q);
    }
    free(name);
    free(args);
    return side;
}

bool ix_is_skill_command(ui_t *u, const char *text) {
    skill_invocation_t inv;
    if (!app_skill_command(u->app, text, &inv)) return false;
    skill_invocation_free(&inv);
    return true;
}

void ix_invoke_skill(ui_t *u, const char *text, json_t *attachments, bool follow_up) {
    ix_invoke_skill_ctx(u, text, NULL, attachments, follow_up);
}

void ix_invoke_skill_ctx(ui_t *u, const char *text, const char *context, json_t *attachments, bool follow_up) {
    json_t *images = NULL, *e;
    json_arr_foreach(attachments, i, e) {
        json_t *img = json_get(e, "image");
        if (!img) continue;
        if (!images) images = json_arr();
        json_push(images, json_clone(img));
    }
    json_free(attachments);
    char *err = NULL;
    json_t *m = app_skill_message_ctx(u->app, text, context, images, &err);
    if (!m) { /* invokeSkillCommandFromText: the draft comes back with the error */
        if (tui_editor_is_empty(u->editor)) tui_editor_set_text(u->editor, text);
        char *msg = xasprintf("Failed to load skill: %s", err ? err : "unknown error");
        add_notice(u, "error", msg);
        free(msg);
        free(err);
        return;
    }
    if (u->worker_running) { /* promptCustomMessage while streaming: queued as a steer / follow-up */
        if (follow_up) agent_follow_up(u->app->agent, m);
        else agent_steer(u->app->agent, m);
        ui_queue_refresh(u);
        return;
    }
    if (!u->app->model) {
        json_free(m);
        start_prompt(u, text); /* reports "No model selected." */
        return;
    }
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = xstrdup(text);
    j->skill_msg = m;
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        add_notice(u, "error", "failed to start agent thread");
        json_free(j->skill_msg);
        free(j->text);
        free(j);
    }
}

void ix_start_prompt(ui_t *u, const char *text) { start_prompt(u, text); }

void ix_start_prompt_with(ui_t *u, const char *text, json_t *attachments) { start_prompt_with(u, text, attachments); }

/* a built user message (`m`, owned) sent as written, no command or template expansion (promptCustomMessage); it is
 * drawn at its message_start */
void ix_start_prompt_message(ui_t *u, json_t *m) {
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = ai_message_text(m);
    j->skill_msg = m; /* app_prompt_skill runs any built prompt message */
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        add_notice(u, "error", "failed to start agent thread");
        json_free(j->skill_msg);
        free(j->text);
        free(j);
    }
}

void ix_start_hidden(ui_t *u, const char *text, const char *ctype) { start_hidden(u, text, ctype); }
void ix_job_wake(ui_t *u) { job_wake_cb(u); }

void ix_start_queued_run(ui_t *u) {
    if (u->worker_running || !u->app->model) return;
    job_t *j = xcalloc(1, sizeof(*j));
    j->u = u;
    j->text = xstrdup("");
    j->queued = true;
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, worker_main, j) != 0) {
        u->worker_running = false;
        free(j->text);
        free(j);
    }
}

/* ---------- pickers ---------- */


/* rebuild the transcript view from the session */
static void reload_chat(ui_t *u) { ui_chat_rebuild(u); }

/* the transcript rebuild draws the `session-folder` note app_switch_session may add (app_note_folder) */
static bool resume_at(ui_t *u, const char *path) {
    ui_side_requests_dispose(u);
    char *err = NULL;
    bool ok = app_switch_session(u->app, path, &err) == 0;
    if (!ok) add_notice(u, "error", err);
    else {
        ui_signals_session_replaced();
        toolcard_frames_reset();
        reload_chat(u);
        add_notice(u, "info", "Session resumed");
        ui_plan_restore(u);
        sched_reload(u);
        pred_restore(u); /* the resumed branch's offered prediction (omp a64df6ce64) */
    }
    free(err);
    tui_request_render(u->tui);
    return ok;
}

/* resume another session file (session selector) */
void ui_resume_session(ui_t *u, const char *path) { resume_at(u, path); }

/* /switch-folder's pick (omc-only): list the session in this folder too (a link; it stays in its own) and open it here */
void ui_switch_folder_pick(ui_t *u, const char *path) {
    char *from = session_recorded_cwd(path), *here = app_session_dir_here(u->app), *err = NULL;
    if (session_link_here(path, here, NULL, &err) != 0) {
        char *m = xasprintf("Could not link the session to this folder: %s", err ? err : "unknown error");
        add_notice(u, "error", m);
        free(m);
    } else if (resume_at(u, path)) {
        char *shown = from ? path_display(from, NULL) : NULL;
        char *m = shown ? xasprintf("Session linked to this folder: /resume here lists it, and %s keeps it too.", shown)
                        : xstrdup("Session linked to this folder: /resume here lists it.");
        add_notice(u, "info", m);
        free(m);
        free(shown);
    }
    free(err);
    free(here);
    free(from);
}


/* ---------- ask bridge (tool thread blocks; the UI thread runs the ask dialog) ---------- */

static void ask_done(void *ud, json_t *answers) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    json_free(u->ask_answers);
    u->ask_answers = answers;
    u->ask_done = true;
    pthread_cond_signal(&u->ask_cv);
    pthread_mutex_unlock(&u->mu);
    tui_request_render(u->tui);
}

static void ask_start(void *ud) {
    ui_t *u = ud;
    ui_ask_dialog_show(u, u->ask_questions, ask_done, u);
}

static bool g_ask_closed; /* the UI loop ended (hang-up, exit): no dialog can answer any more (under u->mu) */

static json_t *ui_ask(void *ud, const json_t *questions) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    if (g_ask_closed) {
        pthread_mutex_unlock(&u->mu);
        return NULL;
    }
    u->ask_questions = json_clone(questions);
    u->ask_answers = NULL;
    u->ask_done = false;
    pthread_mutex_unlock(&u->mu);
    tui_post(u->tui, ask_start, u);
    pthread_mutex_lock(&u->mu);
    while (!u->ask_done) pthread_cond_wait(&u->ask_cv, &u->mu);
    json_t *ans = u->ask_answers;
    u->ask_answers = NULL;
    json_free(u->ask_questions);
    u->ask_questions = NULL;
    pthread_mutex_unlock(&u->mu);
    return ans;
}

/* ---------- formDialog bridge (the ask tool's HTML form; extension-ui-controller #showLocalFormDialog) ---------- */

static void form_done(void *ud, json_t *data, json_t *notes, bool timed_out) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    bool closed = g_ask_closed;
    json_free(u->ask_answers);
    u->ask_answers = data;
    json_free(u->form_notes);
    u->form_notes = notes;
    u->form_timed_out = timed_out;
    u->ask_done = true;
    pthread_cond_signal(&u->ask_cv);
    pthread_mutex_unlock(&u->mu);
    if (!closed) tui_request_render(u->tui);
}

static void form_start(void *ud) {
    ui_t *u = ud;
    ui_form_dialog_show(u, u->form_html, u->form_timeout, u->app->env->cwd, form_done, u);
    toolcard_ask_shown();
}

/* the dialog's signal aborted while the form waited (the run aborted, or a message the user sent instead): close it
 * as cancelled; what was answered goes along (extension-ui-controller onAbandon) */
static void form_abort(void *ud) {
    ui_t *u = ud;
    tui_component_t *ask = ui_ask_current(u);
    if (!ask) return;
    json_t *given = ui_ask_given(ask); /* before the close reports the cancel the tool thread waits on */
    pthread_mutex_lock(&u->mu);
    json_free(u->form_given);
    u->form_given = given;
    pthread_mutex_unlock(&u->mu);
    ui_ask_close(u, NULL); /* destroying it reports a cancel */
}

static json_t *ui_form(void *ud, const char *html, int64_t timeout_ms, bool *timed_out, json_t **notes, json_t **given,
                       volatile sig_atomic_t *cancel, char **err) {
    ui_t *u = ud;
    UNUSED(err);
    *timed_out = false;
    *notes = NULL;
    *given = NULL;
    pthread_mutex_lock(&u->mu);
    if (g_ask_closed) {
        pthread_mutex_unlock(&u->mu);
        return NULL;
    }
    u->form_html = xstrdup(html);
    u->form_timeout = timeout_ms;
    u->form_timed_out = false;
    json_free(u->form_notes);
    u->form_notes = NULL;
    json_free(u->form_given);
    u->form_given = NULL;
    u->ask_answers = NULL;
    u->ask_done = false;
    pthread_mutex_unlock(&u->mu);
    tui_post(u->tui, form_start, u);
    pthread_mutex_lock(&u->mu);
    bool abort_posted = false;
    while (!u->ask_done) {
        if (cancel && *cancel && !abort_posted) {
            abort_posted = true;
            tui_post(u->tui, form_abort, u);
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&u->ask_cv, &u->mu, &ts);
    }
    json_t *data = u->ask_answers;
    u->ask_answers = NULL;
    *timed_out = u->form_timed_out;
    *notes = u->form_notes;
    u->form_notes = NULL;
    *given = u->form_given;
    u->form_given = NULL;
    free(u->form_html);
    u->form_html = NULL;
    pthread_mutex_unlock(&u->mu);
    return data;
}

/* ---------- plan approval (InteractiveMode.handlePlanApproval / #approvePlan / #savePlanAndQuit) ---------- */

#define PLAN_KEEP_CONTEXT_INDEX 2
#define PLAN_KEEP_DISABLE_PERCENT 95.0
#define PLAN_KEEP_DISABLED "Context is over 95% full"

typedef struct {
    ui_t *u;
    ui_plan_review_t *ov;
    bool open, committed;
    char *path, *title, *edited, *feedback, *keep_label, *ann_key, *choice;
    app_role_model_t *cycle;
    size_t ncycle;
    int start_tier, sel_tier;
    bool slider;
    bool exec_pending; /* approval waiting for the aborted run to finish */
    ui_plan_save_t *save;
    char *save_content;
    int hold; /* `blocked` on the plan's approval while the review is open (ui_signals_hold_blocked) */
} plan_review_t;

static plan_review_t g_pr;
static char *g_pending_review_path, *g_pending_review_title;

typedef struct {
    ui_t *u;
    char *label;
} pr_choice_t;

static json_t *g_plan_ann; /* resolved plan path -> PlanReviewAnnotationState */


/* $VISUAL / $EDITOR on a temp file with the TUI stopped (utils/external-editor.ts openInEditor); owned
 * result, NULL when unchanged / failed */
/* getEditorCommand: $VISUAL, else $EDITOR (trimmed), else notepad on Windows; owned, NULL when none */
char *ui_editor_command(void) {
    static const char *const names[] = {"VISUAL", "EDITOR"};
    for (size_t i = 0; i < ARRAY_LEN(names); i++) {
        const char *v = getenv(names[i]);
        if (!v) continue;
        char *t = str_trim(v);
        if (*t) return t;
        free(t);
    }
#ifdef _WIN32
    return xstrdup("notepad"); /* always present in %SystemRoot%\System32 */
#else
    return NULL;
#endif
}

char *ui_external_edit(ui_t *u, const char *text, const char *ext, bool *no_editor) {
    char *ed = ui_editor_command();
    *no_editor = !ed;
    if (!ed) return NULL;
    if (!ext) ext = ".md";
    /* os.tmpdir()/omp-editor-<snowflake><ext>: mkstemps keeps the extension and makes the name unique */
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char *path = xasprintf("%s%somc-editor-XXXXXXXXXX%s", tmp, str_ends(tmp, "/") ? "" : "/", ext);
    int fd = mkstemps(path, (int)strlen(ext));
    if (fd < 0) {
        free(path);
        free(ed);
        return NULL;
    }
    size_t tl = strlen(text);
    for (size_t off = 0; off < tl;) {
        ssize_t w = write(fd, text + off, tl - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
    char *out = NULL;
    if (ui_editor_on_path(u, ed, path) == 0) {
        size_t n;
        out = fs_read(path, &n);
    }
    unlink(path);
    free(path);
    free(ed);
    return out;
}

int ui_editor_on_path(ui_t *u, const char *ed, const char *path) {
    ui_signals_handoff(true);
    tui_handoff(u->tui);
#ifdef _WIN32
    /* resolveEditorSpawnCommand (win32): cmd.exe /d /s /c "<editor> "<file>"", the quotes passed verbatim (cmd strips the
     * outer pair); the path with Windows separators, as path.join gives it there */
    char *wpath = xstrdup(path);
    for (char *c = wpath; *c; c++)
        if (*c == '/') *c = '\\';
    char *cmd = xasprintf("\"%s \"%s\"\"", ed, wpath);
    free(wpath);
    char *wargv[] = {"cmd.exe", "/d", "/s", "/c", cmd, NULL};
    omc_win_spawn_opts_t so = {.fd_in = OMC_WIN_INHERIT, .fd_out = OMC_WIN_INHERIT, .fd_err = OMC_WIN_INHERIT, .verbatim = true};
    pid_t pid = omc_win_spawn(wargv, &so);
    int status = -1;
#else
    /* resolveEditorSpawnCommand: sh -c '<editor> "$1"' sh <file>, stdio inherited from the pane */
    char *cmd = xasprintf("%s \"$1\"", ed);
    const char *argv[] = {"/bin/sh", "-c", cmd, "sh", path, NULL};
    pid_t pid = fork();
    int status = -1;
    if (pid == 0) {
        execv("/bin/sh", (char *const *)argv);
        _exit(127);
    }
#endif
    if (pid > 0)
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    tui_take_back(u->tui);
    ui_signals_handoff(false);
    free(cmd);
    if (pid < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* openInEditor with the default trimTrailingNewline: one trailing "\n" dropped */
static char *external_edit_trimmed(ui_t *u, const char *text, const char *ext, bool *no_editor) {
    char *r = ui_external_edit(u, text, ext, no_editor);
    size_t n = r ? strlen(r) : 0;
    if (n && r[n - 1] == '\n') r[n - 1] = 0;
    return r;
}

/* app.editor.external (InputController.openExternalEditor): the composer's expanded text in $VISUAL/$EDITOR */
static void open_external_editor(ui_t *u) {
    char *cur = tui_editor_get_expanded_text(u->editor);
    bool none = false;
    char *r = external_edit_trimmed(u, cur, ".omp.md", &none);
    if (none) add_notice(u, "warning", "No editor configured. Set $VISUAL or $EDITOR environment variable.");
    else if (r) tui_editor_set_text(u->editor, r);
    free(r);
    free(cur);
    tui_request_render(u->tui);
}

/* editDialogExternally (ask "Other" / note prompts): silent when no editor is configured */
char *ui_dialog_external_edit(ui_t *u, const char *text) {
    bool none = false;
    return external_edit_trimmed(u, text, ".md", &none);
}

static void plan_review_free_state(void) {
    if (g_pr.hold) ui_signals_release_blocked(g_pr.hold);
    free(g_pr.path);
    free(g_pr.title);
    free(g_pr.edited);
    free(g_pr.feedback);
    free(g_pr.keep_label);
    free(g_pr.ann_key);
    free(g_pr.choice);
    app_role_model_cycle_free(g_pr.cycle, g_pr.ncycle);
    ui_t *u = g_pr.u;
    memset(&g_pr, 0, sizeof g_pr);
    g_pr.u = u;
}

bool ix_plan_review_open(void) { return g_pr.open; }

static void plan_review_hide(ui_t *u) {
    if (!g_pr.open) return;
    g_pr.open = false;
    ui_recap_refresh(); /* the idle delay restarts once the review settles (omp eb1c93418d) */
    if (g_pr.hold) ui_signals_release_blocked(g_pr.hold);
    g_pr.hold = 0;
    tui_component_t *c = ui_plan_review_component(g_pr.ov);
    tui_overlay_hide(u->tui, c);
    tui_alt_screen(u->tui, false); /* the parked transcript resumes as it was */
    tui_set_focus(u->tui, &u->editor->base);
    tui_component_destroy(c);
    g_pr.ov = NULL;
}

static void pr_cb_copy(void *ud, const char *content) {
    ui_t *u = ud;
    tui_term_copy_osc52(tui_term(u->tui), content, strlen(content));
    add_notice(u, "receipt", "Copied plan to clipboard");
}

static void pr_cb_external(void *ud) {
    ui_t *u = ud;
    char *abs = app_plan_path(u->app, g_pr.path);
    size_t n;
    char *cur = fs_read(abs, &n);
    if (!cur) {
        char *m = xasprintf("Plan file not found at %s", g_pr.path);
        add_notice(u, "error", m);
        free(m);
        free(abs);
        return;
    }
    bool none = false;
    const char *ext = path_ext(abs);
    char *r = ui_external_edit(u, cur, *ext ? ext : ".md", &none);
    if (none) add_notice(u, "warning", "No editor configured. Set $VISUAL or $EDITOR environment variable.");
    else if (r) {
        fs_write_atomic(abs, r, strlen(r), 0644);
        if (g_pr.ov) ui_plan_review_set_plan(g_pr.ov, r);
    }
    free(r);
    free(cur);
    free(abs);
}

static void pr_cb_annotation_editor(void *ud, const char *draft) {
    ui_t *u = ud;
    bool none = false;
    char *r = ui_external_edit(u, draft, ".md", &none);
    if (none) add_notice(u, "warning", "No editor configured. Set $VISUAL or $EDITOR environment variable.");
    else if (r && g_pr.ov) {
        size_t n = strlen(r);
        if (n && r[n - 1] == '\n') r[n - 1] = 0; /* trimTrailingNewline */
        ui_plan_review_set_annotation_draft(g_pr.ov, r);
    }
    free(r);
}

static void pr_cb_edited(void *ud, const char *content) {
    ui_t *u = ud;
    free(g_pr.edited);
    g_pr.edited = xstrdup(content);
    app_plan_write(u->app, g_pr.path, content);
}

static void pr_cb_feedback(void *ud, const char *fb) {
    (void)ud;
    free(g_pr.feedback);
    g_pr.feedback = xstrdup(fb);
}

static void pr_cb_ann_state(void *ud, const json_t *st) {
    (void)ud;
    if (!g_plan_ann) g_plan_ann = json_obj();
    if (json_len(json_get(st, "annotations")) > 0) json_set(g_plan_ann, g_pr.ann_key, json_clone(st));
    else json_del(g_plan_ann, g_pr.ann_key);
}

/* #planKeepContextChoice: the keep-context meter (`~378k / 1m`) against `m`'s window (the session model's without one),
 * disabled past PLAN_KEEP_DISABLE_PERCENT (owned; NULL without a window) */
static char *plan_keep_meta(app_t *a, const ai_model_t *m, bool *disabled) {
    *disabled = false;
    int64_t window = m && m->context_window > 0 ? m->context_window : a->model ? a->model->context_window : 0;
    if (window <= 0) return NULL;
    int64_t used = a->last_context_tokens;
    char *t = fmt_number((double)MAX(0, used), -1), *w = fmt_number((double)window, -1);
    for (char *q = t; *q; q++) *q = (char)tolower((unsigned char)*q);
    for (char *q = w; *q; q++) *q = (char)tolower((unsigned char)*q);
    char *meta = xasprintf("~%s / %s", t, w);
    free(t);
    free(w);
    *disabled = 100.0 * (double)used / (double)window > PLAN_KEEP_DISABLE_PERCENT;
    return meta;
}

static void pr_cb_slider(void *ud, int index) {
    (void)ud;
    g_pr.sel_tier = index;
    if (index >= 0 && (size_t)index < g_pr.ncycle && g_pr.ov) { /* the keep-context meter re-measured for the tier */
        bool dis = false;
        char *meta = plan_keep_meta(g_pr.u->app, g_pr.cycle[index].model, &dis);
        ui_plan_review_set_choice(g_pr.ov, PLAN_KEEP_CONTEXT_INDEX, meta, dis);
        free(meta);
    }
}

/* ----- approve ----- */

typedef struct {
    ui_t *u;
    char *path, *title, *content;
    bool preserve, compact;
    app_role_model_t *exec; /* borrowed from g_pr.cycle copy below (owned fields) */
    app_role_model_t exec_copy;
    bool has_exec;
} plan_exec_t;

static void post_status(ui_t *u, const char *level, const char *text) { ui_notice(u, level, text); }

static void plan_exec_clear_chat(void *ud) { ui_transcript_reset(ud); }

static void plan_exec_hide(void *ud) {
    ui_t *u = ud;
    plan_review_hide(u);
    plan_review_free_state();
    tui_request_render(u->tui);
}

static void copy_dir(const char *from, const char *to) {
    DIR *d = opendir(from);
    if (!d) return;
    fs_mkdir_p(to, 0700);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *s = path_join(from, de->d_name), *t = path_join(to, de->d_name);
        if (fs_is_dir(s)) copy_dir(s, t);
        else if (fs_is_file(s)) {
            size_t n;
            char *c = fs_read(s, &n);
            if (c) fs_write_atomic(t, c, n, 0644);
            free(c);
        }
        free(s);
        free(t);
    }
    closedir(d);
}

static void *plan_exec_main(void *p) {
    plan_exec_t *x = p;
    ui_t *u = x->u;
    app_t *a = u->app;
    /* #tearDownPlanMode({deferModelRestore}) on approval */
    app_exit_plan_mode(a, true);
    if (!x->preserve) {
        /* handleClearCommand + copyLocalArtifacts + rewrite the plan into the new local root */
        char *old_local = a->env->local_dir ? xstrdup(a->env->local_dir) : NULL;
        app_new_session(a);
        tui_post(u->tui, plan_exec_clear_chat, u);
        if (old_local && a->env->local_dir) copy_dir(old_local, a->env->local_dir);
        free(old_local);
        app_plan_write(a, x->path, x->content);
    } else if (x->compact) {
        json_t *ctx = json_obj();
        json_set_str(ctx, "planFilePath", x->path);
        char *instr = prompt_render("coding-agent/prompts/system/plan-mode-compact-instructions.md", ctx);
        json_free(ctx);
        app_set_plan_reference(a, x->path);
        char *err = NULL;
        if (app_compact(a, instr, &err) != 0) {
            char *m = xasprintf("Compaction failed: %s", err ? err : "compaction failed");
            ui_notice(u, "error", m);
            free(m);
        }
        free(err);
        free(instr);
    }
    app_set_plan_reference(a, x->path);
    app_plan_record_approval(a, x->path);
    char *aerr = NULL;
    char *saved = app_plan_autosave(a, x->title, x->content, &aerr);
    if (saved) {
        char *sp = tc_shorten_path(saved), *m = xasprintf("Saved plan to %s.", sp);
        post_status(u, "receipt", m);
        free(m);
        free(sp);
    } else if (aerr) {
        char *m = xasprintf("Failed to autosave plan: %s", aerr);
        ui_notice(u, "warning", m);
        free(m);
    }
    free(saved);
    free(aerr);
    if (x->has_exec) app_apply_role_model(a, &x->exec_copy); /* #applyPlanExecutionModel */
    /* seed an auto name from the plan title when the session has none */
    char *seeded = app_plan_humanize_title(x->title);
    /* unless automatic titling is off (`--no-title` / PI_NO_TITLE) */
    if (*seeded && !env_truthy("PI_NO_TITLE") && !env_truthy("OMC_NO_TITLE") && a->session && !a->session->title)
        session_set_title(a->session, seeded, "auto");
    free(seeded);
    a->plan_reference_sent = true; /* markPlanReferenceSent: the synthetic prompt carries the plan */
    char *prompt = app_plan_approved_prompt(a, x->path, x->content, x->preserve);
    tui_post(u->tui, plan_exec_hide, u);
    size_t before = json_len(a->agent->messages);
    app_prompt_synthetic(a, prompt);
    free(prompt);
    json_t *run = json_arr();
    pthread_mutex_lock(&a->agent->mu);
    for (size_t i = before; i < json_len(a->agent->messages); i++) json_push(run, json_clone(json_at(a->agent->messages, i)));
    pthread_mutex_unlock(&a->agent->mu);
    const char *ctype = NULL;
    char *cont = app_after_run(a, run, "plan-approved", "interactive", &ctype);
    json_free(run);
    free(u->goal_cont);
    u->goal_cont = cont;
    u->cont_type = ctype;
    tui_post(u->tui, worker_done, u);
    free(x->path);
    free(x->title);
    free(x->content);
    free(x->exec_copy.role);
    free(x);
    return NULL;
}

static void plan_start_exec(ui_t *u) {
    g_pr.exec_pending = false;
    app_t *a = u->app;
    const char *choice = g_pr.choice;
    char *content = g_pr.edited ? xstrdup(g_pr.edited) : app_plan_read(a, g_pr.path);
    if (g_pr.edited) app_plan_write(a, g_pr.path, g_pr.edited);
    if (!content) {
        char *m = xasprintf("Plan file not found at %s", g_pr.path);
        add_notice(u, "error", m);
        free(m);
        plan_review_hide(u);
        plan_review_free_state();
        return;
    }
    plan_exec_t *x = xcalloc(1, sizeof *x);
    x->u = u;
    x->path = xstrdup(g_pr.path);
    x->title = xstrdup(g_pr.title);
    x->content = content;
    x->preserve = strcmp(choice, "Approve and execute") != 0;
    x->compact = !strcmp(choice, "Approve and compact context");
    /* the tier is applied only when the slider was shown and moved off the model that already runs */
    /* the model #exitPlanMode restores: the pre-plan one when the plan role took over */
    const ai_model_t *rm = a->plan_prev_set ? a->plan_prev_model : a->model;
    ai_effort_t rt = a->plan_prev_set ? a->plan_prev_thinking : a->thinking;
    int restored = -1;
    for (size_t i = 0; i < g_pr.ncycle && restored < 0; i++)
        if (g_pr.cycle[i].model == rm && (!g_pr.cycle[i].explicit_thinking || g_pr.cycle[i].thinking == rt)) restored = (int)i;
    if (g_pr.slider && g_pr.sel_tier != restored && g_pr.sel_tier >= 0 && (size_t)g_pr.sel_tier < g_pr.ncycle) {
        x->has_exec = true;
        x->exec_copy = g_pr.cycle[g_pr.sel_tier];
        x->exec_copy.role = xstrdup(g_pr.cycle[g_pr.sel_tier].role);
    }
    if (g_plan_ann) json_del(g_plan_ann, g_pr.ann_key);
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, plan_exec_main, x) != 0) {
        u->worker_running = false;
        add_notice(u, "error", "failed to start agent thread");
        free(x->path), free(x->title), free(x->content), free(x->exec_copy.role), free(x);
        plan_review_hide(u);
        plan_review_free_state();
    }
}

/* ----- save ----- */

static void plan_save_done_now(ui_t *u, const char *path);

static void plan_save_done_posted(void *p) {
    pr_choice_t *c = p;
    plan_save_done_now(c->u, c->label);
    free(c->label);
    free(c);
}

/* the prompt is torn down by the answer: finish outside its key handler */
static void plan_save_done(void *ud, const char *path) {
    ui_t *u = ud;
    pr_choice_t *c = xcalloc(1, sizeof *c);
    c->u = u;
    c->label = path ? xstrdup(path) : NULL;
    tui_post(u->tui, plan_save_done_posted, c);
}

/* #promptPlanSavePath: a tiny-model topic (plan-filename.md) for the suggested name */
typedef struct {
    ui_t *u;
    char *excerpt;
    int gen;
    char *result;
} plan_name_job_t;

static int g_plan_save_gen;

static void plan_name_apply(void *p) {
    plan_name_job_t *j = p;
    if (j->result && g_pr.save && j->gen == g_plan_save_gen) {
        char *fn = app_plan_save_file_name(j->result);
        ui_plan_save_set_suggested(g_pr.save, fn);
        free(fn);
        tui_request_render(j->u->tui);
    }
    free(j->result);
    free(j->excerpt);
    free(j);
}

static void *plan_name_main(void *p) {
    plan_name_job_t *j = p;
    char *sys = prompt_render("coding-agent/prompts/system/plan-filename.md", NULL);
    j->result = app_generate_title_with(j->u->app, j->excerpt, sys);
    free(sys);
    tui_post(j->u->tui, plan_name_apply, j);
    return NULL;
}

/* #savePlan: write the plan where the prompt says; the review stays open and gets the keys back */
static void plan_save_done_now(ui_t *u, const char *path) {
    tui_component_t *c = ui_plan_save_component(g_pr.save);
    tui_overlay_hide(u->tui, c);
    if (g_pr.open && g_pr.ov) tui_set_focus(u->tui, ui_plan_review_component(g_pr.ov));
    else tui_set_focus(u->tui, &u->editor->base);
    char *sel = path ? xstrdup(path) : NULL;
    char *content = g_pr.save_content;
    g_pr.save_content = NULL;
    tui_component_destroy(c);
    g_pr.save = NULL;
    app_t *a = u->app;
    if (sel && content) {
        char *dest = path_abs(sel, a->cwd);
        char *sp = tc_shorten_path(dest);
        if (fs_write_atomic(dest, content, strlen(content), 0644) != 0) {
            char *m = xasprintf("Failed to save plan to %s: %s", sp, strerror(errno));
            add_notice(u, "error", m);
            free(m);
        } else {
            char *m = xasprintf("Saved plan to %s", sp);
            if (g_pr.open && g_pr.ov) ui_plan_review_set_save_notice(g_pr.ov, m); /* the review hides the transcript */
            add_notice(u, "receipt", m);
            free(m);
        }
        free(sp);
        free(dest);
    }
    free(sel);
    free(content);
    tui_request_render(u->tui);
}

/* Save: the plan as it stands (in-overlay edits, else the file), to a prompted path */
static void plan_save_prompt(ui_t *u, const char *current) {
    if (g_pr.save) return;
    char *content = current ? xstrdup(current) : g_pr.edited ? xstrdup(g_pr.edited) : app_plan_read(u->app, g_pr.path);
    if (!content) {
        char *m = xasprintf("Plan file not found at %s", g_pr.path);
        add_notice(u, "error", m);
        free(m);
        return;
    }
    char *suggested = app_plan_save_file_name(g_pr.title);
    g_pr.save_content = content;
    g_pr.save = ui_plan_save_new(suggested, plan_save_done, u);
    free(suggested);
    /* excerpt: the first 6 non-empty trimmed lines */
    sb_t ex = SB_INIT;
    int taken = 0;
    strvec_t lines = str_split(content, "\n");
    for (size_t i = 0; i < lines.n && taken < 6; i++) {
        char *t = str_trim(lines.v[i]);
        if (*t) {
            if (ex.len) sb_putc(&ex, '\n');
            sb_append(&ex, t);
            taken++;
        }
        free(t);
    }
    strvec_free(&lines);
    if (ex.len) {
        plan_name_job_t *j = xcalloc(1, sizeof *j);
        j->u = u;
        j->excerpt = sb_detach(&ex);
        j->gen = ++g_plan_save_gen;
        pthread_t th;
        if (pthread_create(&th, NULL, plan_name_main, j) == 0) pthread_detach(th);
        else {
            free(j->excerpt);
            free(j);
        }
    }
    sb_free(&ex);
    tui_overlay_opts_t o = {TUI_ANCHOR_BOTTOM, 0, 0, 0, 0};
    tui_overlay_show(u->tui, ui_plan_save_component(g_pr.save), &o);
    tui_request_render(u->tui);
}

/* ----- the choice ----- */

static void pr_finish(ui_t *u, const char *choice) {
    free(g_pr.choice);
    g_pr.choice = choice ? xstrdup(choice) : NULL;
    if (!choice) {
        plan_review_hide(u);
        plan_review_free_state();
        return;
    }
    if (!strcmp(choice, "Approve and execute") || !strcmp(choice, "Approve and compact context") ||
        str_eq(choice, g_pr.keep_label)) {
        /* the overlay stays up ("— submitting…") until the execution prompt is queued */
        if (u->worker_running) g_pr.exec_pending = true;
        else plan_start_exec(u);
        return;
    }
    if (!strcmp(choice, "Refine plan")) {
        char *fb = g_pr.feedback ? xstrdup(g_pr.feedback) : xstrdup("");
        char *t = str_trim(fb);
        bool has = *t;
        free(t);
        char *key = g_pr.ann_key ? xstrdup(g_pr.ann_key) : NULL;
        plan_review_hide(u);
        plan_review_free_state();
        if (has) {
            if (g_plan_ann && key) json_del(g_plan_ann, key);
            if (u->worker_running) agent_follow_up(u->app->agent, msg_user_text(fb));
            else start_prompt(u, fb);
        } else add_notice(u, "info", "Refine plan: enter a follow-up prompt.");
        free(key);
        free(fb);
        return;
    }
    plan_review_hide(u);
    plan_review_free_state();
}

/* the overlay may be torn down by the choice: finish on the next loop turn, outside its key handler */
static void pr_finish_posted(void *p) {
    pr_choice_t *c = p;
    pr_finish(c->u, c->label);
    free(c->label);
    free(c);
}

static void pr_post_finish(ui_t *u, const char *label) {
    pr_choice_t *c = xcalloc(1, sizeof *c);
    c->u = u;
    c->label = label ? xstrdup(label) : NULL;
    tui_post(u->tui, pr_finish_posted, c);
}

static void pr_cb_pick(void *ud, const char *label) { pr_post_finish(ud, label); }
static void pr_cb_save(void *ud, const char *content) { plan_save_prompt(ud, content); }
static void pr_cb_cancel(void *ud) { pr_post_finish(ud, NULL); }

static void ui_plan_approval(ui_t *u, const char *plan_path, const char *title) {
    app_t *a = u->app;
    if (!a->plan_mode) {
        add_notice(u, "warning", "Plan mode is not active.");
        return;
    }
    const char *path = plan_path && *plan_path ? plan_path : a->plan_file ? a->plan_file : "local://PLAN.md";
    char *content = app_plan_read(a, path);
    if (!content) {
        char *m = xasprintf("Plan file not found at %s", path);
        add_notice(u, "error", m);
        free(m);
        return;
    }
    if (g_pr.open || g_pr.save) {
        free(content);
        return;
    }
    plan_review_free_state();
    g_pr.u = u;
    g_pr.path = xstrdup(path);
    g_pr.title = xstrdup(title ? title : "plan");
    /* promote the reviewed path into plan-mode state (the next planning turn targets it) */
    app_set_plan_file(a, path);
    g_pr.ann_key = app_plan_path(a, path);

    g_pr.keep_label = xstrdup("Approve and keep context");

    /* model-tier slider over the role models, starting on `default`; hidden with fewer than two */
    int current = 0;
    g_pr.ncycle = app_role_model_cycle(a, &g_pr.cycle, &current);
    int def = -1;
    for (size_t i = 0; i < g_pr.ncycle; i++)
        if (!strcmp(g_pr.cycle[i].role, "default")) def = (int)i;
    g_pr.start_tier = def >= 0 ? def : current;
    g_pr.sel_tier = g_pr.start_tier;
    g_pr.slider = g_pr.ncycle > 1;
    /* keep-context availability follows the model that executes: the selected tier while the slider shows, else the
     * pre-plan model plan mode restores (omp 0e72a9e9a4) */
    bool keep_disabled = false;
    char *keep_meta = plan_keep_meta(a, g_pr.slider ? g_pr.cycle[g_pr.start_tier].model : (a->plan_prev_model ? a->plan_prev_model : a->model),
                                     &keep_disabled);
    /* the approval choices; Refine shows only while the plan has feedback, Save writes a copy and keeps the review */
    const char *options[] = {"Approve and execute", "Approve and compact context", g_pr.keep_label};
    const char *metas[] = {NULL, NULL, keep_meta};
    static const char *const ids[] = {"execute", "compact", "keep"};
    static const char *const does[] = {"Start fresh with just the plan", "Summarize this conversation, then execute", NULL};
    int disabled[] = {PLAN_KEEP_CONTEXT_INDEX};
    const char **labels = xcalloc(MAX(1, g_pr.ncycle), sizeof *labels), **details = xcalloc(MAX(1, g_pr.ncycle), sizeof *details);
    for (size_t i = 0; i < g_pr.ncycle; i++) {
        labels[i] = g_pr.cycle[i].role;
        details[i] = g_pr.cycle[i].model->name && *g_pr.cycle[i].model->name ? g_pr.cycle[i].model->name : g_pr.cycle[i].model->id;
    }
    char *cancel = ui_editor_key("tui.select.cancel"), *help = xasprintf("%s cancel", cancel);
    char *edkey = ui_editor_key("app.editor.external");
    ui_plan_review_opts_t o = {.prompt_title = "Plan mode - next step",
                               .options = options,
                               .noptions = ARRAY_LEN(options),
                               .metas = metas,
                               .ids = ids,
                               .details = does,
                               .disabled_why = PLAN_KEEP_DISABLED,
                               .refine_label = "Refine plan",
                               .disabled = disabled,
                               .ndisabled = keep_disabled ? 1 : 0,
                               .help_text = help,
                               .initial_index = 0,
                               .slider_caption = "continue with",
                               .segment_labels = labels,
                               .segment_details = details,
                               .nsegments = g_pr.slider ? g_pr.ncycle : 0,
                               .slider_index = g_pr.start_tier,
                               .external_editor_label = *edkey ? edkey : NULL,
                               .annotation_state = g_plan_ann ? json_get(g_plan_ann, g_pr.ann_key) : NULL};
    ui_plan_review_cb_t cb = {.on_pick = pr_cb_pick,
                              .on_cancel = pr_cb_cancel,
                              .on_copy = pr_cb_copy,
                              .on_external_editor = pr_cb_external,
                              .on_annotation_editor = pr_cb_annotation_editor,
                              .on_plan_edited = pr_cb_edited,
                              .on_feedback = pr_cb_feedback,
                              .on_annotation_state = pr_cb_ann_state,
                              .on_slider = pr_cb_slider,
                              .on_save = pr_cb_save,
                              .ud = u};
    g_pr.ov = ui_plan_review_new(u->tui, content, &o, &cb);
    free(keep_meta);
    free(edkey);
    free(help);
    free(cancel);
    free(labels);
    free(details);
    free(content);
    g_pr.open = true;
    ui_recap_refresh(); /* a plan awaiting its answer holds idle work (omp eb1c93418d) */
    ui_signals_plan_ready();
    /* the plan waits on the user's approval, after the turn that proposed it has ended */
    char *wait = xasprintf("Review plan: %s", g_pr.title);
    g_pr.hold = ui_signals_hold_blocked("permission", wait);
    free(wait);
    /* fullscreen overlay on the alternate screen */
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t oo = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, ui_plan_review_component(g_pr.ov), &oo);
}

/* tool_execution_end of a `propose` (direct, or run as a bash command) in review mode: its details carry
 * PlanApprovalDetails (event-controller.ts proposeDispatchDetails) */
static void maybe_plan_approval(ui_t *u, const char *tool, const json_t *result, bool is_error) {
    const json_t *in = toolcmd_propose_details(tool, json_get(result, "details"), is_error);
    const char *path = json_get_str(in, "planFilePath"), *title = json_get_str(in, "title");
    if (!path || !title || !json_is_bool(json_get(in, "planExists"))) return;
    if (u->worker_running) { /* the aborted turn settles first (#abortPlanApprovalTurnSilently awaits it) */
        free(g_pending_review_path);
        free(g_pending_review_title);
        g_pending_review_path = xstrdup(path);
        g_pending_review_title = xstrdup(title);
        return;
    }
    ui_plan_approval(u, path, title);
}

/* #hasPlanModeDraftContent: the plan path or any local plan file has content */
static bool plan_has_draft(app_t *a) {
    strvec_t c = app_plan_list(a);
    if (a->plan_file && !strvec_contains(&c, a->plan_file)) strvec_push(&c, a->plan_file);
    bool any = false;
    for (size_t i = 0; i < c.n && !any; i++) {
        char *t = app_plan_read(a, c.v[i]);
        char *tt = t ? str_trim(t) : NULL;
        any = tt && *tt;
        free(tt);
        free(t);
    }
    strvec_free(&c);
    return any;
}

/* #exitPlanMode: one exit restores the normal tools and model without approving the draft (omp 461a95d398) */
static void plan_exit_confirmed(void *ud, bool yes) {
    ui_t *u = ud;
    if (!yes || !u->app->plan_mode) return;
    /* an open review must not outlive the plan mode it approves (omp 660900d90e) */
    if (g_pr.open || g_pr.exec_pending) pr_finish(u, NULL);
    if (u->worker_running) app_abort_user(u->app); /* abort({reason: USER_INTERRUPT_LABEL}) */
    app_exit_plan_mode(u->app, false);
    add_notice(u, "state", "Plan mode disabled.");
    tui_request_render(u->tui);
}

/* /plan-review: the newest local plan file, aborting a running turn first */
static void plan_review_command(ui_t *u) {
    app_t *a = u->app;
    if (!a->plan_mode) {
        add_notice(u, "warning", "Plan mode is not active.");
        return;
    }
    const char *no_plan = "No plan to review yet \xe2\x80\x94 write one to a local://<slug>-plan.md file first.";
    strvec_t plans = app_plan_list(a);
    char *content = plans.n ? app_plan_read(a, plans.v[0]) : NULL;
    char *t = content ? str_trim(content) : NULL;
    if (!t || !*t) {
        add_notice(u, "warning", no_plan);
    } else {
        char *title = app_plan_resolve_title(NULL, content, plans.v[0]);
        if (u->worker_running) { /* #abortPlanApprovalTurnSilently */
            agent_abort_silently(a->agent);
            app_abort(a);
            free(g_pending_review_path);
            free(g_pending_review_title);
            g_pending_review_path = xstrdup(plans.v[0]);
            g_pending_review_title = xstrdup(title);
        } else ui_plan_approval(u, plans.v[0], title);
        free(title);
    }
    free(t);
    free(content);
    strvec_free(&plans);
}

static void plan_exec_resume(ui_t *u) {
    if (g_pr.exec_pending && !u->worker_running) plan_start_exec(u);
    if (g_pending_review_path && !u->worker_running) {
        char *p = g_pending_review_path, *t = g_pending_review_title;
        g_pending_review_path = g_pending_review_title = NULL;
        ui_plan_approval(u, p, t);
        free(p);
        free(t);
    }
}

/* ---------- slash commands ---------- */


static void goal_show(ui_t *u) {
    const goal_t *g = app_goal(u->app);
    if (!g) {
        add_notice(u, "info", "No goal. Start one with /goal <objective>.");
        return;
    }
    char *s = goal_budget(g) ? xasprintf("Goal [%s]: %s\nTokens: %lld / %lld", goal_status(g), goal_objective(g), (long long)goal_used(g),
                                         (long long)goal_budget(g))
                             : xasprintf("Goal [%s]: %s\nTokens: %lld used", goal_status(g), goal_objective(g), (long long)goal_used(g));
    add_notice(u, "info", s);
    free(s);
}

static void goal_command(ui_t *u, const char *arg) {
    app_t *a = u->app;
    if (a->plan_mode) {
        add_notice(u, "warning", "Goal mode is blocked while plan mode is active. Exit plan mode first (/plan).");
        return;
    }
    if (!settings_bool("goal.enabled", true)) {
        add_notice(u, "warning", "Goal mode is disabled. Enable it in settings (goal.enabled).");
        return;
    }
    char *sub = xstrndup(arg, strcspn(arg, " \t"));
    const char *rest = arg + strlen(sub);
    while (*rest == ' ' || *rest == '\t') rest++;
    const goal_t *g = app_goal(a);
    char *err = NULL;
    bool known = true;
    if (!strcmp(sub, "show")) {
        goal_show(u);
    } else if (!strcmp(sub, "pause")) {
        if (app_goal_pause(a) != 0) add_notice(u, "warning", "No goal to pause.");
        else add_notice(u, "state", "Goal paused.");
    } else if (!strcmp(sub, "resume")) {
        if (app_goal_resume(a, &err) != 0) add_notice(u, "warning", err);
        else {
            add_notice(u, "state", "Goal resumed.");
            char *c = app_goal_after_run(a, NULL, false, "interactive");
            if (c && !u->worker_running) start_hidden(u, c, "goal-continuation");
            free(c);
        }
    } else if (!strcmp(sub, "drop")) {
        app_goal_drop(a);
        add_notice(u, "state", "Goal dropped; goal mode ended.");
    } else if (!strcmp(sub, "budget")) {
        /* parseGoalBudget: `12k` or `1e6` is refused, not read as 12 or 1 (omp 6e6bc804a1) */
        int64_t b = 0;
        const char *berr = NULL;
        if (!*rest) add_notice(u, "warning", "Usage: /goal budget <N|off>");
        else if (slash_goal_budget(rest, &b, &berr) != 0) add_notice(u, "warning", berr);
        else if (app_goal_set_budget(a, b, &err) != 0) add_notice(u, "warning", err ? err : "Usage: /goal budget <N|off>");
        else goal_show(u);
    } else if (!strcmp(sub, "set")) {
        if (!*rest) add_notice(u, "warning", "Usage: /goal set <objective>");
        else if (app_goal_replace(a, rest, 0, &err) != 0) add_notice(u, "warning", err);
        else if (!u->worker_running) start_prompt(u, rest);
    } else {
        known = false;
    }
    if (!known) {
        if (g && goal_enabled(g)) {
            if (*arg) add_notice(u, "info", "Goal mode is already active. Use /goal to manage it, or /goal drop to start over.");
            else goal_show(u);
        } else if (g) {
            if (*arg) add_notice(u, "warning", "Resume the current goal first, or drop it before setting a new objective.");
            else goal_show(u);
        } else if (!*arg) {
            add_notice(u, "info", "Usage: /goal <objective>");
        } else if (app_goal_create(a, arg, 0, &err) != 0) {
            add_notice(u, "warning", err);
        } else if (!u->worker_running) {
            start_prompt(u, arg);
        }
    }
    free(err);
    free(sub);
}

static void tui_slash_output(void *ud, const char *text) { add_notice(ud, "info", text); }
/* builtin-registry.ts showReport: ctx.showCommandReport with reportTextView(text.trim()) */
static void tui_slash_report(void *ud, const char *title, const char *text) {
    char *t = str_trim(text);
    ui_show_text_report(ud, title, t);
    free(t);
}

/* command-controller.ts handleAdvisorStatusCommand (one advisor; no quota lines) */
static void advisor_status_report(ui_t *u) {
    app_t *a = u->app;
    sb_t b = SB_INIT;
    char *title;
#define DIMS(x_) tui_fgs(NULL, TUI_TC_DIM, x_)
    if (!a->advisor_enabled) {
        title = xstrdup("Advisor Status");
        sb_append(&b, "Advisor is disabled.");
    } else if (!a->advisor) { /* roster view: configured, nothing live */
        title = xstrdup("Advisor Status (1 advisors)");
        char *g = DIMS("\xe2\x97\x8b"), *nm = tui_bold("default"), *lb = DIMS("[no model]");
        sb_appendf(&b, "%s %s %s", g, nm, lb);
        free(g);
        free(nm);
        free(lb);
    } else {
        title = xstrdup("Advisor Status");
        json_t *st = advisor_stats(a->advisor), *m = json_get(st, "model"), *ms = json_get(st, "messages"), *tk = json_get(st, "tokens");
        char *g = tui_fgs(NULL, TUI_TC_SUCCESS, "\xe2\x97\x8f"), *lb = DIMS("[running]");
        sb_appendf(&b, "%s default %s\n\n", g, lb);
        free(g);
        free(lb);
#define SECTION(t_) do { char *h_ = tui_bold(t_); sb_appendf(&b, "%s\n", h_); free(h_); } while (0)
#define ROW(l_, v_) do { char *d_ = DIMS(l_), *v2_ = (v_); sb_appendf(&b, "%s %s\n", d_, v2_); free(d_); free(v2_); } while (0)
        if (m) {
            SECTION("Provider");
            ROW("Model:", xasprintf("%s/%s", json_get_str(m, "provider"), json_get_str(m, "id")));
        }
        sb_putc(&b, '\n');
        SECTION("Messages");
        ROW("User:", slash_locale_int(json_get_int(ms, "user", 0)));
        ROW("Assistant:", slash_locale_int(json_get_int(ms, "assistant", 0)));
        ROW("Total:", slash_locale_int(json_get_int(ms, "total", 0)));
        sb_putc(&b, '\n');
        SECTION("Context");
        int64_t ct = json_get_int(st, "contextTokens", 0), cw = json_get_int(st, "contextWindow", 0);
        char *cts = slash_locale_int(ct), *cws = slash_locale_int(cw);
        if (cw > 0) ROW("Tokens:", xasprintf("%s / %s (%d%%)", cts, cws, (int)lround(100.0 * (double)ct / (double)cw)));
        else ROW("Tokens:", xstrdup(cts));
        free(cts);
        free(cws);
        sb_putc(&b, '\n');
        SECTION("Spend");
        ROW("Input:", slash_locale_int(json_get_int(tk, "input", 0)));
        ROW("Output:", slash_locale_int(json_get_int(tk, "output", 0)));
        if (json_get_int(tk, "cacheRead", 0) > 0) ROW("Cache Read:", slash_locale_int(json_get_int(tk, "cacheRead", 0)));
        if (json_get_num(st, "cost", 0) > 0) ROW("Cost:", xasprintf("$%.4f", json_get_num(st, "cost", 0)));
#undef ROW
#undef SECTION
        json_free(st);
        while (b.len && b.s[b.len - 1] == '\n') b.s[--b.len] = 0;
    }
#undef DIMS
    ui_show_text_report(u, title, sb_cstr(&b));
    free(title);
    sb_free(&b);
}

/* command-controller.ts handleExportCommand + export/html/args.ts parseExportArgs: a quoted path may contain spaces
 * (parseCommandArgs), backslashes stay literal */
static void export_command(ui_t *u, const char *arg) {
    strvec_t parts = commands_parse_args(arg);
    const char *out = NULL;
    size_t paths = 0;
    bool themes = false;
    for (size_t i = 0; i < parts.n; i++) {
        if (!strcmp(parts.v[i], "--themes")) themes = true;
        else if (!paths++) out = parts.v[i];
    }
    if (paths > 1) {
        add_notice(u, "error", "Failed to export session: Usage: /export [--themes] [path]");
    } else if (out && (!strcmp(out, "--copy") || !strcmp(out, "clipboard") || !strcmp(out, "copy"))) {
        add_notice(u, "warning", "Use /dump to copy the session to clipboard.");
    } else {
        char *written = NULL, *err = NULL;
        if (app_export_html(u->app, out, themes, &written, &err) != 0) {
            char *m = xasprintf("Failed to export session: %s", err ? err : "Unknown error");
            add_notice(u, "error", m);
            free(m);
        } else {
            char *m = xasprintf("Session exported to: %s", written);
            add_notice(u, "receipt", m);
            free(m);
            ui_open_in_browser(written);
        }
        free(written);
        free(err);
    }
    strvec_free(&parts);
}

/* omc-only: the whole session (every branch, artifacts, local:// files) as one portable JSONL file */
static void export_transcript_command(ui_t *u, const char *arg) {
    strvec_t parts = commands_parse_args(arg);
    if (parts.n > 1) {
        add_notice(u, "error", "Usage: /export-transcript [path]");
        strvec_free(&parts);
        return;
    }
    app_t *a = u->app;
    char *name = xasprintf("omc-transcript-%s.jsonl", session_short_id(session_id(a->session)));
    char *out = parts.n ? path_abs(parts.v[0], a->cwd) : path_join(a->cwd, name);
    if (parts.n && fs_is_dir(out)) {
        char *in = path_join(out, name);
        free(out);
        out = in;
    }
    transcript_stats_t st;
    char *err = NULL;
    if (transcript_export(a->session, out, &st, &err) != 0) {
        char *m = xasprintf("Failed to export transcript: %s", err);
        add_notice(u, "error", m);
        free(m);
    } else {
        char *m = xasprintf("Transcript exported to: %s (%zu entries, %zu files). Resume it elsewhere with "
                            "/import-transcript <path>.",
                            out, st.entries, st.files);
        add_notice(u, "info", m);
        free(m);
    }
    free(err);
    free(out);
    free(name);
    strvec_free(&parts);
}

/* omc-only: write the transcript as a new session of this cwd (folders rewritten) and resume it */
static void import_transcript_command(ui_t *u, const char *arg) {
    static const char *const USAGE = "Usage: /import-transcript <path> [--map OLD=NEW]...";
    if (u->worker_running) {
        add_notice(u, "warning", "Wait for the current turn to finish before importing a transcript.");
        return;
    }
    strvec_t parts = commands_parse_args(arg), maps = {0};
    const char *in = NULL;
    bool bad = false;
    for (size_t i = 0; i < parts.n && !bad; i++) {
        if (str_eq(parts.v[i], "--map") && i + 1 < parts.n) strvec_push(&maps, parts.v[++i]);
        else if (str_starts(parts.v[i], "--map=")) strvec_push(&maps, parts.v[i] + 6);
        else if (!in && !str_starts(parts.v[i], "--")) in = parts.v[i];
        else bad = true;
    }
    if (bad || !in) add_notice(u, "error", USAGE);
    else {
        app_t *a = u->app;
        char *path = path_abs(in, a->cwd), *err = NULL;
        transcript_stats_t st;
        char *file = transcript_import(path, a->cwd, a->opts.session_dir, &maps, &st, &err);
        if (!file) {
            char *m = xasprintf("Failed to import transcript: %s", err);
            add_notice(u, "error", m);
            free(m);
        } else {
            ui_resume_session(u, file);
            char *m = xasprintf("Imported %zu entries and %zu files; folder references now point to %s.", st.entries,
                                st.files, a->cwd);
            add_notice(u, "info", m);
            free(m);
            if (st.dropped_dirs) {
                m = xasprintf("%zu additional workspace folder%s not found here and dropped (/add-dir adds one).",
                              st.dropped_dirs, st.dropped_dirs == 1 ? "" : "s");
                add_notice(u, "warning", m);
                free(m);
            }
        }
        free(file);
        free(err);
        free(path);
    }
    strvec_free(&maps);
    strvec_free(&parts);
}

/* ---------- workspace and session lifecycle: /fresh, /move, /wt, /restart, /local (WP-21) ---------- */

static VEC(session_wt_t) g_owned_wt; /* worktrees this launch created (onStart or /wt), for worktree.onExit */
typedef struct {
    session_wt_t wt;
    char *fingerprint;
} wt_exit_plan_t;
static VEC(wt_exit_plan_t) g_wt_plan; /* removed after the terminal is handed back */
static size_t g_wt_plan_next;
static bool g_restart;
static char *g_restart_resume, *g_restart_cwd;

bool interactive_restart_requested(char **resume, char **cwd) {
    *resume = g_restart_resume;
    *cwd = g_restart_cwd;
    g_restart_resume = g_restart_cwd = NULL;
    bool r = g_restart;
    g_restart = false;
    return r;
}

/* handleFreshCommand */
static void fresh_command(ui_t *u) {
    int n = app_fresh_session(u->app);
    if (n < 0) {
        add_notice(u, "warning", "Wait for the current response to finish or abort it before refreshing provider state.");
        return;
    }
    char *m = xasprintf("Fresh provider session started (%d %s pruned).", n, n == 1 ? "provider state" : "provider states");
    add_notice(u, "info", m);
    free(m);
}

/* #relocateSession: false when nothing moved (same directory, or the move failed and was reported) */
static bool relocate_session(ui_t *u, const char *path) {
    app_t *a = u->app;
    if (!strcmp(path, a->cwd)) return false;
    char *err = NULL;
    if (app_move(a, path, &err) != 0) {
        add_notice(u, "error", err);
        free(err);
        return false;
    }
    ui_signals_session_title();
    ui_mcp_rescope(u); /* reloadTuiPluginState: the destination project's MCP servers (agents load per spawn) */
    tui_request_render(u->tui);
    return true;
}

typedef struct {
    ui_t *u;
    char *path;
} move_ctx_t;

/* the move notice for the model (announceSessionMove), painted like other displayed custom messages */
static void announce_move(ui_t *u, const char *from_cwd) {
    toolcard_wait_close(u);
    msgview_t *v = mv_new(MV_CUSTOM);
    v->msg = app_announce_move(u->app, from_cwd, u->app->cwd);
    add_view(u, v);
}

/* a /move or /wt that interrupted a running turn lands once the turn unwound (worker_done) */
static char *g_move_pending;
static struct {
    bool on, keep;
    char *branch;
} g_wt_pending;

/* #relocateSession after the confirmations: a running turn is interrupted first (its tool calls would keep running
 * against the directory being left), then the session moves and the move is recorded */
static void move_land(ui_t *u, const char *path) {
    if (u->worker_running) {
        free(g_move_pending);
        g_move_pending = xstrdup(path);
        app_abort_user(u->app);
        return;
    }
    char *from = xstrdup(u->app->cwd);
    bool quiet = app_move_is_quiet(u->app); /* an empty session moves without a word, as if it had started there */
    if (relocate_session(u, path) && !quiet) {
        char *m = xasprintf("Moved to %s", path);
        ui_success_line(u, m, false);
        free(m);
        announce_move(u, from);
    }
    free(from);
}

static void move_create_confirmed(void *ud, bool yes) {
    move_ctx_t *c = ud;
    if (yes) {
        if (fs_mkdir_p(c->path, 0755) != 0) {
            char *m = xasprintf("Failed to create directory: %s", strerror(errno));
            add_notice(c->u, "error", m);
            free(m);
        } else move_land(c->u, c->path);
    }
    free(c->path);
    free(c);
}

/* handleMoveCommand with a path */
static void move_to(ui_t *u, const char *input) {
    size_t n = strlen(input);
    char *unquoted = n > 1 && input[0] == '"' && input[n - 1] == '"' ? xstrndup(input + 1, n - 2) : xstrdup(input);
    if (!*unquoted) {
        add_notice(u, "error", "Usage: /move <path>");
        free(unquoted);
        return;
    }
    char *resolved = app_resolve_user_path(u->app, unquoted);
    free(unquoted);
    if (!fs_is_dir(resolved)) {
        char *parent = path_dirname(resolved);
        bool ok = fs_is_dir(parent);
        free(parent);
        if (!ok) {
            char *m = xasprintf("Cannot create \"%s\": parent directory does not exist", path_basename(resolved));
            add_notice(u, "error", m);
            free(m);
            free(resolved);
            return;
        }
        move_ctx_t *c = xcalloc(1, sizeof *c);
        c->u = u;
        c->path = resolved;
        char *msg = xasprintf("\"%s\" does not exist. Create it?", path_basename(resolved));
        ui_hook_confirm(u, "Create directory?", msg, move_create_confirmed, c);
        free(msg);
        return;
    }
    move_land(u, resolved);
    free(resolved);
}

static tui_component_t *g_move_ov;

static void move_overlay_done(void *ud, const char *dir) {
    ui_t *u = ud;
    char *d = dir ? xstrdup(dir) : NULL;
    if (g_move_ov) {
        tui_overlay_hide(u->tui, g_move_ov);
        tui_component_destroy(g_move_ov);
        g_move_ov = NULL;
    }
    tui_set_focus(u->tui, &u->editor->base);
    if (d) move_to(u, d);
    free(d);
    tui_request_render(u->tui);
}

static void move_command(ui_t *u, const char *arg) {
    char *t = str_trim(arg);
    if (*t) move_to(u, t);
    else if (!g_move_ov) { /* no argument: the path autocomplete overlay */
        g_move_ov = ui_move_overlay_new(u->app->cwd, move_overlay_done, u);
        tui_overlay_opts_t o = {TUI_ANCHOR_BOTTOM, 0, 0, 0, 0};
        tui_overlay_show(u->tui, g_move_ov, &o);
        tui_overlay_fill_screen(u->tui, g_move_ov); /* bottom of the screen, over a short transcript too */
        tui_request_render(u->tui);
    }
    free(t);
}

typedef struct {
    ui_t *u;
    char *branch;
    bool keep;
} wt_ctx_t;

/* runWorktreeHook: the post-checkout hook of a worktree /wt created runs off the UI thread under a status spinner
 * (omp 911a80022a, fbff86448f); its warnings show when it ends and the session rescans skills and commands (deferred to
 * the end of a turn that started meanwhile). The spinner row is removed only while it is still the hook's: a turn
 * starting during the hook takes the row over. */
typedef struct {
    ui_t *u;
    char *path, *base;
    strvec_t warnings;
} wt_hook_t;

static strvec_t g_wt_in_hook;      /* paths of owned worktrees whose hook still runs (an exit keeps them) */
static bool g_wt_rescan_pending;   /* the skills/commands rescan waits for the running turn */

static void wt_hook_done(void *ud) {
    wt_hook_t *h = ud;
    ui_t *u = h->u;
    for (size_t i = 0; i < g_wt_in_hook.n; i++)
        if (str_eq(g_wt_in_hook.v[i], h->path)) {
            free(g_wt_in_hook.v[i]);
            memmove(&g_wt_in_hook.v[i], &g_wt_in_hook.v[i + 1], (g_wt_in_hook.n - i - 1) * sizeof *g_wt_in_hook.v);
            g_wt_in_hook.n--;
            break;
        }
    if (u->wt_hook_row && !g_wt_in_hook.n) {
        u->wt_hook_row = false;
        if (!u->worker_running) {
            ui_working_stop(u);
            ui_working_set_message(u, NULL);
        }
    }
    /* the session rediscovers skills and commands so it sees what the hook added */
    if (u->worker_running) g_wt_rescan_pending = true;
    else app_refresh_skills_and_commands(u->app);
    for (size_t i = 0; i < h->warnings.n; i++) add_notice(u, "warning", h->warnings.v[i]);
    strvec_free(&h->warnings);
    free(h->path);
    free(h->base);
    free(h);
    tui_request_render(u->tui);
}

static void *wt_hook_main(void *arg) {
    wt_hook_t *h = arg;
    session_wt_run_hook(h->path, h->base, &h->warnings);
    post_late(wt_hook_done, h);
    return NULL;
}

static void wt_hook_start(ui_t *u, const session_wt_t *wt) {
    wt_hook_t *h = xcalloc(1, sizeof *h);
    h->u = u;
    h->path = xstrdup(wt->path);
    h->base = xstrdup(wt->base_commit ? wt->base_commit : "");
    strvec_push(&g_wt_in_hook, wt->path);
    if (!u->worker_running) {
        ui_working_set_message(u, "Running post-checkout hook\xe2\x80\xa6");
        ui_working_start(u);
        u->wt_hook_row = true;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, wt_hook_main, h) == 0) pthread_detach(t);
    else wt_hook_main(h); /* no thread: run inline; the post lands on the next loop pass */
    tui_request_render(u->tui);
}

/* a turn ended: a rescan the hook left for it runs now */
static void wt_hook_turn_end(ui_t *u) {
    if (!g_wt_rescan_pending) return;
    g_wt_rescan_pending = false;
    app_refresh_skills_and_commands(u->app);
}

static void wt_hooks_shutdown(void) {
    g_wt_rescan_pending = false;
    strvec_free(&g_wt_in_hook); /* libomc can run the TUI again in this process */
}

static void wt_run_cb(void *ud) {
    wt_ctx_t *c = ud;
    ui_t *u = c->u;
    char *source = xstrdup(u->app->cwd), *err = NULL;
    session_wt_t wt;
    int rc = session_wt_create(source, c->branch, c->keep, &wt, &err);
    ui_working_stop(u);
    ui_working_set_message(u, NULL);
    if (rc != 0) {
        char *m = xasprintf("Worktree creation failed: %s", err);
        add_notice(u, "error", m);
        free(m);
    } else if (!relocate_session(u, wt.path)) {
        session_wt_free(&wt);
    } else {
        announce_move(u, source);
        int cleaned = 0;
        char *cerr = NULL;
        if (wt.kept_changes) cleaned = session_wt_clean_source(source, &cerr);
        if (cleaned < 0) {
            char *m = xasprintf("Worktree created, but cleaning source checkout failed: %s", cerr);
            add_notice(u, "warning", m);
            free(m);
        }
        char *sum = session_wt_summary(&wt, cleaned > 0);
        ui_success_line(u, sum, false);
        free(sum);
        free(cerr);
        vec_push(&g_owned_wt, wt);
        wt_hook_start(u, &g_owned_wt.v[g_owned_wt.n - 1]);
    }
    free(err);
    free(source);
    free(c->branch);
    free(c);
    tui_request_render(u->tui);
}

/* handleWorktreeCommand: create on the next tick so the "Creating worktree on …" row paints first */
static void wt_command(ui_t *u, const char *arg, bool keep) {
    if (u->worker_running) { /* interrupt the turn first; the worktree is created once it unwound */
        free(g_wt_pending.branch);
        g_wt_pending.on = true;
        g_wt_pending.keep = keep;
        g_wt_pending.branch = arg ? xstrdup(arg) : NULL;
        app_abort_user(u->app);
        return;
    }
    char *t = arg ? str_trim(arg) : xstrdup("");
    wt_ctx_t *c = xcalloc(1, sizeof *c);
    c->u = u;
    c->branch = *t ? xstrdup(t) : session_wt_default_branch();
    c->keep = keep;
    free(t);
    char *m = xasprintf("Creating worktree on %s\xe2\x80\xa6", c->branch);
    ui_working_set_message(u, m);
    free(m);
    ui_working_start(u);
    tui_add_timer(u->tui, 30, false, wt_run_cb, c);
}

/* worker_done: a /move or /wt that interrupted the turn lands now, before queued input can start a turn in the
 * directory being left (withQueueDrainPaused) */
static void move_settled(ui_t *u) {
    if (g_move_pending) {
        char *p = g_move_pending;
        g_move_pending = NULL;
        move_land(u, p);
        free(p);
    }
    if (g_wt_pending.on) {
        char *b = g_wt_pending.branch;
        g_wt_pending.on = false;
        g_wt_pending.branch = NULL;
        wt_command(u, b, g_wt_pending.keep);
        free(b);
    }
}

/* ---------- the foreign-config offer (modes/foreign-config-migration.ts offerForeignConfigMigration) ---------- */

static fc_tools_t g_fc_tools;
static fc_found_list_t g_fc_found;
static size_t g_fc_next;
static bool g_fc_kept_files;

static void fc_offer_next(ui_t *u);

static void fc_offer_choice(void *ud, int choice) {
    ui_t *u = ud;
    const fc_found_t *f = &g_fc_found.v[g_fc_next++];
    if (choice == 0 || choice == 1) {
        char *mcp = mcp_config_path("user", u->app->cwd);
        strvec_t skipped = {0};
        int kept = fc_keep(f, choice == 1, mcp, &skipped);
        free(mcp);
        bool has_mcp = false;
        for (size_t i = 0; i < f->items.n; i++) {
            if (f->items.v[i].kind == FC_MCP) has_mcp = true;
            else g_fc_kept_files = true;
        }
        char *st = xasprintf("Kept %d of %zu from %s.%s", kept, f->items.n, f->tool->label,
                             has_mcp ? " Run /mcp reload to connect its MCP servers." : "");
        add_notice(u, "info", st);
        free(st);
        if (skipped.n) {
            sb_t b = SB_INIT;
            sb_appendf(&b, "Not kept from %s:", f->tool->label);
            for (size_t i = 0; i < skipped.n; i++) {
                char *d = fc_display(skipped.v[i]);
                sb_appendf(&b, "\n%s", d);
                free(d);
            }
            add_notice(u, "warning", b.s);
            sb_free(&b);
        }
        strvec_free(&skipped);
    }
    fc_offer_next(u);
}

/* one tool per question; a tool with nothing to keep is only a warning. When every tool is done the marker records
 * that the offer ran and kept skills and commands go live. */
static void fc_offer_next(ui_t *u) {
    const char *agent = omc_agent_dir();
    while (g_fc_next < g_fc_found.n) {
        const fc_found_t *f = &g_fc_found.v[g_fc_next];
        char *text = fc_describe(f, agent);
        if (f->items.n == 0) {
            add_notice(u, "warning", text);
            free(text);
            g_fc_next++;
            continue;
        }
        static const char *const labels[] = {"Keep, symlinked", "Keep, copied", "Don't keep"};
        static const char *const descs[] = {"Link each file; MCP servers are copied into mcp.json",
                                            "Copy each file and MCP server", "Leave them where they are"};
        ui_hook_select_desc(u, text, labels, descs, NULL, 3, NULL, fc_offer_choice, u);
        free(text);
        return;
    }
    fc_mark_reviewed(agent);
    if (g_fc_kept_files) app_refresh_skills_and_commands(u->app);
    fc_found_free(&g_fc_found);
    fc_tools_free(&g_fc_tools);
}

static void fc_offer_start(ui_t *u) {
    if (!g_fc_tools.n) return;
    fc_find(&g_fc_tools, omc_agent_dir(), &g_fc_found);
    g_fc_next = 0;
    fc_offer_next(u);
}

static void fc_offer_cb(void *ud) { fc_offer_start(ud); }

static void wt_onstart_confirmed(void *ud, bool yes) {
    if (yes) wt_command(ud, NULL, false);
    fc_offer_start(ud);
}

/* maybeAutoCreateWorktree (worktree.onStart: off | ask | create) for a fresh launch; the foreign-config offer follows */
static void wt_onstart_cb(void *ud) {
    ui_t *u = ud;
    const char *policy = settings_str("worktree.onStart", "off");
    if (!str_eq(policy, "off") && session_wt_can_auto_create(u->app->cwd)) {
        if (str_eq(policy, "ask")) {
            ui_hook_confirm(u, "Create a worktree for this session?",
                            "Work happens on a new wt/* branch; this checkout stays untouched.", wt_onstart_confirmed, u);
            return;
        }
        wt_command(u, NULL, false);
    }
    fc_offer_start(u);
}

static void wt_exit_next(ui_t *u);

static void wt_exit_confirmed(void *ud, bool yes) {
    ui_t *u = ud;
    if (yes) {
        session_wt_t *w = &g_owned_wt.v[g_wt_plan_next];
        session_wt_state_t st;
        char *err = NULL;
        if (session_wt_snapshot(w, &st, &err) == 0) {
            wt_exit_plan_t p = {.wt = *w, .fingerprint = xstrdup(st.fingerprint)};
            memset(w, 0, sizeof *w);
            vec_push(&g_wt_plan, p);
        }
        session_wt_state_free(&st);
        free(err);
    }
    wt_exit_next(u);
}

/* planWorktreeExit, newest first: a worktree may have been forked from an older owned one */
static void wt_exit_next(ui_t *u) {
    const char *policy = settings_str("worktree.onExit", "keep");
    while (g_wt_plan_next > 0) {
        session_wt_t *w = &g_owned_wt.v[--g_wt_plan_next];
        if (!w->path) continue;
        session_wt_state_t st;
        char *err = NULL;
        if (session_wt_snapshot(w, &st, &err) != 0) {
            add_notice(u, "warning", err);
            free(err);
            continue;
        }
        const char *action = session_wt_decide_exit(policy, &st);
        if (str_eq(action, "remove")) {
            /* under `force` no fingerprint is approved: the worktree goes even if it changes while closing */
            wt_exit_plan_t p = {.wt = *w, .fingerprint = str_eq(policy, "force") ? NULL : xstrdup(st.fingerprint)};
            memset(w, 0, sizeof *w);
            vec_push(&g_wt_plan, p);
        } else if (str_eq(action, "prompt")) {
            char *msg = session_wt_exit_message(w, &st);
            session_wt_state_free(&st);
            ui_hook_confirm(u, "Remove worktree?", msg, wt_exit_confirmed, u);
            free(msg);
            return;
        }
        session_wt_state_free(&st);
    }
    tui_stop(u->tui, 0);
}

/* InteractiveMode.shutdown: apply worktree.onExit to this launch's worktrees, then close */
static void ix_shutdown(ui_t *u) {
    if (g_closing) {
        tui_stop(u->tui, 0);
        return;
    }
    g_closing = true;
    free(u->goal_cont); /* #teardown: cancelGoalContinuation */
    u->goal_cont = NULL;
    /* #beginClose no longer shows a status: a fast close stays silent (omp fff5380c94) */
    if (str_eq(settings_str("worktree.onExit", "keep"), "keep") || !g_owned_wt.n) {
        tui_stop(u->tui, 0);
        return;
    }
    if (u->worker_running) app_abort(u->app);
    /* a worktree whose post-checkout hook still runs is kept rather than removed under the hook */
    for (size_t i = 0; i < g_owned_wt.n; i++) {
        session_wt_t *w = &g_owned_wt.v[i];
        if (!w->path || !strvec_contains(&g_wt_in_hook, w->path)) continue;
        char *sp = tc_shorten_path(w->path);
        char *m = xasprintf("Kept worktree %s: its post-checkout hook is still running.", sp);
        add_notice(u, "warning", m);
        free(m);
        free(sp);
        session_wt_free(w);
        memset(w, 0, sizeof *w);
    }
    g_wt_plan_next = g_owned_wt.n;
    wt_exit_next(u);
}

/* removeExitWorktrees, once the terminal is back: kept / failed worktrees are reported on stderr */
static void wt_exit_remove(void) {
    for (size_t i = 0; i < g_wt_plan.n; i++) {
        char *m = session_wt_remove_planned(&g_wt_plan.v[i].wt, g_wt_plan.v[i].fingerprint);
        if (m) fprintf(stderr, "\x1b[33m%s\x1b[39m\n", m);
        free(m);
        session_wt_free(&g_wt_plan.v[i].wt);
        free(g_wt_plan.v[i].fingerprint);
    }
    vec_free(&g_wt_plan);
    for (size_t i = 0; i < g_owned_wt.n; i++) session_wt_free(&g_owned_wt.v[i]);
    vec_free(&g_owned_wt);
}

/* InteractiveMode.restart: close like /exit (no worktree prompts) and relaunch with the same flags, resuming this
 * session when it is on disk (cli.c restart_exec) */
static void restart_command(ui_t *u) {
    app_t *a = u->app;
    if (g_closing) return;
#ifndef _WIN32
    /* a removed working directory keeps the session open (omp 81becfed1c, 4662a48a23: stat what realpath names) */
    char *rp = realpath(".", NULL);
    struct stat cst;
    bool gone = (!rp && errno == ENOENT) || (rp && stat(rp, &cst) != 0 && errno == ENOENT);
    free(rp);
    if (gone) {
        add_notice(u, "error", "Could not restart: the working directory no longer exists. Run /move <dir> first.");
        return;
    }
#endif
    g_restart = true;
    free(g_restart_resume);
    g_restart_resume = a->session && a->session->file && a->session->on_disk ? xstrdup(a->session->file) : NULL;
    free(g_restart_cwd);
    g_restart_cwd = a->session ? xstrdup(session_cwd(a->session)) : get_cwd(); /* sessionManager.getCwd() (after /move) */
    tui_stop(u->tui, 0);
}

/* ---- /local + app.local.open (modes/local-file-editor.ts) ---- */

typedef struct {
    char *name, *path;
    int64_t size, mtime;
} local_file_t;
typedef VEC(local_file_t) local_files_t;

static void local_walk(const char *root, const char *rel, local_files_t *out, int depth) {
    if (depth > 32) return;
    char *dir = *rel ? path_join(root, rel) : xstrdup(root);
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) == 0) {
        for (size_t i = 0; i < dl.n; i++) {
            char *r = *rel ? xasprintf("%s/%s", rel, dl.v[i].name) : xstrdup(dl.v[i].name);
            char *p = path_join(root, r);
            if (dl.v[i].is_dir && !dl.v[i].is_link) local_walk(root, r, out, depth + 1);
            else if (fs_is_file(p)) {
                local_file_t f = {.name = xstrdup(r), .path = xstrdup(p), .size = fs_size(p), .mtime = fs_mtime_ms(p)};
                vec_push(out, f);
            }
            free(p);
            free(r);
        }
        dirlist_free(&dl);
    }
    free(dir);
}

static int local_cmp(const void *x, const void *y) {
    const local_file_t *a = x, *b = y;
    if (a->mtime != b->mtime) return a->mtime > b->mtime ? -1 : 1;
    return strcmp(a->name, b->name);
}

static void local_files_free(local_files_t *l) {
    for (size_t i = 0; i < l->n; i++) {
        free(l->v[i].name);
        free(l->v[i].path);
    }
    vec_free(l);
}

/* locate + validate: realpath inside the local root, a regular file; NULL with *err (owned) */
static char *local_locate(ui_t *u, const char *name, const char *display, char **err) {
    const char *root = u->app->env->local_dir;
    char *rr = root ? path_real(root) : NULL;
    char *joined = root ? path_join(root, name) : NULL;
    char *real = joined ? path_real(joined) : NULL;
    size_t rl = rr ? strlen(rr) : 0;
    char *out = NULL;
    struct stat st;
    if (!real || !rr || strncmp(real, rr, rl) != 0 || (real[rl] != '/' && real[rl] != 0))
        *err = xasprintf("Local file not found: %s", display);
    else if (stat(real, &st) != 0) *err = xasprintf("Local file not found: %s", display);
    else if (S_ISDIR(st.st_mode)) *err = xasprintf("%s is a directory; name a file inside it.", display);
    else if (!S_ISREG(st.st_mode)) *err = xasprintf("%s is not a regular file.", display);
    else out = xstrdup(real);
    free(rr);
    free(joined);
    free(real);
    return out;
}

static void local_open(ui_t *u, const char *path, const char *url) {
    char *ed = ui_editor_command();
    if (!ed) {
        add_notice(u, "warning", "No editor configured. Set $VISUAL or $EDITOR environment variable.");
        return;
    }
    int code = ui_editor_on_path(u, ed, path);
    free(ed);
    char *m = code != 0 ? xasprintf("Editor exited with code %d; %s keeps whatever it saved.", code, url)
                        : xasprintf("Closed %s in editor.", url);
    add_notice(u, code != 0 ? "warning" : "info", m);
    free(m);
}

typedef struct {
    ui_t *u;
    local_files_t files;
} local_pick_t;

static void local_picked(void *ud, int idx) {
    local_pick_t *p = ud;
    if (idx >= 0 && (size_t)idx < p->files.n) {
        char *url = xasprintf("local://%s", p->files.v[idx].name), *err = NULL;
        char *path = local_locate(p->u, p->files.v[idx].name, url, &err); /* the listing is stale: re-resolve */
        if (path) local_open(p->u, path, url);
        else add_notice(p->u, "error", err);
        free(path);
        free(err);
        free(url);
    }
    local_files_free(&p->files);
    free(p);
}

/* openLocalFileInEditor: the picker when `target` is blank, else that file */
static void local_command(ui_t *u, const char *target) {
    char *ed = ui_editor_command();
    if (!ed) {
        add_notice(u, "warning", "No editor configured. Set $VISUAL or $EDITOR environment variable.");
        return;
    }
    free(ed);
    char *t = str_trim(target ? target : "");
    if (*t) {
        bool explicit_url = !strncasecmp(t, "local:/", 7);
        const char *name = t;
        if (explicit_url) {
            name = t + 7;
            while (*name == '/') name++;
        }
        char *display = explicit_url ? xstrdup(t) : xasprintf("local://%s", t), *err = NULL;
        char *path = local_locate(u, name, display, &err);
        if (path) local_open(u, path, display);
        else add_notice(u, "error", err);
        free(path);
        free(err);
        free(display);
        free(t);
        return;
    }
    free(t);
    local_pick_t *p = xcalloc(1, sizeof *p);
    p->u = u;
    if (u->app->env->local_dir) local_walk(u->app->env->local_dir, "", &p->files, 0);
    if (!p->files.n) {
        add_notice(u, "info", "No local:// files in this session yet.");
        free(p);
        return;
    }
    xqsort(p->files.v, p->files.n, sizeof *p->files.v, local_cmp);
    strvec_t labels = {0}, descs = {0};
    for (size_t i = 0; i < p->files.n; i++) {
        strvec_push_own(&labels, xasprintf("local://%s", p->files.v[i].name));
        strvec_push_own(&descs, fmt_bytes(p->files.v[i].size));
    }
    ui_hook_select_desc(u, "Open local:// file in external editor", (const char *const *)labels.v, (const char *const *)descs.v, NULL,
                        labels.n, NULL, local_picked, p);
    strvec_free(&labels);
    strvec_free(&descs);
}

/* /modelpreset without arguments: "Switch to model preset" selector, then `switch <name>` */
static void modelpreset_run(ui_t *u, const char *args) {
    mp_outcome_t o;
    mp_command(u->app, args, &o);
    add_notice(u, o.failed || o.usage ? "warning" : "info", o.message);
    mp_outcome_free(&o);
    tui_request_render(u->tui);
}

typedef struct {
    ui_t *u;
    strvec_t names;
} preset_pick_t;

static void modelpreset_picked(void *ud, int index) {
    preset_pick_t *pp = ud;
    if (index >= 0 && (size_t)index < pp->names.n) {
        char *args = xasprintf("switch %s", pp->names.v[index]);
        modelpreset_run(pp->u, args);
        free(args);
    }
    strvec_free(&pp->names);
    free(pp);
}

static void modelpreset_tui(ui_t *u, const char *arg) {
    if (*arg) {
        modelpreset_run(u, arg);
        return;
    }
    strvec_t names = mp_names();
    if (!names.n) {
        add_notice(u, "info", MP_NO_PRESETS);
        strvec_free(&names);
        return;
    }
    preset_pick_t *pp = xcalloc(1, sizeof *pp);
    pp->u = u;
    pp->names = names;
    /* opens on the preset in use; typing filters, as in the other pickers */
    char *active = mp_active();
    int initial = 0;
    for (size_t i = 0; active && i < pp->names.n; i++)
        if (str_eq(pp->names.v[i], active)) initial = (int)i;
    free(active);
    ui_hook_select_at(u, "Switch to model preset", (const char *const *)pp->names.v, pp->names.n, initial, true,
                      modelpreset_picked, pp);
}

/* `/reload` in the TUI: the text handler once the MCP servers reconnected (on the UI thread) */
typedef struct {
    ui_t *u;
    char *line;
} reload_job_t;

static void reload_run(void *p) {
    reload_job_t *j = p;
    slash_result_t res;
    slash_execute_text_report(j->u->app, j->line, tui_slash_output, tui_slash_report, j->u, &res);
    slash_result_free(&res);
    free(j->line);
    free(j);
}

static VEC(reload_job_t *) g_queued_reloads; /* given while the agent worked */

static void reload_settled(ui_t *u) {
    for (size_t i = 0; i < g_queued_reloads.n; i++) ui_mcp_reload_then(u, reload_run, g_queued_reloads.v[i]);
    vec_free(&g_queued_reloads);
}

/* the pictures of a draft's attachments (owned), NULL without any */
static json_t *draft_images(const json_t *attachments) {
    json_t *images = NULL, *e;
    json_arr_foreach(attachments, i, e) {
        const json_t *img = json_get(e, "image");
        if (!img) continue;
        if (!images) images = json_arr();
        json_push(images, json_clone(img));
    }
    return images;
}

static bool handle_command_inner(ui_t *u, const char *line);
/* a command may rename, replace or move the session: the terminal title follows */
static bool handle_command(ui_t *u, const char *line) {
    bool r = handle_command_inner(u, line);
    ui_signals_session_title();
    return r;
}

static bool handle_command_inner(ui_t *u, const char *line) {
    /* executeBuiltinSlashCommand: name or alias from the shared registry; a command that takes no
     * arguments does not match when some are given (the text goes to the model) */
    slash_parsed_t parsed;
    const slash_cmd_t *sc = slash_match(line, &parsed);
    if (!sc) return false;
    if (!sc->tui) { /* text-mode handler adapted to the TUI: output becomes status lines, reports a report panel */
        slash_result_t res;
        slash_execute_text_report(u->app, line, tui_slash_output, tui_slash_report, u, &res);
        slash_result_free(&res);
        slash_parsed_free(&parsed);
        return true;
    }
    const char *cmd = sc->name;
    const char *arg = parsed.args;
    bool handled = true;
    app_t *a = u->app;
    if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) {
        ix_shutdown(u);
    } else if (!strcmp(cmd, "fresh")) {
        fresh_command(u);
    } else if (!strcmp(cmd, "move")) { /* builtin-lifecycle.ts move handleTui */
        move_command(u, arg);
    } else if (!strcmp(cmd, "wt")) {
        wt_command(u, arg, true);
    } else if (!strcmp(cmd, "restart")) {
        restart_command(u);
    } else if (!strcmp(cmd, "local")) {
        local_command(u, arg);
    } else if (!strcmp(cmd, "settings")) {
        ui_overlay_settings(u);
    } else if (!strcmp(cmd, "hotkeys")) {
        ui_overlay_hotkeys(u);
    } else if (!strcmp(cmd, "login") || !strcmp(cmd, "logout")) {
        /* `/login <value>`: the pasted code of a waiting MCP OAuth flow */
        if (strcmp(cmd, "login") || !*arg || !ui_mcp_manual_input(u, arg)) ui_overlay_login(u, !strcmp(cmd, "logout"));
    } else if (!strcmp(cmd, "model") || !strcmp(cmd, "switch")) {
        /* builtin-modes.ts model / switch handleTui: a selector switches session-only (switchModelTui) */
        if (!*arg) {
            if (!strcmp(cmd, "model")) ui_overlay_model(u);
            else ui_overlay_model_picker(u);
        } else {
            char *lv = NULL, *speed_err = NULL;
            ai_model_speed_t speed = AI_SPEED_NONE;
            const ai_model_t *m = slash_resolve_model_switch(arg, &lv, &speed);
            if (!m) {
                char *e = xasprintf("Unknown model: %s", arg);
                add_notice(u, "error", e);
                free(e);
            } else if (speed && (speed_err = ai_model_speed_error(m, speed))) {
                add_notice(u, "error", speed_err); /* switchModelTui: showError(modelSpeedError) */
                free(speed_err);
            } else {
                ui_switch_session_model(u, m, lv);
                if (speed) app_set_model_speed(a, speed); /* switchSessionModel(model, level, speed) */
            }
            free(lv);
        }
    } else if (!strcmp(cmd, "modelpreset")) { /* builtin-modes.ts modelpreset handleTui */
        modelpreset_tui(u, arg);
    } else if (!strcmp(cmd, "effort")) { /* builtin-modes.ts effort handleTui */
        if (!*arg) {
            if (a->model && a->model->reasoning) ui_overlay_thinking(u);
            else {
                char *m = slash_no_thinking_message(a);
                add_notice(u, "info", m);
                free(m);
            }
        } else {
            char *lv = NULL, *err = NULL;
            if (slash_resolve_effort(a, arg, &lv, &err) != 0) add_notice(u, "error", err);
            else {
                app_set_thinking_level(a, lv);
                char *m = xasprintf("Thinking set to %s.", lv);
                add_notice(u, "info", m);
                free(m);
            }
            free(lv);
            free(err);
        }
    } else if (!strcmp(cmd, "fast") || !strcmp(cmd, "ultrafast") || !strcmp(cmd, "slow") || !strcmp(cmd, "extended-context")) {
        /* builtin-modes.ts speedToggle / slow / extended-context handleTui: refresh the status line, show the reply */
        char *low = str_trim(arg);
        for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
        bool speed = !strcmp(cmd, "fast") || !strcmp(cmd, "ultrafast");
        modelctl_reply_t kind = MODELCTL_CONFIRM;
        char *m = speed                  ? modelctl_speed_command(a, !strcmp(cmd, "ultrafast"), low, &kind)
                  : !strcmp(cmd, "slow") ? modelctl_slow_command(a, low)
                                         : modelctl_extended_context_command(arg);
        const char *use = !strcmp(cmd, "fast")        ? SPEED_USAGE("fast")
                          : !strcmp(cmd, "ultrafast") ? SPEED_USAGE("ultrafast")
                          : !strcmp(cmd, "slow")      ? SPEED_USAGE("slow")
                                                      : "Usage: /extended-context [on|off|status]";
        add_notice(u, kind == MODELCTL_ERROR ? "warning" : "info", m ? m : use); /* a rejected speed warns */
        free(m);
        free(low);
        tui_request_render(u->tui);
    } else if (!strcmp(cmd, "text-tools")) {
        char *low = str_trim(arg);
        for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
        bool failed;
        char *m = text_tools_command(a->model, low, &failed);
        add_notice(u, failed ? "warning" : "info", m ? m : TEXT_TOOLS_USAGE);
        free(m);
        free(low);
    } else if (!strcmp(cmd, "quiet")) {
        /* omc-only: startup.quietWarnings mutes startup warnings and status lines, the welcome banner stays
         * (omp's startup.quiet also drops the banner) */
        char *low = str_trim(arg);
        for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
        bool on = settings_bool("startup.quietWarnings", false);
        if (!strcmp(low, "status")) {
            add_notice(u, "info", on ? "Quiet startup is on." : "Quiet startup is off.");
        } else if (!*low || !strcmp(low, "on") || !strcmp(low, "off")) {
            bool next = *low ? !strcmp(low, "on") : !on;
            if (settings_set_global("startup.quietWarnings", json_bool(next)) != 0)
                add_notice(u, "error", "Could not save the setting to config.yml.");
            else
                add_notice(u, "info", next ? "Quiet startup on: warnings stay hidden the next time omc opens."
                                           : "Quiet startup off: warnings show again the next time omc opens.");
        } else {
            add_notice(u, "info", "Usage: /quiet [on|off|status]");
        }
        free(low);
        tui_request_render(u->tui);
    } else if (!strcmp(cmd, "migrate")) {
        /* omp -> omc: settings, models, credentials, MCP, skills, rules, agents, themes, sessions, prompt history */
        migrate_opts_t mo = {.sessions = true};
        if (strstr(arg, "--dry-run")) mo.dry_run = true;
        if (strstr(arg, "--force")) mo.force = true;
        if (strstr(arg, "--no-sessions")) mo.sessions = false;
        sb_t rep = SB_INIT;
        char *err = NULL;
        int rc = omc_migrate(migrate_omp_dir(), omc_agent_dir(), &mo, &rep, &err);
        if (rc < 0) {
            add_notice(u, "error", err ? err : "migration failed");
        } else {
            if (!mo.dry_run) {
                auth_reload();
                sb_append(&rep, "Restart omc to load the migrated settings, models and MCP servers.");
            }
            add_notice(u, rc ? "warning" : "info", sb_cstr(&rep));
        }
        free(err);
        sb_free(&rep);
    } else if (!strcmp(cmd, "memory")) {
        memory_cmd_result_t r;
        memory_command(a, arg, &r);
        if (str_eq(r.level, "panel")) {
            ui_show_markdown_report(u, r.title, r.text);
        } else {
            add_notice(u, r.level, r.text);
        }
        memory_cmd_result_free(&r);
    } else if (!strcmp(cmd, "plan")) { /* handlePlanModeCommand */
        if (a->plan_mode) {
            if (plan_has_draft(a))
                ui_hook_confirm(u, "Exit plan mode?", "This exits plan mode without approving a plan.", plan_exit_confirmed, u);
            else plan_exit_confirmed(u, true);
        } else if (!settings_bool("plan.enabled", true)) {
            add_notice(u, "warning", "Plan mode is disabled. Enable it in settings (plan.enabled).");
        } else if (a->opts.no_tools) { /* plan mode ends by `propose`, which a --no-tools session does not register */
            add_notice(u, "warning", "Plan mode is unavailable in a --no-tools session.");
        } else {
            app_enter_plan_mode(a, NULL, true);
            char *m = xasprintf("Plan mode enabled. Plan file: %s", a->plan_file);
            add_notice(u, "state", m);
            free(m);
            if (*arg) start_prompt(u, arg);
        }
    } else if (!strcmp(cmd, "plan-review")) { /* openPlanReview */
        plan_review_command(u);
    } else if (!strcmp(cmd, "goal")) {
        goal_command(u, arg);
    } else if (!strcmp(cmd, "jobs")) {
        ui_jobs_command(u, arg);
    } else if (!strcmp(cmd, "agents")) { /* builtin-session.ts agents: the agent-definitions hub */
        ui_agents_hub_open(u);
    } else if (!strcmp(cmd, "hub")) { /* builtin-session.ts hub: the live Agent Hub on its Activity tab */
        if (!tray_open_tape(u)) ui_agent_hub_open(u, true, false, false);
    } else if (!strcmp(cmd, "advisor")) { /* builtin-collaboration.ts advisor handleTui */
        char *verb, *rest;
        slash_subcommand(arg, &verb, &rest);
        if (!*verb || !strcmp(verb, "toggle")) add_notice(u, "info", slash_advisor_set(a, -1));
        else if (!strcmp(verb, "on")) add_notice(u, "info", slash_advisor_set(a, 1));
        else if (!strcmp(verb, "off")) add_notice(u, "info", slash_advisor_set(a, 0));
        else if (!strcmp(verb, "status")) advisor_status_report(u);
        else if (!strcmp(verb, "dump")) { /* handleAdvisorDumpCommand */
            char *h = app_advisor_history_text(a, strcasecmp(rest, "raw") != 0);
            if (!h) add_notice(u, "error", "Advisor is not active for this session.");
            else if (!*h) add_notice(u, "error", "Advisor has no history yet.");
            else {
                tui_term_copy_osc52(tui_term(u->tui), h, strlen(h));
                add_notice(u, "receipt", "Advisor history copied to clipboard");
            }
            free(h);
        }
        else add_notice(u, "info", "Usage: /advisor [on|off|status|dump [raw]|configure]");
        free(verb);
        free(rest);
    } else if (!strcmp(cmd, "guided-goal")) {
        if (a->plan_mode) add_notice(u, "warning", "Goal mode is blocked while plan mode is active. Exit plan mode first (/plan).");
        else if (app_goal(a)) add_notice(u, "info", "A goal already exists. Use /goal to manage it, or /goal drop to start over.");
        else if (u->worker_running) add_notice(u, "warning", "Wait for the agent to finish first.");
        else {
            app_goal_expose_tool(a);
            json_t *c = json_obj();
            if (*arg) json_set_str(c, "initial", arg);
            char *k = prompt_render("coding-agent/prompts/goals/guided-goal-interview.md", c);
            json_free(c);
            start_hidden(u, k, "guided-goal");
            free(k);
        }
    } else if (!strcmp(cmd, "tree")) {
        tc_tree_open(u);
    } else if (!strcmp(cmd, "branch")) { /* also /rewind (registry alias) */
        tc_rewind_open(u);
    } else if (!strcmp(cmd, "retry")) {
        retry_key(u);
    } else if (!strcmp(cmd, "btw")) {
        /* the draft's pictures go with the question (wholeDraftHandler); one that did not start comes back to an empty
         * editor with them (runWithDetachedDraft restoreText) */
        json_t *images = draft_images(u->cmd_attachments);
        if (!ui_btw_command(u, arg, images, NULL) && *arg && tui_editor_is_empty(u->editor)) {
            tui_editor_set_text(u->editor, line);
            ui_attach_restore(u, u->cmd_attachments);
            u->cmd_attachments = NULL;
        }
        json_free(images);
    } else if (!strcmp(cmd, "omfg")) {
        if (json_len(u->cmd_attachments)) { /* refuseImages */
            tui_editor_set_text(u->editor, line);
            ui_attach_restore(u, u->cmd_attachments);
            u->cmd_attachments = NULL;
            add_notice(u, "warning", "/omfg takes text only; remove the images to run it");
        } else ui_omfg_command(u, arg);
    } else if (!strcmp(cmd, "queue")) {
        iq_queue_command(u, arg);
    } else if (!strcmp(cmd, "handoff")) {
        iq_handoff(u, arg);
    } else if (!strcmp(cmd, "shake")) { /* command-controller.ts handleShakeCommand */
        char *err = NULL;
        const char *mode = slash_parse_shake_mode(arg, &err);
        if (!mode) add_notice(u, "warning", err);
        else {
            app_shake_result_t r;
            app_shake(a, mode, &r);
            if (r.tool_results_dropped + r.blocks_dropped + r.images_dropped + r.thinking_dropped == 0) {
                add_notice(u, "info", "Nothing to shake.");
            } else {
                reload_chat(u);
                char *m = app_shake_summary(&r);
                add_notice(u, "state", m);
                free(m);
            }
        }
        free(err);
    } else if (!strcmp(cmd, "rename")) {
        char *t = *arg ? xstrdup(arg) : app_generate_title(a);
        if (t && *t) {
            session_set_title(a->session, t, "user");
            char *m = xasprintf("Session renamed to \"%s\".", t);
            add_notice(u, "state", m);
            free(m);
        } else add_notice(u, "info", "Could not generate a session title. Use /rename <title> to set one.");
        free(t);
    } else if (!strcmp(cmd, "delete")) { /* handleDeleteCommand */
        if (!app_session_file(a)) add_notice(u, "error", "Nothing to delete (in-memory session)");
        else {
            ui_side_requests_dispose(u);
            char *path = xstrdup(app_session_file(a));
            app_new_session(a);
            ui_signals_session_new();
            unlink(path);
            free(path);
            ui_session_banner(u, "Session deleted");
        }
    } else if (!strcmp(cmd, "todo")) {
        ui_todo_command(u, arg);
    } else if (!strcmp(cmd, "tools")) {
        ui_tools_command(u);
    } else if (!strcmp(cmd, "context")) {
        ui_context_command(u);
    } else if (!strcmp(cmd, "usage")) {
        ui_usage_command(u, arg);
    } else if (!strcmp(cmd, "skills")) {
        sb_t b = SB_INIT;
        for (size_t i = 0; i < a->disc.skills.n; i++)
            sb_appendf(&b, "  %-20s %s\n", a->disc.skills.v[i].name, a->disc.skills.v[i].description ? a->disc.skills.v[i].description : "");
        add_notice(u, "info", b.len ? sb_cstr(&b) : "No skills discovered.");
        sb_free(&b);
    } else if (!strcmp(cmd, "mcp")) {
        ui_mcp_command(u, line);
    } else if (!strcmp(cmd, "ssh")) {
        ui_ssh_command(u, line);
    } else if (!strcmp(cmd, "dump")) {
        char *verb, *rest;
        slash_subcommand(arg, &verb, &rest);
        if (!strcmp(verb, "all") || !strcmp(verb, "anon")) { /* #writeDumpArchive */
            dump_archive_t ar;
            char *err = NULL;
            int rc = app_dump_archive(a, !strcmp(verb, "anon"), &ar, &err);
            if (rc == 0) add_notice(u, "error", "No messages to dump yet.");
            else if (rc < 0) {
                char *m = xasprintf("Failed to write session dump: %s", err ? err : "Unknown error");
                add_notice(u, "error", m);
                free(m);
            } else {
                tui_term_copy_osc52(tui_term(u->tui), ar.path, strlen(ar.path));
                char *r = dump_archive_report(&ar);
                char *m = xasprintf("%s\nArchive path copied to clipboard", r);
                add_notice(u, "info", m);
                free(m);
                free(r);
                dump_archive_free(&ar);
            }
            free(err);
        } else if (*verb) add_notice(u, "info", "Usage: /dump [all|anon]");
        else { /* handleDumpCommand */
            char *text = app_format_session_text(a);
            if (!text || !*text) add_notice(u, "error", "No messages to dump yet.");
            else {
                char *err = NULL, *side = app_dump_llm_request(a, &err);
                char *doc = side ? xasprintf("%s\n\n---\nLLM request JSON: %s\nThis file persists on disk and may contain raw context/secrets \xe2\x80\x94 treat accordingly.", text, side) : xstrdup(text);
                tui_term_copy_osc52(tui_term(u->tui), doc, strlen(doc));
                sb_t st = SB_INIT;
                sb_append(&st, "Session copied to clipboard");
                if (side) sb_appendf(&st, "\nLLM request JSON: %s", side);
                if (err) sb_appendf(&st, "\nLLM request JSON unavailable: %s", err);
                add_notice(u, "info", sb_cstr(&st));
                sb_free(&st);
                free(doc);
                free(side);
                free(err);
            }
            free(text);
        }
        free(verb);
        free(rest);
    } else if (!strcmp(cmd, "clear")) { /* handleResetContextCommand */
        size_t dropped = json_len(a->agent->messages);
        if (u->worker_running || app_clear_context(a) != 0)
            add_notice(u, "warning", "Wait for the current response to finish or abort it before resetting the context.");
        else {
            char *m = xasprintf("Context reset \xe2\x80\x94 %zu %s dropped; session continues.", dropped, dropped == 1 ? "message" : "messages");
            ui_session_banner(u, m);
            free(m);
        }
    } else if (!strcmp(cmd, "schedule")) {
        schedule_command(u, arg, line);
    } else if (!strcmp(cmd, "new")) {
        ui_side_requests_dispose(u);
        app_new_session(a);
        ui_signals_session_new();
        sched_reload(u);
        ui_transcript_reset(u);
        ui_sync_retry_hint(u); /* clearTransientSessionUi */
    } else if (!strcmp(cmd, "resume")) {
        if (!*arg) ui_overlay_session(u);
        else {
            char *path = session_resolve(arg, a->cwd);
            if (!path) {
                char *m = xasprintf("Session \"%s\" not found", arg);
                add_notice(u, "error", m);
                free(m);
            } else ui_resume_session(u, path);
            free(path);
        }
    } else if (!strcmp(cmd, "switch-folder")) { /* omc-only */
        if (u->worker_running) add_notice(u, "warning", "Wait for the current turn to finish before switching sessions.");
        else ui_overlay_session_switch(u);
    } else if (!strcmp(cmd, "reload")) { /* reloadTuiPluginState reconnects the MCP servers, then handleReload */
        reload_job_t *j = xcalloc(1, sizeof *j);
        j->u = u;
        j->line = xstrdup(line);
        bool tree, keep;
        /* a usage error reloads nothing; a focused subagent view reloads only its own skills */
        if (!slash_parse_reload_args(arg, &tree, &keep) || u->app->opts.subagent) reload_run(j);
        else if (u->worker_running) { /* reloadWouldWait: once the agent yields */
            add_notice(u, "info", "Reload queued; it runs once the agent yields.");
            vec_push(&g_queued_reloads, j);
        } else ui_mcp_reload_then(u, reload_run, j);
    } else if (!strcmp(cmd, "compact")) { /* builtin-lifecycle.ts compact handleTui + handleCompactCommand */
        const char *mode;
        char *focus, *err = NULL;
        if (!slash_parse_compact_args(arg, &mode, &focus, &err)) add_notice(u, "warning", err);
        else if (str_eq(mode, "handoff")) iq_handoff(u, focus); /* a background mode never holds the turn */
        else iq_compact(u, arg); /* the worker parses the mode/focus again (iqueue.c bg_main) */
        free(focus);
        free(err);
    } else if (!strcmp(cmd, "session")) {
        ui_session_command(u, arg);
    } else if (!strcmp(cmd, "export")) {
        export_command(u, arg);
    } else if (!strcmp(cmd, "export-transcript")) {
        export_transcript_command(u, arg);
    } else if (!strcmp(cmd, "import-transcript")) {
        import_transcript_command(u, arg);
    } else if (!strcmp(cmd, "copy")) {
        cc_copy_command(u, arg);
    } else if (!strcmp(cmd, "open")) {
        cc_open_command(u, arg);
    } else if (!strcmp(cmd, "loop")) {
        char *prompt = lp_command(u, arg);
        if (prompt) iq_submit_mode(u, prompt, NULL, true, false); /* the first iteration runs through the normal submit flow */
        free(prompt);
    } else if (!strcmp(cmd, "fork")) {
        char *t = str_trim(arg ? arg : ""), *how = str_lower(t);
        free(t);
        if (!*how) fork_command_bare(u);
        else if (!strcmp(how, "pane")) fork_terminal(u, TL_PANE);
        else if (!strcmp(how, "window") || !strcmp(how, "tab")) fork_terminal(u, TL_WINDOW);
        else add_notice(u, "error", "Usage: /fork [pane|window|tab]");
        free(how);
    } else if (xc_command(u, cmd, parsed.name, arg)) { /* modes/extractl.c */
    } else {
        handled = false;
    }
    slash_parsed_free(&parsed);
    return handled;
}

/* ---------- prompt history (persisted across sessions) ---------- */

static void history_load(tui_editor_t *ed) {
    char *p = omc_agent_path("prompt-history.jsonl");
    size_t n;
    char *data = fs_read(p, &n);
    free(p);
    if (!data) return;
    strvec_t lines = str_split_lines(data, n);
    size_t start = lines.n > 500 ? lines.n - 500 : 0;
    for (size_t i = start; i < lines.n; i++) {
        json_t *j = json_parse_str(lines.v[i]);
        const char *t = json_get_str(j, "text");
        if (t && *t) tui_editor_add_history(ed, t);
        json_free(j);
    }
    strvec_free(&lines);
    free(data);
}

static void history_append(const char *text, const char *cwd) {
    char *p = omc_agent_path("prompt-history.jsonl");
    json_t *j = json_obj();
    json_set_str(j, "text", text);
    json_set_str(j, "cwd", cwd);
    json_set_int(j, "ts", now_ms());
    char *line = json_dump(j, 0);
    sb_t b = SB_INIT;
    sb_append(&b, line);
    sb_putc(&b, '\n');
    fs_append(p, b.s, b.len);
    sb_free(&b);
    free(line);
    json_free(j);
    free(p);
}

/* ---------- input ---------- */

/* cycleThinkingFromComposer: off -> auto -> the model's explicit selectors -> off, for the viewed session */
void ix_cycle_thinking(ui_t *u) {
    /* Shift+Tab, Tab's way back: from the composer to the ask waiting above it */
    if (ui_ask_focus(u)) return;
    ui_hint_record("effort");
    app_t *a = ui_view_app(u);
    if (!a->model || !a->model->reasoning) {
        add_notice(u, "info", "Current model does not support thinking");
        return;
    }
    app_cycle_thinking(a);
    tui_request_render(u->tui);
}

bool ix_handle_command(ui_t *u, const char *line) { return handle_command(u, line); }

void ix_history_add(ui_t *u, const char *text) {
    tui_editor_add_history(u->editor, text);
    history_append(text, u->app->cwd);
}

/* input-controller.ts #resolveBareSlashCommand: a bare command word (no leading `/`) as the whole
 * submission. `exit`/`quit`/`q` (any case) quit in an empty session (input.bareExitOnEmptySession);
 * with input.bareSlashCommands any command name or alias runs, and once the session has messages a
 * first Enter only arms it (*confirm). Returns the "/word" to run (owned) or NULL. */
/* #isKnownNonBuiltinSlashCommandToken: a skill, file, MCP prompt or prompt-template command name */
static bool known_command_token(ui_t *u, const char *tok) {
    app_t *a = u->app;
    if (str_starts(tok, "skill:") && settings_bool("skills.enableSkillCommands", true) && discovery_find_skill(&a->disc, tok + 6))
        return true;
    if (commands_find(&a->file_cmds, tok)) return true;
    for (size_t i = 0; i < a->prompt_tpls.n; i++)
        if (!strcmp(a->prompt_tpls.v[i].name, tok)) return true;
    char *slash = xasprintf("/%s", tok);
    bool mcp = app_is_mcp_prompt_command(a, slash);
    free(slash);
    return mcp;
}

static char *bare_slash_command(ui_t *u, const char *raw, const char *armed, bool *confirm) {
    *confirm = false;
    if (!raw || !*raw || raw[0] == '/' || json_len(u->att_images)) return NULL;
    for (const char *p = raw; *p; p++)
        if (isspace((unsigned char)*p)) return NULL;
    bool empty = !u->worker_running && json_len(u->app->agent->messages) == 0;
    char *folded = xstrdup(raw);
    for (char *p = folded; *p; p++) *p = (char)tolower((unsigned char)*p);
    char *out = NULL;
    if (empty && (!strcmp(folded, "exit") || !strcmp(folded, "quit") || !strcmp(folded, "q")) &&
        settings_bool("input.bareExitOnEmptySession", true)) {
        out = xasprintf("/%s", folded);
    } else if (settings_bool("input.bareSlashCommands", false)) {
        const char *tok = slash_lookup(raw) || known_command_token(u, raw) ? raw
                          : slash_lookup(folded) || known_command_token(u, folded) ? folded
                                                                                   : NULL;
        if (tok) {
            out = xasprintf("/%s", tok);
            *confirm = !empty && !str_eq(armed, raw);
        }
    }
    free(folded);
    return out;
}

static char *g_armed_bare; /* bare word held for a confirming second Enter */
static char *g_armed_bare_session;

/* subagent-commands.ts SUBAGENT_COMMANDS: the commands a focused subagent view runs against the viewed session.
 * `*tui` entries keep their TUI handler; the session reports and controls run their text handler bound to the
 * subagent's session (omp fd8dbee0ed). Host-only, relocation, main-mode and mutating forms stay with main. */
static bool subagent_command(const char *name, const char *args, bool *tui) {
    char *verb, *rest;
    slash_subcommand(args, &verb, &rest);
    bool none = !*verb, bare = !*rest, ok;
    bool on_off = none || ((str_eq(verb, "on") || str_eq(verb, "off")) && bare);
    *tui = str_eq(name, "copy") || str_eq(name, "debug") || str_eq(name, "effort") || str_eq(name, "export") ||
           str_eq(name, "jobs") || str_eq(name, "usage");
    if (str_eq(name, "jobs")) ok = none || (str_eq(verb, "full") && bare);
    else if (str_eq(name, "usage")) ok = none || (str_eq(verb, "show") && bare);
    else if (*tui) ok = true;
    else if (str_eq(name, "advisor"))
        ok = none || str_eq(verb, "status") || str_eq(verb, "dump") || ((str_eq(verb, "on") || str_eq(verb, "off")) && bare);
    else if (str_eq(name, "computer") || str_eq(name, "fast") || str_eq(name, "ultrafast")) ok = on_off;
    else if (str_eq(name, "dump")) ok = none || ((str_eq(verb, "all") || str_eq(verb, "anon")) && bare);
    else if (str_eq(name, "memory"))
        ok = none || str_eq(verb, "view") || str_eq(verb, "stats") || str_eq(verb, "diagnose") || str_eq(verb, "queue");
    else if (str_eq(name, "session")) ok = none || (str_eq(verb, "info") && bare);
    else if (str_eq(name, "todo")) ok = none;
    else if (str_eq(name, "reload")) ok = slash_parse_reload_args(args, &(bool){false}, &(bool){false});
    else {
        static const char *const ANY[] = {"changelog", "context", "dirs", "extended-context", "rename", "sampling",
                                          "share", "skillful", "slow", "stats", "text-tools", "tools", "trace", NULL};
        ok = false;
        for (size_t i = 0; ANY[i] && !ok; i++) ok = str_eq(name, ANY[i]);
    }
    free(verb);
    free(rest);
    return ok;
}

/* a slash command in a focused subagent view: the subagent commands run against the viewed session (`tui` entries
 * keep their TUI handler, the rest their text handler bound to it); false when it runs only in the main session */
static bool focused_command(ui_t *u, const char *t) {
    slash_parsed_t p;
    bool viewer = false, tui = false;
    if (*t == '/' && slash_parse(t, &p)) {
        const slash_cmd_t *c = slash_lookup(p.name);
        viewer = c && subagent_command(c->name, p.args ? p.args : "", &tui);
        slash_parsed_free(&p);
    }
    if (viewer && tui) {
        app_t *main_app = u->app;
        u->app = u->view; /* the command acts on the viewed session */
        handle_command(u, t);
        u->app = main_app;
        return true;
    }
    if (!viewer) return false;
    /* executeViewedBuiltinSlashCommand: the text handler bound to the viewed session */
    slash_result_t res;
    slash_execute_text_report(u->view, t, tui_slash_output, tui_slash_report, u, &res);
    bool ran = res.kind != SLASH_NONE;
    if (res.kind == SLASH_PROMPT && res.prompt) { /* a residual prompt steers the focused agent */
        char *err = NULL;
        if (!agents_prompt(u->focus_id, res.prompt, &err)) add_notice(u, "error", err ? err : "prompt failed");
        free(err);
    }
    slash_result_free(&res);
    return ran;
}

static void main_session_required(ui_t *u) {
    char *ll = ui_double_tap_hint("left");
    char *m = xasprintf("That command runs in the main session \xe2\x80\x94 press %s to return first", ll);
    add_notice(u, "hint", m);
    free(m), free(ll);
}

bool ix_subagent_command(const char *name, const char *args) {
    bool tui;
    return subagent_command(name, args, &tui);
}

/* runInlineBuiltin: an inline slash command picked mid-draft (`/<name>[ <choice>]`); the draft stays as it is */
static void run_inline_command(ui_t *u, const char *text) {
    if (u->view) {
        if (!focused_command(u, text)) main_session_required(u);
    } else handle_command(u, text);
}

/* #submitToFocusedSession: the editor is a plain chat box for the focused subagent. `attachments` are borrowed */
static void focused_submit(ui_t *u, tui_editor_t *ed, const char *text, const json_t *attachments) {
    char *t = str_trim(text);
    if (!*t) {
        if (agent_is_running(u->view->agent) && agent_has_interruptible_input(u->view->agent)) agent_abort_deliver_queued(u->view->agent);
        free(t);
        return;
    }
    if (*t == '/' || iq_command_draft(t, ed->submitted_paste_led)) {
        if (focused_command(u, t)) {
            tui_editor_add_history(ed, t);
            free(t);
            tui_request_render(u->tui);
            return;
        }
        main_session_required(u);
        if (json_len(attachments)) ui_attach_restore_draft(u, text, json_clone(attachments));
        else tui_editor_set_text(ed, text);
        free(t);
        tui_request_render(u->tui);
        return;
    }
    tui_editor_add_history(ed, t);
    char *err = NULL;
    if (!agents_prompt_attachments(u->focus_id, t, attachments, &err)) {
        if (json_len(attachments)) ui_attach_restore_draft(u, t, json_clone(attachments)); /* #restoreFailedSubmission */
        add_notice(u, "error", err ? err : "prompt failed");
        free(err);
    }
    free(t);
    tui_request_render(u->tui);
}

/* expandKeyLabel for the tool cards: app.tools.expand's first key in the symbol preset, else ctrl+o */
static char *expand_key_label(void) {
    char *k = ui_editor_key("app.tools.expand");
    if (!*k) {
        free(k);
        k = tui_key_hint("ctrl+o");
    }
    return k;
}

/* #switchOnMentionedPrelude: a sent mention of the `media` prelude switches it on for this session */
static void switch_on_media(ui_t *u, const char *text) {
    if (!strstr(text, MENTION_MEDIA_URL) || media_availability(u->app)) return;
    mention_chips_t chips;
    mention_url_chips(text, ui_mention_chip_host(), NULL, NULL, &chips);
    bool named = false;
    for (size_t i = 0; i < chips.n; i++) named = named || !strcmp(chips.v[i].url, MENTION_MEDIA_URL);
    mention_chips_free(&chips);
    if (!named) return;
    bool was = settings_bool("media.enabled", true);
    settings_set_runtime("media.enabled", json_bool(true));
    if (media_availability(u->app)) {
        add_notice(u, "info", MENTION_MEDIA_LABEL " enabled for this session.");
        return;
    }
    settings_set_runtime("media.enabled", json_bool(was));
    add_notice(u, "warning", MENTION_MEDIA_LABEL " is unavailable in this session.");
}

static void on_submit(tui_editor_t *ed, const char *text, void *ud) {
    ui_t *u = ud;
    if (u->focus_id && u->view) {
        char *draft = NULL;
        json_t *pictures = ui_attach_take(u, text, &draft);
        if (composer_send_addressed(u, draft, pictures)) tui_editor_add_history(ed, text);
        else focused_submit(u, ed, draft, pictures);
        json_free(pictures);
        free(draft);
        return;
    }
    char *t = str_trim(text);
    if (*t) {
        tui_editor_add_history(ed, t);
        history_append(t, u->app->cwd);
    }
    {
        const char *sid = session_id(u->app->session);
        char *armed = g_armed_bare && str_eq(g_armed_bare_session, sid) ? g_armed_bare : NULL;
        g_armed_bare = NULL;
        free(g_armed_bare_session);
        g_armed_bare_session = NULL;
        bool confirm = false;
        char *bare = bare_slash_command(u, text, armed, &confirm);
        free(armed);
        if (bare && confirm) {
            g_armed_bare = xstrdup(t);
            g_armed_bare_session = xstrdup(sid);
            tui_editor_set_text(ed, t);
            char *m = xasprintf("Press Enter again to run %s; add a leading space to send \"%s\" as a message", bare, t);
            add_notice(u, "hint", m);
            free(m);
            free(bare);
            free(t);
            return;
        }
        if (bare) {
            free(t);
            t = bare;
        }
    }
    /* staged image attachments: keep the referenced ones, renumbered (compactImageMarkers) */
    char *compacted = NULL;
    json_t *attachments = ui_attach_take(u, t, &compacted);
    free(t);
    t = compacted;
    /* `? <question>` is the /btw shortcut: it runs as the slash command it stands for (a bare `?` or a `??` draft stays a
     * prompt, omp 732c594b57) */
    if (t[0] == '?' && t[1] != '?') {
        char *q = str_trim(t + 1);
        if (*q) {
            free(t);
            t = xasprintf("/btw %s", q);
        }
        free(q);
    }
    /* an address wins over the viewed chat or note; a /btw note the composer talks to takes plain drafts as its follow-ups (an
     * empty Enter does nothing) */
    if (composer_send_addressed(u, t, attachments)) json_free(attachments);
    else if (ui_btw_focused(u) && *t != '/' && !ui_draft_mode(t, NULL, NULL, NULL)) {
        json_t *images = draft_images(attachments);
        if (*t && !ui_btw_follow_up(u, t, images)) {
            tui_editor_set_text(ed, t);
            ui_attach_restore(u, attachments);
            attachments = NULL;
        }
        json_free(images);
        json_free(attachments);
    } else {
        switch_on_media(u, t);
        iq_submit_mode(u, t, attachments, false, ed->submitted_paste_led);
    }
    free(t);
    tui_request_render(u->tui);
}

/* ---------- app keybindings (input-controller.ts setupKeyHandlers + CustomEditor.handleInput) ---------- */

/* InteractiveMode.clearEditor: a cleared draft stays reachable with Up (composer.recallClearedDrafts) */
static void clear_editor_draft(ui_t *u) {
    if (settings_bool("composer.recallClearedDrafts", true)) tui_editor_remember_draft(u->editor);
    tui_editor_clear(u->editor);
    ui_attach_clear(u);
    tui_request_render(u->tui);
}

/* app.interrupt (editor.onEscape) */
static void on_escape(ui_t *u) {
    if (ui_mcp_escape(u)) return; /* MCP OAuth wait / running /mcp test */
    if (tc_escape(u)) return; /* abortBranchSummary */
    if (ui_omfg_escape(u)) return;
    if (ui_report_dismiss(u)) return; /* dismissCommandReport */
    if (u->focus_id) { /* Esc never interrupts the focused agent: clear the draft, else return to main */
        if (!tui_editor_is_empty(u->editor)) {
            tui_editor_clear(u->editor);
            tui_request_render(u->tui);
        } else ui_unfocus(u, "Returned to main session");
        return;
    }
    if (iq_escape(u)) return; /* maintenance / turn abort (queue back to the editor), bash or python mode */
    if (async_wait_stop(u)) return;
    char *text = tui_editor_get_text(u->editor);
    char *tt = str_trim(text);
    if (*tt) {
        u->last_escape = 0; /* Esc never destroys a draft */
    } else {
        /* double Esc on an empty editor: doubleEscapeAction (rewind selector by default, or the tree) */
        const char *action = settings_str("doubleEscapeAction", "rewind");
        if (str_eq(action, "branch")) action = "rewind"; /* legacy value */
        if (!str_eq(action, "none")) {
            int64_t now = mono_ms();
            if (now - u->last_escape < 500) {
                handle_command(u, str_eq(action, "tree") ? "/tree" : "/branch");
                tc_rewind_from_escape();
                u->last_escape = 0;
                tui_request_render(u->tui);
            } else {
                u->last_escape = now;
            }
        }
    }
    free(tt);
    free(text);
}

void ui_interrupt(ui_t *u) {
    if (ui_btw_key(u, &(tui_key_t){.kind = TUI_KEY_ESCAPE})) return; /* a side question's panel goes first, as with the key */
    iq_stop_confirmed = true;
    on_escape(u);
    iq_stop_confirmed = false;
}

void ui_stop(ui_t *u) {
    if (u->focus_id) ui_stop_agent(u, u->focus_id);
    else ui_interrupt(u);
}

static void clear_confirmed(void *ud, bool yes) {
    if (yes) clear_editor_draft(ud);
}

/* #gateClear (input.confirmClear): `double` hints on the first press and clears on a second inside 500 ms, `confirm`
 * clears only on an explicit yes. A gated clear never arms the double-press exit; an empty draft keeps the plain
 * clear-then-exit ladder. */
static bool gate_clear(ui_t *u, int64_t now) {
    static int64_t last_tap;
    const char *mode = settings_str("input.confirmClear", "off");
    if (!str_eq(mode, "double") && !str_eq(mode, "confirm")) return false;
    char *text = tui_editor_get_text(u->editor), *t = str_trim(text ? text : "");
    bool empty = !*t && !json_len(u->att_images);
    free(t), free(text);
    if (empty) return false;
    if (str_eq(mode, "double")) {
        if (now - last_tap < 500) {
            last_tap = 0;
            clear_editor_draft(u);
        } else {
            last_tap = now;
            char *k = ui_editor_key("app.clear"), *m = xasprintf("Press %s again to clear the prompt", k);
            add_notice(u, "hint", m);
            free(m), free(k);
        }
        return true;
    }
    ui_hook_confirm(u, "Clear the prompt?", "This discards the current draft.", clear_confirmed, u);
    return true;
}

/* app.clear (handleCtrlC): clear the draft; a second press within 500 ms exits. Never aborts a turn. */
static void on_ctrl_c(ui_t *u) {
    int64_t now = mono_ms();
    if (now - u->last_ctrl_c < 500) {
        ix_shutdown(u);
        return;
    }
    if (gate_clear(u, now)) return;
    clear_editor_draft(u);
    u->last_ctrl_c = now;
}

static void exit_confirmed(void *ud, bool yes) {
    if (yes) ix_shutdown(ud);
}

/* #gateExit (input.confirmExit) for the exit chord on an empty editor: `double` quits on a second press inside 500 ms
 * after a hint, `confirm` asks and any answer but yes keeps the session. Skipped once shutdown runs. */
static bool gate_exit(ui_t *u) {
    static int64_t last_tap;
    if (g_closing) return false;
    const char *mode = settings_str("input.confirmExit", "off");
    if (str_eq(mode, "double")) {
        int64_t now = mono_ms();
        if (now - last_tap < 500) {
            last_tap = 0;
            return false;
        }
        last_tap = now;
        char *k = ui_editor_key("app.exit"), *m = xasprintf("Press %s again to exit", k);
        add_notice(u, "hint", m);
        free(m), free(k);
        return true;
    }
    if (!str_eq(mode, "confirm")) return false;
    ui_hook_confirm(u, "Exit omc?", "This ends the session and its running work.", exit_confirmed, u);
    return true;
}

/* app.thinking.toggle (toggleThinkingBlockVisibility) */
static void toggle_thinking_blocks(ui_t *u) {
    app_t *a = u->app;
    if (a->thinking == EFFORT_OFF) {
        bool seen = false; /* reasoning already streamed unlocks the toggle even with thinking off */
        pthread_mutex_lock(&a->agent->mu);
        json_t *m, *blk;
        json_arr_foreach(a->agent->messages, i, m) {
            if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
            json_arr_foreach(json_get_arr(m, "content"), j, blk) if (str_eq(json_get_str(blk, "type"), "thinking")) seen = true;
        }
        pthread_mutex_unlock(&a->agent->mu);
        if (!seen) {
            add_notice(u, "info", "Thinking is off \xe2\x80\x94 enable thinking to show blocks");
            return;
        }
    }
    u->hide_thinking = !u->hide_thinking;
    settings_set_global("hideThinkingBlock", json_bool(u->hide_thinking));
    for (size_t i = 0; i < tui_container_count(u->chat); i++) tui_component_invalidate(u->chat->children.v[i]);
    tui_request_full_render(u->tui); /* resetDisplay: already-scrolled rows re-render too */
    add_notice(u, "state", u->hide_thinking ? "Thinking blocks: hidden" : "Thinking blocks: visible");
}

/* app.clipboard.copyLine / copyPrompt (handleCopyCurrentLine / handleCopyPrompt) */
static void copy_editor_text(ui_t *u, bool line) {
    char *text = line ? tui_editor_current_line(u->editor) : tui_editor_get_text(u->editor);
    if (!*text) {
        add_notice(u, "info", "Nothing to copy");
        free(text);
        return;
    }
    tui_term_copy_osc52(tui_term(u->tui), text, strlen(text));
    sb_t pv = SB_INIT; /* sanitizeText, then the first 30 characters */
    size_t chars = 0;
    for (const char *p = text; *p;) {
        unsigned char c = (unsigned char)*p;
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (c >= 0x20 && c != 0x7f) {
            if (chars < 30) sb_appendn(&pv, p, (size_t)n);
            chars++;
        } else if (c == '\n' || c == '\t') {
            if (chars < 30) sb_putc(&pv, (char)c);
            chars++;
        }
        for (int i = 0; i < n && *p; i++) p++;
    }
    char *m = xasprintf("%s%s%s", line ? "Copied line: " : "Copied: ", sb_cstr(&pv), chars > 30 ? "..." : "");
    add_notice(u, "receipt", m);
    free(m);
    sb_free(&pv);
    free(text);
}

/* formatKeyHints(keys of `action`): every bound key, "/"-joined */
static char *action_keys_hint(const char *action) {
    const strvec_t *v = tui_keybindings_get(tui_keybindings_global(), action);
    sb_t b = SB_INIT;
    for (size_t i = 0; v && i < v->n; i++) {
        char *h = tui_key_hint(v->v[i]);
        sb_appendf(&b, "%s%s", i ? "/" : "", h);
        free(h);
    }
    return sb_detach(&b);
}

/* `#` prompt actions (createPromptActionAutocompleteProvider), run after the editor removed the typed `#query` */
static void on_prompt_action(tui_editor_t *ed, const char *action, const char *prefix, void *ud) {
    ui_t *u = ud;
    if (!strcmp(action, "copy-line")) copy_editor_text(u, true);
    else if (!strcmp(action, "copy-prompt")) copy_editor_text(u, false);
    else if (!strcmp(action, "undo")) tui_editor_undo_past_transient(ed, prefix);
    else if (!strcmp(action, "cursor-message-end")) tui_editor_move_to_message_end(ed);
    else if (!strcmp(action, "cursor-message-start")) tui_editor_move_to_message_start(ed);
    else if (!strcmp(action, "cursor-line-start")) tui_editor_move_to_line_start(ed);
    else if (!strcmp(action, "cursor-line-end")) tui_editor_move_to_line_end(ed);
    else if (str_starts(action, "slash:")) { /* an inline slash command: its `/invocation` already left the draft */
        char *t = xasprintf("/%s", action + strlen("slash:"));
        run_inline_command(u, t);
        free(t);
    }
    tui_request_render(u->tui);
}

static void register_prompt_actions(ui_t *u, tui_ac_default_t *ac) {
    static const struct {
        const char *id, *label, *keys, *desc, *keywords;
    } ACTIONS[] = {
        {"copy-line", "Copy current line", "app.clipboard.copyLine", NULL, "copy line clipboard current"},
        {"copy-prompt", "Copy whole prompt", "app.clipboard.copyPrompt", NULL, "copy prompt clipboard message"},
        {"undo", "Undo", "tui.editor.undo", NULL, "undo revert edit history"},
        {"cursor-message-end", "Move cursor to message end", NULL, "Current message",
         "move cursor message end prompt last bottom"},
        {"cursor-message-start", "Move cursor to message start", NULL, "Current message",
         "move cursor message start beginning prompt first top"},
        {"cursor-line-start", "Move cursor to line start", "tui.editor.cursorLineStart", NULL,
         "move cursor line start beginning home"},
        {"cursor-line-end", "Move cursor to line end", "tui.editor.cursorLineEnd", NULL, "move cursor line end"},
    };
    for (size_t i = 0; i < ARRAY_LEN(ACTIONS); i++) {
        char *desc = ACTIONS[i].keys ? action_keys_hint(ACTIONS[i].keys) : xstrdup(ACTIONS[i].desc);
        tui_ac_default_add_action(ac, ACTIONS[i].id, ACTIONS[i].label, desc, ACTIONS[i].keywords);
        free(desc);
    }
    u->editor->on_action = on_prompt_action;
    u->editor->action_ud = u;
}

/* restartRequest: fail the viewed session's provider request in flight as a stream stall, so the session's automatic
 * retry sends it again (F5 mid-request) */
static void restart_request(ui_t *u, reqtrace_t *live) {
    if (!live) add_notice(u, "info", "No request in flight");
    else if (!reqtrace_restart(live)) add_notice(u, "info", "The request is already being aborted");
}

/* app.retry (handleRetry) and the TUI's /retry: retry the failed last turn, else "Nothing to retry". The composer
 * text is an unsent draft, not the request retry resends. */
static void retry_key(ui_t *u) {
    /* mid-request there is no failed turn yet: F5 abandons the request in flight instead */
    app_t *view = ui_view_app(u);
    reqtrace_t *live = view->requests ? reqmon_live(view->requests) : NULL;
    if (live) {
        restart_request(u, live);
        reqtrace_unref(live);
        return;
    }
    if (u->worker_running || !app_retry_prepare(u->app)) {
        add_notice(u, "info", "Nothing to retry");
        return;
    }
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, retry_main, u) != 0) u->worker_running = false;
}

typedef struct {
    ui_t *u;
    char *act, *role, *text;
    int64_t at;
} turn_act_t;

static void transcript_action(void *ud) {
    turn_act_t *a = ud;
    ui_t *u = a->u;
    size_t n = strlen(a->act);
    if (str_starts(a->act, "copy-")) {
        if (a->text && *a->text) {
            tui_term_copy_osc52(tui_term(u->tui), a->text, strlen(a->text));
            add_notice(u, "receipt", "Copied to clipboard");
        }
    } else if (n > 5 && !strcmp(a->act + n - 5, "-turn")) {
        a->act[n - 5] = 0;
        tc_turn_action(u, a->act, a->role, a->at);
    } else if (!strcmp(a->act, "retry")) {
        retry_key(u);
    } else if (!strcmp(a->act, "switch-model")) {
        ui_overlay_model_picker(u);
    } else if (!strcmp(a->act, "restart-request")) {
        app_t *view = ui_view_app(u);
        reqtrace_t *live = view->requests ? reqmon_live(view->requests) : NULL;
        restart_request(u, live);
        reqtrace_unref(live);
    }
    tui_request_render(u->tui);
    free(a->act), free(a->role), free(a->text);
    free(a);
}

void ui_transcript_action(ui_t *u, const char *act, const char *role, int64_t at, const char *text) {
    turn_act_t *a = xcalloc(1, sizeof *a);
    *a = (turn_act_t){.u = u, .act = xstrdup(act ? act : ""), .role = xstrdup(role), .text = text ? xstrdup(text) : NULL, .at = at};
    tui_post(u->tui, transcript_action, a);
}

/* #handleInlineMouse (tui.mouse): pointer motion moves the hover band over a HUD agent row, a left click
 * focuses that agent; every SGR report is consumed so mouse bytes never reach the editor */
static bool inline_mouse(ui_t *u, const tui_key_t *k) {
    if (!k->text || !settings_bool("tui.mouse", false)) return false;
    int b, x, y;
    char fin = 0;
    if (sscanf(k->text, "\x1b[<%d;%d;%d%c", &b, &x, &y, &fin) != 4) return false;
    int row = tui_frame_row_at(u->tui, y);
    const char *id = row >= 0 ? ui_hud_agent_at(row) : NULL;
    bool motion = (b & 32) != 0;
    if (motion) {
        if (!str_eq(id, u->hover_id)) {
            free(u->hover_id);
            u->hover_id = id ? xstrdup(id) : NULL;
            tui_request_render(u->tui);
        }
    } else if (fin == 'M' && (b & 3) == 0 && !(b & 64) && id) {
        char *err = NULL, *target = xstrdup(id);
        if (!ui_focus_agent(u, target, &err) && err) add_notice(u, "error", err);
        free(err);
        free(target);
    }
    return true;
}

/* TranscriptWheel.lines (omp e34383d8c1): tui.wheelLines rows per report, else one row per isolated notch up to six on a
 * fast spin (the gap between reports sets the rate) */
static int wheel_lines(int direction) {
    static int64_t last = INT64_MIN / 2;
    static int last_dir;
    static double average, fraction;
    double fixed = settings_num("tui.wheelLines", 0);
    if (fixed > 0 && isfinite(fixed)) {
        average = fraction = 0;
        return MAX(1, (int)fixed);
    }
    int64_t now = mono_ms(), gap = now - last;
    bool same = direction == last_dir && gap >= 0;
    last_dir = direction;
    last = now;
    if (!same || gap > 200) {
        average = fraction = 0;
        return 1;
    }
    if (gap < 5) return 1;
    average = average > 0 ? (average + (double)gap) / 2 : (double)gap;
    double total = MAX(1.0, MIN(6.0, 100.0 / average)) + fraction;
    int lines = (int)floor(total);
    fraction = total - lines;
    return lines;
}

/* tui.screen: fullscreen: the transcript window's keys (app.transcript.*), the find bar, and the pointer (wheel,
 * selection, scrollbar); inline they reach the editor */
static bool fullscreen_key(ui_t *u, const tui_key_t *k) {
    tui_t *t = u->tui;
    if (!tui_fullscreen(t)) return false;
    if (tui_fullscreen_search_key(t, k)) return true; /* the open find bar takes every key */
    if (k->kind == TUI_KEY_FOCUS_OUT) tui_fullscreen_blur(t);
    if (k->kind == TUI_KEY_MOUSE) return tui_fullscreen_mouse(t, k);
    if (tui_editor_autocomplete_open(u->editor)) return false; /* the completion list keeps its own paging */
    if (tui_kb(k, "tui.input.submit")) { /* a submitted prompt brings the transcript back to its live end */
        tui_fullscreen_scroll(t, TUI_FS_END, 0);
        return false;
    }
    if (tui_kb(k, "app.transcript.search")) return tui_fullscreen_search(t);
    if (tui_kb(k, "app.transcript.copySelection") && tui_fullscreen_copy_selection(t)) return true;
    static const struct {
        const char *action;
        int motion;
    } SEL[] = {{"app.transcript.selectLeft", FSV_LEFT},          {"app.transcript.selectRight", FSV_RIGHT},
               {"app.transcript.selectUp", FSV_UP},              {"app.transcript.selectDown", FSV_DOWN},
               {"app.transcript.selectLineStart", FSV_LINE_START}, {"app.transcript.selectLineEnd", FSV_LINE_END},
               {"app.transcript.clearSelection", FSV_CLEAR}};
    if (tui_kb(k, "app.transcript.pageUp")) return tui_fullscreen_scroll(t, TUI_FS_PAGE, -1);
    if (tui_kb(k, "app.transcript.pageDown")) return tui_fullscreen_scroll(t, TUI_FS_PAGE, 1);
    if (tui_kb(k, "app.transcript.halfPageUp")) return tui_fullscreen_scroll(t, TUI_FS_HALF, -1);
    if (tui_kb(k, "app.transcript.halfPageDown")) return tui_fullscreen_scroll(t, TUI_FS_HALF, 1);
    if (tui_kb(k, "app.transcript.previousPrompt")) return tui_fullscreen_scroll(t, TUI_FS_PROMPT, -1);
    if (tui_kb(k, "app.transcript.nextPrompt")) return tui_fullscreen_scroll(t, TUI_FS_PROMPT, 1);
    if (tui_kb(k, "app.transcript.lineUp")) return tui_fullscreen_scroll(t, TUI_FS_LINE, -1);
    if (tui_kb(k, "app.transcript.lineDown")) return tui_fullscreen_scroll(t, TUI_FS_LINE, 1);
    if (tui_kb(k, "app.transcript.top")) return tui_fullscreen_scroll(t, TUI_FS_TOP, 0);
    if (tui_kb(k, "app.transcript.bottom")) return tui_fullscreen_scroll(t, TUI_FS_END, 0);
    for (size_t i = 0; i < ARRAY_LEN(SEL); i++)
        if (tui_kb(k, SEL[i].action)) return tui_fullscreen_select(t, SEL[i].motion);
    return false;
}

static void final_frame_cb(void *ud) {
    ui_t *u = ud;
    if (u->editor) tui_editor_set_predictions(u->editor, NULL, NULL, NULL);
}

/* copySelection: the clipboard the terminal reaches (OSC 52) */
static void copy_selection_cb(void *ud, const char *text) {
    ui_t *u = ud;
    tui_term_copy_osc52(tui_term(u->tui), text, strlen(text));
}

/* apply tui.screen and its fullscreen options (startup and /settings) */
void ui_apply_screen_mode(ui_t *u) {
    bool fs = !tui_native_rendering() && str_eq(settings_str("tui.screen", "inline"), "fullscreen"); /* Tern scrolls by itself */
    tui_set_fullscreen(u->tui, fs, settings_bool("tui.scrollbar", true), settings_bool("tui.exitTranscript", true));
    /* shell.ts: fullscreen owns button drags (any motion when tui.mouse asks for it), tui.fullscreenMouse off leaves
     * the mouse to the terminal; inline, tui.mouse */
    bool inline_any = settings_bool("tui.mouse", false);
    int mode = !fs ? (inline_any ? 2 : 0) : !settings_bool("tui.fullscreenMouse", true) ? 0 : inline_any ? 2 : 1;
    tui_term_set_mouse_mode(tui_term(u->tui), mode);
    tui_set_fullscreen_pointer(u->tui, settings_bool("tui.copyOnSelect", true), wheel_lines, copy_selection_cb, u);
}

/* a wheel notch over the ask card scrolls a question taller than it; past its edge, or off the card, the pointer goes on
 * to the fullscreen transcript (omp e66fa405da, e889b1ec05) */
static bool ask_wheel(ui_t *u, const tui_key_t *k) {
    tui_component_t *ask = ui_ask_slot_ask();
    if (k->kind != TUI_KEY_MOUSE || !ask || !k->text || tui_fullscreen_search_open(u->tui)) return false;
    int b, x, y;
    char fin = 0;
    if (sscanf(k->text, "\x1b[<%d;%d;%d%c", &b, &x, &y, &fin) != 4 || fin != 'M' || !(b & 64) || (b & 2)) return false;
    return ui_form_wheel(ask, tui_frame_row_at(u->tui, y), (b & 1) ? 1 : -1);
}

static bool key_hook(tui_t *t, const tui_key_t *k, void *ud) {
    ui_t *u = ud;
    if (tui_key_matches(k, "ctrl+shift+d") && !ui_pause_active()) { /* the TUI's global onDebug key (Shift+Ctrl+D) */
        dc_debug_open(u);
        return true;
    }
    /* Ctrl+R does nothing while a dialog holds the composer's place: the search would close it (omp ee28e1203a,
     * 07d1643ca7). The ask dialog and form pass the keys they do not bind on to the global listeners (omp 5dbc7bf8c4) */
    if (!tui_overlay_visible(t) && ui_selector_open(u)) {
        tui_component_t *top = ui_selector_top(u);
        if (ui_ask_is_dialog(top) || ui_form_is_dialog(top)) {
            if (tui_kb(k, "app.thinking.toggle")) {
                toggle_thinking_blocks(u);
                return true;
            }
            if (tui_kb(k, "app.editor.external") && !(ui_ask_is_dialog(top) && ui_ask_prompt_open(top))) {
                open_external_editor(u);
                return true;
            }
            if (tui_kb(k, "app.display.reset")) {
                tui_component_invalidate(&tui_root(t)->base);
                tui_request_full_render(t);
                return true;
            }
            if (tui_kb(k, "app.tools.toggleVisibility")) {
                ui_toggle_tool_activity(u);
                return true;
            }
        }
    }
    /* in a Tern terminal a click gives the composer its keys back while a dialog waits over it */
    if (tui_overlay_visible(t) || (ui_selector_open(u) && tui_focus(t) != &u->editor->base)) return false;
    if (ask_wheel(u, k)) return true;
    if (fullscreen_key(u, k)) return true;
    if (k->kind == TUI_KEY_MOUSE) return inline_mouse(u, k);
    if (ui_btw_key(u, k)) return true; /* the /btw panel owns Esc while shown; c/f/b act on its answer */

    /* global listeners: they act on the transcript, whatever holds focus */
    if (tui_kb(k, "app.thinking.toggle")) {
        toggle_thinking_blocks(u);
        return true;
    }
    if (tui_kb(k, "app.history.search")) {
        ui_history_search(u);
        return true;
    }
    if (tui_kb(k, "app.editor.external")) {
        open_external_editor(u);
        return true;
    }
    if (tui_kb(k, "app.local.open")) { /* openLocalFilePicker: the /local picker */
        local_command(u, NULL);
        return true;
    }
    if (tui_kb(k, "app.display.reset")) { /* resetDisplayAfterAppearanceRefresh */
        tui_component_invalidate(&tui_root(t)->base);
        tui_request_full_render(t);
        return true;
    }
    if (tui_kb(k, "app.tools.toggleVisibility")) {
        ui_toggle_tool_activity(u);
        return true;
    }
    if (tui_kb(k, "app.tools.expand")) {
        if (u->tool_activity == TOOL_ACTIVITY_HIDDEN) { /* toggleToolOutputExpansion while tool activity is hidden */
            char *key = ui_editor_key("app.tools.toggleVisibility");
            char *hint = *key ? xasprintf("%s or /settings", key) : xstrdup("/settings");
            char *msg = xasprintf("Tool activity is hidden \xe2\x80\x94 show it with %s before expanding", hint);
            add_notice(u, "info", msg);
            free(msg);
            free(hint);
            free(key);
            tui_request_render(t);
            return true;
        }
        u->expand_tools = !u->expand_tools;
        u->expand_seq++;
        add_notice(u, "state", u->expand_tools ? "Tool output expansion: enabled" : "Tool output expansion: disabled");
        for (size_t i = 0; i < tui_container_count(u->chat); i++) tui_component_invalidate(u->chat->children.v[i]);
        tui_request_render(t);
        return true;
    }
    if (tui_focus(t) != &u->editor->base) return false;

    /* app.agents.hub goes into Tern's tray where there is one, app.session.observe always opens the Agent Hub */
    if (tui_kb(k, "app.agents.hub")) {
        ui_agent_hub_key(u, false, false);
        return true;
    }
    if (tui_kb(k, "app.session.observe")) {
        ui_agent_hub_open(u, false, false, false);
        return true;
    }
    /* onLeftAtStart: plain ← on an empty composer feeds the ←← gesture (hub from main, back to main when focused) */
    if (k->kind == TUI_KEY_LEFT && !k->mods) {
        char *txt = tui_editor_get_text(u->editor), *tt = str_trim(txt);
        bool empty = !*tt;
        free(txt), free(tt);
        if (empty) {
            ui_left_tap(u);
            return true;
        }
    }

    /* CustomEditor action keys, in its precedence order */
    if (tui_kb(k, "app.clipboard.pasteImage")) {
        ui_attach_paste_clipboard(u);
        return true;
    }
    if (tui_kb(k, "app.clipboard.pasteTextRaw")) {
        ui_attach_paste_raw(u);
        return true;
    }
    if (tui_kb(k, "app.suspend")) {
        ui_signals_handoff(true);
        int rc = tui_suspend(t);
        ui_signals_handoff(false);
        if (rc >= 0) ui_signals_resumed(); /* the shell prompt meanwhile dropped working / blocked records */
        if (rc < 0) {
            char *m = xasprintf("Failed to suspend: %s", strerror(-rc));
            add_notice(u, "error", m);
            free(m);
        }
        return true;
    }
    if (tui_kb(k, "app.model.select")) {
        ui_overlay_model(u);
        return true;
    }
    if (tui_kb(k, "app.model.selectTemporary")) { /* showModelSelector({temporaryOnly: true}) */
        ui_overlay_model_picker(u);
        return true;
    }
    if (tui_kb(k, "app.model.cycleBackward") || tui_kb(k, "app.model.cycleForward")) {
        int idx = app_cycle_role_model(u->app, tui_kb(k, "app.model.cycleBackward"));
        if (idx < 0) add_notice(u, "info", "Only one role model available");
        else ui_show_model_cycle_track(u, idx);
        tui_request_render(t);
        return true;
    }
    if (tui_kb(k, "app.thinking.cycle") && !tui_editor_autocomplete_open(u->editor)) {
        ix_cycle_thinking(u);
        return true;
    }
    if (tui_kb(k, "app.interrupt") && !tui_editor_autocomplete_open(u->editor)) {
        if (composer_clear_address(u)) return true;
        on_escape(u);
        return true;
    }
    if (tui_kb(k, "app.clear")) {
        on_ctrl_c(u);
        return true;
    }
    if (tui_kb(k, "app.exit")) {
        char id[64];
        tui_key_id(k, id, sizeof id);
        /* the readline ^D overlap: with a draft the key deletes forward instead */
        if (tui_keybindings_key_bound(tui_keybindings_global(), id, "tui.editor.deleteCharForward") &&
            !tui_editor_is_empty(u->editor))
            return false;
        if (!gate_exit(u)) ix_shutdown(u);
        return true;
    }
    if (tui_kb(k, "app.message.dequeue")) {
        iq_dequeue(u);
        tui_request_render(t);
        return true;
    }
    if (tui_kb(k, "app.clipboard.copyPrompt")) {
        copy_editor_text(u, false);
        return true;
    }
    /* custom key handlers (plan mode, session actions, follow-up, copy line) keep precedence over retry */
    if (tui_kb(k, "app.plan.toggle")) {
        handle_command(u, "/plan");
        tui_request_render(t);
        return true;
    }
    static const char *const SESSION_KEYS[][2] = {{"app.session.new", "/new"},
                                                  {"app.session.tree", "/tree"},
                                                  {"app.session.fork", "/branch"},
                                                  {"app.session.resume", "/resume"}};
    for (size_t i = 0; i < ARRAY_LEN(SESSION_KEYS); i++)
        if (tui_kb(k, SESSION_KEYS[i][0])) {
            handle_command(u, SESSION_KEYS[i][1]);
            tui_request_render(t);
            return true;
        }
    if (tui_kb(k, "app.message.followUp")) {
        iq_follow_up(u);
        return true;
    }
    if (tui_kb(k, "app.clipboard.copyLine")) {
        copy_editor_text(u, true);
        return true;
    }
    if (tui_kb(k, "app.retry")) {
        retry_key(u);
        tui_request_render(t);
        return true;
    }
    return false;
}

static void signals_init_cb(void *ud) {
    tui_set_response_hook(((ui_t *)ud)->tui, ui_signals_response);
    ui_signals_init(ud);
}

/* the resumed transcript is part of the UI from the start; what startup posted ahead of this has been added to it (main.ts
 * releaseFirstFrame) */
static void first_frame_cb(void *ud) { tui_release_first_frame(ud); }

static void apply_emoji_support(void) { /* emoji glyph forms per terminal (omp c589710b61) */
    bool vs16 = false, bare = true;
    tui_emoji_support(tui_terminal_id(), &vs16, &bare);
    tui_sym_set_emoji(vs16, bare);
}

/* host.onChange (shell.ts, frame.tsx start, title-generator.ts): the renderer was chosen, or an unconfirmed Tern start fell
 * back to rows. Tern draws with its own Nerd Font whatever symbolPreset says, animates by itself and names the tab after the
 * session; the cells get the settings back. */
static void renderer_changed(void *ud) {
    ui_t *u = ud;
    bool native = tui_native_rendering();
    tui_sym_set_terminal_preset(native ? "nerd" : NULL);
    apply_emoji_support();
    if (native && u->welcome) ui_welcome_skip_intro(u->welcome);
    ui_apply_screen_mode(u);
    ui_signals_renderer_changed();
    ui_chrome_renderer_changed(u);
    tui_component_invalidate(&tui_root(u->tui)->base);
    tui_request_render(u->tui);
}

static bool editor_faint(void *ud) { return ui_ask_holds_keys(ud); }
static bool editor_up_from_top(void *ud) { return ui_ask_focus(ud); } /* ↑ on the first line: to the ask above */
/* omp dock.held: the dock keeps its rows only while a working row shows; idle, it rises under the transcript */
static bool dock_held(void *ud) {
    ui_t *u = ud;
    return ui_working_shown(u) || ui_working_busy(u);
}

/* launch startup inputs (run_interactive_mode_ex) */
static const interactive_start_t *g_start;
static bool g_start_picker; /* the startup session picker is open: Esc quits ("No session selected") */
static bool g_start_cancelled;

static void initial_prompt_cb(void *ud) {
    job_t *j = ud;
    /* submitCliPrompt: a registered `/skill:<name>` in the positional text runs the skill, with the stdin / @file
     * text before it as context; only positional text selects a skill (omp 883e5dd019, 2ef4227f95) */
    size_t cs = g_start ? g_start->command_start : 0;
    if (cs > strlen(j->text)) cs = 0;
    if (ix_is_skill_command(j->u, j->text + cs)) {
        char *ctx = xstrndup(j->text, cs);
        ix_invoke_skill_ctx(j->u, j->text + cs, ctx, j->attachments, false);
        free(ctx);
    } else {
        start_prompt_with(j->u, j->text, j->attachments);
    }
    j->attachments = NULL;
    /* further positional messages are prompts of their own after the first (omp awaits each session.prompt) */
    for (size_t i = 0; g_start && g_start->more && i < g_start->more->n; i++) {
        char *serr = NULL;
        json_t *sm = ix_is_skill_command(j->u, g_start->more->v[i]) ? app_skill_message(j->u->app, g_start->more->v[i], NULL, &serr) : NULL;
        if (serr) {
            char *msg = xasprintf("Failed to load skill: %s", serr);
            add_notice(j->u, "error", msg);
            free(msg), free(serr);
            continue;
        }
        if (sm) {
            agent_follow_up(j->u->app->agent, sm);
            continue;
        }
        char *x = app_expand_templates(j->u->app, g_start->more->v[i]);
        json_t *content = json_arr();
        json_push(content, text_block(x));
        agent_follow_up(j->u->app->agent, msg_user_content(content));
        free(x);
    }
    if (g_start && g_start->more && g_start->more->n) ui_queue_refresh(j->u);
    if (!j->u->worker_running) ui_signals_settle_startup(); /* rejected before any run */
    free(j->text);
    free(j);
}

/* --restore: go on with the interrupted turn of the resumed session (AgentSession.restoreInterruptedTurn) */
static void restore_cb(void *ud) {
    ui_t *u = ud;
    /* restoreInterruptedTurn: close the cut-off turn, then retry() it (a batch cut off before any call started runs
     * again; one whose call started never does: its effects may have landed) */
    json_t *branch = NULL;
    if (u->worker_running || !app_restore_interrupted_turn(u->app, &branch) ||
        !app_retry_prepare_ex(u->app, !restore_last_batch_started(branch))) {
        json_free(branch);
        return;
    }
    u->worker_running = true;
    if (pthread_create(&u->worker, NULL, retry_main, u) != 0) u->worker_running = false;
    else app_restore_terminated_jobs(u->app, branch); /* delivered when the retried run ends (worker_done) */
    json_free(branch);
}

/* watchLoginExpiry: warns daily about logins about to end, at startup and hourly while the session stays open */
static void login_expiry_cb(void *ud) {
    strvec_t notices = login_expiry_notices(now_ms());
    for (size_t i = 0; i < notices.n; i++) add_notice(ud, "warning", notices.v[i]);
    strvec_free(&notices);
}

static void whats_new_cb(void *ud) {
    ui_t *u = ud;
    if (!tui_has_rendered(u->tui)) {
        tui_add_timer(u->tui, 10, false, whats_new_cb, u);
        return;
    }
    tui_container_t *notes = tui_container_new(), *root = tui_root(u->tui);
    xc_whats_new(u, notes);
    size_t at = 0;
    while (at < root->children.n && root->children.v[at] != &u->chat->base) at++;
    if (notes->children.n) tui_container_insert(root, at, &notes->base); /* right above the transcript */
    else tui_component_destroy(&notes->base);
    tui_request_render(u->tui);
}

static void startup_picker_cb(void *ud) {
    g_start_picker = true;
    ui_overlay_session(ud);
}

/* the startup picker closed: Esc (no resume) quits like omp's standalone picker */
bool ix_startup_picker(void) { return g_start_picker; }

bool ix_startup_picker_closed(ui_t *u, bool resumed) {
    if (!g_start_picker) return false;
    g_start_picker = false;
    if (resumed) {
        updatectl_open_gate(u); /* the resumed transcript is drawn by then: the update notice follows it */
        return false;
    }
    g_start_cancelled = true;
    tui_stop(u->tui, 0);
    return true;
}

static void setup_done_cb(void *ud) {
    if (g_ui && g_ui->welcome) ui_welcome_play_intro(g_ui->welcome, g_ui->tui); /* playWelcomeIntro */
    if (g_ui) updatectl_open_gate(g_ui); /* main.ts: the version banner waits for the setup wizard */
    if (ud) initial_prompt_cb(ud);
}

static void setup_start_cb(void *ud) {
    job_t *j = ud;
    ui_setup_run(g_ui, setup_done_cb, j);
}

int run_interactive_mode(app_t *a, const char *initial) {
    g_ask_closed = false; /* omc_main can run more than once in a process (libomc) */
    ui_t u = {0};
    g_ui = &u;
    u.app = a;
    u.hide_thinking = settings_bool("hideThinkingBlock", false);
    u.tool_activity = ui_tool_activity_mode(settings_str("display.toolActivity", "detailed"));
    tokrate_init(&u.tokrate);
    tui_set_tight(settings_bool("tui.tight", false));
    apply_emoji_support();
    tui_md_set_colorful(settings_bool("tui.colorfulMarkdown", true));
    tui_md_set_link_urls(settings_bool("tui.showLinkUrl", true));
    tui_md_set_code_frame(settings_bool("tui.codeFrame", false));
    ui_apply_motion();
    tui_hyperlinks_apply_setting(settings_str("tui.hyperlinks", "auto")); /* applyHyperlinkSetting */
    bool light = str_eq(tui_detect_theme_name(), "light");
    tui_set_terminal_background_light(light);
    kbcfg_init_global(); /* KeybindingsManager.create(): agent-dir keybindings.yml (+ legacy .json migration) */
    pthread_mutex_init(&u.mu, NULL);
    pthread_cond_init(&u.ask_cv, NULL);
    hmap_init(&u.tools);
    ui_apply_appearance(); /* theme.dark/light (titanium/light), symbolPreset, colorBlindMode */
    u.tui = tui_new(NULL);
    late_posts(u.tui);
    if (!u.tui) {
        fprintf(stderr, "omc: cannot initialize terminal (not a TTY?). Use -p for print mode.\n");
        return 1;
    }
    /* Tern knows omp's chat session by this role, and names every omp surface "omp". A pane it woke from hibernation keeps its
     * frozen transcript until the resumed one is drawn, but a picker has to show */
    bool woke = tui_take_hibernation_wake() && !(g_start && g_start->resume_picker);
    ui_native_stylesheets();
    tui_set_host(u.tui, &(tui_host_opts_t){.title = "omp", .role = "omp.session", .dark = !light, .hold_first_frame = woke,
                                           .on_change = renderer_changed, .ud = &u});
    tui_container_t *root = tui_root(u.tui);
    ui_apply_screen_mode(&u); /* tui.screen (fullscreen) and the mouse capture it and tui.mouse need */
    /* main.ts clearInitialTerminalHistory: an inline session starts on an erased display, resumed ones too */
    tui_set_clear_on_start(u.tui, true);
    /* shutdown: the composer's prediction ghost leaves with the session (omp's last frame shows none) */
    tui_set_before_stop(u.tui, final_frame_cb, &u);
    tui_sym_set_preset(settings_str("symbolPreset", "unicode"));
    tui_sym_set_context_icon(settings_str("statusLine.contextIcon", "auto"));
    /* the session's config warnings head the header (interactive-mode.ts #buildConfigWarningComponents):
     * retry.fallbackChains validation (turn-recovery validateRetryFallbackChains), then the discovery failures of
     * env-redirected local providers, which omp's initial background discovery moves there once it settles
     * (#surfaceModelRegistryWarningsAfterDiscovery). The registry warnings startup already holds are main.ts notifs
     * after the welcome instead: the models.yml findings always, and the discovery failures when startup had to await
     * a discovery pass to find a model (sdk.ts resolveModelDiscoveryFallback: no model from the static catalog) */
    bool mute_warnings = settings_bool("startup.quietWarnings", false); /* omc-only: /quiet */
    strvec_t models_warns = {0}, discovery_warns = {0};
    catalog_take_models_file_warnings(&models_warns);
    if (!mute_warnings) catalog_drain_config_warnings(&discovery_warns);
    bool discovery_awaited = !a->model || json_get_bool(a->model->raw, "discovered", false);
    {
        strvec_t warns = {0};
        mr_fallback_validate(&warns);
        if (!discovery_awaited)
            for (size_t i = 0; i < discovery_warns.n; i++) strvec_push(&warns, discovery_warns.v[i]);
        bool mute = mute_warnings;
        for (size_t i = 0; i < warns.n && !mute; i++) {
            char *t = xasprintf("Warning: %s", warns.v[i]);
            char *styled = tui_fgs(NULL, TUI_TC_WARNING, t);
            tui_container_add(root, &tui_text_new(styled, 1, 0)->base);
            tui_container_add(root, &tui_spacer_new(1)->base);
            free(styled);
            free(t);
        }
        strvec_free(&warns);
    }
    /* header: welcome banner between one-row spacers (omp Composer#rebuildHeader) */
    if (!settings_bool("startup.quiet", false)) {
        u.welcome = ui_welcome_new();
        bool *final = ui_welcome_final(u.welcome);
        *final = a->opts.resume || a->opts.continue_recent;
        tui_container_add(root, ui_gap_new(final));
        tui_container_add(root, u.welcome);
        tui_container_add(root, ui_gap_new(final));
        /* headerAfter: the startup release notes (modes/extractl.c), added after the first session-bound frame */
        tui_add_timer(u.tui, 1, false, whats_new_cb, &u);
    }
    u.chat = ui_transcript_new(false); /* the welcome banner brings its own trailing spacer */
    ui_transcript_mount(u.tui, u.chat);
    tui_add_timer(u.tui, 1, false, login_expiry_cb, &u);
    tui_add_timer(u.tui, 3600000, true, login_expiry_cb, &u);
    tui_set_dock_hold(u.tui, dock_held, &u);
    u.editor = tui_editor_new();
    u.editor->redo_key = true; /* tui.editor.redo is the prompt's (omp 0684e54895) */
    u.editor->faint_fn = editor_faint; /* the composer under an ask holding the keys draws faint */
    u.editor->up_from_top = editor_up_from_top;
    u.editor->ask_hook_ud = &u;
    ui_dock_mount(&u);
    tui_editor_set_on_submit(u.editor, on_submit, &u);
    ui_chrome_setup(&u);
    composer_attach(&u);
    pred_attach(&u);
    history_load(u.editor);
    tui_ac_default_t *ac = tui_ac_default_new(a->cwd);
    ui_slash_register(&u, ac);
    register_prompt_actions(&u, ac);
    tui_editor_set_inline_hint(u.editor, tui_ac_default_inline_hint, ac);
    tui_editor_set_autocomplete(u.editor, tui_ac_default_provider, ac);
    tui_editor_set_token_hook(u.editor, skill_chip_hook, &u);
    mention_engine_t *mentions = ui_mentions_new(&u);
    tui_editor_set_mentions(u.editor, mentions, slash_args_cb, ac);
    tui_editor_set_mention_model_arg(u.editor, model_arg_cb);
    mention_engine_warm(mentions);
    ui_keywords_attach(&u);
    ui_queue_shorthand_attach(&u);
    tc_expand_key_fn = expand_key_label;
    toolcards_init();
    tui_set_focus(u.tui, &u.editor->base);
    tui_set_key_hook(u.tui, key_hook, &u);
    /* replay resumed history */
    ui_chat_rebuild(&u);
    if (json_len(a->session->entries)) {
        ui_plan_restore(&u);
        pred_restore(&u);
    }
    sched_reload(&u);
    if (!a->plan_mode && !a->plan_yolo_target && app_plan_should_start(a) && a->opts.no_tools) /* #enterPlanMode refuses */
        add_notice(&u, "warning", "Plan mode is unavailable in a --no-tools session.");
    else if (!a->plan_mode && !a->plan_yolo_target && app_plan_should_start(a)) { /* #applyPlanModeDefault */
        app_enter_plan_mode(a, NULL, true);
        char *m = xasprintf("Plan mode enabled. Plan file: %s", a->plan_file);
        add_notice(&u, "state", m);
        free(m);
    }
    ix_view_subscribe(&u, a, true);
    agent_subscribe(a->agent, main_run_listener, &u);
    ui_agents_init(&u);
    a->notice = ui_notice;
    a->notice_ud = &u;
    a->wake = ui_wake;
    a->wake_ud = &u;
    a->reload_task_agents = true; /* reloadTuiPluginState: refreshAgentDiscovery */
    a->env->ui.ask = ui_ask;
    a->env->ui.form = ui_form;
    a->env->ui.tool_frame = ui_tool_frame;
    a->env->ui.ud = &u;
    ui_approval_install(&u);
    ui_mcp_install(&u);
    app_set_plan_review_ui(a, true);
    g_pr.u = &u;
    /* startupRun: setup scenes and the worktree.onStart `ask` question wait on the user before any prompt runs,
     * so they keep the boot `idle` */
    bool fresh = !a->opts.resume && !a->opts.continue_recent && !a->opts.fork && !(g_start && g_start->resume_picker);
    /* pendingForeignConfigMigration over the raw global and project layers */
    {
        const json_t *layers[] = {settings_global(), settings_project()};
        fc_pending(layers, 2, home_dir(), omc_agent_dir(), &g_fc_tools);
    }
    ui_signals_set_startup_run(initial && !ui_setup_pending(a->opts.resume || a->opts.continue_recent) &&
                               g_fc_tools.n == 0 && !(fresh && str_eq(settings_str("worktree.onStart", "off"), "ask")));
    tui_post(u.tui, signals_init_cb, &u); /* the terminal title / program status claim the terminal first */
    job_t *init_job = NULL;
    if (initial) {
        init_job = xcalloc(1, sizeof(*init_job));
        init_job->u = &u;
        init_job->text = xstrdup(initial);
        json_t *img;
        json_arr_foreach(g_start ? g_start->images : NULL, i, img) {
            if (!init_job->attachments) init_job->attachments = json_arr();
            json_t *at = json_obj();
            json_set(at, "image", json_clone(img));
            json_push(init_job->attachments, at);
        }
    }
    if (g_start && g_start->resume_picker) tui_post(u.tui, startup_picker_cb, &u);
    /* worktree.onStart applies to fresh launches only; the foreign-config offer runs after it */
    if (fresh) tui_post(u.tui, wt_onstart_cb, &u);
    else if (g_fc_tools.n) tui_post(u.tui, fc_offer_cb, &u);
    if (g_start && g_start->restore) tui_post(u.tui, restore_cb, &u);
    /* main.ts notifs, in its order: the model registry's config warnings (models.yml findings, then discovery failures),
     * then the model scope */
    ui_warn_theme_load(&u); /* the startup theme failed and dark stands in (omp bbeb8f328b) */
    if (g_start && g_start->warning) add_notice(&u, "warning", g_start->warning); /* notifyResumeCwdFallback */
    if (a->resume_warning) add_notice(&u, "warning", a->resume_warning); /* describePendingToolCalls */
    for (size_t i = 0; i < models_warns.n; i++) add_notice(&u, "warning", models_warns.v[i]);
    for (size_t i = 0; discovery_awaited && i < discovery_warns.n; i++) add_notice(&u, "warning", discovery_warns.v[i]);
    strvec_free(&models_warns);
    strvec_free(&discovery_warns);
    if (g_start && g_start->notice) add_notice(&u, "info", g_start->notice);
    /* main.ts checkForNewVersion: in the background from here; its notice lands after the startup transcript */
    bool setup_pending = ui_setup_pending(a->opts.resume || a->opts.continue_recent);
    updatectl_start(&u, !setup_pending && !(g_start && g_start->resume_picker));
    /* first-run setup wizard (omp main.ts: stale setupVersion, not resuming, TTY); the welcome intro
     * plays after it instead of at startup */
    if (setup_pending) {
        tui_post(u.tui, setup_start_cb, init_job);
    } else {
        if (u.welcome) ui_welcome_play_intro(u.welcome, u.tui);
        if (init_job) tui_post(u.tui, initial_prompt_cb, init_job);
    }
    tui_post(u.tui, first_frame_cb, u.tui);
    int code = tui_run(u.tui);
    tui_sym_set_terminal_preset(NULL);
    updatectl_shutdown(); /* nothing more may be posted to the TUI freed below */
    late_posts(NULL);
    wt_hooks_shutdown();
    ui_model_picker_shutdown();
    /* a tool thread waiting on the ask dialog would block the worker join forever once the loop is gone
     * (terminal closed mid-question): answer it as cancelled */
    pthread_mutex_lock(&u.mu);
    g_ask_closed = true;
    if ((u.ask_questions || u.form_html) && !u.ask_done) {
        u.ask_done = true;
        pthread_cond_broadcast(&u.ask_cv);
    }
    pthread_mutex_unlock(&u.mu);
    ui_approval_shutdown(&u); /* likewise for a call waiting on an approval prompt: denied */
    composer_editors_end();
    ui_signals_dispose(g_restart ? UI_END_RESTART : code > 128 ? UI_END_KILLED : UI_END_QUIT);
    ui_mcp_uninstall(); /* a settings listener outlives this run and must not reach this stack frame */
    /* AgentSession.dispose records the session's exit before it stops the turn; a termination signal reaches every live
     * session's postmortem exit recorder (SIGQUIT, which omp leaves to its default death, records nothing) */
    const char *sig_reason = code > 128 ? postmortem_signal_reason(code - 128) : NULL;
    postmortem_hints_t sig_hints = {0};
    if (sig_reason) {
        postmortem_hints_snapshot(&sig_hints);
        postmortem_record_all(sig_reason);
    } else {
        /* /restart tears down as a process exit (omp f793019693): the relaunched `--restore` goes on with the turn */
        app_record_session_exit(a, code == 128 + SIGQUIT ? NULL : g_restart ? "exit" : "dispose");
    }
    if (u.worker_running) {
        /* cutsTurnOff: the host's SIGTERM / SIGHUP (a terminal restarting) or /restart ends the process under the turn:
         * label it interrupted so `omc --restore` goes on with it; a quit or Ctrl+C stops it */
        if (code == 128 + SIGTERM || code == 128 + SIGHUP || g_restart) agent_abort_reason(a->agent, INTERRUPTED_TURN_ERROR);
        app_abort(a);
        pthread_join(u.worker, NULL);
    }
    ui_btw_free(&u);
    ui_omfg_free(&u);
    pred_shutdown(&u);
    xc_recording_shutdown(&u); /* save a running /record */
    tc_shutdown(&u);
    cc_shutdown(&u);
    lp_shutdown(&u);
    iq_shutdown(&u);
    ui_agents_shutdown(&u);
    ix_view_subscribe(&u, u.app, false);
    agent_unsubscribe(u.app->agent, main_run_listener, &u);
    a->notice = NULL;
    a->wake = NULL;
    a->env->ui.ask = NULL;
    a->env->ui.form = NULL;
    a->env->ui.tool_frame = NULL;
    app_set_plan_review_ui(a, false);
    if (g_pr.open) plan_review_hide(&u);
    plan_review_free_state();
    if (u.picker && tui_overlay_visible(u.tui)) tui_overlay_hide(u.tui, &u.picker->base);
    ui_mentions_free(mentions);
    tui_free(u.tui);
    tray_free(&u);
    ui_dock_free(&u);
    tui_ac_default_free(ac);
    hmap_free(&u.tools, NULL);
    json_free(u.pending_partial);
    tokrate_destroy(&u.tokrate);
    free(u.hover_id);
    if (g_move_ov) {
        tui_component_destroy(g_move_ov);
        g_move_ov = NULL;
    }
    wt_exit_remove();
    g_closing = false;
    if (sig_reason) { /* exitAfterSignal: the recovery hints after the teardown (SIGINT prints none) */
        postmortem_hints_write(&sig_hints, postmortem_signal_heading(code - 128));
        postmortem_hints_free(&sig_hints);
    } else if (code < 128 && a->session && a->session->file && a->session->on_disk && !g_start_cancelled && !g_restart) {
        /* #close: the resume command on its own line (triple-click selects it), once the session is on disk */
        char *head = cli_dim("Resume this session with"), *cmdl = xasprintf("%s --resume %s", OMC_NAME, session_id(a->session));
        char *cmd = cli_dim(cmdl);
        fprintf(stderr, "\n%s\n%s\n", head, cmd);
        free(head);
        free(cmdl);
        free(cmd);
    }
    return code;
}

int run_interactive_mode_ex(app_t *a, const interactive_start_t *st) {
    interactive_start_t s = *st;
    strvec_t rest = {0};
    const char *initial = s.initial;
    /* without @file / piped context every positional message is its own prompt (omp initialMessages) */
    if (!initial && s.more && s.more->n) {
        initial = s.more->v[0];
        s.command_start = 0;
        for (size_t i = 1; i < s.more->n; i++) strvec_push(&rest, s.more->v[i]);
        s.more = &rest;
    }
    g_start = &s;
    g_start_cancelled = false;
    int code = run_interactive_mode(a, initial);
    g_start = NULL;
    json_free(s.images);
    strvec_free(&rest);
    if (g_start_cancelled) {
        /* omp's startup picker ran before the session: nothing was resumed */
        char *d = tui_fgs(NULL, TUI_TC_DIM, "No session selected");
        fprintf(stdout, "%s\n", d);
        free(d);
    }
    return code;
}
