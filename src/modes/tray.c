/* tray.c - see tray.h. The feed (what the acts do) is in trayfeed.c. */
#include "modes/tray.h"

#include "config/usage.h"
#include "core/fs.h"
#include "tools/jobtext.h"
#include "tui/ansi.h"
#include "ui/cardtext.h"

#include <math.h>

#define CALL_ELAPSED_MS 5000 /* TRAY_CALL_ELAPSED_MIN_MS: a running call then shows how long it runs */
#define TAIL_LIMIT 5         /* TRAY_TAIL_LIMIT */
#define DONE_NAMES 3         /* TRAY_DONE_NAMES */
#define DONE_LIST 50         /* TRAY_DONE_LIST_LIMIT */
#define QUIET_CARDS 48       /* TRAY_QUIET_CARD_LIMIT */
#define SPAN_LIMIT 400       /* TAPE_SPAN_LIMIT */
#define DOT " \xc2\xb7 "

static const char *str(const json_t *o, const char *key) { return json_get_str(o, key) ? json_get_str(o, key) : ""; }
static bool is(const json_t *o, const char *key, const char *value) { return str_eq(json_get_str(o, key), value); }

bool tray_active(const char *status) { return str_eq(status, "queued") || str_eq(status, "running"); }

/* ---------- memory ---------- */

typedef struct {
    int64_t t0, t1; /* t1 0: open */
    const char *state;
    char *label, *tool, *file, *url;
} span_t;

/* one agent between builds */
typedef struct {
    char *id;
    int64_t place;       /* its creation: it never moves within its group; ties keep the order of this list */
    bool timed, live, dismissed, seen;
    int64_t start, acted, duration; /* duration -1: none */
    const char *settled; /* how it ended as first seen: reopening a killed agent does not turn it into a done one */
    /* the Tape: what it did */
    VEC(span_t) spans;
    span_t call; /* the open one; label NULL: none */
    int64_t last_end;
    bool closed;
} mem_t;

struct tray_memory {
    VEC(mem_t *) agents;
    hmap_t by_id;
};

tray_memory_t *tray_memory_new(void) {
    tray_memory_t *m = xcalloc(1, sizeof *m);
    hmap_init(&m->by_id);
    return m;
}

static void span_free(span_t *s) {
    free(s->label), free(s->tool), free(s->file), free(s->url);
    *s = (span_t){0};
}

void tray_memory_free(tray_memory_t *m) {
    if (!m) return;
    for (size_t i = 0; i < m->agents.n; i++) {
        mem_t *a = m->agents.v[i];
        for (size_t k = 0; k < a->spans.n; k++) span_free(&a->spans.v[k]);
        vec_free(&a->spans);
        span_free(&a->call);
        free(a->id);
        free(a);
    }
    vec_free(&m->agents);
    hmap_free(&m->by_id, NULL);
    free(m);
}

static mem_t *recall(tray_memory_t *m, const char *id, int64_t created) {
    mem_t *a = hmap_get(&m->by_id, id);
    if (a) return a;
    a = xcalloc(1, sizeof *a);
    a->id = xstrdup(id);
    a->place = created;
    vec_push(&m->agents, a);
    hmap_put(&m->by_id, id, a);
    return a;
}

void tray_memory_dismiss(tray_memory_t *m, const char *id) {
    mem_t *a = hmap_get(&m->by_id, id);
    if (a) a->dismissed = true;
}

/* ---------- words ---------- */

/* a tool's name as a verb: `ast_grep` -> `Ast grep` */
static char *call_verb(const char *tool) {
    char *words = xstrdup(tool);
    for (char *p = words; *p; p++)
        if (*p == '_') *p = ' ';
    char *v = card_line(words, CARD_SHORT);
    free(words);
    if (*v >= 'a' && *v <= 'z') *v = (char)(*v - 'a' + 'A');
    return v;
}

/* the argument as the run monitor keeps it: one row */
static char *args_row(const json_t *call) {
    const char *args = json_get_str(call, "args");
    if (!args) return NULL;
    char *safe = card_tool_args(args, json_get_str(call, "key")), *row = card_line(safe, CARD_CONTENT);
    free(safe);
    return row;
}

/* what a call acts on: the names of the files a path argument lists, else the argument; owned */
static char *call_subject(const json_t *call) {
    char *row = args_row(call);
    if (!row || !(is(call, "key", "path") || is(call, "key", "file_path"))) return row ? row : xstrdup("");
    strvec_t files = str_split(row, ", ");
    sb_t b = SB_INIT;
    for (size_t i = 0; i < files.n; i++) {
        char *f = files.v[i];
        size_t n = strlen(f);
        while (n > 1 && f[n - 1] == '/') f[--n] = 0;
        const char *base = path_basename(f);
        sb_appendf(&b, "%s%s", i ? ", " : "", *base ? base : f);
    }
    strvec_free(&files);
    free(row);
    char *r = card_flat(sb_cstr(&b), CARD_CONTENT);
    sb_free(&b);
    return r;
}

/* the call a card names, into its face; `done`: with what it changed */
static void set_call(json_t *face, const json_t *call, bool done) {
    json_set(face, "tool", json_str_own(call_verb(str(call, "tool"))));
    json_set(face, "text", json_str_own(call_subject(call)));
    json_set_int(face, "added", done ? json_get_int(call, "added", 0) : 0);
    json_set_int(face, "removed", done ? json_get_int(call, "removed", 0) : 0);
    json_set_bool(face, "callFailed", done && json_get_bool(call, "isError", false));
}

static void set_plain(json_t *face, char *text) {
    json_set_str(face, "tool", "");
    json_set(face, "text", json_str_own(text));
    json_set_int(face, "added", 0);
    json_set_int(face, "removed", 0);
    json_set_bool(face, "callFailed", false);
}

char *tray_doing_text(const json_t *face) {
    const char *tool = str(face, "tool"), *text = str(face, "text");
    int64_t added = json_get_int(face, "added", 0), removed = json_get_int(face, "removed", 0);
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s%s%s", tool, *tool && *text ? " " : "", text);
    if (json_get_bool(face, "callFailed", false)) sb_append(&b, " failed");
    else {
        if (added) sb_appendf(&b, " +%lld", (long long)added);
        if (removed) sb_appendf(&b, " \xe2\x88\x92%lld", (long long)removed);
    }
    return sb_detach(&b);
}

/* what it was asked, else "" */
static char *task_line(const json_t *a) { return card_plain_line(str(a, "task")); }

/* what a finished agent last said, else its summary, else what it was asked */
static char *outcome_line(const json_t *a) {
    char *said = card_plain_lines(json_get_arr(a, "said"));
    if (!*said && !json_get(a, "run")) {
        free(said);
        said = card_plain_line(str(a, "activity"));
    }
    if (*said) return said;
    free(said);
    return task_line(a);
}

/* why its run failed, as one line; "" when nothing says */
static char *failure_line(const json_t *a) {
    const char *p = str(a, "error");
    for (;;) { /* firstLine: the first one that is not blank */
        size_t n = strcspn(p, "\n");
        char *line = xstrndup(p, n), *text = card_line(line, CARD_CONTENT);
        free(line);
        if (*text || !p[n]) return text;
        free(text);
        p += n + 1;
    }
}

static char *model_text(const char *id, const char *level) {
    bool shown = level && *level && !str_eq(level, "off") && !str_eq(level, "inherit");
    char *t = shown ? xasprintf("%s" DOT "%s", id, level) : xstrdup(id), *r = card_line(t, CARD_TITLE);
    free(t);
    return r;
}

/* the model that produced its work */
static char *served_model(const json_t *a) {
    if (json_get(a, "runModel")) return model_text(str(a, "runModel"), json_get_str(a, "runLevel"));
    return json_get(a, "model") ? model_text(str(a, "model"), json_get_str(a, "level")) : xstrdup("");
}

/* the one a live session runs on now, so that a switch shows at once */
static char *current_model(const json_t *a) {
    return json_get(a, "model") ? model_text(str(a, "model"), json_get_str(a, "level")) : served_model(a);
}

/* `22%` of the context, else `12K tok`, else "" */
static char *context_stats(const json_t *a) {
    int64_t used = json_get_int(a, "contextTokens", 0), window = json_get_int(a, "contextWindow", 0), tokens = json_get_int(a, "tokens", 0);
    if (used > 0 && window > 0) return xasprintf("%lld%%", (long long)floor((double)used / (double)window * 100 + 0.5));
    if (tokens <= 0) return xstrdup("");
    char *n = fmt_number((double)tokens, -1), *r = xasprintf("%s tok", n);
    free(n);
    return r;
}

static char *tools_text(int64_t n) { return xasprintf("%lld tool%s", (long long)n, n == 1 ? "" : "s"); }

/* the parts that are not empty, joined; takes them */
static char *joined(const char *sep, char *const *parts, size_t n) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (parts[i] && *parts[i]) sb_appendf(&b, "%s%s", b.len ? sep : "", parts[i]);
        free(parts[i]);
    }
    return sb_detach(&b);
}

/* ---------- states ---------- */

static bool runs(const json_t *a) { return is(a, "status", "running"); }
static bool run_active(const json_t *a) { return is(a, "run", "active"); }
/* waits inside a call on its own agents or jobs (isWaitingOnOwnWork) */
static bool waits(const json_t *a) {
    return run_active(a) && !json_get_bool(a, "queued", false) && is(json_get_obj(json_get_obj(a, "calls"), "current"), "tool", "wait");
}

/* The state its run and the registry add up to; NULL: no run is known. The registry also hears agents a message woke. */
static const char *agent_status(const json_t *a) {
    if (runs(a) || run_active(a)) return run_active(a) && json_get_bool(a, "queued", false) ? "queued" : "running";
    const char *run = json_get_str(a, "run");
    return !run ? NULL : str_eq(run, "completed") ? "done" : str_eq(run, "failed") ? "failed" : "stopped";
}

/* how a finished one ended, as first seen */
static const char *finished_status(mem_t *m, const json_t *a) {
    if (m->settled) return m->settled;
    m->settled = is(a, "run", "failed") || is(a, "job", "failed") ? "failed" : is(a, "run", "aborted") || is(a, "status", "aborted") ? "stopped" : "done";
    return m->settled;
}

/* its result reached its parent, or no background job ran it; a cancelled job delivers nothing */
static bool result_reached(const json_t *a) {
    if (!json_get(a, "job")) return true;
    if (is(a, "job", "running")) return false;
    return is(a, "job", "cancelled") || json_get_bool(a, "consumed", false);
}

/* its run clock, and `acted`, which moves only when a later call starts or it settles */
static void remember(mem_t *m, const char *status, const json_t *a, int64_t now) {
    bool live = tray_active(status), active = run_active(a);
    int64_t took = json_get(a, "run") ? json_get_int(a, "durationMs", 0) : -1, last = json_get(a, "run") ? json_get_int(a, "lastActivity", now) : now;
    int64_t run_start = active ? now - took : now;
    const json_t *current = active ? json_get_obj(json_get_obj(a, "calls"), "current") : NULL;
    int64_t call = json_get_int(current, "startMs", 0);
    if (!m->timed) {
        m->timed = true;
        m->live = live;
        m->start = live ? run_start : last - MAX(took, 0);
        m->acted = live ? (call ? call : m->start) : last;
        m->duration = live ? -1 : took >= 0 ? took : MAX((int64_t)0, last - m->start);
    } else if (live && !m->live) {
        m->live = true;
        m->start = run_start;
        m->duration = -1;
    } else if (!live && m->live) {
        m->live = false;
        m->acted = MAX(m->acted, last);
        m->duration = took >= 0 ? took : MAX((int64_t)0, last - m->start);
    }
    if (live && call > m->acted) m->acted = call;
}

/* ---------- the Tape's history ---------- */

static void close_span(mem_t *m, span_t s) {
    if (m->spans.n == SPAN_LIMIT) {
        span_free(&m->spans.v[0]);
        memmove(&m->spans.v[0], &m->spans.v[1], --m->spans.n * sizeof s);
    }
    vec_push(&m->spans, s);
}

/* a call as a span: `Edit dialog.css`, and what it opens (the first file a path argument names, or a URL) */
static span_t call_span(const json_t *call, int64_t t0) {
    char *verb = call_verb(str(call, "tool")), *subject = call_subject(call), *args = args_row(call);
    span_t s = {.t0 = t0, .state = "run", .label = xasprintf("%s%s%s", verb, *subject ? " " : "", subject), .tool = xstrdup(str(call, "tool"))};
    if (args && (is(call, "key", "path") || is(call, "key", "file_path"))) {
        char *comma = strstr(args, ", ");
        if (comma) *comma = 0;
        s.file = *args ? xstrdup(args) : NULL;
    } else if (args && is(call, "key", "url") && (str_starts(args, "http://") || str_starts(args, "https://"))) s.url = xstrdup(args);
    free(verb), free(subject), free(args);
    return s;
}

/* each call from when it started (one seen only once it ended: from the end of the one before) to when it ended, then the result */
static void record(mem_t *m, const char *status, const json_t *a, int64_t start, int64_t duration, int64_t now, const char *why) {
    const json_t *calls = json_get_obj(a, "calls"), *recent = json_get_arr(calls, "recent"), *current = run_active(a) ? json_get_obj(calls, "current") : NULL;
    for (size_t i = json_len(recent); i-- > 0;) { /* newest first there */
        const json_t *call = json_at(recent, i);
        int64_t end = json_get_int(call, "endMs", 0);
        if (end <= m->last_end) continue;
        span_t s;
        if (m->call.label && str_eq(m->call.tool, str(call, "tool")) && m->call.t0 <= end) {
            s = m->call;
            m->call = (span_t){0};
        } else s = call_span(call, MIN(end, MAX(m->last_end, start)));
        s.t1 = end;
        s.state = json_get_bool(call, "isError", false) ? "err" : "ok";
        close_span(m, s);
        m->last_end = end;
    }
    int64_t began = json_get_int(current, "startMs", 0);
    if (began && !(m->call.label && m->call.t0 == began && str_eq(m->call.tool, str(current, "tool")))) {
        if (m->call.label) { /* it left that call without its end being seen */
            m->call.t1 = began;
            m->call.state = "ok";
            close_span(m, m->call);
            m->last_end = MAX(m->last_end, began);
        }
        m->call = call_span(current, began);
    }
    if (tray_active(status)) {
        m->closed = false;
        return;
    }
    if (m->closed) return;
    m->closed = true;
    bool failed = str_eq(status, "failed");
    int64_t end = duration >= 0 ? start + duration : now;
    if (m->call.label) {
        m->call.t1 = end;
        m->call.state = failed ? "err" : "ok";
        close_span(m, m->call);
        m->call = (span_t){0};
    }
    span_t s = {.t0 = MIN(end, MAX(m->last_end, start)), .t1 = end, .state = failed ? "err" : "ok"};
    if (failed) s.label = *why ? xasprintf("Failed: %s", why) : xstrdup("Failed");
    else if (str_eq(status, "done")) {
        char *said = outcome_line(a);
        s.label = *said ? xasprintf("Done: %s", said) : xstrdup("Done");
        free(said);
    } else s.label = xstrdup("Stopped");
    close_span(m, s);
    m->last_end = end;
}

/* ---------- faces ---------- */

/* the title is the id it was spawned under; its type says more unless it is the same word */
static char *agent_title(const json_t *a) { return card_line(str(a, "id"), CARD_TITLE); }

static char *agent_type(const json_t *a, const char *title) {
    char *type = card_line(str(a, "type"), CARD_SHORT);
    if (!strcmp(type, title)) *type = 0;
    return type;
}

/* the closer look adds operations to list, or a task other than what the card says */
static bool has_look(const json_t *a, const char *text) {
    const json_t *calls = json_get_obj(a, "calls");
    if (json_len(json_get_arr(calls, "recent")) || (run_active(a) && (json_get(calls, "current") || json_get(calls, "writing")))) return true;
    char *task = task_line(a);
    bool look = *task && strcmp(task, text) != 0;
    free(task);
    return look;
}

static json_t *new_face(const json_t *a, const char *status, char *why) {
    json_t *f = json_obj();
    json_set_str(f, "item", "agent");
    json_set(f, "key", json_str_own(xasprintf("agent:%s", str(a, "id"))));
    json_set_str(f, "ref", str(a, "id"));
    json_set(f, "name", json_str_own(agent_title(a)));
    json_set_str(f, "status", status);
    json_set(f, "why", json_str_own(why));
    return f;
}

/* the parts both kinds of agent cards end with; `tools` -1: unknown. Takes `model` and `stats`. */
static void finish_face(json_t *f, const json_t *a, const char *state, int64_t tools, char *model, char *stats, int64_t start, int64_t duration) {
    const char *status = json_get_str(f, "status"), *name = json_get_str(f, "name");
    char *type = agent_type(a, name);
    char *const aria[] = {xstrdup(name), xstrdup(type), xstrdup(state), tray_doing_text(f), tools >= 0 ? tools_text(tools) : NULL};
    json_set(f, "aria", json_str_own(joined(", ", aria, ARRAY_LEN(aria))));
    json_set_int(f, "unread", json_get_int(a, "unread", 0));
    json_set(f, "type", json_str_own(type));
    json_set(f, "model", json_str_own(model));
    if (tools >= 0) json_set_int(f, "tools", tools);
    json_set(f, "stats", json_str_own(stats));
    json_set_int(f, "start", start);
    if (duration >= 0) json_set_int(f, "duration", duration);
    json_set_bool(f, "openable", json_get_bool(a, "openable", false));
    json_set_bool(f, "switchModel", strcmp(status, "stopped") != 0 && json_get_bool(a, "live", false) && !is(a, "status", "aborted"));
    json_set_bool(f, "look", has_look(a, str(f, "text")));
}

/* the card of an agent under way, or settled with a result nobody read yet; NULL: it gets none of that kind */
static json_t *agent_face(mem_t *m, const json_t *a, int64_t now) {
    const char *status = agent_status(a);
    if (!status) return NULL;
    remember(m, status, a, now);
    char *why = !strcmp(status, "failed") ? failure_line(a) : xstrdup("");
    record(m, status, a, m->start, m->duration, now, why);
    bool live = tray_active(status);
    if (live) {
        m->dismissed = false;
        m->settled = NULL;
    } else if (m->dismissed || result_reached(a)) {
        free(why);
        return NULL;
    }
    json_t *f = new_face(a, status, why);
    const json_t *calls = json_get_obj(a, "calls");
    if (!strcmp(status, "queued")) set_plain(f, xstrdup("Queued"));
    else if (!strcmp(status, "running")) { /* of a woken agent only the registry's gist is current */
        const json_t *call = !run_active(a) ? NULL : json_get(calls, "current") ? json_get_obj(calls, "current") : json_get_obj(calls, "writing");
        const json_t *last = run_active(a) ? json_at(json_get_arr(calls, "recent"), 0) : NULL;
        if (call || last) set_call(f, call ? call : last, !call);
        else set_plain(f, json_get(a, "activity") ? card_line(str(a, "activity"), CARD_CONTENT) : xstrdup("Thinking"));
    } else if (!strcmp(status, "done")) {
        char *said = outcome_line(a);
        if (*said) set_plain(f, said);
        else free(said), set_plain(f, xstrdup("Done"));
    } else set_plain(f, xstrdup(!strcmp(status, "stopped") ? "Stopped" : *why ? why : "Failed"));
    json_set_int(f, "acted", m->acted);
    bool waiting = !strcmp(status, "running") && waits(a);
    json_set_bool(f, "waiting", waiting);
    finish_face(f, a, waiting ? "waiting" : status, json_get(a, "run") ? json_get_int(a, "tools", 0) : -1, live ? current_model(a) : served_model(a),
                context_stats(a), m->start, m->duration);
    return f;
}

/* a finished agent's own card in a quiet tray: what is not known is left out */
static json_t *finished_face(mem_t *m, const json_t *a, int64_t now) {
    const char *status = finished_status(m, a);
    bool failed = !strcmp(status, "failed");
    char *why = failed ? failure_line(a) : xstrdup("");
    int64_t took = json_get_int(a, "durationMs", 0), tools = json_get_int(a, "tools", 0), acted = json_get_int(a, "lastActivity", 0);
    double cost = json_get_num(a, "cost", 0);
    record(m, status, a, acted - took, took, now, why);
    json_t *f = new_face(a, status, why);
    set_plain(f, failed ? xstrdup(*why ? why : "Failed") : outcome_line(a));
    json_set_int(f, "acted", acted);
    json_set_bool(f, "waiting", false);
    char *const stats[] = {context_stats(a), cost > 0 ? usage_fmt_cost(cost) : NULL};
    finish_face(f, a, status, tools ? tools : -1, served_model(a), joined(DOT, stats, 2), acted - took, took ? took : -1);
    return f;
}

static json_t *done_entry(mem_t *m, const json_t *a) {
    int64_t took = json_get_int(a, "durationMs", 0), tools = json_get_int(a, "tools", 0);
    double cost = json_get_num(a, "cost", 0);
    json_t *e = json_obj();
    json_set_str(e, "id", str(a, "id"));
    json_set(e, "name", json_str_own(agent_title(a)));
    json_set_str(e, "status", finished_status(m, a));
    char *const meta[] = {served_model(a), took > 0 ? fmt_duration((double)took) : NULL, tools > 0 ? tools_text(tools) : NULL,
                          cost > 0 ? usage_fmt_cost(cost) : NULL};
    json_set(e, "meta", json_str_own(joined(DOT, meta, ARRAY_LEN(meta))));
    json_set(e, "line", json_str_own(outcome_line(a)));
    json_set_bool(e, "openable", json_get_bool(a, "openable", false));
    return e;
}

/* ---------- the build ---------- */

typedef struct {
    mem_t *m;
    const json_t *a;
    json_t *face;
    size_t seq;
} row_t;

static int by_place(const void *x, const void *y) {
    const row_t *a = x, *b = y;
    if (a->m->place != b->m->place) return a->m->place < b->m->place ? -1 : 1;
    return a->seq < b->seq ? -1 : a->seq > b->seq;
}

/* failed, live, done, stopped */
static int urgency(const char *status) { return !strcmp(status, "failed") ? 0 : tray_active(status) ? 1 : !strcmp(status, "done") ? 2 : 3; }

/* the card for finished agents without one: `done[0..n)` in their places, listed newest first */
static json_t *done_face(const row_t *done, size_t n, bool more) {
    json_t *f = json_obj(), *entries = json_arr();
    sb_t names = SB_INIT;
    for (size_t i = 0; i < n && i < DONE_LIST; i++) {
        const row_t *r = &done[n - 1 - i];
        json_push(entries, done_entry(r->m, r->a));
        if (i < DONE_NAMES) sb_appendf(&names, "%s%s", i ? ", " : "", json_get_str(json_at(entries, i), "name"));
    }
    if (n > DONE_NAMES) sb_appendf(&names, " +%zu", n - DONE_NAMES);
    char *name = xasprintf("%zu %sdone", n, more ? "more " : "");
    json_set_str(f, "item", "done");
    json_set_str(f, "key", "done");
    json_set_str(f, "ref", "done");
    json_set_str(f, "status", "done");
    json_set(f, "aria", json_str_own(xasprintf("%s, finished and delivered, %s", name, sb_cstr(&names))));
    json_set(f, "name", json_str_own(name));
    json_set_int(f, "count", (int64_t)n);
    json_set(f, "names", json_str_own(sb_detach(&names)));
    json_set(f, "entries", entries);
    json_set_bool(f, "look", true);
    return f;
}

json_t *tray_items(tray_memory_t *mem, const json_t *fleet, bool show_agents, int64_t now, bool *quiet) {
    json_t *items = json_arr();
    const json_t *a;
    size_t n = show_agents ? json_len(fleet) : 0, rest = 0, finished = 0, shown = 0;
    *quiet = true;
    row_t *rows = xcalloc(n + 1, sizeof *rows), *done = xcalloc(n + 1, sizeof *done);
    for (size_t i = 0; i < mem->agents.n; i++) mem->agents.v[i]->seen = false;
    json_arr_foreach(fleet, i, a) {
        if (i >= n) break;
        mem_t *m = recall(mem, str(a, "id"), json_get_int(a, "createdAt", now));
        m->seen = true;
        rows[i] = (row_t){m, a, agent_face(m, a, now), i};
        const char *status = json_get_str(rows[i].face, "status");
        if (status && (tray_active(status) || !strcmp(status, "failed"))) *quiet = false;
    }
    for (size_t i = 0; i < mem->agents.n; i++) mem->agents.v[i]->timed &= mem->agents.v[i]->seen; /* a gone agent's clock is forgotten */
    qsort(rows, n, sizeof *rows, by_place);
    if (*quiet) { /* the newest finished ones have cards of their own, the earlier and the dismissed ones go to the done card */
        for (size_t i = 0; i < n; i++) shown += !rows[i].m->dismissed;
        for (size_t i = 0; i < n; i++) {
            json_free(rows[i].face);
            rows[i].face = NULL;
            if (!rows[i].m->dismissed && shown - finished++ <= QUIET_CARDS) rows[i].face = finished_face(rows[i].m, rows[i].a, now);
            else done[rest++] = rows[i];
        }
    } else
        for (size_t i = 0; i < n; i++)
            if (!rows[i].face && !runs(rows[i].a)) done[rest++] = rows[i];
    for (int group = 0; group < 4; group++)
        for (size_t i = 0; i < n; i++) {
            row_t *r = &rows[group == 1 ? n - 1 - i : i]; /* a new agent leads the live ones */
            if (r->face && urgency(json_get_str(r->face, "status")) == group) json_push(items, r->face);
        }
    if (rest) json_push(items, done_face(done, rest, *quiet));
    free(rows);
    free(done);
    return items;
}

/* ---------- the closer look ---------- */

/* a call in the list: its own intent, else its argument */
static json_t *tail_row(const json_t *call, const char *state, int64_t age) {
    json_t *e = json_obj();
    char *text;
    if (json_get(call, "intent")) {
        char *label = tool_intent_label(str(call, "intent"));
        text = card_line(label, CARD_CONTENT);
        free(label);
    } else if (!(text = args_row(call))) text = xstrdup("");
    json_set(e, "tool", json_str_own(card_line(str(call, "tool"), CARD_SHORT)));
    json_set(e, "text", json_str_own(text));
    json_set_str(e, "state", state);
    if (age > CALL_ELAPSED_MS) json_set_int(e, "age", age);
    return e;
}

json_t *tray_agent_detail(const json_t *a, int64_t now) {
    json_t *d = json_obj(), *tail = json_arr();
    const json_t *calls = json_get_obj(a, "calls"), *recent = json_get_arr(calls, "recent");
    const json_t *current = run_active(a) ? json_get_obj(calls, "current") : NULL, *writing = run_active(a) && !current ? json_get_obj(calls, "writing") : NULL;
    for (size_t i = MIN(json_len(recent), (size_t)(TAIL_LIMIT - (current || writing))); i-- > 0;) {
        const json_t *call = json_at(recent, i);
        json_push(tail, tail_row(call, json_get_bool(call, "isError", false) ? "err" : "ok", 0));
    }
    if (current) json_push(tail, tail_row(current, "run", now - json_get_int(current, "startMs", now)));
    if (writing) json_push(tail, tail_row(writing, "run", 0));
    json_set(d, "task", json_str_own(task_line(a)));
    json_set(d, "tail", tail);
    return d;
}

/* ---------- the Tape ---------- */

static json_t *span_json(const span_t *s) {
    json_t *o = json_obj();
    json_set_int(o, "t0", s->t0);
    if (s->t1) json_set_int(o, "t1", s->t1);
    json_set_str(o, "state", s->state);
    json_set_str(o, "label", s->label);
    if (s->tool) json_set_str(o, "tool", s->tool);
    if (s->file || s->url) {
        json_t *t = json_obj();
        json_set_str(t, "kind", s->file ? "file" : "url");
        json_set_str(t, "value", s->file ? s->file : s->url);
        json_set(o, "target", t);
    }
    return o;
}

static json_t *lane(const char *ref, const char *name, const char *kind, const char *status, char *meta, json_t *spans) {
    json_t *l = json_obj();
    json_set_str(l, "ref", ref);
    json_set_str(l, "name", name);
    json_set_str(l, "kind", kind);
    json_set_str(l, "status", status);
    json_set(l, "meta", json_str_own(meta));
    json_set(l, "spans", spans);
    return l;
}

static int span_order(const void *a, const void *b) {
    int64_t x = json_get_int(*(const json_t *const *)a, "t0", 0), y = json_get_int(*(const json_t *const *)b, "t0", 0);
    return x < y ? -1 : x > y;
}

static json_t *agent_spans(const tray_memory_t *mem, const char *id, int64_t *start) {
    json_t *spans = json_arr();
    const mem_t *m = hmap_get(&mem->by_id, id);
    for (size_t i = 0; m && i < m->spans.n; i++) json_push(spans, span_json(&m->spans.v[i]));
    if (m && m->call.label) json_push(spans, span_json(&m->call));
    if (!json_len(spans)) return spans;
    xqsort(spans->u.arr.items, spans->u.arr.n, sizeof *spans->u.arr.items, span_order);
    *start = MIN(*start, json_get_int(json_at(spans, 0), "t0", *start));
    return spans;
}

static const char *job_status(const json_t *j) {
    return is(j, "status", "running") ? "running" : is(j, "status", "completed") ? "done" : is(j, "status", "failed") ? "failed" : "stopped";
}

/* a job's lifetime as one span; it stays until its result reached its owner */
static json_t *job_lane(const json_t *j, int64_t now) {
    const char *status = job_status(j);
    char *label = job_display_label(json_get_str(j, "intent"), str(j, "label")), *name = card_line(label, CARD_TITLE);
    char *command = card_line(str(j, "command"), CARD_LINE), *why = NULL;
    if (!strcmp(status, "failed")) {
        json_t *e = json_obj();
        json_set_str(e, "error", str(j, "error"));
        why = failure_line(e);
        json_free(e);
    }
    const char *what = *command ? command : name;
    span_t s = {.t0 = json_get_int(j, "startedAt", now), .state = !strcmp(status, "failed") ? "err" : tray_active(status) ? "run" : "ok"};
    s.label = why && *why ? xasprintf("%s: %s", what, why) : xstrdup(what);
    if (!tray_active(status)) s.t1 = MAX(s.t0, json_get_int(j, "endedAt", now));
    json_t *spans = json_arr();
    json_push(spans, span_json(&s));
    json_t *l = lane(str(j, "id"), name, "job", status, xasprintf("%s" DOT "%s", str(j, "id"), str(j, "type")), spans);
    span_free(&s);
    free(label), free(name), free(command), free(why);
    return l;
}

static int job_order(const void *a, const void *b) {
    int64_t x = json_get_int(*(const json_t *const *)a, "startedAt", 0), y = json_get_int(*(const json_t *const *)b, "startedAt", 0);
    return x < y ? -1 : x > y;
}

json_t *tray_tape(tray_memory_t *mem, const json_t *fleet, const json_t *jobs, const json_t *items, int64_t now) {
    int64_t start = now;
    json_t *lanes = json_arr(), *live = json_arr(), *old = json_arr();
    const json_t *item, *e, *a;
    json_arr_foreach(items, i, item) {
        json_arr_foreach(json_get_arr(item, "entries"), k, e) /* the done card's */
            json_push(old, lane(str(e, "id"), str(e, "name"), "agent", str(e, "status"), xstrdup(str(e, "meta")), agent_spans(mem, str(e, "id"), &start)));
        if (!is(item, "item", "agent")) continue;
        double cost = 0;
        json_arr_foreach(fleet, k, a) if (is(a, "id", str(item, "ref"))) cost = json_get_num(a, "cost", 0);
        int64_t began = json_get_int(item, "start", now), took = json_get_int(item, "duration", now - began);
        start = MIN(start, began);
        char *const meta[] = {took > 0 ? fmt_duration((double)took) : NULL, cost > 0 ? usage_fmt_cost(cost) : NULL};
        json_push(live, lane(str(item, "ref"), str(item, "name"), "agent", str(item, "status"), joined(DOT, meta, 2), agent_spans(mem, str(item, "ref"), &start)));
    }
    size_t n = 0;
    const json_t **by_start = xcalloc(json_len(jobs) + 1, sizeof *by_start), *j;
    json_arr_foreach(jobs, i, j) {
        if (json_get(j, "agentId") || !(is(j, "status", "running") || (!is(j, "status", "cancelled") && !json_get_bool(j, "consumed", false)))) continue;
        by_start[n++] = j;
    }
    xqsort(by_start, n, sizeof *by_start, job_order);
    for (size_t i = 0; i < n; i++) {
        start = MIN(start, json_get_int(by_start[i], "startedAt", now));
        json_push(live, job_lane(by_start[i], now));
    }
    free(by_start);
    for (int group = 0; group < 4; group++)
        json_arr_foreach(live, i, e) if (urgency(str(e, "status")) == group) json_push(lanes, json_ref((json_t *)e));
    json_arr_foreach(old, i, e) json_push(lanes, json_ref((json_t *)e));
    json_free(live);
    json_free(old);
    json_t *t = json_obj();
    json_set_int(t, "start", start);
    json_set_int(t, "now", now);
    json_set(t, "lanes", lanes);
    return t;
}

/* ---------- the main agent ---------- */

/* `task` call `id` runs an agent inline: the call returns only when that agent does */
static bool runs_inline(const json_t *fleet, const char *id) {
    const json_t *a;
    json_arr_foreach(fleet, i, a) if (run_active(a) && !json_get(a, "jobId") && is(a, "parentToolCallId", id)) return true;
    return false;
}

const char *tray_main_state(const tray_main_t *m, const json_t *fleet) {
    if (!m->looping) return "idle";
    if (!m->ids.n) return m->still_waiting ? "waiting" : "working";
    for (size_t i = 0; i < m->ids.n; i++)
        if (strcmp(m->tools.v[i], "wait") != 0 && !(!strcmp(m->tools.v[i], "task") && runs_inline(fleet, m->ids.v[i]))) return "working";
    return "waiting";
}

bool tray_main_event(tray_main_t *m, agent_event_type_t type, const char *id, const char *tool, const json_t *fleet) {
    switch (type) {
    case AGENT_EV_AGENT_START:
        m->looping = true;
        m->still_waiting = false;
        return true;
    case AGENT_EV_AGENT_END:
        m->looping = m->still_waiting = false;
        strvec_free(&m->ids);
        strvec_free(&m->tools);
        return true;
    case AGENT_EV_TOOL_START:
        if (!str_eq(tool, "wait")) m->still_waiting = false;
        strvec_push(&m->ids, id ? id : "");
        strvec_push(&m->tools, tool ? tool : "");
        return true;
    case AGENT_EV_TOOL_END:
        for (size_t i = 0; i < m->ids.n; i++) {
            if (!str_eq(m->ids.v[i], id)) continue;
            bool waiting = !strcmp(tray_main_state(m, fleet), "waiting");
            free(m->ids.v[i]), free(m->tools.v[i]);
            memmove(&m->ids.v[i], &m->ids.v[i + 1], (--m->ids.n - i) * sizeof *m->ids.v);
            memmove(&m->tools.v[i], &m->tools.v[i + 1], (--m->tools.n - i) * sizeof *m->tools.v);
            if (!m->ids.n) m->still_waiting = waiting;
            return true;
        }
        return false;
    default: return false;
    }
}
