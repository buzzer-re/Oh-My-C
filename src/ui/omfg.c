/* omfg.c - `/omfg <complaint>`: a rule that would have caught what the user complains about (port of omp
 * coding-agent/src/modes/controllers/omfg-controller.ts). The model writes one in a side turn, up to three times with what was wrong with
 * the last; the user then says where to keep it, or how to amend it. The panel stands in the dock (ui/overlays/omfg.h) with its
 * dialogs under it, so the rule stays in view.
 *
 * A worker thread runs the attempts and writes what the panel shows; the UI thread asks and saves. */
#include "ui/overlays/omfg.h"
#include "ui/ui.h"

#include "coding/omfgrule.h"
#include "config/settings.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "ui/tools/tc.h"

#define MAX_ATTEMPTS 3

typedef enum { ASK_NOTHING, ASK_UNMATCHED, ASK_WHERE, ASK_AMENDMENT, ASK_OVERWRITE } ask_t;

typedef struct omfg_req {
    ui_t *u;
    int refs; /* ui_t.omfg, the worker and the open question each hold one */
    char *complaint;
    /* what the panel shows, under `mu` */
    pthread_mutex_t mu;
    char *message, *error;
    sb_t candidate;
    bool drafting;
    omfg_end_t end;
    omfg_rows_t rows;
    /* the attempts: the worker's while it runs */
    pthread_t worker;
    struct omfg_req *next; /* of the requests whose worker runs */
    volatile sig_atomic_t cancel;
    sb_t feedback;  /* what was wrong so far */
    char *previous; /* the last candidate */
    omfg_rule_t rule;
    bool have_rule, validated;
    char *failure;
    /* the question to the user */
    ask_t ask;
    int timer;
    const char *config_dir; /* the project's: .omc or .omp */
    char *path;             /* where the rule goes */
} omfg_req_t;

static omfg_req_t *g_working;

static void unref(omfg_req_t *r) {
    if (--r->refs) return;
    free(r->complaint), free(r->message), free(r->error), free(r->previous), free(r->failure), free(r->path);
    sb_free(&r->candidate), sb_free(&r->feedback);
    omfg_rows_free(&r->rows);
    omfg_rule_free(&r->rule);
    pthread_mutex_destroy(&r->mu);
    free(r);
}

/* ---------- the panel ---------- */

static void set_status(omfg_req_t *r, bool drafting, char *message) { /* takes `message` */
    pthread_mutex_lock(&r->mu);
    free(r->message);
    r->message = message;
    r->drafting = drafting;
    pthread_mutex_unlock(&r->mu);
    tui_request_render(r->u->tui);
}

static void set_candidate(omfg_req_t *r, const char *text) {
    pthread_mutex_lock(&r->mu);
    sb_clear(&r->candidate);
    sb_append(&r->candidate, text);
    pthread_mutex_unlock(&r->mu);
    tui_request_render(r->u->tui);
}

static void finish(omfg_req_t *r, omfg_end_t end, const char *error) {
    set_status(r, false, xstrdup(end == OMFG_FAILED ? "Could not create rule." : "Rule was not saved."));
    r->end = end;
    r->error = error ? xstrdup(error) : NULL;
}

static omfg_view_t view_of(omfg_req_t *r) {
    return (omfg_view_t){r->complaint, r->message, sb_cstr(&r->candidate), r->error, r->drafting, r->end};
}

static void slot_render(tui_component_t *c, int width, strvec_t *out) {
    omfg_req_t *r = ((ui_t *)c->user)->omfg;
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    omfg_view_t v = view_of(r);
    omfg_panel_rows(&v, &r->rows, width, out);
    pthread_mutex_unlock(&r->mu);
}

static tui_node_t *slot_describe(tui_component_t *c) {
    omfg_req_t *r = ((ui_t *)c->user)->omfg;
    if (!tui_native_rendering()) return NULL;
    if (!r) return tui_describe_nothing();
    pthread_mutex_lock(&r->mu);
    omfg_view_t v = view_of(r);
    tui_node_t *n = omfg_panel(&v);
    pthread_mutex_unlock(&r->mu);
    return n;
}

static void slot_invalidate(tui_component_t *c) {
    omfg_req_t *r = ((ui_t *)c->user)->omfg;
    if (r) omfg_rows_free(&r->rows);
}

static const tui_component_vt SLOT_VT = {"omfg-slot", slot_render, NULL, slot_invalidate, NULL};

tui_component_t *ui_omfg_slot_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &SLOT_VT);
    c->describe = slot_describe;
    c->user = u;
    return c;
}

/* #closeActiveRequest: a question still open stays and changes nothing any more */
static bool close_active(ui_t *u) {
    omfg_req_t *r = u->omfg;
    if (!r) return false;
    u->omfg = NULL;
    r->cancel = 1;
    tui_release_dock(u->tui);
    unref(r);
    return true;
}

/* ---------- the attempts, on the worker ---------- */

static void on_delta(void *ud, const char *delta) {
    omfg_req_t *r = ud;
    pthread_mutex_lock(&r->mu);
    sb_append(&r->candidate, delta);
    pthread_mutex_unlock(&r->mu);
    tui_request_render(r->u->tui);
}

static char *render_prompt(omfg_req_t *r) {
    json_t *c = json_obj();
    json_set_str(c, "complaint", r->complaint);
    if (r->feedback.len) json_set_str(c, "feedback", sb_cstr(&r->feedback));
    if (r->previous) json_set_str(c, "previousRule", r->previous);
    char *p = prompt_render("coding-agent/prompts/system/omfg-user.md", c);
    json_free(c);
    return p;
}

/* historyOutputs: what the assistant said and did in the live context */
static void history(app_t *a, ttsr_outputs_t *out) {
    json_t *said = json_arr(), *m;
    pthread_mutex_lock(&a->agent->mu);
    json_arr_foreach(a->agent->messages, i, m)
        if (str_eq(json_get_str(m, "role"), "assistant") && json_is_arr(json_get(m, "content"))) json_push(said, json_clone(m));
    pthread_mutex_unlock(&a->agent->mu);
    json_arr_foreach(said, i, m) ttsr_message_outputs(a, m, out);
    json_free(said);
}

static int ask_judge(void *ud, const char *question, const ttsr_output_t *output, char **err) {
    omfg_req_t *r = ud;
    return ttsr_ask(r->u->app, question, output, &r->cancel, err);
}

/* takes `candidate`, the text shown to the model as the last one */
static void failed(omfg_req_t *r, char *why, char *candidate) {
    sb_appendf(&r->feedback, "%s%s\nFailed candidate:\n%s", r->feedback.len ? "\n\n" : "", why, candidate);
    free(why);
    free(r->previous);
    r->previous = candidate;
}

/* one attempt; true: no other one is needed or possible */
static bool attempt(omfg_req_t *r, int n) {
    char *prompt = render_prompt(r), *reply = NULL, *err = NULL;
    app_ephemeral_t e = {.prompt_text = prompt, .on_text_delta = on_delta, .ud = r, .cancel = &r->cancel, .usage_purpose = "omfg"};
    set_candidate(r, "");
    set_status(r, true, xasprintf("Attempt %d/%d \xc2\xb7 generating\xe2\x80\xa6", n, MAX_ATTEMPTS));
    json_t *msg = app_ephemeral_turn(r->u->app, &e, &reply, &err);
    free(prompt);
    json_free(msg);
    if (!msg || r->cancel) {
        r->failure = err;
        free(reply);
        return true;
    }
    omfg_rule_t rule;
    if (!omfg_rule_parse(reply, &rule, &err)) {
        char *json = omfg_rule_json(reply);
        failed(r, xasprintf("Attempt %d failed: invalid rule (%s).", n, err), json ? json : str_trim(reply));
        set_status(r, false, xasprintf("Attempt %d/%d \xc2\xb7 %s", n, MAX_ATTEMPTS, err));
        free(err), free(reply);
        return false;
    }
    free(reply);
    set_candidate(r, rule.file);
    set_status(r, false, xasprintf("Attempt %d/%d \xc2\xb7 validating\xe2\x80\xa6", n, MAX_ATTEMPTS));
    ttsr_outputs_t outputs = {0};
    omfg_check_t check;
    history(r->u->app, &outputs);
    if (omfg_rule_check(&rule, &outputs, ask_judge, r, &check)) set_candidate(r, rule.file);
    ttsr_outputs_free(&outputs);
    if (r->have_rule) omfg_rule_free(&r->rule);
    r->rule = rule;
    r->have_rule = true;
    r->validated = check.matched;
    if (!check.matched) failed(r, xasprintf("Attempt %d failed validation:\n%s", n, check.feedback), xstrdup(rule.file));
    free(check.feedback);
    return check.matched || check.unjudged; /* another rule does not bring a judge: the user decides on this one */
}

static void attempts_done(void *ud);

static void *worker_main(void *ud) {
    omfg_req_t *r = ud;
    for (int n = 1; n <= MAX_ATTEMPTS && !r->cancel; n++)
        if (attempt(r, n)) break;
    tui_post(r->u->tui, attempts_done, r);
    return NULL;
}

/* #generateCandidate; `amendment` NULL: the first round */
static void generate(omfg_req_t *r, const char *amendment) {
    sb_clear(&r->feedback);
    free(r->previous);
    r->previous = NULL;
    if (amendment) {
        sb_appendf(&r->feedback, "User requested this amendment before saving:\n%s", amendment);
        r->previous = xstrdup(r->rule.file);
    }
    if (r->have_rule) omfg_rule_free(&r->rule);
    r->have_rule = r->validated = false;
    int rc = pthread_create(&r->worker, NULL, worker_main, r);
    if (rc != 0) {
        finish(r, OMFG_FAILED, strerror(rc));
        return;
    }
    r->refs++;
    r->next = g_working;
    g_working = r;
}

/* the worker ended */
static void joined(omfg_req_t *r) {
    pthread_join(r->worker, NULL);
    for (omfg_req_t **p = &g_working; *p; p = &(*p)->next)
        if (*p == r) {
            *p = r->next;
            break;
        }
}

/* ---------- the questions ---------- */

static void save(omfg_req_t *r);

/* the question is answered; false: the request it was for is gone. Drops the question's hold on `r`, which `u->omfg` keeps. */
static bool answered(omfg_req_t *r) {
    bool active = r->u->omfg == r;
    tui_remove_timer(r->u->tui, r->timer);
    r->timer = 0;
    r->ask = ASK_NOTHING;
    unref(r);
    return active;
}

static void ask(omfg_req_t *r, ask_t what, const char *message);

static void ask_where(omfg_req_t *r) { ask(r, ASK_WHERE, "Choose where to save or amend the TTSR rule\xe2\x80\xa6"); }

static void unmatched_answer(void *ud, bool yes) {
    omfg_req_t *r = ud;
    if (!answered(r)) return;
    if (yes) ask_where(r);
    else finish(r, OMFG_NOT_SAVED, NULL);
}

static void where_answer(void *ud, int option) {
    omfg_req_t *r = ud;
    if (!answered(r)) return;
    if (option < 0) {
        close_active(r->u);
        return;
    }
    if (option == 2) {
        ask(r, ASK_AMENDMENT, "Describe how to amend the rule\xe2\x80\xa6");
        return;
    }
    char *base = option ? xstrdup(omc_agent_dir()) : path_join(r->u->app->cwd, r->config_dir), *name = xasprintf("%s.md", r->rule.rule.name);
    free(r->path);
    r->path = path_join3(base, "rules", name);
    free(name), free(base);
    if (fs_exists(r->path)) ask(r, ASK_OVERWRITE, NULL);
    else save(r);
}

static void amendment_answer(void *ud, const char *text) {
    omfg_req_t *r = ud;
    if (!answered(r)) return;
    char *t = text ? str_trim(text) : xstrdup("");
    if (*t) generate(r, t);
    else ask_where(r);
    free(t);
}

static void overwrite_answer(void *ud, bool yes) {
    omfg_req_t *r = ud;
    if (!answered(r)) return;
    if (yes) save(r);
    else finish(r, OMFG_NOT_SAVED, NULL);
}

/* The project's config directory as rule discovery picks it: the first of these that holds something. */
static const char *project_config_dir(const char *cwd) {
    static const char *const DIRS[] = {".omc", ".omp"};
    for (size_t i = 0; i < ARRAY_LEN(DIRS); i++) {
        char *d = path_join(cwd, DIRS[i]);
        dirlist_t dl;
        bool used = fs_list_dir(d, &dl) == 0;
        if (used) {
            used = dl.n > 0;
            dirlist_free(&dl);
        }
        free(d);
        if (used) return DIRS[i];
    }
    return DIRS[0];
}

/* Opens the question once no other dialog stands in the composer's place. One that took this one's place (an approval) has dropped it:
 * it comes back after that. */
static void present(void *ud) {
    omfg_req_t *r = ud;
    ui_t *u = r->u;
    if (u->omfg != r) {
        answered(r);
        return;
    }
    if (ui_selector_open(u)) return;
    if (r->ask == ASK_UNMATCHED) {
        ui_hook_confirm(u, "Validation", "Couldn't confirm this rule matches the conversation. Save anyway?", unmatched_answer, r);
    } else if (r->ask == ASK_WHERE) {
        r->config_dir = project_config_dir(u->app->cwd);
        char *project = xasprintf("This project (%s/rules)", r->config_dir);
        const char *const options[] = {project, "Global \xe2\x80\x94 all projects (~/.omc/agent/rules)", "Amend with feedback\xe2\x80\xa6"};
        ui_hook_select(u, "Save TTSR rule where?", options, ARRAY_LEN(options), where_answer, r);
        free(project);
    } else if (r->ask == ASK_AMENDMENT) {
        ui_hook_input(u, "Amend TTSR rule", "e.g. Make it specific to Ruby string eval in tool:write(*.rb)", amendment_answer, r);
    } else {
        char *path = tc_shorten_path(r->path), *message = xasprintf("%s already exists. Overwrite it?", path);
        ui_hook_confirm(u, "Overwrite TTSR rule?", message, overwrite_answer, r);
        free(message), free(path);
    }
}

/* `message` NULL: the panel says what it said */
static void ask(omfg_req_t *r, ask_t what, const char *message) {
    if (message) set_status(r, false, xstrdup(message));
    r->refs++;
    r->ask = what;
    r->timer = tui_add_timer(r->u->tui, 250, true, present, r);
    present(r);
}

/* ---------- the outcome ---------- */

static void save(omfg_req_t *r) {
    ui_t *u = r->u;
    int rc = fs_write(r->path, r->rule.file, strlen(r->rule.file));
    if (rc != 0) {
        char *why = xasprintf("%s, open '%s'", strerror(-rc), r->path);
        finish(r, OMFG_FAILED, why);
        free(why);
        return;
    }
    ttsr_t *t = app_ttsr(u->app);
    rule_t rule;
    if (rule_from_markdown(r->rule.rule.name, r->rule.file, r->path, &rule)) {
        char *err = NULL;
        if (t && !ttsr_add_rule(t, &rule, &err)) LOGW("omfg: rule %s not registered: %s", rule.name, err ? err : "?");
        free(err);
        rule_clear(&rule);
    }
    char *path = tc_shorten_path(r->path), *said = xasprintf("Saved TTSR rule to %s", path);
    close_active(u);
    add_notice(u, "info", said);
    free(said), free(path);
}

static void attempts_done(void *ud) {
    omfg_req_t *r = ud;
    joined(r);
    if (r->u->omfg == r) {
        if (r->failure) finish(r, OMFG_FAILED, r->failure);
        else if (!r->have_rule) finish(r, OMFG_FAILED, "The model did not return a valid TTSR rule.");
        else if (r->validated) ask_where(r);
        else ask(r, ASK_UNMATCHED, "Couldn't confirm a conversation match.");
    }
    unref(r);
}

/* ---------- the controller ---------- */

void ui_omfg_command(ui_t *u, const char *complaint) {
    char *t = str_trim(complaint);
    if (!*t) {
        add_notice(u, "info", "Usage: /omfg <complaint>");
    } else if (!u->app->model) {
        add_notice(u, "error", "No active model available for /omfg.");
    } else {
        close_active(u);
        omfg_req_t *r = xcalloc(1, sizeof *r);
        pthread_mutex_init(&r->mu, NULL);
        r->u = u;
        r->refs = 1;
        r->complaint = xstrdup(t);
        r->message = xstrdup("Generating TTSR rule\xe2\x80\xa6");
        r->drafting = true;
        u->omfg = r;
        generate(r, NULL);
        tui_request_render(u->tui);
    }
    free(t);
}

bool ui_omfg_escape(ui_t *u) { return close_active(u); }

void ui_side_requests_dispose(ui_t *u) {
    ui_btw_dispose(u);
    close_active(u);
}

void ui_omfg_free(ui_t *u) {
    close_active(u);
    for (omfg_req_t *r = g_working; r; r = r->next) r->cancel = 1;
    while (g_working) {
        omfg_req_t *r = g_working;
        joined(r);
        unref(r);
    }
}
