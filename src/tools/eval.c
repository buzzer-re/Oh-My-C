/* eval tool: persistent Python kernel (assets/eval_kernel.py) with a host bridge for tool calls and the
 * session helpers (completion/judge/judge_batch/budget/output; see coding/evalhost.h).
 *
 * Kernel <-> host channel: newline-delimited JSON over the kernel's private duplicates of its original stdin/stdout
 * pipes. At startup the kernel points fd 0 at /dev/null and fd 1 at fd 2 (the stderr pipe), so stray writes from C
 * extensions, os.system or subprocesses can never corrupt the framing; the host reads that pipe as raw cell output.
 *   kernel -> host  {type:"ready"} | {type:"call",id,name,args} | {type:"cancel",id} | {type:"result",id,stdout,error,images}
 *   host -> kernel  {type:"exec",id,code} | {type:"reply",id,ok,value|error} | {type:"interrupt",id}
 * A host reader thread owns the read side; every bridge call runs on its own worker thread so concurrent helper calls
 * (asyncio.gather over judge(), background threads) never block each other. Interrupts (timeout, abort) send SIGINT
 * and cancel the cell's in-flight calls; a kernel that does not answer within 5 s is killed. Waits on helpers
 * (wait(), judge(), drain(), and every session tool but an MCP one) pause the cell deadline, which restarts when the call
 * returns. */
#define _GNU_SOURCE
#include "tools.h"
#include "jobs.h"
#include "artifacts.h"
#include "outsink.h"
#include "shell.h"

#include "config/settings.h"
#include "core/embed.h"
#include "core/fs.h"
#include "core/proc.h"
#include "prompt/template.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define INTERRUPT_ESCALATION_MS 5000
#define STARTUP_TIMEOUT_MS 15000
#define RAW_CAP (1u << 20)
#define LINE_CAP ((size_t)256 << 20)

typedef struct bcall bcall_t;
typedef struct eval_state eval_state_t;

/* write side of the channel + in-flight bridge calls; shared (refcounted) with worker threads */
typedef struct {
    pthread_mutex_t mu; /* calls, pausing, refs */
    pthread_cond_t cv;
    pthread_mutex_t wmu; /* writes */
    int fd;
    bool closed;
    int refs;
    bcall_t *calls;
    int pausing;
} chan_t;

struct bcall {
    bcall_t *next;
    int64_t id, cell;
    char *name;
    json_t *args;
    volatile sig_atomic_t cancel;
    bool pauses;
    chan_t *ch;
    eval_state_t *st;
    char *tool_call_id;
};

typedef struct {
    child_t child;
    chan_t *ch;
    pthread_t reader;
    bool reader_started;
    volatile sig_atomic_t stop;
    sb_t rbuf; /* reader-private */
    /* guarded by ch->mu */
    int64_t cell_id;
    bool cell_active, ready, eof;
    json_t *result;
    sb_t raw;
    bool raw_truncated;
    sb_t err_tail; /* STDERR_TAIL_CHARS: the end of what the runner wrote to stderr, to say why it stopped */
    eval_state_t *st;
} kernel_t;

struct eval_state {
    tool_env_t *env;
    agent_tool_t *self;
    pthread_mutex_t mu; /* one cell at a time */
    kernel_t *k;
    /* session keys a kernel served a cell for: a later cell of one without a live kernel reports the loss, also after the
     * session was released and switched back to; only an explicit reset forgets it (omp 3967d6bcc6) */
    strvec_t served;
    char *python;
    /* session context for bridged tool calls (set per cell, read by workers) */
    pthread_mutex_t cmu;
    agent_t *agent;
    void *app;
    char *tool_call_id;
    strvec_t bash_jobs; /* bash jobs the cell's tool calls left running */
    /* outstanding worker threads */
    int workers;
    pthread_cond_t wcv;
    json_t *tool_names;
    /* the `sh` helper's persistent shell, apart from the bash tool's (eval/shell-bridge.ts sessionKey `eval:<id>`) */
    pthread_mutex_t shmu;
    shell_t *sh;
};

static int64_t g_cell_serial;

/* ---------- channel ---------- */

static chan_t *chan_new(int fd) {
    chan_t *c = xcalloc(1, sizeof(*c));
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    pthread_mutex_init(&c->wmu, NULL);
    c->fd = fd;
    c->refs = 1;
    return c;
}

static chan_t *chan_ref(chan_t *c) {
    pthread_mutex_lock(&c->mu);
    c->refs++;
    pthread_mutex_unlock(&c->mu);
    return c;
}

static void chan_unref(chan_t *c) {
    pthread_mutex_lock(&c->mu);
    bool last = --c->refs == 0;
    pthread_mutex_unlock(&c->mu);
    if (!last) return;
    if (!c->closed && c->fd >= 0) close(c->fd);
    pthread_mutex_destroy(&c->mu);
    pthread_mutex_destroy(&c->wmu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

static void chan_close(chan_t *c) {
    pthread_mutex_lock(&c->wmu);
    if (!c->closed) {
        c->closed = true;
        if (c->fd >= 0) close(c->fd);
        c->fd = -1;
    }
    pthread_mutex_unlock(&c->wmu);
}

static int chan_send(chan_t *c, const json_t *j) {
    char *s = json_dump(j, 0);
    size_t n = strlen(s);
    s = xrealloc(s, n + 2);
    s[n++] = '\n';
    int rc = 0;
    pthread_mutex_lock(&c->wmu);
    if (c->closed) rc = -1;
    for (size_t off = 0; !rc && off < n;) {
        ssize_t w = write(c->fd, s + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            rc = -1;
        } else {
            off += (size_t)w;
        }
    }
    pthread_mutex_unlock(&c->wmu);
    free(s);
    return rc;
}

/* ---------- bridge calls ---------- */

/* the session tool a bridged name resolves to: the registered name, else edit's wire alias (`apply_patch`) */
static agent_tool_t *bridge_tool(eval_state_t *st, agent_t *ag, const char *name) {
    agent_tool_t *t = ag ? agent_find_tool(ag, name) : NULL;
    if (!t && ag && str_eq(name, "apply_patch") && str_eq(st->env->edit_mode, "apply_patch")) t = agent_find_tool(ag, "edit");
    return t;
}

/* isEvalBridgeToolCallable: checkpoint/rewind need direct toolResult events to commit session changes; yield needs
 * direct loop events to finalize the delegated task */
static bool bridge_callable(const char *name) {
    return !str_eq(name, "checkpoint") && !str_eq(name, "rewind") && !str_eq(name, "yield");
}

static bool call_pauses(eval_state_t *st, const char *name, const json_t *args) {
    if (str_eq(name, "__wait__") || str_eq(name, "__judge__") || str_eq(name, "__prelude__")) return true;
    if (str_eq(name, "__judge_batch__")) return str_eq(json_get_str(args, "op"), "drain");
    if (str_starts(name, "__") && str_ends(name, "__")) return false;
    /* an omc session tool bounds its own work (bash/task/wait carry timeouts), so it pauses the cell watchdog; an
     * external MCP server may never answer, so its calls stay charged to the cell (omp 3967d6bcc6) */
    pthread_mutex_lock(&st->cmu);
    agent_t *ag = st->agent;
    pthread_mutex_unlock(&st->cmu);
    agent_tool_t *t = bridge_tool(st, ag, name);
    return t && !t->mcp_server;
}

/* runSessionTool's checks, as the loop makes them for a direct call: plan mode, the schema, the tool's own approval. The
 * arguments are normalized in place; false with *err when the call may not run */
static bool bridge_admit(bcall_t *c, agent_t *ag, agent_tool_t *t, const char *call_id, json_t *args, char **err) {
    json_t *call = json_obj();
    json_set_str(call, "type", "toolCall");
    json_set_str(call, "id", call_id);
    json_set_str(call, "parentToolCallId", c->tool_call_id);
    json_set_str(call, "name", t->name);
    json_set(call, "arguments", json_clone(args));
    char *reason = NULL, *recv = NULL;
    bool blocked = ag->hooks.before_tool && ag->hooks.before_tool(ag->hooks.ud, ag, call, &reason) == TOOL_BLOCK;
    if (!blocked) {
        char *verr = schema_validate_args(t->parameters, args, &recv);
        if (verr && !t->lenient_args) {
            *err = xasprintf("Validation failed for tool \"%s\":\n%s\n\nReceived arguments:\n%s", t->name, verr, recv ? recv : "{}");
        } else {
            json_set(call, "arguments", json_clone(args));
            blocked = ag->hooks.approve_tool && ag->hooks.approve_tool(ag->hooks.ud, ag, call, args, &c->cancel, &reason) == TOOL_BLOCK;
            if (!blocked) blocked = ag->hooks.bridged_call && ag->hooks.bridged_call(ag->hooks.ud, ag, call, &reason);
        }
        free(verr);
        free(recv);
    }
    if (blocked) *err = reason ? reason : xstrdup("Tool call was blocked");
    else free(reason);
    json_free(call);
    return !*err;
}

/* run one session tool for the kernel: {text, images?} or *err (tool error text) */
/* summarizeToolResult backgroundJobIds: the bash jobs a call left running, recorded with the cell */
static void note_bash_jobs(eval_state_t *st, const json_t *d) {
    const json_t *x, *async = json_get_obj(d, "async");
    pthread_mutex_lock(&st->cmu);
    json_arr_foreach(json_get_arr(d, "backgroundJobs"), i, x)
        if (json_get_str(x, "id")) strvec_push(&st->bash_jobs, json_get_str(x, "id"));
    if (str_eq(json_get_str(async, "type"), "bash") && str_eq(json_get_str(async, "state"), "running") && json_get_str(async, "jobId"))
        strvec_push(&st->bash_jobs, json_get_str(async, "jobId"));
    pthread_mutex_unlock(&st->cmu);
}

/* the rows [{id, label}] of those still running (owned; NULL when none), so a resumed session knows of them (omp 5248027098) */
static json_t *running_bash_jobs(eval_state_t *st) {
    json_t *rows = NULL;
    pthread_mutex_lock(&st->cmu);
    for (size_t i = 0; i < st->bash_jobs.n && st->env->jobs; i++) {
        json_t *j = jobs_get(st->env->jobs, st->bash_jobs.v[i]);
        if (str_eq(json_get_str(j, "status"), "running")) {
            json_t *o = json_obj();
            json_set_str(o, "id", st->bash_jobs.v[i]);
            json_set_str(o, "label", json_get_str(j, "label") ? json_get_str(j, "label") : "");
            if (!rows) rows = json_arr();
            json_push(rows, o);
        }
        json_free(j);
    }
    pthread_mutex_unlock(&st->cmu);
    return rows;
}

static json_t *run_tool(bcall_t *c, char **err) {
    eval_state_t *st = c->st;
    pthread_mutex_lock(&st->cmu);
    agent_t *ag = st->agent;
    void *app = st->app;
    pthread_mutex_unlock(&st->cmu);
    agent_tool_t *t = bridge_tool(st, ag, c->name);
    if (!t || t == st->self) {
        *err = xstrdup(t ? "eval cannot call itself" : "unknown tool");
        return NULL;
    }
    if (!bridge_callable(t->name)) {
        *err = xasprintf("`%s` cannot run through the eval bridge; call the direct `%s` tool.", t->name, t->name);
        return NULL;
    }
    /* FREEFORM tools (edit in a grammar mode) take their raw text as `{input}`, as providers deliver it */
    json_t *targs;
    const char *mode = st->env->edit_mode;
    if (json_is_str(c->args) && str_eq(t->name, "edit") &&
        (str_eq(mode, "hashline") || str_eq(mode, "apply_patch") || str_eq(mode, "sloppy") || str_eq(mode, "magic"))) {
        targs = json_obj();
        json_set_str(targs, "input", json_sv(c->args));
    } else {
        targs = json_is_obj(c->args) ? json_clone(c->args) : json_obj();
    }
    char *uuid = uuid_v4(), *call_id = xasprintf("js-%s-%s", t->name, uuid);
    free(uuid);
    if (!bridge_admit(c, ag, t, call_id, targs, err)) {
        free(call_id);
        json_free(targs);
        return NULL;
    }
    /* the script parses the result, so it gets the whole result, not the model's display of it */
    tool_ctx_t sub = {.agent = ag, .tool_call_id = call_id, .tool_name = t->name, .cancel = &c->cancel, .app = app,
                      .programmatic = true};
    tool_result_t tr = {0};
    t->execute(t, &sub, targs, &tr);
    note_bash_jobs(st, tr.details);
    /* the script reads the result, so nothing but the result reaches the model: a reminder leads it (afterBridgedToolCall) */
    char *beside = ag->hooks.bridged_result ? ag->hooks.bridged_result(ag->hooks.ud, ag, call_id) : NULL;
    if (beside && !tr.content) tr.content = json_arr();
    if (beside) json_arr_insert(tr.content, 0, text_block(beside));
    free(beside);
    json_free(targs);
    free(call_id);
    char *txt = tool_result_joined_text(&tr);
    json_t *v = NULL;
    if (tr.is_error) {
        *err = txt && *txt ? txt : xstrdup("tool error");
        if (*err != txt) free(txt);
    } else {
        v = json_obj();
        json_set(v, "text", json_str_own(txt));
        json_t *imgs = json_arr(), *blk;
        json_arr_foreach(tr.content, i, blk) if (str_eq(json_get_str(blk, "type"), "image")) json_push(imgs, json_clone(blk));
        if (json_len(imgs)) json_set(v, "images", imgs);
        else json_free(imgs);
    }
    tool_result_free(&tr);
    return v;
}

/* ---------- the `sh` helper (eval/shell-bridge.ts runEvalShell) ---------- */

/* output characters kept per command, so a runaway command cannot exhaust host or kernel memory */
#define SH_MAX_OUTPUT ((size_t)16 * 1024 * 1024)

typedef struct {
    sb_t out;
    bool truncated;
} sh_capture_t;

static void sh_on_output(void *ud, int stream, const char *data, size_t len) {
    sh_capture_t *c = ud;
    if (c->truncated) return;
    size_t room = SH_MAX_OUTPUT - c->out.len;
    if (len > room) {
        sb_appendn(&c->out, data, room);
        c->truncated = true;
        return;
    }
    sb_appendn(&c->out, data, len);
}

/* one command on the session's eval shell, run to completion: {output, exitCode} or {output, timedOut}; *err on
 * malformed arguments or a cancelled run (a non-zero exit or a timeout is a result) */
static json_t *eval_shell(eval_state_t *st, const json_t *args, volatile sig_atomic_t *cancel, char **err) {
    const char *command = json_get_str(args, "command");
    if (!json_is_obj(args) || !command) {
        *err = xstrdup("sh() expects a command string");
        return NULL;
    }
    /* no `cwd` argument (omp 969eb4521c): every command starts in the session cwd */
    const json_t *toj = json_get(args, "timeout");
    if (toj && (!json_is_num(toj) || !(json_get_num(args, "timeout", -1) >= 0))) {
        *err = xstrdup("sh() timeout must be a non-negative number of seconds");
        return NULL;
    }
    char *cwd = xstrdup(st->env->cwd);
    /* 0 disables the command deadline: the cell's own deadline governs */
    double tsec = toj ? json_get_num(args, "timeout", 0) : 0;
    sh_capture_t cap = {SB_INIT, false};
    /* sessionShellEnv (omp 2637ea27dc): in the spawn environment and on the persistent shell's run line */
    strvec_t senv = {0};
    tool_session_shell_env(st->env, &senv);
    /* shell-bridge.ts: no tool call id of its own (an empty value replaces one inherited from a parent agent) */
    strvec_push(&senv, "PI_TOOL_CALL_ID=");
    const char **envv = tool_bash_env_with(&senv);
    char *exports = tool_env_exports(&senv);
    proc_opts_t o = {.cwd = cwd,
                     .env_extra = envv,
                     .shell_preamble = exports,
                     .timeout_ms = tsec > 0 ? (int64_t)(tsec * 1000) : 0,
                     .max_output = SH_MAX_OUTPUT,
                     .merge_stderr = true,
                     .new_session = true,
                     .cancel = cancel,
                     .on_output = sh_on_output,
                     .ud = &cap};
    proc_result_t r;
    pthread_mutex_lock(&st->shmu);
    if (!st->sh) st->sh = shell_new();
    int rc = shell_run(st->sh, command, cwd, &o, &r);
    pthread_mutex_unlock(&st->shmu);
    free(envv);
    free(exports);
    strvec_free(&senv);
    free(cwd);
    if (cap.truncated) sb_appendf(&cap.out, "\n[output truncated: sh() keeps the first %zu characters]\n", SH_MAX_OUTPUT);
    size_t olen = 0;
    char *output = out_sanitize(cap.out.s ? cap.out.s : "", cap.out.len, &olen);
    sb_free(&cap.out);
    json_t *v = NULL;
    if (rc != 0) {
        *err = xstrdup("sh() command failed: missing exit status");
    } else if (r.timed_out) {
        v = json_obj();
        json_set(v, "output", json_str_own(output));
        output = NULL;
        json_set_bool(v, "timedOut", true);
    } else if (r.cancelled || (cancel && *cancel)) {
        *err = xstrdup("sh() command was cancelled");
    } else {
        v = json_obj();
        json_set(v, "output", json_str_own(output));
        output = NULL;
        json_set_int(v, "exitCode", r.term_signal ? 128 + r.term_signal : r.exit_code);
    }
    free(output);
    proc_result_free(&r);
    return v;
}

static void *call_main(void *p) {
    bcall_t *c = p;
    eval_state_t *st = c->st;
    char *err = NULL;
    json_t *value = NULL;
    if (str_eq(c->name, "__shell__")) {
        value = eval_shell(st, c->args, &c->cancel, &err);
    } else if (str_starts(c->name, "__") && str_ends(c->name, "__")) {
        if (str_eq(c->name, "__prelude__") && c->tool_call_id) json_set_str(c->args, "toolCallId", c->tool_call_id);
        if (st->env->eval_bridge) value = st->env->eval_bridge(st->env, c->name, c->args, c->cell, &c->cancel, &err);
        else err = xasprintf("%s is unavailable in this session", c->name);
    } else {
        value = run_tool(c, &err);
    }
    json_t *reply = json_obj();
    json_set_str(reply, "type", "reply");
    json_set_int(reply, "id", c->id);
    json_set_bool(reply, "ok", err == NULL);
    if (err) json_set_str(reply, "error", err);
    else {
        json_set(reply, "value", value ? value : json_null());
        value = NULL;
    }
    chan_send(c->ch, reply);
    json_free(reply);
    json_free(value);
    free(err);
    chan_t *ch = c->ch;
    pthread_mutex_lock(&ch->mu);
    for (bcall_t **pp = &ch->calls; *pp; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    if (c->pauses) ch->pausing--;
    pthread_cond_broadcast(&ch->cv);
    pthread_mutex_unlock(&ch->mu);
    chan_unref(ch);
    free(c->name);
    free(c->tool_call_id);
    json_free(c->args);
    free(c);
    pthread_mutex_lock(&st->cmu);
    st->workers--;
    pthread_cond_broadcast(&st->wcv);
    pthread_mutex_unlock(&st->cmu);
    return NULL;
}

static void spawn_call(kernel_t *k, json_t *m) {
    eval_state_t *st = k->st;
    bcall_t *c = xcalloc(1, sizeof(*c));
    c->id = json_get_int(m, "id", 0);
    c->name = xstrdup(json_get_str(m, "name") ? json_get_str(m, "name") : "");
    c->args = json_take(m, "args");
    if (!c->args) c->args = json_obj();
    c->st = st;
    c->pauses = call_pauses(st, c->name, c->args);
    c->ch = chan_ref(k->ch);
    pthread_mutex_lock(&st->cmu);
    c->tool_call_id = st->tool_call_id ? xstrdup(st->tool_call_id) : NULL;
    st->workers++;
    pthread_mutex_unlock(&st->cmu);
    pthread_mutex_lock(&k->ch->mu);
    c->cell = k->cell_id;
    c->next = k->ch->calls;
    k->ch->calls = c;
    if (c->pauses) k->ch->pausing++;
    pthread_cond_broadcast(&k->ch->cv);
    pthread_mutex_unlock(&k->ch->mu);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, call_main, c) != 0) call_main(c);
    pthread_attr_destroy(&at);
}

/* cancel in-flight calls (cell < 0: all) */
static void cancel_calls(chan_t *ch, int64_t cell) {
    pthread_mutex_lock(&ch->mu);
    for (bcall_t *c = ch->calls; c; c = c->next)
        if (cell < 0 || c->cell == cell) c->cancel = 1;
    pthread_mutex_unlock(&ch->mu);
}

/* ---------- kernel process ---------- */

static void handle_msg(kernel_t *k, json_t *m) {
    const char *type = json_get_str(m, "type");
    if (str_eq(type, "call")) {
        spawn_call(k, m);
    } else if (str_eq(type, "cancel")) {
        int64_t id = json_get_int(m, "id", -1);
        pthread_mutex_lock(&k->ch->mu);
        for (bcall_t *c = k->ch->calls; c; c = c->next)
            if (c->id == id) c->cancel = 1;
        pthread_mutex_unlock(&k->ch->mu);
    } else if (str_eq(type, "result")) {
        pthread_mutex_lock(&k->ch->mu);
        if (k->cell_active && json_get_int(m, "id", -1) == k->cell_id && !k->result) {
            k->result = m;
            m = NULL;
        }
        pthread_cond_broadcast(&k->ch->cv);
        pthread_mutex_unlock(&k->ch->mu);
    } else if (str_eq(type, "ready")) {
        pthread_mutex_lock(&k->ch->mu);
        k->ready = true;
        pthread_cond_broadcast(&k->ch->cv);
        pthread_mutex_unlock(&k->ch->mu);
    }
    json_free(m);
}

#define STDERR_TAIL_CHARS 2000

/* keep the last STDERR_TAIL_CHARS bytes (cut on a UTF-8 boundary); caller holds ch->mu */
static void err_tail_add(kernel_t *k, const char *buf, size_t n) {
    sb_appendn(&k->err_tail, buf, n);
    if (k->err_tail.len <= STDERR_TAIL_CHARS) return;
    size_t cut = k->err_tail.len - STDERR_TAIL_CHARS;
    while (cut < k->err_tail.len && ((unsigned char)k->err_tail.s[cut] & 0xC0) == 0x80) cut++;
    memmove(k->err_tail.s, k->err_tail.s + cut, k->err_tail.len - cut);
    sb_truncate(&k->err_tail, k->err_tail.len - cut);
}

static void *reader_main(void *p) {
    kernel_t *k = p;
    int out_fd = k->child.out_fd, err_fd = k->child.err_fd;
    bool err_open = err_fd >= 0;
    char buf[65536];
    while (!k->stop) {
        struct pollfd pf[2] = {{out_fd, POLLIN, 0}, {err_fd, POLLIN, 0}};
        int n = poll(pf, err_open ? 2 : 1, 100);
        if (n <= 0) continue;
        if (err_open && (pf[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t r = read(err_fd, buf, sizeof buf);
            if (r <= 0) err_open = false;
            else {
                pthread_mutex_lock(&k->ch->mu);
                err_tail_add(k, buf, (size_t)r);
                if (k->cell_active) {
                    if (k->raw.len + (size_t)r <= RAW_CAP) sb_appendn(&k->raw, buf, (size_t)r);
                    else k->raw_truncated = true;
                }
                pthread_mutex_unlock(&k->ch->mu);
            }
        }
        if (!(pf[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        ssize_t r = read(out_fd, buf, sizeof buf);
        if (r <= 0) break;
        sb_appendn(&k->rbuf, buf, (size_t)r);
        size_t start = 0;
        for (;;) {
            char *nl = memchr(k->rbuf.s + start, '\n', k->rbuf.len - start);
            if (!nl) break;
            size_t len = (size_t)(nl - (k->rbuf.s + start));
            json_t *m = json_parse(k->rbuf.s + start, len, NULL);
            start += len + 1;
            if (m) handle_msg(k, m);
        }
        if (start) {
            memmove(k->rbuf.s, k->rbuf.s + start, k->rbuf.len - start);
            sb_truncate(&k->rbuf, k->rbuf.len - start);
        }
        if (k->rbuf.len > LINE_CAP) break; /* runaway frame: treat as a dead kernel */
    }
    pthread_mutex_lock(&k->ch->mu);
    k->eof = true;
    pthread_cond_broadcast(&k->ch->cv);
    pthread_mutex_unlock(&k->ch->mu);
    return NULL;
}

static void cv_wait_ms(pthread_cond_t *cv, pthread_mutex_t *mu, int64_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(cv, mu, &ts);
}

static void kernel_stop(eval_state_t *st) {
    kernel_t *k = st->k;
    if (!k) return;
    st->k = NULL;
    child_kill(&k->child, SIGKILL);
    k->stop = 1;
    if (k->reader_started) pthread_join(k->reader, NULL);
    chan_close(k->ch);
    cancel_calls(k->ch, -1);
    k->child.in_fd = -1; /* owned (and closed) by the channel */
    child_close(&k->child);
    chan_unref(k->ch);
    sb_free(&k->rbuf);
    sb_free(&k->raw);
    sb_free(&k->err_tail);
    json_free(k->result);
    free(k);
}

/* the runner is UTF-8 source and the prelude uses asyncio.to_thread: Python 3.9+ (omp 3967d6bcc6 probe) */
static bool python_ok(const char *path) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static char *ok_path; /* the last interpreter that passed */
    pthread_mutex_lock(&mu);
    bool cached = ok_path && !strcmp(ok_path, path);
    pthread_mutex_unlock(&mu);
    if (cached) return true;
    const char *argv[] = {path, "-c", "import sys;v=sys.version_info;sys.exit(0 if v>=(3,9) else 200+min(v[0],3)*10+min(v[1],9))", NULL};
    proc_opts_t o = {.timeout_ms = 10000};
    proc_result_t r;
    bool ok = proc_run(argv, &o, &r) == 0 && !r.timed_out && r.exit_code == 0 && !r.term_signal;
    if (ok) {
        pthread_mutex_lock(&mu);
        free(ok_path);
        ok_path = xstrdup(path);
        pthread_mutex_unlock(&mu);
    } else if (r.exit_code >= 220 && r.exit_code <= 239) {
        LOGW("eval: %s: Python %d.%d is too old; 3.9+ required", path, (r.exit_code - 200) / 10, (r.exit_code - 200) % 10);
    }
    proc_result_free(&r);
    return ok;
}

static char *find_python(void) {
    const char *cfg = settings_str("python.interpreter", NULL);
    if (cfg && fs_is_exec(cfg) && python_ok(cfg)) return xstrdup(cfg);
    const char *names[] = {"python3", "python"}; /* python3 first */
    for (size_t i = 0; i < ARRAY_LEN(names); i++) {
        char *p = which(names[i]);
        if (p && python_ok(p)) return p;
        free(p);
    }
    return NULL;
}

/* omp getSafeProjectCwd(dir): `dir` when it is still a directory, else the process directory, else home. A removed
 * session cwd (a deleted worktree) must not keep the kernel from starting. */
static char *safe_spawn_cwd(const char *dir) {
    if (dir && *dir && fs_is_dir(dir)) return xstrdup(dir);
    char *here = get_cwd();
    if (here && fs_is_dir(here)) return here;
    free(here);
    return xstrdup(home_dir());
}

/* filterEnv (omp eval/py/runtime.ts): a Python kernel sees only a safe allowlist of the environment, plus the names and
 * prefixes `eval.envPassthrough.*` opts into; provider API keys are never passed. Pushes the names to unset. */
static bool env_key_eq(const char *a, size_t al, const char *b) {
#ifdef _WIN32
    return strlen(b) == al && !strncasecmp(a, b, al);
#else
    return strlen(b) == al && !strncmp(a, b, al);
#endif
}

static bool env_key_prefix(const char *a, size_t al, const char *p) {
    size_t pl = strlen(p);
#ifdef _WIN32
    return pl <= al && !strncasecmp(a, p, pl);
#else
    return pl <= al && !strncmp(a, p, pl);
#endif
}

static void kernel_env_unsets(strvec_t *out) {
    static const char *const allow[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "TERM", "TERM_PROGRAM",
        "TERM_PROGRAM_VERSION", "TMPDIR", "TEMP", "TMP", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME",
        "XDG_RUNTIME_DIR", "SSH_AUTH_SOCK", "SSH_AGENT_PID", "CONDA_PREFIX", "CONDA_DEFAULT_ENV", "VIRTUAL_ENV", "PROTO_HOME",
        "PYTHONPATH", "LD_LIBRARY_PATH",
        /* Windows */
        "APPDATA", "COMPUTERNAME", "COMSPEC", "HOMEDRIVE", "HOMEPATH", "LOCALAPPDATA", "NUMBER_OF_PROCESSORS", "OS",
        "PATHEXT", "PROCESSOR_ARCHITECTURE", "PROCESSOR_IDENTIFIER", "PROGRAMDATA", "PROGRAMFILES", "PROGRAMFILES(X86)",
        "PROGRAMW6432", "SESSIONNAME", "SYSTEMDRIVE", "SYSTEMROOT", "USERDOMAIN", "USERDOMAIN_ROAMINGPROFILE", "USERPROFILE",
        "USERNAME", "WINDIR", NULL};
    static const char *const deny[] = {"OPENAI_API_KEY", "ANTHROPIC_API_KEY", "GOOGLE_API_KEY", "GEMINI_API_KEY",
                                       "OPENROUTER_API_KEY", "PERPLEXITY_API_KEY", "PERPLEXITY_COOKIES", "EXA_API_KEY",
                                       "AZURE_OPENAI_API_KEY", "MISTRAL_API_KEY", NULL};
    static const char *const prefixes[] = {"LC_", "XDG_", "PI_", NULL};
    strvec_t names = {0}, pfx = {0};
    json_t *x;
    json_arr_foreach(settings_get("eval.envPassthrough.names"), i, x) {
        char *t = json_is_str(x) ? str_trim(json_sv(x)) : NULL;
        if (t && *t) strvec_push(&names, t);
        free(t);
    }
    json_arr_foreach(settings_get("eval.envPassthrough.prefixes"), i, x) {
        char *t = json_is_str(x) ? str_trim(json_sv(x)) : NULL;
        if (t && *t) strvec_push(&pfx, t); /* blank prefixes are ignored */
        free(t);
    }
    for (char **e = environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        size_t kl = eq ? (size_t)(eq - *e) : strlen(*e);
        if (!kl) continue;
        bool keep = false, denied = false;
        for (size_t i = 0; deny[i] && !denied; i++) denied = env_key_eq(*e, kl, deny[i]);
        for (size_t i = 0; allow[i] && !keep && !denied; i++) keep = env_key_eq(*e, kl, allow[i]);
        for (size_t i = 0; prefixes[i] && !keep && !denied; i++) keep = env_key_prefix(*e, kl, prefixes[i]);
        for (size_t i = 0; i < names.n && !keep && !denied; i++) keep = env_key_eq(*e, kl, names.v[i]);
        for (size_t i = 0; i < pfx.n && !keep && !denied; i++) keep = env_key_prefix(*e, kl, pfx.v[i]);
        if (!keep) strvec_push_own(out, xstrndup(*e, kl));
    }
    strvec_free(&names);
    strvec_free(&pfx);
}

static int kernel_start(eval_state_t *st, char **err) {
    if (st->k) return 0;
    if (!st->python) st->python = find_python();
    if (!st->python) {
        *err = xstrdup("Python 3 is not installed (set python.interpreter)");
        return -1;
    }
    size_t n;
    const char *src = embed_get("assets/eval_kernel.py", &n);
    if (!src) {
        *err = xstrdup("eval kernel asset missing");
        return -1;
    }
    tool_env_t *env = st->env;
    char *code = xstrndup(src, n);
    char *local = env->local_dir ? xasprintf("OMC_EVAL_LOCAL_ROOT=%s", env->local_dir)
                                 : xasprintf("OMC_EVAL_LOCAL_ROOT=%s/.omc-local", env->cwd);
    const char *argv[] = {st->python, "-u", "-c", code, NULL};
    strvec_t kenv = {0};
    kernel_env_unsets(&kenv);
    static const char *const fixed[] = {"PYTHONUNBUFFERED=1", "MPLBACKEND=Agg", "PYTHONIOENCODING=utf-8", "PYTHONUTF8=1"};
    for (size_t i = 0; i < ARRAY_LEN(fixed); i++) strvec_push(&kenv, fixed[i]);
    strvec_push(&kenv, local);
    vec_push(&kenv, NULL);
    const char *const *env_extra = (const char *const *)kenv.v;
    kernel_t *k = xcalloc(1, sizeof(*k));
    k->st = st;
    k->child.in_fd = k->child.out_fd = k->child.err_fd = -1;
    char *spawn_cwd = safe_spawn_cwd(env->cwd);
    int rc = child_spawn(argv, spawn_cwd, env_extra, true, true, &k->child);
    kenv.n--; /* the NULL terminator */
    strvec_free(&kenv);
    free(spawn_cwd);
    free(code);
    free(local);
    if (rc != 0) {
        *err = xasprintf("failed to start %s: %s", st->python, strerror(errno));
        free(k);
        return -1;
    }
    k->ch = chan_new(k->child.in_fd);
    st->k = k;
    if (pthread_create(&k->reader, NULL, reader_main, k) != 0) {
        kernel_stop(st);
        *err = xstrdup("python kernel failed to start (no reader thread)");
        return -1;
    }
    k->reader_started = true;
    int64_t deadline = mono_ms() + STARTUP_TIMEOUT_MS;
    pthread_mutex_lock(&k->ch->mu);
    while (!k->ready && !k->eof && mono_ms() < deadline) cv_wait_ms(&k->ch->cv, &k->ch->mu, 100);
    bool ok = k->ready, exited = k->eof;
    pthread_mutex_unlock(&k->ch->mu);
    if (!ok) {
        if (exited) {
            /* a kernel that exits during startup says so with its exit code and the end of its stderr; the exit can
             * come before the last stderr bytes are read, so give them a moment (STDERR_SETTLE_MS) */
            int xcode = child_wait(&k->child, 1000);
            if (k->child.err_fd >= 0) {
                char buf[4096];
                int64_t until = mono_ms() + 200;
                while (mono_ms() < until) {
                    struct pollfd pf = {k->child.err_fd, POLLIN, 0};
                    if (poll(&pf, 1, 20) <= 0) continue;
                    ssize_t r = read(k->child.err_fd, buf, sizeof buf);
                    if (r <= 0) break;
                    pthread_mutex_lock(&k->ch->mu);
                    err_tail_add(k, buf, (size_t)r);
                    pthread_mutex_unlock(&k->ch->mu);
                }
            }
            pthread_mutex_lock(&k->ch->mu);
            char *tail = str_trim(k->err_tail.s ? k->err_tail.s : "");
            pthread_mutex_unlock(&k->ch->mu);
            char *reason = xcode >= 0 ? xasprintf("Python kernel exited with code %d", xcode)
                                      : xstrdup("Python kernel stopped responding");
            *err = *tail ? xasprintf("Python kernel init failed: %s; its last stderr output: %s", reason, tail)
                         : xasprintf("Python kernel init failed: %s", reason);
            free(reason);
            free(tail);
        } else {
            *err = xstrdup("Python kernel init timed out");
        }
        kernel_stop(st);
        return -1;
    }
    return 0;
}

/* ---------- execute ---------- */

static void interrupt_cell(eval_state_t *st, kernel_t *k, int64_t cell) {
    /* named first: a cell the kernel has not started yet is stopped as it starts (the signal alone would be lost) */
    json_t *im = json_obj();
    json_set_str(im, "type", "interrupt");
    json_set_int(im, "id", cell);
    chan_send(k->ch, im);
    json_free(im);
    if (k->child.pid > 0) kill(-k->child.pid, SIGINT);
    cancel_calls(k->ch, cell);
    if (st->env->eval_bridge) {
        json_t *a = json_obj();
        json_set_int(a, "cell", cell);
        char *err = NULL;
        json_free(st->env->eval_bridge(st->env, "__interrupt__", a, cell, NULL, &err));
        free(err);
        json_free(a);
    }
}

/* the methods of each `media` group this session can run, null when it has none */
static json_t *media_actions(tool_env_t *env) {
    const char *image = env->media_availability ? env->media_availability(env) : NULL;
    return image ? schema_lit("{\"image\":[\"gen\",\"edit\"]}") : json_null();
}

/* TOOL_TIMEOUTS.eval: default 30 s, 1-3600 s; tools.maxTimeout (seconds, <= 0: none) caps the resolved value */
#define EVAL_TIMEOUT_DEFAULT 30
#define EVAL_TIMEOUT_MIN 1
#define EVAL_TIMEOUT_MAX 3600

/* clampTimeout("eval", raw, tools.maxTimeout): an absent raw takes the default */
static double eval_clamp_timeout_ex(bool given, double raw, double max_timeout) {
    double t = given ? raw : EVAL_TIMEOUT_DEFAULT;
    if (max_timeout > 0 && max_timeout < t) t = max_timeout;
    return t < EVAL_TIMEOUT_MIN ? EVAL_TIMEOUT_MIN : t > EVAL_TIMEOUT_MAX ? EVAL_TIMEOUT_MAX : t;
}
static double eval_clamp_timeout(bool given, double raw) {
    return eval_clamp_timeout_ex(given, raw, settings_num("tools.maxTimeout", 0));
}

/* like a shell command, a cell follows the batch's earlier writes; it also follows earlier cells, since one kernel runs
 * one foreground cell at a time in the order the model wrote them */
static bool eval_waits_for(const tool_earlier_t *call, void *ud) {
    (void)ud;
    return str_eq(call->name, "eval") || tool_effect_waits_for(TOOL_EFFECT_EXEC, call->effect);
}

static int eval_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    if (!tool_ctx_wait_earlier(ctx, eval_waits_for, NULL)) return 0;
    eval_state_t *st = self->ud;
    const char *lang = json_get_str(args, "language");
    const char *code = json_get_str(args, "code");
    if (!code) {
        tool_result_error(out, "code is required");
        return 0;
    }
    if (lang && strcmp(lang, "py") != 0 && strcmp(lang, "python") != 0) {
        tool_result_error(out, "Only the Python runtime (language: \"py\") is available in omc");
        return 0;
    }
    /* clampTimeout("eval", timeout, tools.maxTimeout); 0 disables the deadline. A timeout that moved leads the
     * result as a notice (eval.ts timeoutNotice). */
    const json_t *treq = json_get(args, "timeout");
    bool tgiven = treq && json_is_num(treq);
    double tsec = tgiven && treq->u.num.d == 0 ? 0 : eval_clamp_timeout(tgiven, tgiven ? treq->u.num.d : 0);
    char *tnotice = NULL;
    if (tgiven && treq->u.num.d != tsec) {
        sb_t nb = SB_INIT;
        sb_append(&nb, "[timeout clamped: "); /* formatTimeoutClampNotice */
        json_js_num_sb(&nb, treq->u.num.d);
        sb_append(&nb, "s \xe2\x86\x92 ");
        json_js_num_sb(&nb, tsec);
        sb_append(&nb, "s]");
        tnotice = sb_detach(&nb);
    }
    int64_t tms = tsec > 0 ? (int64_t)(tsec * 1000) : 0;
    pthread_mutex_lock(&st->mu);
    const char *sid = ctx && ctx->agent && ctx->agent->session_id ? ctx->agent->session_id : "";
    if (json_get_bool(args, "reset", false)) { /* an intentional reset is no surprise restart */
        kernel_stop(st);
        for (size_t i = 0; i < st->served.n; i++)
            if (str_eq(st->served.v[i], sid)) {
                free(st->served.v[i]);
                st->served.v[i] = st->served.v[--st->served.n];
                break;
            }
    }
    if (st->k) { /* a kernel that died between cells (crash, kill, out-of-memory) is replaced on this call */
        pthread_mutex_lock(&st->k->ch->mu);
        bool dead = st->k->eof;
        pthread_mutex_unlock(&st->k->ch->mu);
        if (dead) kernel_stop(st);
    }
    bool restarted = !st->k && strvec_contains(&st->served, sid);
    char *err = NULL;
    if (kernel_start(st, &err) != 0) {
        tool_result_error(out, "%s", err);
        free(err);
        free(tnotice);
        pthread_mutex_unlock(&st->mu);
        return 0;
    }
    if (!strvec_contains(&st->served, sid)) strvec_push(&st->served, sid);
    kernel_t *k = st->k;
    pthread_mutex_lock(&st->cmu);
    st->agent = ctx->agent;
    st->app = ctx->app;
    free(st->tool_call_id);
    st->tool_call_id = ctx->tool_call_id ? xstrdup(ctx->tool_call_id) : NULL;
    strvec_free(&st->bash_jobs);
    pthread_mutex_unlock(&st->cmu);
    int64_t cell = __atomic_add_fetch(&g_cell_serial, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&k->ch->mu);
    k->cell_id = cell;
    k->cell_active = true;
    json_free(k->result);
    k->result = NULL;
    sb_clear(&k->raw);
    k->raw_truncated = false;
    pthread_mutex_unlock(&k->ch->mu);
    json_t *req = json_obj();
    json_set_str(req, "type", "exec");
    json_set_int(req, "id", cell);
    json_set_str(req, "code", code);
    json_set(req, "media", media_actions(st->env)); /* the kernel adds or removes `media` before the cell runs */
    chan_send(k->ch, req);
    json_free(req);

    int64_t t0 = mono_ms();
    int64_t deadline = tms ? mono_ms() + tms : 0, escalate_at = 0;
    bool timed_out = false, aborted = false, paused = false;
    json_t *result = NULL;
    pthread_mutex_lock(&k->ch->mu);
    for (;;) {
        if (k->result || k->eof) break;
        int64_t now = mono_ms();
        if (!escalate_at) {
            /* helper waits pause the deadline; a fresh window starts once they return */
            if (k->ch->pausing > 0) paused = true;
            else if (paused) {
                paused = false;
                if (tms) deadline = now + tms;
            }
            bool cancel = ctx->cancel && *ctx->cancel;
            bool expired = deadline && !paused && now >= deadline;
            if (cancel || expired) {
                timed_out = expired && !cancel;
                aborted = cancel;
                escalate_at = now + INTERRUPT_ESCALATION_MS;
                pthread_mutex_unlock(&k->ch->mu);
                interrupt_cell(st, k, cell);
                pthread_mutex_lock(&k->ch->mu);
                continue;
            }
        } else if (now >= escalate_at) {
            break;
        }
        cv_wait_ms(&k->ch->cv, &k->ch->mu, 100);
    }
    result = k->result;
    k->result = NULL;
    k->cell_active = false;
    bool eof = k->eof;
    char *raw = k->raw.len ? xstrndup(k->raw.s, k->raw.len) : NULL;
    bool raw_trunc = k->raw_truncated;
    sb_clear(&k->raw);
    pthread_mutex_unlock(&k->ch->mu);

    bool killed = false;
    if (!result) {
        killed = true;
        kernel_stop(st);
    }
    pthread_mutex_unlock(&st->mu);

    /* omp: the cell runtime's own OutputSink (head/tail + column cap) shapes the cell output; a second sink
     * mirrors the raw stream into the call's `eval` artifact and supplies the truncation meta (summarizeFinal) */
    out_sink_opts_t so;
    out_sink_opts_from_settings(&so);
    out_sink_t *cellsink = out_sink_new(&so);
    so.artifact_alloc = st->env->artifacts ? artifacts_alloc_lazy : NULL; /* claimed on the first overflow */
    so.artifact_alloc_ud = st->env->artifacts;
    out_sink_t *rawsink = out_sink_new(&so);
    sb_t stream = SB_INIT;
    const char *so_out = json_get_str(result, "stdout");
    if (so_out && *so_out) sb_append(&stream, so_out);
    if (raw) {
        if (stream.len && stream.s[stream.len - 1] != '\n') sb_putc(&stream, '\n');
        sb_append(&stream, raw);
        if (raw_trunc) sb_append(&stream, "\n[raw output truncated]");
    }
    const char *e = json_get_str(result, "error");
    bool failed = e && !timed_out && !aborted && result;
    if (failed || (e && timed_out)) { /* an interrupted cell's error stays in its output */
        if (stream.len && stream.s[stream.len - 1] != '\n') sb_putc(&stream, '\n');
        sb_append(&stream, e);
    }
    free(raw);
    out_sink_push(cellsink, stream.s ? stream.s : "", stream.len);
    out_sink_push(rawsink, stream.s ? stream.s : "", stream.len);
    sb_free(&stream);
    out_summary_t cs, rs;
    /* the timeout leads the cell's output as its sink notice (kernel-session-registry.ts timeoutAnnotation) */
    char *tbody = timed_out ? tool_timeout_notice(tms) : NULL;
    char *tnote = !timed_out ? NULL
                  : killed   ? xasprintf("%s; kernel killed, state gone", tbody)
                             : xasprintf("%s; kernel interrupted, state kept", tbody);
    free(tbody);
    out_sink_dump(cellsink, tnote, &cs);
    free(tnote);
    out_sink_dump(rawsink, NULL, &rs);
    out_sink_free(cellsink);
    out_sink_free(rawsink);
    char *combined = str_trim(cs.output);
    size_t clen = strlen(combined);
    sb_t b = SB_INIT;
    /* the first cell to run on a replacement opens with this, once per replacement: what earlier cells defined is gone */
    if (restarted) sb_append(&b, "[Python kernel restarted; earlier state gone]\n");
    size_t nimg = json_len(json_get_arr(result, "images"));
    if (failed) {
        out->is_error = true;
        if (clen) sb_appendf(&b, "%s\n\n[exit code 1]", combined);
        else sb_append(&b, "[exit code 1]");
    } else if (clen) {
        sb_append(&b, combined);
    } else if (!timed_out && !aborted && result && !restarted) {
        if (nimg) sb_appendf(&b, "(%zu image%s; no text output)", nimg, nimg == 1 ? "" : "s");
        else sb_append(&b, "(no output)");
    }
    if (timed_out) {
        out->is_error = true;
    } else if (aborted) {
        if (b.len && b.s[b.len - 1] != '\n') sb_putc(&b, '\n');
        sb_append(&b, killed ? "Cell aborted; kernel restarted (state lost)." : "Cell aborted (kernel interrupted; state kept).");
        out->is_error = true;
    } else if (!result) {
        if (b.len && b.s[b.len - 1] != '\n') sb_putc(&b, '\n');
        sb_append(&b, eof ? "Python kernel exited (state lost); re-run setup." : "Python kernel stopped responding (state lost).");
        out->is_error = true;
    }
    if (tnotice) { /* `${notice}\n\n${outputText}` */
        char *t = b.len ? xasprintf("%s\n\n%s", tnotice, sb_cstr(&b)) : xstrdup(tnotice);
        tool_result_text(out, t);
        free(t);
    } else {
        tool_result_text(out, sb_cstr(&b));
    }
    /* omp EvalToolDetails: one cell for the transcript's code-cell card */
    out->details = json_obj();
    json_t *cells = json_arr(), *cj = json_obj();
    json_set_int(cj, "index", 0);
    if (json_get_str(args, "title")) json_set_str(cj, "title", json_get_str(args, "title"));
    json_set_str(cj, "code", code);
    json_set_str(cj, "language", "python");
    json_set_str(cj, "output", combined);
    json_set_str(cj, "status", out->is_error ? "error" : "complete");
    if (result && !timed_out && !aborted) json_set_int(cj, "exitCode", failed ? 1 : 0);
    json_set_int(cj, "durationMs", mono_ms() - t0);
    json_push(cells, cj);
    json_set(out->details, "cells", cells);
    json_set_str(out->details, "language", "python");
    json_t *langs = json_arr();
    json_push_str(langs, "python");
    json_set(out->details, "languages", langs);
    if (out->is_error) json_set_bool(out->details, "isError", true);
    json_t *left = running_bash_jobs(st);
    if (left) json_set(out->details, "backgroundJobs", left);
    if (tnotice) json_set_str(out->details, "notice", tnotice);
    free(tnotice);
    /* summarizeFinal: shown = the trimmed cell output; totals add what the raw capture lost */
    out_summary_t fin = rs;
    fin.output_lines = clen ? (int64_t)out_count_nl(combined, clen) + 1 : 0;
    fin.output_bytes = (int64_t)clen;
    fin.total_lines = fin.output_lines + MAX(0, rs.total_lines - rs.output_lines);
    fin.total_bytes = fin.output_bytes + MAX(0, rs.total_bytes - rs.output_bytes);
    fin.elided_bytes = fin.elided_lines = -1;
    json_t *meta = NULL;
    out_meta_from_summary(&meta, &fin, "tail", 1, 0);
    if (meta) json_set(out->details, "meta", meta);
    free(combined);
    out_summary_free(&cs);
    out_summary_free(&rs);
    json_t *img;
    json_arr_foreach(json_get_arr(result, "images"), i, img) tool_result_image(out, json_get_str(img, "data"), json_get_str(img, "mimeType"));
    sb_free(&b);
    json_free(result);
    return 0;
}

static void eval_destroy(agent_tool_t *t) {
    eval_state_t *st = t->ud;
    pthread_mutex_lock(&st->mu);
    kernel_stop(st);
    strvec_free(&st->served);
    strvec_free(&st->bash_jobs);
    pthread_mutex_unlock(&st->mu);
    /* bridge workers reference the session: wait for the (cancelled) calls to return */
    pthread_mutex_lock(&st->cmu);
    int64_t until = mono_ms() + 30000;
    while (st->workers > 0 && mono_ms() < until) cv_wait_ms(&st->wcv, &st->cmu, 100);
    bool drained = st->workers == 0;
    pthread_mutex_unlock(&st->cmu);
    if (!drained) {
        LOGW("eval: %d bridge call(s) still running at shutdown", st->workers);
        return; /* leak the state rather than free it under a running worker */
    }
    free(st->python);
    free(st->tool_call_id);
    json_free(st->tool_names);
    shell_free(st->sh);
    pthread_mutex_destroy(&st->shmu);
    pthread_mutex_destroy(&st->mu);
    pthread_mutex_destroy(&st->cmu);
    pthread_cond_destroy(&st->wcv);
    free(st);
}

/* ---------- description & doc topics ---------- */

static json_t *eval_schema(void);

static bool names_have(const json_t *names, const char *n) {
    json_t *x;
    json_arr_foreach(names, i, x) if (str_eq(json_sv(x), n)) return true;
    return false;
}

/* template context (tools/eval.ts evalTemplateContext): Python only (no JS runtime); `spawns` (agent()/workpool()),
 * `evalTools` (@tool / tool(fn)), `timedPromotion` (omc's cells never move to the background) and every prelude but
 * `media` stay off because omc's kernel does not offer them, so the description never advertises a helper that is
 * missing. */
static json_t *template_ctx(const json_t *tool_names) {
    json_t *ctx = json_obj();
    json_set_bool(ctx, "py", true);
    json_set_bool(ctx, "js", false);
    json_set_bool(ctx, "evalTools", false);
    json_set_bool(ctx, "spawns", false);
    json_set_bool(ctx, "eagerDelegation", false); /* only read under `spawns` (off) */
    json_set_bool(ctx, "waitTool", tool_names ? names_have(tool_names, "wait") : true);
    json_set_bool(ctx, "timedPromotion", false);
    json_set_bool(ctx, "autoProvision", true);
    /* the deadline an omitted `timeout` resolves to under tools.maxTimeout, and whether a larger one is possible */
    double max_timeout = settings_num("tools.maxTimeout", 0);
    double def = eval_clamp_timeout_ex(false, 0, max_timeout);
    json_set(ctx, "timeoutDefault", json_num(def));
    json_set_bool(ctx, "timeoutRaisable", eval_clamp_timeout_ex(true, EVAL_TIMEOUT_MAX, max_timeout) > def);
    return ctx;
}

/* help://eval/<topic> docs: judge (incl. completion), helpers, and the `media` index and its topics */
static json_t *topics_for(tool_env_t *env, const json_t *tool_names) {
    json_t *ctx = template_ctx(tool_names);
    json_t *t = json_obj();
    json_set(t, "judge", json_str_own(tool_prompt("eval-judge", ctx)));
    json_set(t, "helpers", json_str_own(tool_prompt("eval-helpers", ctx)));
    json_free(ctx);
    const char *image = env && env->media_availability ? env->media_availability(env) : NULL;
    if (image) {
        json_t *mc = json_obj();
        json_set_bool(mc, "image_model_required", str_eq(image, "explicit"));
        json_set(t, "media", json_str_own(tool_prompt("media", mc)));
        json_set(t, "media.image", json_str_own(tool_prompt("media-image", mc)));
        json_free(mc);
    }
    return t;
}

json_t *eval_default_doc_topics(void) { return topics_for(NULL, NULL); }

static json_t *eval_doc_topics(agent_tool_t *self) {
    eval_state_t *st = self->ud;
    return topics_for(st->env, st->tool_names);
}

static char *eval_description(tool_env_t *env, const json_t *tool_names) {
    json_t *ctx = template_ctx(tool_names);
    if (json_len(tool_names)) json_set(ctx, "toolNames", json_clone(tool_names));
    /* a session without `read` cannot open help://eval/<topic>: inline every topic */
    /* getEvalToolDescription: `media` is omc's only eval prelude */
    json_t *preludes = json_arr();
    if (env->media_availability && env->media_availability(env)) {
        json_t *m = json_obj();
        json_set_str(m, "name", "media");
        json_set_str(m, "summary", "Generate and edit images.");
        json_push(preludes, m);
    }
    json_set(ctx, "preludes", preludes);
    json_set(ctx, "inlinePreludes", json_arr());
    json_t *topics = tool_names && !names_have(tool_names, "read") ? topics_for(env, tool_names) : NULL;
    json_set_bool(ctx, "inlineTopics", json_len(topics) > 0);
    tpl_doc_t *d = prompt_doc("coding-agent/prompts/tools/eval.md", ctx);
    const char *k;
    json_t *v;
    json_obj_foreach(topics, i, k, v) tpl_doc_add(d, "inlineTopics", TPL_APPEND, json_sv(v), 0);
    char *desc = prompt_doc_render(d);
    tpl_doc_free(d);
    json_free(topics);
    json_free(ctx);
    return desc;
}

void eval_set_tool_names(agent_tool_t *t, const json_t *names) {
    eval_state_t *st = t->ud;
    json_free(st->tool_names);
    st->tool_names = json_clone(names);
    char *d = eval_description(st->env, names);
    free(t->description);
    t->description = d;
    /* the timeout default follows tools.maxTimeout (EvalTool.parameters reads the session settings) */
    json_free(t->parameters);
    t->parameters = eval_schema();
}

/* omp 345271b1b4: kernels are keyed by session; a session transition (/new, resume, fork) releases the previous
 * session's kernel and `sh` shell so the next cell starts fresh instead of reusing the old session's state */
void eval_release_session(agent_tool_t *t) {
    if (!t || t->execute != eval_execute) return;
    eval_state_t *st = t->ud;
    pthread_mutex_lock(&st->mu);
    kernel_stop(st);
    pthread_mutex_unlock(&st->mu);
    pthread_mutex_lock(&st->shmu);
    shell_free(st->sh);
    st->sh = NULL;
    pthread_mutex_unlock(&st->shmu);
}

/* evalTimeoutSchema(tools.maxTimeout): the timeout field's description states the default and any configured ceiling */
static char *eval_timeout_description(void) {
    double max_timeout = settings_num("tools.maxTimeout", 0);
    sb_t b = SB_INIT;
    sb_append(&b, "Cell deadline in seconds (default ");
    json_js_num_sb(&b, eval_clamp_timeout_ex(false, 0, max_timeout));
    sb_appendf(&b, "); nonzero values clamp to %d\xe2\x80\x93%d; 0 disables it.", EVAL_TIMEOUT_MIN, EVAL_TIMEOUT_MAX);
    if (max_timeout > 0) {
        sb_append(&b, " Configured tools.maxTimeout: ");
        json_js_num_sb(&b, max_timeout);
        sb_append(&b, "s (effective ceiling ");
        json_js_num_sb(&b, eval_clamp_timeout_ex(true, EVAL_TIMEOUT_MAX, max_timeout));
        sb_append(&b, "s).");
    }
    return sb_detach(&b);
}

static json_t *eval_schema(void) {
    json_t *s = schema_lit("{\"type\":\"object\",\"properties\":{\"language\":{\"const\":\"py\",\"description\":"
                           "\"\\\"py\\\": Python\"},\"code\":{\"type\":\"string\","
                           "\"description\":\"Code or standalone % command.\"},\"title\":{\"type\":"
                           "\"string\"},\"timeout\":{\"type\":\"number\"},"
                           "\"reset\":{\"type\":\"boolean\",\"description\":\"Wipe only this kernel.\"}},\"required\":["
                           "\"language\",\"code\"],\"additionalProperties\":false}");
    json_set(json_get_obj(json_get_obj(s, "properties"), "timeout"), "description", json_str_own(eval_timeout_description()));
    return s;
}

agent_tool_t *tool_eval_new(tool_env_t *env) {
    char *py = find_python();
    if (!py) return NULL; /* runtime unavailable: tool not offered */
    free(py);
    char *desc = eval_description(env, NULL);
    json_t *s = eval_schema();
    agent_tool_t *t = agent_tool_new("eval", "Eval", desc, s, eval_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    t->intent_mode = INTENT_OMIT; /* eval.ts derives the intent from the cell (function intent) */
    eval_state_t *st = xcalloc(1, sizeof(*st));
    st->env = env;
    st->self = t;
    pthread_mutex_init(&st->mu, NULL);
    pthread_mutex_init(&st->cmu, NULL);
    pthread_mutex_init(&st->shmu, NULL);
    pthread_cond_init(&st->wcv, NULL);
    t->ud = st;
    t->destroy = eval_destroy;
    t->doc_topics = eval_doc_topics;
    return t;
}
