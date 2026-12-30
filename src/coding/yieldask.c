/* yieldask.c - see yieldask.h */
#include "coding/yieldask.h"

#include "coding/agents.h"
#include "coding/app.h"
#include "coding/costgate.h"
#include "coding/evalhost.h"
#include "coding/guards.h"
#include "config/model_resolver.h"
#include "config/settings.h"
#include "prompt/template.h"
#include "tools/jobs.h"
#include "tools/tools.h"

#include <ctype.h>

#define JUDGE_TIMEOUT_MS 4000
#define EXTRACT_TIMEOUT_MS 10000
#define EXTRACT_MAX_TOKENS 1024
#define MIN_REPLY_CHARS 8
#define USER_REQUEST_CHARS 800
#define REPLY_CHARS 2400
#define REPLY_HEAD_FRACTION 0.25 /* the go-ahead phrases ("Say the word", "Want me to…?") sit at the end */
#define MAX_FORM_FIELDS 6
#define MAX_RADIO_OPTIONS 6
#define MAX_CHECKBOX_OPTIONS 8
#define MAX_CARDS 5
#define SLUG_CHARS 40
#define SIDE_LABEL_CHARS 24

/* ---------- text ---------- */

static bool istarts(const char *s, const char *prefix) { return !strncasecmp(s, prefix, strlen(prefix)); }

static size_t cp_offset(const char *s, size_t n) { /* byte offset of the n-th code point */
    size_t i = 0;
    while (s[i] && n) {
        i++;
        while (((unsigned char)s[i] & 0xC0) == 0x80) i++;
        n--;
    }
    return i;
}

/* sliceHeadTail: the trimmed text, its middle cut out past `max` characters (owned) */
static char *slice_head_tail(const char *text, size_t max, double head_fraction) {
    static const char MARKER[] = "\n\xe2\x80\xa6[cut]\xe2\x80\xa6\n";
    char *t = str_trim(text);
    size_t n = utf8_strlen(t);
    if (n <= max) return t;
    size_t budget = max - 9, head = (size_t)((double)budget * head_fraction), tail = budget - head; /* the marker's 9 characters */
    char *out = xasprintf("%.*s%s%s", (int)cp_offset(t, head), t, MARKER, t + cp_offset(t, n - tail));
    free(t);
    return out;
}

/* RELAY_REQUEST_RE: a request another agent or a monitor relayed; nobody is there to answer a form */
static bool relayed_request(const char *s) {
    if (istarts(s, "<irc>") || istarts(s, "Note from the ")) return true;
    if (istarts(s, "From")) {
        const char *p = s + 4, *q;
        while (isspace((unsigned char)*p)) p++;
        for (q = p; isalnum((unsigned char)*q) || *q == '_' || *q == '-'; q++) {}
        return p > s + 4 && q > p && *q == ':';
    }
    static const char *const LEVELS[] = {"HIGH", "MEDIUM", "LOW", "CRITICAL"};
    for (size_t i = 0; i < ARRAY_LEN(LEVELS); i++) {
        char *p = xasprintf("**[%s]", LEVELS[i]);
        const char *rest = istarts(s, p) ? s + strlen(p) : NULL;
        free(p);
        if (!rest) continue;
        const char *w = rest;
        while (isspace((unsigned char)*w)) w++;
        if (w > rest && istarts(w, "sentinel")) return true;
    }
    return false;
}

/* ---------- the gate ---------- */

static double prob(const json_t *answers, const char *id) { return json_get_num(json_get_obj(answers, id), "bool", 0); }

bool yieldask_gate(const json_t *answers) {
    const char *kind = json_get_str(json_get_obj(answers, "action_kind"), "choice");
    return prob(answers, "asks_greenlight") >= 0.85 && kind && strcmp(kind, "none") != 0 && strcmp(kind, "commit_ship") != 0 &&
           prob(answers, "end_of_work_wrapup") < 0.5 && prob(answers, "needs_user_prereq") < 0.6;
}

/* the questions of judge/yield-to-ask.json: a true/false rubric is a yes-no question, other criteria a choice (owned) */
static json_t *questions(void) {
    char *raw = prompt_load("coding-agent/prompts/judge/yield-to-ask.json");
    json_t *file = raw ? json_parse_str(raw) : NULL, *qs = json_obj(), *spec;
    const char *id;
    json_obj_foreach(file, i, id, spec) {
        json_t *q = json_obj();
        const json_t *crit = json_get_obj(spec, "criteria");
        json_set_str(q, "type", !crit || (json_get(crit, "true") && json_get(crit, "false")) ? "bool" : "choice");
        json_set_str(q, "instructions", json_get_str(spec, "instructions"));
        if (crit) json_set(q, "criteria", json_clone(crit));
        json_set(qs, id, q);
    }
    json_free(file);
    free(raw);
    return qs;
}

/* ---------- the form ---------- */

static void add_escaped(sb_t *b, const char *s, size_t n) { /* Bun.escapeHTML */
    for (size_t i = 0; i < n; i++) {
        const char *e = s[i] == '&' ? "&amp;" : s[i] == '<' ? "&lt;" : s[i] == '>' ? "&gt;" : s[i] == '"' ? "&quot;" : s[i] == '\'' ? "&#x27;" : NULL;
        if (e) sb_append(b, e);
        else sb_putc(b, s[i]);
    }
}

/* renderInlineHtml: escaped text on one line, `code` spans as <code> */
static void add_inline(sb_t *b, const char *text) {
    char *line = hf_one_line(text);
    const char *p = line;
    for (;;) {
        const char *open = strchr(p, '`'), *close = open ? strchr(open + 1, '`') : NULL;
        if (!close) break;
        if (close == open + 1) { /* an empty pair is text; its second backtick can still open a span */
            add_escaped(b, p, (size_t)(close - p));
            p = close;
            continue;
        }
        add_escaped(b, p, (size_t)(open - p));
        sb_append(b, "<code>");
        add_escaped(b, open + 1, (size_t)(close - open - 1));
        sb_append(b, "</code>");
        p = close + 1;
    }
    add_escaped(b, p, strlen(p));
    free(line);
}

/* sanitizeSlug: a lower-case `[a-z0-9_]` name, unique among `used` (owned by it) */
static const char *slug(const char *raw, const char *fallback, strvec_t *used) {
    sb_t b = SB_INIT;
    for (const char *p = raw; *p; p++) {
        char c = (char)tolower((unsigned char)*p);
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (ok) sb_putc(&b, c);
        else if (!b.len || b.s[b.len - 1] != '_') sb_putc(&b, '_');
    }
    const char *s = sb_cstr(&b);
    while (*s == '_') s++;
    size_t n = strlen(s);
    while (n && s[n - 1] == '_') n--;
    char *base = n ? xstrndup(s, MIN(n, (size_t)SLUG_CHARS)) : xstrdup(fallback), *name = xstrdup(base);
    sb_free(&b);
    for (int suffix = 2; strvec_contains(used, name); suffix++) {
        free(name);
        name = xasprintf("%s_%d", base, suffix);
    }
    free(base);
    strvec_push_own(used, name);
    return used->v[used->n - 1];
}

/* OTHER_OPTION_RE /^other(?:\s*\(.*\))?$/i: the UI adds that option itself */
static bool other_option(const char *s) {
    if (!istarts(s, "other")) return false;
    const char *p = s + 5;
    if (!*p) return true;
    while (isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    return *p == '(' && n > 1 && p[n - 1] == ')';
}

static char *side_label(const json_t *spec, const char *key, const char *def) {
    const char *v = json_get_str(spec, key);
    char *s = hf_one_line(v ? v : "");
    s[cp_offset(s, SIDE_LABEL_CHARS)] = 0;
    if (*s) return s;
    free(s);
    return xstrdup(def);
}

static void add_input(sb_t *b, const char *type, const char *name, const char *value, bool checked, const char *label) {
    sb_appendf(b, "<label><input type=\"%s\" name=\"%s\" value=\"%s\"%s> ", type, name, value, checked ? " checked" : "");
    add_inline(b, label);
    sb_append(b, "</label>");
}

static bool render_deck(const json_t *spec, sb_t *html) {
    strvec_t used = {0}, names = {0}, texts = {0};
    const json_t *card;
    json_arr_foreach(json_get_arr(spec, "cards"), i, card) {
        const char *name = json_get_str(card, "name"), *text = json_get_str(card, "text");
        char *one = name && text ? hf_one_line(text) : NULL;
        if (one && *one && texts.n < MAX_CARDS) {
            char fallback[24];
            snprintf(fallback, sizeof fallback, "item_%zu", texts.n + 1);
            strvec_push(&names, slug(name, fallback, &used));
            strvec_push(&texts, one);
        }
        free(one);
    }
    char *yes = side_label(spec, "yes", "Yes"), *no = side_label(spec, "no", "No");
    if (texts.n == 1) { /* one yes/no question is quicker as two radio options than as a one-card deck */
        sb_append(html, "<form><fieldset><legend>");
        add_inline(html, texts.v[0]);
        sb_append(html, "</legend>");
        add_input(html, "radio", names.v[0], "yes", true, yes);
        add_input(html, "radio", names.v[0], "no", false, no);
        sb_append(html, "</fieldset></form>");
    } else if (texts.n) {
        const char *prompt = json_get_str(spec, "prompt");
        sb_append(html, "<form>");
        if (prompt && prompt[strspn(prompt, " \t\r\n")]) {
            sb_append(html, "<p>");
            add_inline(html, prompt);
            sb_append(html, "</p>");
        }
        sb_append(html, "<booldeck yes=\"");
        add_escaped(html, yes, strlen(yes));
        sb_append(html, "\" no=\"");
        add_escaped(html, no, strlen(no));
        sb_append(html, "\">");
        for (size_t i = 0; i < texts.n; i++) {
            sb_appendf(html, "<card name=\"%s\"><p>", names.v[i]);
            add_inline(html, texts.v[i]);
            sb_append(html, "</p></card>");
        }
        sb_append(html, "</booldeck></form>");
    }
    bool any = texts.n > 0;
    free(yes), free(no);
    strvec_free(&used), strvec_free(&names), strvec_free(&texts);
    return any;
}

static bool render_fields(const json_t *spec, sb_t *html) {
    strvec_t used = {0};
    const json_t *f, *o;
    size_t nf = 0, considered = 0;
    sb_append(html, "<form>");
    json_arr_foreach(json_get_arr(spec, "fields"), i, f) {
        const char *name = json_get_str(f, "name"), *legend = json_get_str(f, "legend");
        char *head = name && legend && json_get_arr(f, "options") ? hf_one_line(legend) : xstrdup("");
        if (!*head || considered++ >= MAX_FORM_FIELDS) {
            free(head);
            continue;
        }
        bool multi = json_get_bool(f, "multi", false), checked_seen = false;
        size_t max = multi ? MAX_CHECKBOX_OPTIONS : MAX_RADIO_OPTIONS, n = 0;
        strvec_t values = {0}, labels = {0};
        VEC(bool) checked = {0};
        json_arr_foreach(json_get_arr(f, "options"), k, o) {
            const char *value = json_get_str(o, "value"), *label = json_get_str(o, "label");
            char *one = value && label ? hf_one_line(label) : xstrdup(""), *raw = str_trim(value ? value : "");
            if (*one && n < max && !other_option(one) && !other_option(raw)) {
                char fallback[24];
                snprintf(fallback, sizeof fallback, "opt_%zu", ++n);
                slug(value, fallback, &values);
                strvec_push(&labels, one);
                bool on = json_get_bool(o, "checked", false) && (multi || !checked_seen);
                checked_seen |= on;
                vec_push(&checked, on);
            }
            free(one), free(raw);
        }
        if (n >= (multi ? 1u : 2u)) {
            char fallback[24];
            snprintf(fallback, sizeof fallback, "q_%zu", ++nf);
            const char *field = slug(name, fallback, &used);
            sb_append(html, "<fieldset><legend>");
            add_inline(html, head);
            sb_append(html, "</legend>");
            for (size_t k = 0; k < n; k++) add_input(html, multi ? "checkbox" : "radio", field, values.v[k], checked.v[k], labels.v[k]);
            sb_append(html, "</fieldset>");
        }
        strvec_free(&values), strvec_free(&labels);
        vec_free(&checked);
        free(head);
    }
    sb_append(html, "</form>");
    strvec_free(&used);
    return nf > 0;
}

char *yieldask_form_html(const char *reply, bool *unusable) {
    *unusable = true;
    /* the object of the reply, whatever fence or remark surrounds it */
    const char *a = reply ? strchr(reply, '{') : NULL, *z = reply ? strrchr(reply, '}') : NULL;
    json_t *spec = a && z > a ? json_parse(a, (size_t)(z - a) + 1, NULL) : NULL;
    const char *kind = json_get_str(spec, "kind");
    sb_t html = SB_INIT;
    bool ok = false;
    if (str_eq(kind, "none")) *unusable = false;
    else if ((str_eq(kind, "booldeck") && json_get_arr(spec, "cards")) || (str_eq(kind, "form") && json_get_arr(spec, "fields"))) {
        *unusable = false;
        ok = str_eq(kind, "form") ? render_fields(spec, &html) : render_deck(spec, &html);
    }
    json_free(spec);
    if (ok) return sb_detach(&html);
    sb_free(&html);
    return NULL;
}

/* ---------- the answer ---------- */

char *yieldask_answer_text(const hf_form_t *form, const json_t *data, const json_t *notes) {
    json_t *all = hf_answers(form, data), *x;
    sb_t b = SB_INIT;
    size_t na = 0, nn = 0;
    json_arr_foreach(all, i, x) {
        char *t = str_trim(json_get_str(x, "answer") ? json_get_str(x, "answer") : "");
        na += *t != 0;
        free(t);
    }
    json_arr_foreach(notes, i, x) {
        char *t = str_trim(json_get_str(x, "text") ? json_get_str(x, "text") : "");
        nn += *t != 0;
        free(t);
    }
    bool bare = na == 1 && nn == 0;
    json_arr_foreach(all, i, x) {
        const char *answer = json_get_str(x, "answer");
        char *t = str_trim(answer ? answer : "");
        if (*t) sb_appendf(&b, "%s%s%s \xe2\x86\x92 %s", b.len ? "\n" : "", bare ? "" : "- ", json_get_str(x, "question"), answer);
        free(t);
    }
    json_arr_foreach(notes, i, x) {
        char *t = str_trim(json_get_str(x, "text") ? json_get_str(x, "text") : "");
        if (*t) {
            char *indented = str_replace(t, "\n", "\n  ");
            sb_appendf(&b, "%s- Note on %s [%s%s]: %s", b.len ? "\n" : "", json_get_str(x, "question"), json_get_str(x, "option"),
                       json_get_bool(x, "unchosen", false) ? " (not chosen)" : "", indented);
            free(indented);
        }
        free(t);
    }
    json_free(all);
    if (b.len) return sb_detach(&b);
    sb_free(&b);
    return NULL;
}

/* ---------- the turn end ---------- */

/* the signal of one step: the run's abort, input the user queued meanwhile, or the step's deadline */
typedef struct {
    app_t *a;
    int64_t deadline; /* 0: none */
    volatile sig_atomic_t flag;
    volatile sig_atomic_t stop;
    pthread_t th;
    bool running;
} step_t;

static bool superseded(app_t *a) { return a->agent->cancel || agent_queued_count(a->agent) > 0; }

static void *step_main(void *p) {
    step_t *s = p;
    while (!s->stop && !s->flag) {
        if (superseded(s->a) || (s->deadline && mono_ms() >= s->deadline)) s->flag = 1;
        else sleep_ms(20);
    }
    return NULL;
}

static void step_begin(step_t *s, app_t *a, int64_t budget_ms) {
    memset(s, 0, sizeof *s);
    s->a = a;
    s->deadline = budget_ms ? mono_ms() + budget_ms : 0;
    s->running = pthread_create(&s->th, NULL, step_main, s) == 0;
}

static void step_end(step_t *s) {
    s->stop = 1;
    if (s->running) pthread_join(s->th, NULL);
}

static bool classify(app_t *a, const char *request, const char *reply) {
    json_t *state = json_obj(), *qs = questions();
    json_set(state, "user_request", json_str_own(slice_head_tail(request, USER_REQUEST_CHARS, 0.5)));
    json_set(state, "assistant_reply", json_str_own(slice_head_tail(reply, REPLY_CHARS, REPLY_HEAD_FRACTION)));
    step_t s;
    double usage[3] = {0};
    char *err = NULL;
    step_begin(&s, a, JUDGE_TIMEOUT_MS);
    json_t *ans = evalhost_judge(a, state, qs, &s.flag, usage, &err);
    step_end(&s);
    costgate_add(a, usage[2]);
    if (!ans) LOGD("yield-to-ask: classification failed: %s", err ? err : "");
    bool yes = ans && yieldask_gate(ans);
    json_free(ans), json_free(state), json_free(qs);
    free(err);
    return yes;
}

/* extractYieldAskForm: the form's HTML from the @smol role's models in turn (owned), NULL when there is none */
static char *extract(app_t *a, const char *request, const char *reply) {
    char *req = slice_head_tail(request, USER_REQUEST_CHARS, 0.5), *rep = slice_head_tail(reply, REPLY_CHARS, REPLY_HEAD_FRACTION);
    json_t *vars = json_obj();
    json_set(vars, "userRequest", json_str_own(req));
    json_set(vars, "assistantReply", json_str_own(rep));
    char *system = prompt_render("coding-agent/prompts/system/yield-to-ask-extract.md", NULL);
    char *user = prompt_render("coding-agent/prompts/system/yield-to-ask-user.md", vars);
    json_free(vars);
    mr_chain_t chain;
    mr_role_chain("smol", NULL, &chain);
    char *html = NULL;
    step_t s;
    step_begin(&s, a, EXTRACT_TIMEOUT_MS);
    bool settled = false;
    for (size_t i = 0; i < chain.n && !settled && !s.flag; i++) {
        const ai_model_t *m = chain.v[i].model;
        if (!m || (settings_bool("models.offline", false) && (!a->model || !str_eq(m->provider, a->model->provider)))) continue;
        char *key = app_api_key_for(m);
        if (!key && !catalog_provider_keyless(m->provider)) continue;
        json_t *sys = json_arr(), *msgs = json_arr();
        json_push_str(sys, system ? system : "");
        json_push(msgs, msg_user_text(user ? user : ""));
        ai_context_t ctx = {.system_prompt = sys, .messages = msgs};
        ai_stream_opts_t o;
        ai_stream_opts_init(&o);
        o.api_key = key;
        o.max_tokens = EXTRACT_MAX_TOKENS;
        ai_effort_t e;
        if (chain.v[i].level && effort_parse(chain.v[i].level, &e) == 0) o.reasoning = model_clamp_effort(m, e);
        o.cancel = &s.flag;
        json_t *r = ai_complete(m, &ctx, &o);
        app_note_side_usage(a, "yield-to-ask:extract", r);
        const char *stop = json_get_str(r, "stopReason");
        if (str_eq(stop, "error") || !r) LOGD("yield-to-ask: smol extraction error model=%s: %s", m->id, json_get_str(r, "errorMessage"));
        else if (!str_eq(stop, "aborted")) {
            char *text = ai_message_text(r);
            bool unusable;
            html = yieldask_form_html(text, &unusable);
            settled = !unusable;
            if (unusable) LOGD("yield-to-ask: smol returned unparseable spec model=%s", m->id);
            free(text);
        }
        json_free(r), json_free(sys), json_free(msgs);
        free(key);
    }
    step_end(&s);
    mr_chain_free(&chain);
    free(system), free(user);
    return html;
}

/* the settled reply's text, NULL unless it is a finished text-only turn long enough to ask something (owned) */
static char *settled_reply(app_t *a) {
    char *out = NULL;
    pthread_mutex_lock(&a->agent->mu);
    size_t n = json_len(a->agent->messages);
    const json_t *last = n ? json_at(a->agent->messages, n - 1) : NULL, *b;
    if (str_eq(json_get_str(last, "role"), "assistant") && str_eq(json_get_str(last, "stopReason"), "stop")) {
        sb_t t = SB_INIT;
        bool calls = false;
        json_arr_foreach(json_get_arr(last, "content"), i, b) {
            const char *type = json_get_str(b, "type");
            calls |= str_eq(type, "toolCall");
            if (str_eq(type, "text")) sb_appendf(&t, "%s%s", t.len ? "\n" : "", json_get_str(b, "text") ? json_get_str(b, "text") : "");
        }
        char *trimmed = str_trim(sb_cstr(&t));
        sb_free(&t);
        if (!calls && utf8_strlen(trimmed) >= MIN_REPLY_CHARS) out = trimmed;
        else free(trimmed);
    }
    pthread_mutex_unlock(&a->agent->mu);
    return out;
}

json_t *yieldask_run(app_t *a) {
    tool_env_t *env = a->env;
    if (a->opts.subagent || !env->can_prompt_user || !env->ui.form || !agent_find_tool(a->agent, "ask") || superseded(a)) return NULL;
    /* something outside the model will resume the run: it only pauses here */
    if (env->jobs && (jobs_running(env->jobs) || jobs_undelivered(env->jobs))) return NULL;
    if (!tools_judge_gate_open("features.yieldToAsk")) return NULL;
    char *reply = settled_reply(a), *raw = reply ? guards_latest_request(a) : NULL, *request = str_trim(raw ? raw : ""), *html = NULL;
    free(raw);
    if (reply && *request && !relayed_request(request) && classify(a, request, reply) && !superseded(a)) html = extract(a, request, reply);
    free(reply), free(request);
    if (!html || superseded(a)) {
        free(html);
        return NULL;
    }
    /* no auto-submit timeout: a form the model never asked for must not approve anything while the user is away */
    bool timed_out = false;
    json_t *notes = NULL, *given = NULL, *msg = NULL;
    char *err = NULL;
    step_t s;
    step_begin(&s, a, 0);
    agents_user_wait(env, true);
    json_t *data = env->ui.form(env->ui.ud, html, 0, &timed_out, &notes, &given, &s.flag, &err);
    agents_user_wait(env, false);
    step_end(&s);
    if (data && !err && !superseded(a)) {
        hf_form_t *form = hf_parse(html);
        char *text = yieldask_answer_text(form, data, notes);
        hf_form_free(form);
        if (text) {
            msg = msg_user_text(text);
            json_set_str(msg, "attribution", "user");
        }
        free(text);
    }
    json_free(data), json_free(notes), json_free(given);
    free(err), free(html);
    return msg;
}
