/* treectl.c - /tree and rewind controllers (port of omp SelectorController.showTreeSelector,
 * showUserMessageSelector and #rewindTo, omp 19.4.10).
 *
 * Esc Esc (doubleEscapeAction), /branch (/rewind) and /tree run one in-place move over app_navigate_tree; the pickers
 * differ only in how they draw the history. /tree opens the session tree selector in the composer's place; the rewind
 * selector is a fullscreen page on the alternate screen. A pick stops running work first (the move follows once the
 * turn settled), then, with branchSummary.enabled, a "Summarize branch?" prompt offers No summary / Summarize /
 * Summarize with custom prompt (Shift+Enter in /tree skips it and summarizes; Esc reopens the picker). Summaries run
 * off the UI thread behind a "Summarizing branch... (Esc to cancel)" row; typed input queues meanwhile, Esc aborts and
 * reopens the picker. The path the leaf leaves stays in the session file as a branch; a picked user request rewinds
 * past itself and its draft replaces the editor text, any other pick is kept. Shift+L labels are appended as label
 * entries. A Tern terminal's hover tools and hold menu act on one turn (tc_turn_action, omp runTurnAction): Edit and Retry move
 * past its prompt without the summary prompt, Rewind opens the selector on it, Fork continues in a new session. omp's Undo (a
 * native toast button) and the `ask` re-answer are not in omc. */
#include "modes/interactive.h"
#include "tui/native/backend.h"

#include "config/settings.h"

#include <pthread.h>

typedef enum { PICK_TREE, PICK_REWIND } picker_t;

static struct {
    ui_t *u;
    char *pending_id;   /* a pick waiting for the posted close */
    bool pending_sum, pending_retry;
    char *target;       /* the move's target while the summary prompt / editor is open or the summary runs */
    picker_t from;      /* the picker the move came from: Esc in the summary prompt, or an aborted summary, reopens it */
    bool summarize;     /* Shift+Enter in /tree: summarize without asking */
    bool running;       /* summary thread */
    pthread_t th;
    char *custom;
    int rc;
    app_nav_result_t res;
    char *err;
    tui_component_t *rewind;
    int part;           /* the last content part of a reply the move keeps, -1: all of the entry */
    char *start_at;     /* what the page was left on: it opens there again in a Tern terminal */
    char *rewind_after; /* a pick made while a turn ran: the move follows once it settled */
    bool withdraw;      /* the move withdraws an unanswered turn (Esc): no summary prompt, the draft merged */
    enum { TURN_NONE, TURN_EDIT, TURN_RETRY } turn; /* the move of a turn's action: no summary prompt; RETRY sends again */
} g = {.part = -1};

static void navigate(ui_t *u, bool summarize, const char *custom);
static void rewind_open(ui_t *u, const char *start_at);
static void summary_prompt(ui_t *u);

static bool user_request(const json_t *e) {
    const json_t *m = json_get(e, "message");
    const char *t = json_get_str(e, "type");
    return (str_eq(t, "message") && (str_eq(json_get_str(m, "role"), "user") ||
                                     (str_eq(json_get_str(m, "role"), "custom") && str_eq(json_get_str(m, "attribution"), "user")))) ||
           (str_eq(t, "custom_message") && str_eq(json_get_str(e, "attribution"), "user") &&
            (str_eq(json_get_str(e, "customType"), "skill-prompt") || str_eq(json_get_str(e, "customType"), "collab-prompt")));
}

static void rewind_close(ui_t *u) {
    if (!g.rewind) return;
    tui_component_t *c = g.rewind;
    g.rewind = NULL;
    tui_overlay_hide(u->tui, c);
    tui_alt_screen(u->tui, false);
    tui_set_focus(u->tui, &u->editor->base);
    tui_component_destroy(c);
    tui_request_render(u->tui);
}

/* `done`: the fullscreen picker closes once the transcript is rebuilt, or before a prompt or summary needs the screen
 * (the tree picker closed at the pick) */
static void picker_done(ui_t *u) { rewind_close(u); }

static void reopen(ui_t *u) {
    char *at = g.start_at;
    g.start_at = NULL;
    if (g.from == PICK_TREE) tc_tree_open(u);
    else rewind_open(u, tui_native_rendering() ? at : NULL);
    free(at);
}

/* ---------- the move (#rewindTo) ---------- */

static void finish_nav(ui_t *u, int rc, app_nav_result_t *res, char *err) {
    bool resend = g.turn == TURN_RETRY && rc == 0 && res->editor_text;
    g.turn = TURN_NONE;
    if (rc == 1) { /* the summary was aborted: back to the picker */
        picker_done(u);
        reopen(u);
    } else if (rc < 0) {
        picker_done(u);
        add_notice(u, "error", err ? err : "Navigation failed");
    } else {
        ui_chat_rebuild(u);
        /* a user request's draft replaces the editor text; a withdrawn turn's prompt goes ahead of what was typed or
         * restored from the queue since Enter (mergeDraft) */
        char *later = g.withdraw && res->editor_text ? tui_editor_get_text(u->editor) : NULL;
        if (later && *later) {
            char *merged = xasprintf("%s\n%s", res->editor_text, later);
            tui_editor_set_text(u->editor, merged);
            free(merged);
        } else if (res->editor_text) tui_editor_set_text(u->editor, res->editor_text);
        free(later);
        /* its images return to the composer with their source paths (omp 304496793d) */
        if (res->attachments) ui_attach_restore(u, res->attachments);
        res->attachments = NULL;
        picker_done(u); /* the rebuilt transcript is the feedback: no status (the path left stays a branch in /tree) */
    }
    free(res->editor_text);
    res->editor_text = NULL;
    json_free(res->attachments);
    res->attachments = NULL;
    free(err);
    g.withdraw = false;
    if (resend) tui_editor_submit(u->editor);
    tui_request_render(u->tui);
}

static void nav_done(void *p) {
    ui_t *u = p;
    pthread_join(g.th, NULL);
    g.running = false;
    ui_working_set_message(u, NULL);
    ui_working_stop(u);
    iq_hold(u, false);
    char *err = g.err;
    g.err = NULL;
    free(g.target);
    g.target = NULL;
    free(g.custom);
    g.custom = NULL;
    finish_nav(u, g.rc, &g.res, err);
}

static void *nav_main(void *p) {
    ui_t *u = p;
    g.rc = app_navigate_tree(u->app, g.target, g.part, g.summarize, g.custom, &g.res, &g.err);
    tui_post(u->tui, nav_done, u);
    return NULL;
}

static void navigate(ui_t *u, bool summarize, const char *custom) {
    if (!summarize) {
        app_nav_result_t res;
        char *err = NULL;
        int rc = app_navigate_tree(u->app, g.target, g.part, false, NULL, &res, &err);
        free(g.target);
        g.target = NULL;
        finish_nav(u, rc, &res, err);
        return;
    }
    /* the summary runs under the composer, where the interrupt key aborts it */
    picker_done(u);
    g.summarize = true;
    free(g.custom);
    g.custom = custom ? xstrdup(custom) : NULL;
    g.running = true;
    iq_hold(u, true);
    char *esc = ui_editor_key("app.interrupt");
    if (!*esc) free(esc), esc = tui_key_hint("escape");
    char *msg = xasprintf("Summarizing branch... (%s to cancel)", esc);
    ui_working_set_message(u, msg);
    ui_working_start(u);
    free(msg), free(esc);
    if (pthread_create(&g.th, NULL, nav_main, u) != 0) {
        g.running = false;
        iq_hold(u, false);
        ui_working_stop(u);
        add_notice(u, "error", "failed to start the branch summary");
    }
}

static void summary_prompt(ui_t *u);

/* cancelling the custom prompt returns to the summary choice */
static void custom_done(void *ud, const char *text) {
    if (text) navigate((ui_t *)ud, true, text);
    else summary_prompt(ud);
}

static void summary_choice(void *ud, int index) {
    ui_t *u = ud;
    if (index < 0) { /* Esc: back to the picker */
        free(g.target);
        g.target = NULL;
        reopen(u);
    } else if (index == 2) ui_hook_editor(u, "Custom summarization instructions", custom_done, u);
    else navigate(u, index == 1, NULL);
}

static void summary_prompt(ui_t *u) {
    static const char *const OPTS[] = {"No summary", "Summarize", "Summarize with custom prompt"};
    ui_hook_select(u, "Summarize branch?", OPTS, 3, summary_choice, u);
}

/* the work is idle: move to `id` (owned) */
static void rewind_go(ui_t *u, char *id) {
    session_t *s = u->app->session;
    const json_t *e = s ? session_get(s, id) : NULL;
    if (!e) {
        picker_done(u);
        g.turn = TURN_NONE;
        free(id);
        return;
    }
    bool user = user_request(e);
    const json_t *m = json_get(e, "message");
    bool ask = str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), "toolResult") &&
               str_eq(json_get_str(m, "toolName"), "ask");
    if (str_eq(id, s->leaf_id) && !user && !ask && g.part < 0) {
        picker_done(u);
        add_notice(u, "info", "Already at this point");
        free(id);
        return;
    }
    free(g.target);
    g.target = id;
    if (!g.withdraw && !g.turn && !g.summarize && settings_bool("branchSummary.enabled", false)) {
        picker_done(u);
        summary_prompt(u);
    } else navigate(u, g.summarize, NULL);
}

/* a pick from either picker: running work stops first, the move follows once the turn settled */
static void rewind_to(ui_t *u, char *id, picker_t from, bool summarize) {
    if (from == PICK_TREE || summarize) g.turn = TURN_NONE;
    if (from == PICK_TREE || g.turn) g.part = -1;
    g.from = from;
    g.summarize = summarize;
    free(g.start_at);
    g.start_at = from == PICK_REWIND ? xstrdup(id) : NULL;
    if (u->worker_running) {
        free(g.rewind_after);
        g.rewind_after = id;
        app_abort(u->app);
        return;
    }
    rewind_go(u, id);
}

void tc_withdraw_turn(ui_t *u) {
    session_t *s = u->app->session;
    char *prompt = NULL;
    json_t *branch = s ? session_path_to(s, s->leaf_id) : NULL;
    for (size_t i = json_len(branch); i > 0 && !prompt; i--)
        if (user_request(json_at(branch, i - 1))) prompt = xstrdup(json_get_str(json_at(branch, i - 1), "id"));
    json_free(branch);
    /* the prompt has not reached the branch yet: the unstarted turn still stops */
    g.withdraw = prompt != NULL;
    g.part = -1;
    g.from = PICK_REWIND;
    g.summarize = false;
    free(g.rewind_after);
    g.rewind_after = prompt;
    app_abort(u->app);
}

void tc_rewind_settled(ui_t *u) {
    char *id = g.rewind_after;
    g.rewind_after = NULL;
    if (!id) return;
    /* abortForRewind: input the abort put back on the queues is dropped, with the queued compaction, pending goal
     * continuation and `.`/`c` resume */
    agent_clear_queues(u->app->agent);
    free(u->yield_compaction);
    u->yield_compaction = NULL;
    free(u->compact_pending);
    u->compact_pending = NULL;
    json_free(u->compaction_queue);
    u->compaction_queue = NULL;
    free(u->goal_cont);
    u->goal_cont = NULL;
    u->resume_pending = false;
    ui_queue_refresh(u);
    rewind_go(u, id);
}

/* ---------- /tree ---------- */

static void tree_picked(void *p) {
    ui_t *u = p;
    char *id = g.pending_id;
    g.pending_id = NULL;
    if (!id) return;
    ui_close_selector(u);
    rewind_to(u, id, PICK_TREE, g.pending_sum);
}

static void tree_select(void *ud, const char *entry_id, bool summarize) {
    ui_t *u = ud;
    if (g.pending_id) return;
    g.pending_id = xstrdup(entry_id);
    g.pending_sum = summarize;
    tui_post(u->tui, tree_picked, u); /* the selector closes outside its own key handler */
}

static void tree_cancel_posted(void *p) { ui_close_selector((ui_t *)p); }

static void tree_cancel(void *ud) {
    ui_t *u = ud;
    tui_post(u->tui, tree_cancel_posted, u);
}

static void tree_label(void *ud, const char *entry_id, const char *label) {
    ui_t *u = ud;
    if (u->app->session) session_append_label(u->app->session, entry_id, label);
    tui_request_render(u->tui);
}

void tc_tree_open(ui_t *u) {
    session_t *s = u->app->session;
    if (!s || !json_len(s->entries)) {
        add_notice(u, "info", "No entries in session");
        return;
    }
    if (g.running || g.rewind_after) {
        add_notice(u, "warning", "Cannot switch branches while the agent is running.");
        return;
    }
    ui_tree_cb_t cb = {tree_select, tree_cancel, tree_label, u, ui_session_title(u)};
    int rows = tui_term(u->tui)->rows;
    tui_component_t *c = ui_tree_selector_new(s->entries, s->leaf_id, rows, settings_str("treeFilterMode", "branches"), &cb);
    ui_show_selector(u, c, c);
}

/* ---------- rewind ---------- */

static void rewind_picked(void *p) {
    ui_t *u = p;
    char *id = g.pending_id;
    g.pending_id = NULL;
    g.turn = TURN_NONE;
    if (id) rewind_to(u, id, PICK_REWIND, false);
}

static void rewind_select(void *ud, const char *entry_id, int part) {
    ui_t *u = ud;
    if (g.pending_id) return;
    g.pending_id = xstrdup(entry_id);
    g.part = part;
    tui_post(u->tui, rewind_picked, u);
}

static void rewind_cancel_posted(void *p) { rewind_close((ui_t *)p); }

static void rewind_cancel(void *ud) {
    ui_t *u = ud;
    tui_post(u->tui, rewind_cancel_posted, u);
}

/* a turn's Retry or Fork from the page: it closes, then the turn's prompt is sent again, or a new session continues from the turn */
static void rewind_turn_posted(void *p) {
    ui_t *u = p;
    char *id = g.pending_id;
    bool retry = g.pending_retry;
    g.pending_id = NULL;
    rewind_close(u);
    if (id && retry && ix_composer_has_draft(u)) {
        add_notice(u, "hint", "Send or clear the draft to retry this turn");
    } else if (id && retry) {
        json_t *path = session_path_to(u->app->session, id);
        char *prompt = NULL;
        for (size_t i = json_len(path); i-- > 0 && !prompt;)
            if (user_request(json_at(path, i))) prompt = xstrdup(json_get_str(json_at(path, i), "id"));
        json_free(path);
        g.turn = TURN_RETRY;
        if (prompt) rewind_to(u, prompt, PICK_REWIND, false);
    } else if (id) ix_fork_at(u, id);
    free(id);
}

static void rewind_turn_act(void *ud, const char *act, const char *entry_id) {
    ui_t *u = ud;
    if (g.pending_id) return;
    g.pending_id = xstrdup(entry_id);
    g.pending_retry = !strcmp(act, "retry");
    tui_post(u->tui, rewind_turn_posted, u);
}

static void rewind_open(ui_t *u, const char *start_at) {
    if (g.rewind || g.rewind_after) return;
    if (g.running) {
        add_notice(u, "warning", "Cannot switch branches while the agent is running.");
        return;
    }
    ui_rewind_cb_t cb = {rewind_select, rewind_cancel, rewind_turn_act, u};
    tui_component_t *c = ui_rewind_selector_new(u, &cb);
    if (!c) {
        add_notice(u, "info", "No messages to branch from");
        return;
    }
    if (start_at) ui_rewind_start_at(c, start_at);
    g.rewind = c;
    /* fullscreen page on the alternate screen: the parked transcript stays untouched until the rewind */
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, c, &o);
    tui_request_render(u->tui);
}

void tc_rewind_open(ui_t *u) { rewind_open(u, NULL); }
void tc_rewind_from_escape(void) {
    if (g.rewind) ui_rewind_from_escape(g.rewind);
}

/* ---------- a turn's actions (runTurnAction) ---------- */

void tc_turn_action(ui_t *u, const char *turn, const char *role, int64_t at) {
    bool retry = !strcmp(turn, "retry"), edit = !strcmp(turn, "edit");
    if (retry && ix_composer_has_draft(u)) {
        add_notice(u, "hint", "Send or clear the draft to retry this turn");
        return;
    }
    if (g.running || g.rewind_after || g.rewind) {
        add_notice(u, "warning", "Cannot switch branches while the agent is running.");
        return;
    }
    session_t *s = u->app->session;
    json_t *branch = s ? session_current_path(s) : NULL;
    ssize_t found = -1;
    for (size_t i = json_len(branch); i > 0 && found < 0; i--) {
        const json_t *e = json_at(branch, i - 1), *m = json_get(e, "message");
        if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), role) &&
            json_d2i(json_get_num(m, "timestamp", 0)) == at)
            found = (ssize_t)i - 1;
    }
    /* the turn's prompt: the message itself, or the last one asked before the answer */
    ssize_t prompt = found;
    if ((retry || edit) && strcmp(role, "user") != 0)
        while (prompt >= 0 && !user_request(json_at(branch, (size_t)prompt))) prompt--;
    char *id = prompt >= 0 ? xstrdup(json_get_str(json_at(branch, (size_t)prompt), "id")) : NULL;
    json_free(branch);
    if (!id) {
        add_notice(u, "info", found < 0 ? "That message is no longer on this branch" : "No prompt to resend before this answer");
    } else if (retry || edit) {
        g.turn = retry ? TURN_RETRY : TURN_EDIT;
        rewind_to(u, id, PICK_REWIND, false); /* takes `id` */
        return;
    } else if (!strcmp(turn, "rewind")) {
        rewind_open(u, id);
    } else if (!strcmp(turn, "fork")) {
        ix_fork_at(u, id);
    }
    free(id);
}

/* ---------- lifecycle ---------- */

bool tc_escape(ui_t *u) {
    if (!g.running) return false;
    app_abort_branch_summary(u->app);
    return true;
}

void tc_shutdown(ui_t *u) {
    if (g.rewind) rewind_close(u);
    free(g.rewind_after), free(g.start_at);
    g.rewind_after = g.start_at = NULL;
    if (!g.running) return;
    app_abort_branch_summary(u->app);
    pthread_join(g.th, NULL);
    g.running = false;
    u->bg_kind = 0;
    free(g.res.editor_text);
    json_free(g.res.attachments);
    free(g.err);
    free(g.target);
    free(g.custom);
    memset(&g, 0, sizeof g);
    g.part = -1;
}
