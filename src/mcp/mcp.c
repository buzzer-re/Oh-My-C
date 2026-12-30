#define _GNU_SOURCE
#include "mcp.h"
#include "mcperr.h"
#include "elicit.h"

#include "ai/toolschema.h"
#include "config/settings.h"
#include "core/fs.h"
#include "core/proc.h"
#include "net/http.h"
#include "text/regex.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

/* protocol.ts: the 2026-07-28 revision (stateless: discovery, per-request _meta) and the newest handshake-era one */
#define MCP_PROTOCOL_VERSION "2026-07-28"
#define MCP_LEGACY_PROTOCOL_VERSION "2025-11-25"
#define MCP_MAX_ROUND_TRIPS 8          /* input_required rounds a request may take */
#define PROBE_DISCOVER_GRACE_MS 250    /* how long a server that answered initialize may still answer server/discover */
static json_t *project_roots(void);

typedef enum { T_STDIO, T_HTTP, T_SSE } transport_t;

/* lifecycle of a managed server */
typedef enum { S_CONNECTING, S_READY, S_FAILED } sstate_t;

typedef struct {
    int64_t id;
    json_t *result; /* owned response object */
    bool done;
    int64_t progress_at; /* mono ms of the last notifications/progress for this request's progress token (0: none) */
} pending_t;

struct mcp_server {
    char *name;
    json_t *cfg;
    /* per-session tool views (MCPManager #scopedTools): a tool added while a call to this server ran is visible only
     * to the scopes listed here (tool name -> [scope]); a tool absent here is visible to every scope */
    json_t *scoped;
    int inflight_calls;
    int tool_refreshes;           /* tools/list refreshes announced and not finished */
    bool call_provoked;           /* the pending refresh answers a list_changed received during a call */
    pthread_mutex_t refresh_mu;   /* one tools/list refresh at a time: a later list holds what an earlier notice announced */
    transport_t transport;
    char *url;          /* http/sse */
    char *post_url;     /* sse: endpoint for POST */
    char *session_id;   /* streamable http Mcp-Session-Id */
    bool modern;        /* speaks MCP 2026-07-28 (server/discover answered); else the initialize handshake */
    char *protocol;     /* the legacy session's negotiated protocolVersion (MCP-Protocol-Version on HTTP) */
    pthread_t listen_th;
    bool listen_started;
    http_headers_t headers;
    child_t child;
    bool child_started;
    pthread_t reader;
    bool reader_started;
    volatile bool closing;
    volatile sig_atomic_t cancel; /* aborts HTTP requests and the SSE stream when closing */
    volatile int *ext_cancel;     /* probe: caller's cancel flag */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    VEC(pending_t *) pending;
    int64_t next_id;
    /* catalogs (guarded by mu once the server is shared) */
    json_t *tools;      /* tools/list result array */
    json_t *cached_tools; /* MCPToolCache hit when the startup window closed with the server still connecting:
                           * registered as deferred tools while it is not connected (NULL: none) */
    json_t *prompts;    /* prompts/list result array (servers advertising the prompts capability), or NULL */
    json_t *resources;  /* resources/list (servers advertising resources), or NULL */
    json_t *templates;  /* resources/templates/list, or NULL */
    json_t *caps;       /* initialize capabilities */
    json_t *info;       /* initialize serverInfo */
    json_t *subscribed; /* URIs subscribed with resources/subscribe, or NULL */
    char *instructions;
    char *error;
    char *eof_error; /* stdio EOF before a response: the subprocess exit status (StdioTransport) */
    char *eof_code;  /* its MCPTransportError code: the exit code or the signal name, NULL when still running */
    char *www_auth; /* last 401 challenge (OAuth discovery) */
    char *login_unusable; /* why the stored OAuth login was not sent (MCPOAuthLoginRequiredError), guarded by mu */
    bool login_polled;    /* the store was reread for this connect (a login another process saved) */
    int http_status; /* last HTTP error status */
    bool no_oauth;   /* probe without stored OAuth tokens (config key "_noOAuth") */
    bool connected;  /* transport alive */
    sstate_t state;
    int64_t timeout_ms;
    int refs;
    mcp_manager_t *mgr; /* NULL for probes */
};

struct mcp_manager {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    VEC(mcp_server_t *) servers;
    mcp_callbacks_t cb;
    bool notifications;
    bool tool_cache; /* MCPToolCache enabled (mcp_set_tool_cache) */
    json_t *tool_scopes; /* per-session views opened so far (scope -> true) */
    int bg; /* background threads still using the manager */
    bool closing;
};

static void srv_ref(mcp_server_t *s) { __atomic_add_fetch(&s->refs, 1, __ATOMIC_SEQ_CST); }
static void server_free(mcp_server_t *s);
static void srv_unref(mcp_server_t *s) {
    if (s && __atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST) == 0) server_free(s);
}

/* ---------- config ---------- */

static char *expand_env(const char *s) {
    sb_t b = SB_INIT;
    for (const char *p = s; *p; p++) {
        if (p[0] == '$' && p[1] == '{') {
            const char *e = strchr(p, '}');
            if (e) {
                char *name = xstrndup(p + 2, (size_t)(e - p - 2));
                char *def = strstr(name, ":-");
                const char *val;
                if (def) {
                    *def = 0;
                    val = env_get(name);
                    if (!val) val = def + 2;
                } else {
                    val = env_get(name);
                }
                sb_append(&b, val ? val : "");
                free(name);
                p = e;
                continue;
            }
        }
        sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

static void expand_tree(json_t *j) {
    if (json_is_str(j)) {
        char *e = expand_env(j->u.str.s);
        free(j->u.str.s);
        j->u.str.s = e;
        j->u.str.len = strlen(e);
    } else if (json_is_arr(j)) {
        for (size_t i = 0; i < j->u.arr.n; i++) expand_tree(j->u.arr.items[i]);
    } else if (json_is_obj(j)) {
        for (size_t i = 0; i < j->u.obj.n; i++) expand_tree(j->u.obj.vals[i]);
    }
}

static void add_servers_ex(json_t *out, json_t *disabled, json_t *forced, const char *path, const char *map_path, const char *provider);
static void add_servers(json_t *out, json_t *disabled, const char *path, const char *map_path, const char *provider) {
    add_servers_ex(out, disabled, NULL, path, map_path, provider);
}

static void add_servers_ex(json_t *out, json_t *disabled, json_t *forced, const char *path, const char *map_path, const char *provider) {
    size_t n;
    char *s = fs_read(path, &n);
    if (!s) return;
    json_t *j = json_parse(s, n, NULL);
    free(s);
    if (!json_is_obj(j)) {
        json_free(j);
        return;
    }
    json_t *dis = json_get_arr(j, "disabledServers"), *x;
    if (disabled) json_arr_foreach(dis, i, x) if (json_is_str(x)) json_push_str(disabled, json_sv(x));
    if (forced) json_arr_foreach(json_get_arr(j, "enabledServers"), i, x) if (json_is_str(x)) json_push_str(forced, json_sv(x));
    json_t *map = json_path(j, map_path);
    if (!json_is_obj(map) && strcmp(map_path, "mcpServers") == 0) map = json_get_obj(j, "servers");
    const char *k;
    json_t *v;
    json_obj_foreach(map, i, k, v) {
        if (!json_is_obj(v) || json_get(out, k)) continue;
        json_t *c = json_clone(v);
        json_set_str(c, "_source", path);
        json_set_str(c, "_provider", provider);
        json_set(out, k, c);
    }
    json_free(j);
}

/* process.platform (mcp.h) */
const char *mcp_node_platform(void) {
#if defined(_WIN32)
    return "win32";
#elif defined(__APPLE__)
    return "darwin";
#elif defined(__ANDROID__)
    return "android";
#elif defined(__CYGWIN__)
    return "cygwin";
#elif defined(__linux__)
    return "linux";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__OpenBSD__)
    return "openbsd";
#elif defined(__NetBSD__)
    return "netbsd";
#elif defined(__sun)
    return "sunos";
#elif defined(_AIX)
    return "aix";
#elif defined(__HAIKU__)
    return "haiku";
#else
    return "linux";
#endif
}

/* parseMcpPlatforms: an array of known process.platform values, else NULL (a typo such as "windows" must not hide the
 * server everywhere, so the list is ignored and the server runs everywhere) */
static json_t *mcp_platforms(json_t *v) {
    static const char *const KNOWN[] = {"aix",     "android", "cygwin",  "darwin", "freebsd", "haiku",
                                        "linux",   "netbsd",  "openbsd", "sunos",  "win32"};
    if (!json_is_arr(v)) return NULL;
    const json_t *x;
    json_arr_foreach(v, i, x) {
        bool ok = false;
        for (size_t k = 0; json_is_str(x) && k < ARRAY_LEN(KNOWN); k++) ok = ok || !strcmp(json_sv(x), KNOWN[k]);
        if (!ok) return NULL;
    }
    return v;
}

static bool listed_in(const json_t *arr, const char *name) {
    const json_t *x;
    json_arr_foreach(arr, i, x) if (json_is_str(x) && !strcmp(json_sv(x), name)) return true;
    return false;
}

json_t *mcp_discover_config(const char *cwd) { return mcp_discover_config_ex(cwd, NULL, NULL); }

json_t *mcp_discover_config_ex(const char *cwd, const json_t *allowed, json_t **drops) {
    if (drops) *drops = json_obj();
    json_t *out = json_obj();
    json_t *disabled = json_arr(), *forced = json_arr();
    bool project = settings_bool("mcp.enableProjectConfig", true) && project_trusted();
    static const struct {
        const char *rel, *provider;
    } proj[] = {{".omc/mcp.json", "OMP"},         {".omp/mcp.json", "OMP"},         {".omc/.mcp.json", "OMP"},
                {".omp/.mcp.json", "OMP"},        {"mcp.json", "MCP Config"},      {".mcp.json", "MCP Config"},
                {".claude/.mcp.json", "Claude Code"}, {".claude/mcp.json", "Claude Code"}};
    for (size_t i = 0; project && i < ARRAY_LEN(proj); i++) {
        char *p = path_join(cwd, proj[i].rel);
        add_servers(out, NULL, p, "mcpServers", proj[i].provider);
        free(p);
    }
    /* the user mcp.json owns the disabledServers denylist and the enabledServers allowlist */
    char *up = omc_agent_path("mcp.json");
    add_servers_ex(out, disabled, forced, up, "mcpServers", "OMP");
    free(up);
    char *up2 = omc_agent_path(".mcp.json");
    add_servers(out, NULL, up2, "mcpServers", "OMP");
    free(up2);
    /* omp 55237d7e69: Claude Code's and Cursor's user-level MCP configs (~/.claude.json, ~/.cursor) are not read */
    json_t *x;
    /* the session allow-list (mcp.allowedServers, --only-mcp): every other name is not part of this session at all */
    if (!allowed) allowed = settings_get("mcp.allowedServers");
    if (json_len(allowed))
        for (size_t i = json_len(out); i > 0; i--)
            if (!listed_in(allowed, out->u.obj.keys[i - 1])) json_del(out, out->u.obj.keys[i - 1]);
    json_arr_foreach(disabled, i, x) json_del(out, json_sv(x));
    json_t *sd = settings_get("mcp.disabledServers");
    json_arr_foreach(sd, i, x) if (json_is_str(x)) json_del(out, json_sv(x));
    /* drop explicitly disabled (isMcpServerEnabled: the allowlist overrides only an entry's `enabled: false`); a
     * `platforms` list (OMP-specific: native and mcp.json files) that omits this OS suppresses the same way, and only
     * an enable by name (the user enabledServers list) outranks it: the entry's own `enabled: true` describes the
     * platforms it lists */
    for (size_t i = 0; i < json_len(out);) {
        json_t *c = out->u.obj.vals[i];
        const char *name = out->u.obj.keys[i];
        bool listed = listed_in(forced, name);
        if (!listed && json_is_bool(json_get(c, "enabled")) && !json_get_bool(c, "enabled", true)) {
            json_del(out, name);
            continue;
        }
        json_t *pl = str_eq(json_get_str(c, "_provider"), "Claude Code") ? NULL : mcp_platforms(json_get(c, "platforms"));
        if (listed || !pl || listed_in(pl, mcp_node_platform())) {
            i++;
            continue;
        }
        if (drops) {
            sb_t r = SB_INIT;
            json_t *p;
            json_arr_foreach(pl, k, p) sb_appendf(&r, "%s%s", k ? ", " : "", json_sv(p));
            json_t *d = json_obj();
            json_set_str(d, "kind", "platform");
            json_set(d, "reason", json_str_own(xasprintf("configured for %s, not %s", r.len ? r.s : "no platform", mcp_node_platform())));
            json_set_str(d, "source", json_get_str(c, "_source"));
            json_set(*drops, name, d);
            sb_free(&r);
        }
        json_del(out, name);
    }
    json_free(disabled);
    json_free(forced);
    expand_tree(out);
    return out;
}

/* ---------- JSON-RPC plumbing ---------- */

static void handle_notification(mcp_server_t *s, const char *method, const json_t *params);

static int send_msg(mcp_server_t *s, const json_t *msg, char **err);

static void deliver(mcp_server_t *s, json_t *msg) {
    if (!json_is_obj(msg)) {
        json_free(msg);
        return;
    }
    json_t *idj = json_get(msg, "id");
    if (json_is_num(idj) && (json_get(msg, "result") || json_get(msg, "error"))) {
        int64_t id = idj->is_int ? idj->u.num.i : json_d2i(idj->u.num.d);
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->pending.n; i++) {
            if (s->pending.v[i]->id == id && !s->pending.v[i]->done) {
                s->pending.v[i]->result = msg;
                s->pending.v[i]->done = true;
                msg = NULL;
                pthread_cond_broadcast(&s->cv);
                break;
            }
        }
        pthread_mutex_unlock(&s->mu);
        json_free(msg);
        return;
    }
    const char *method = json_get_str(msg, "method");
    if (method && !idj && !strcmp(method, "notifications/progress")) {
        /* routeProgressNotification: progress for a request's token shows the server is still working on it */
        const json_t *params = json_get(msg, "params"), *tok = json_get(params, "progressToken");
        if (json_is_num(tok) && json_is_num(json_get(params, "progress"))) {
            int64_t id = tok->is_int ? tok->u.num.i : json_d2i(tok->u.num.d);
            pthread_mutex_lock(&s->mu);
            for (size_t i = 0; i < s->pending.n; i++)
                if (s->pending.v[i]->id == id && !s->pending.v[i]->done) s->pending.v[i]->progress_at = mono_ms();
            pthread_cond_broadcast(&s->cv);
            pthread_mutex_unlock(&s->mu);
        }
        json_free(msg);
        return;
    }
    if (method && !idj) { /* server notification */
        handle_notification(s, method, json_get(msg, "params"));
        json_free(msg);
        return;
    }
    /* server -> client request (e.g. ping, roots/list): answer minimal */
    if (method && idj) {
        json_t *resp = json_obj();
        json_set_str(resp, "jsonrpc", "2.0");
        json_set(resp, "id", json_clone(idj));
        if (!strcmp(method, "ping")) json_set(resp, "result", json_obj());
        else if (!strcmp(method, "roots/list")) {
            json_t *r = json_obj();
            json_set(r, "roots", project_roots());
            json_set(resp, "result", r);
        } else {
            json_t *e = json_obj();
            json_set_int(e, "code", -32601);
            json_set_str(e, "message", "Method not found");
            json_set(resp, "error", e);
        }
        if (s->transport == T_STDIO) {
            char *werr = NULL; /* send_msg writes the whole line (a large id could exceed one pipe write) */
            if (send_msg(s, resp, &werr) != 0) LOGW("mcp %s: reply to %s failed: %s", s->name, method, werr ? werr : "?");
            free(werr);
        }
        json_free(resp);
    }
    json_free(msg);
}

/* Bun's signalCode: the signal's SIG* name */
static const char *sig_name(int sig) {
    static const struct {
        int n;
        const char *name;
    } T[] = {{SIGHUP, "SIGHUP"}, {SIGINT, "SIGINT"}, {SIGQUIT, "SIGQUIT"}, {SIGILL, "SIGILL"}, {SIGABRT, "SIGABRT"},
             {SIGBUS, "SIGBUS"}, {SIGFPE, "SIGFPE"}, {SIGKILL, "SIGKILL"}, {SIGSEGV, "SIGSEGV"}, {SIGPIPE, "SIGPIPE"},
             {SIGALRM, "SIGALRM"}, {SIGTERM, "SIGTERM"}, {SIGUSR1, "SIGUSR1"}, {SIGUSR2, "SIGUSR2"}};
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (T[i].n == sig) return T[i].name;
    return "SIGKILL";
}

static void *stdio_reader(void *p) {
    mcp_server_t *s = p;
    sb_t line = SB_INIT;
    char buf[65536];
    while (!s->closing) {
        struct pollfd pf = {s->child.out_fd, POLLIN, 0};
        int r = poll(&pf, 1, 200);
        if (r <= 0) continue;
        ssize_t n = read(s->child.out_fd, buf, sizeof buf);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (line.len < (64u << 20)) sb_putc(&line, buf[i]);
                continue;
            }
            if (line.len) deliver(s, json_parse(line.s, line.len, NULL));
            sb_clear(&line);
        }
    }
    sb_free(&line);
    /* StdioTransport EOF (omp b45330e867): the exit status, peeked without reaping (the child is reaped at close),
     * waited for up to 100 ms; a process still alive keeps the closed-stdout wording */
    char *eof = NULL, *code = NULL;
    pid_t pid = s->child.pid;
    if (!s->closing && pid > 0) {
        siginfo_t si;
        int64_t until = mono_ms() + 100;
        for (;;) {
            memset(&si, 0, sizeof si);
            if (waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == pid) break;
            si.si_pid = 0;
            if (mono_ms() >= until) break;
            sleep_ms(10);
        }
        if (si.si_pid == pid && si.si_code == CLD_EXITED) {
            eof = xasprintf("MCP subprocess exited with code %d before responding", si.si_status);
            code = xasprintf("%d", si.si_status);
        } else if (si.si_pid == pid && (si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED)) {
            eof = xasprintf("MCP subprocess was killed by %s before responding", sig_name(si.si_status));
            code = xstrdup(sig_name(si.si_status));
        } else eof = xstrdup("MCP subprocess closed stdout before responding");
    }
    pthread_mutex_lock(&s->mu);
    s->connected = false;
    if (eof) {
        free(s->eof_error);
        free(s->eof_code);
        s->eof_error = eof;
        s->eof_code = code;
    }
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* SSE delivery for streamable HTTP POST responses and legacy SSE */
typedef struct {
    mcp_server_t *s;
    sse_parser_t sse;
    sb_t body;
    bool is_sse;
    int status;
    char *auth_server; /* a 401's or 403's `Mcp-Auth-Server` header */
} post_ctx_t;

static int post_sse_cb(void *ud, const char *event, const char *data, size_t len) {
    post_ctx_t *c = ud;
    UNUSED(event);
    deliver(c->s, json_parse(data, len, NULL));
    return 0;
}

/* #statusError: `HTTP 401: <body> [WWW-Authenticate: ...; Mcp-Auth-Server: ...]`; the older SSE transport names no headers. s->mu held. */
static char *unauthorized(const post_ctx_t *c) {
    const char *www = c->s->transport == T_HTTP ? c->s->www_auth : NULL, *server = c->s->transport == T_HTTP ? c->auth_server : NULL;
    sb_t b = SB_INIT;
    sb_appendf(&b, "HTTP %d: %s", c->status, c->body.s ? c->body.s : "");
    if (www || server) sb_append(&b, " [");
    if (www) sb_appendf(&b, "WWW-Authenticate: %s%s", www, server ? "; " : "");
    if (server) sb_appendf(&b, "Mcp-Auth-Server: %s", server);
    if (www || server) sb_putc(&b, ']');
    char *message = mcp_sanitize_diag(sb_cstr(&b), MCP_MAX_MESSAGE_CHARS);
    sb_free(&b);
    return message;
}

static int post_hdr(void *ud, int status, const http_headers_t *h) {
    post_ctx_t *c = ud;
    c->status = status;
    if (status == 401 || status == 403) {
        const char *w = http_headers_get(h, "WWW-Authenticate");
        pthread_mutex_lock(&c->s->mu);
        free(c->s->www_auth);
        c->s->www_auth = w ? xstrdup(w) : NULL;
        pthread_mutex_unlock(&c->s->mu);
        const char *a = http_headers_get(h, "Mcp-Auth-Server");
        free(c->auth_server);
        c->auth_server = a ? xstrdup(a) : NULL;
    }
    const char *ct = http_headers_get(h, "Content-Type");
    c->is_sse = ct && str_istr(ct, "text/event-stream");
    const char *sid = http_headers_get(h, "Mcp-Session-Id");
    if (sid) {
        pthread_mutex_lock(&c->s->mu);
        free(c->s->session_id);
        c->s->session_id = xstrdup(sid);
        pthread_mutex_unlock(&c->s->mu);
    }
    return 0;
}

static int post_data(void *ud, const char *d, size_t n) {
    post_ctx_t *c = ud;
    if (c->is_sse && c->status < 300) return sse_feed(&c->sse, d, n);
    if (c->body.len < (64u << 20)) sb_appendn(&c->body, d, n);
    return 0;
}

/* Bearer token from a stored MCP OAuth credential unless the config sets Authorization itself. A login that can no
 * longer authorize a request is not sent: the server is tried without credentials, since it may serve anonymous
 * requests, and the reason is kept for the connected warning and a refusal (omp #resolveConnectConfig). */
static void add_oauth(mcp_server_t *s, http_headers_t *h) {
    if (s->no_oauth || http_headers_get(h, "Authorization")) return;
    pthread_mutex_lock(&s->mu);
    bool poll = !s->login_polled;
    s->login_polled = true;
    pthread_mutex_unlock(&s->mu);
    char *why = NULL;
    char *tok = mcp_oauth_bearer(s->url, poll, &why);
    if (tok && *tok) {
        char *v = xasprintf("Bearer %s", tok);
        http_headers_set(h, "Authorization", v);
        free(v);
    }
    free(tok);
    pthread_mutex_lock(&s->mu);
    free(s->login_unusable);
    s->login_unusable = why;
    pthread_mutex_unlock(&s->mu);
}

/* encodeMcpHeaderValue: as-is when plain visible ASCII (and not the sentinel shape), else =?base64?...?= of its UTF-8 */
static char *mcp_header_value(const char *v) {
    size_t n = strlen(v);
    bool plain = true;
    for (size_t i = 0; i < n && plain; i++) {
        unsigned char c = (unsigned char)v[i];
        bool edge = i == 0 || i == n - 1;
        plain = (c >= 0x21 && c <= 0x7e) || (!edge && (c == 0x20 || c == '\t'));
    }
    bool sentinel = n >= 12 && !strncmp(v, "=?base64?", 9) && !strcmp(v + n - 2, "?=");
    if (plain && !sentinel) return xstrdup(v);
    char *b = base64_encode((const unsigned char *)v, n);
    char *r = xasprintf("=?base64?%s?=", b);
    free(b);
    return r;
}

/* MCP_CLIENT_INFO (protocol.ts): the identity omp declares in both eras, kept 1:1 */
static json_t *mcp_client_info(void) {
    json_t *ci = json_obj();
    json_set_str(ci, "name", "omp-coding-agent");
    json_set_str(ci, "version", "1.0.0");
    return ci;
}

/* requestMeta: the _meta every 2026-07-28 request carries (revision, capabilities, identity); a request declares
 * exactly the capabilities of the asks it can answer: roots always, form elicitation only where a form can be shown
 * (MCP_ASK_CAPABILITIES) */
static json_t *request_meta(bool elicit) {
    json_t *m = json_obj();
    json_set_str(m, "io.modelcontextprotocol/protocolVersion", MCP_PROTOCOL_VERSION);
    json_set(m, "io.modelcontextprotocol/clientCapabilities",
             json_parse_str(elicit ? "{\"roots\":{},\"elicitation\":{\"form\":{}}}" : "{\"roots\":{}}"));
    json_t *ci = mcp_client_info();
    json_set(m, "io.modelcontextprotocol/clientInfo", ci);
    return m;
}

/* withRequestMeta: the required request metadata merged over any caller _meta (a progress token) */
static json_t *with_request_meta_caps(json_t *params, bool elicit) {
    if (!params) params = json_obj();
    json_t *meta = json_get_obj(params, "_meta");
    if (!meta) {
        meta = json_obj();
        json_set(params, "_meta", meta);
    }
    json_t *rm = request_meta(elicit);
    const char *k;
    json_t *v;
    json_obj_foreach(rm, i, k, v) json_set(meta, k, json_clone(v));
    json_free(rm);
    return params;
}

static json_t *with_request_meta(json_t *params) { return with_request_meta_caps(params, false); }

/* projectRoots: the session's project directory as the one root */
static json_t *project_roots(void) {
    char *cwd = get_cwd();
    json_t *roots = json_arr(), *r = json_obj();
    char *uri = xasprintf("file://%s", cwd);
    json_set_str(r, "uri", uri);
    const char *base = strrchr(cwd, '/');
    json_set_str(r, "name", base && base[1] ? base + 1 : cwd);
    json_push(roots, r);
    free(uri);
    free(cwd);
    return roots;
}

static int http_send(mcp_server_t *s, const json_t *msg, char **err);
/* a request's own HTTP bounds (tools/call deadlines), else the server's timeout */
static __thread int64_t tl_http_total = -1, tl_http_idle = -1;
/* #statusError: the JSON-RPC error a modern server put in the body of a failed POST, captured for the request that asked
 * (tl_want_status_rpc) and taken by it (owned) */
static __thread json_t *tl_status_rpc;
static __thread bool tl_want_status_rpc;

/* jsonRpcErrorOf: {code: number, message: string, data?} */
static bool json_rpc_error_of(const json_t *e) { return json_is_obj(e) && json_is_num(json_get(e, "code")) && json_is_str(json_get(e, "message")); }

static int http_send(mcp_server_t *s, const json_t *msg, char **err) {
    char *body = json_dump(msg, 0);
    http_headers_t h = {0};
    for (size_t i = 0; i < s->headers.n; i++) http_headers_add(&h, s->headers.v[i].name, s->headers.v[i].value);
    add_oauth(s, &h);
    http_headers_set(&h, "Content-Type", "application/json");
    http_headers_set(&h, "Accept", "application/json, text/event-stream");
    pthread_mutex_lock(&s->mu);
    const char *method = json_get_str(msg, "method");
    if (s->modern && method) {
        /* #postHeaders: every message is its own POST carrying the request metadata headers */
        const json_t *params = json_get_obj(msg, "params");
        const char *ver = json_get_str(json_get_obj(params, "_meta"), "io.modelcontextprotocol/protocolVersion");
        http_headers_set(&h, "MCP-Protocol-Version", ver ? ver : MCP_PROTOCOL_VERSION);
        http_headers_set(&h, "Mcp-Method", method);
        const char *np = !strcmp(method, "tools/call") || !strcmp(method, "prompts/get") ? "name"
                         : !strcmp(method, "resources/read")                         ? "uri"
                                                                                      : NULL;
        const char *nv = np ? json_get_str(params, np) : NULL;
        if (nv) {
            char *enc = mcp_header_value(nv);
            http_headers_set(&h, "Mcp-Name", enc);
            free(enc);
        }
    } else {
        if (s->session_id) http_headers_set(&h, "Mcp-Session-Id", s->session_id);
        /* Streamable HTTP echoes the negotiated version on every request after initialize */
        if (s->connected && s->protocol) http_headers_set(&h, "MCP-Protocol-Version", s->protocol);
    }
    pthread_mutex_unlock(&s->mu);
    post_ctx_t c = {.s = s};
    sse_init(&c.sse, post_sse_cb, &c);
    const char *url = s->transport == T_SSE ? s->post_url : s->url;
    http_req_t req = {.method = "POST", .url = url, .headers = &h, .body = body, .body_len = strlen(body),
                      .timeout_ms = tl_http_total >= 0 ? tl_http_total : s->timeout_ms ? s->timeout_ms + 5000 : 0,
                      .idle_timeout_ms = tl_http_idle > 0 ? tl_http_idle : 0, .on_headers = post_hdr, .on_data = post_data,
                      .ud = &c, .max_redirects = 5, .cancel = &s->cancel};
    http_resp_t r;
    int rc = http_request(&req, &r);
    if (rc == 0 && c.is_sse) sse_finish(&c.sse);
    if (rc != 0) {
        *err = xstrdup(r.error ? r.error : "request failed");
    } else if (c.status == 401) {
        s->http_status = 401;
        /* a server that refuses the credential-less connect: the skipped login needs renewal */
        pthread_mutex_lock(&s->mu);
        *err = s->login_unusable ? xstrdup(s->login_unusable) : unauthorized(&c);
        pthread_mutex_unlock(&s->mu);
        rc = -1;
    } else if (c.status >= 400) {
        s->http_status = c.status;
        *err = xasprintf("HTTP %d: %.300s", c.status, sb_cstr(&c.body));
        rc = -1;
        /* a modern server reports protocol errors (header mismatch, unsupported version, unknown method) as a JSON-RPC
         * error body under a 4xx status: that error is the server's own answer, the status its cause */
        if (tl_want_status_rpc && s->modern && method && c.status != 403 && c.body.len) {
            json_t *j = json_parse(c.body.s, c.body.len, NULL);
            if (json_rpc_error_of(json_get(j, "error"))) {
                json_free(tl_status_rpc);
                tl_status_rpc = json_take(j, "error");
            }
            json_free(j);
        }
    } else if (!c.is_sse && c.body.len && s->transport == T_HTTP) {
        json_t *j = json_parse(c.body.s, c.body.len, NULL);
        if (json_is_arr(j)) {
            for (size_t i = 0; i < json_len(j); i++) deliver(s, json_clone(json_at(j, i)));
            json_free(j);
        } else {
            deliver(s, j);
        }
    }
    sse_free(&c.sse);
    sb_free(&c.body);
    free(c.auth_server);
    http_resp_free(&r);
    http_headers_free(&h);
    free(body);
    return rc;
}

static int send_msg(mcp_server_t *s, const json_t *msg, char **err) {
    if (s->transport == T_STDIO) {
        char *line = json_dump(msg, 0);
        sb_t b = SB_INIT;
        sb_append(&b, line);
        sb_putc(&b, '\n');
        free(line);
        pthread_mutex_lock(&s->mu);
        size_t off = 0;
        int rc = 0;
        while (off < b.len) {
            ssize_t w = write(s->child.in_fd, b.s + off, b.len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EPIPE && s->connected) break; /* it just exited: the reader reports how, as omp's onExit does */
                rc = -1;
                *err = errno == EPIPE && s->eof_error ? xstrdup(s->eof_error) : xasprintf("write to %s failed: %s", s->name, strerror(errno));
                break;
            }
            off += (size_t)w;
        }
        pthread_mutex_unlock(&s->mu);
        sb_free(&b);
        return rc;
    }
    return http_send(s, msg, err);
}

static const char *transport_kind(const mcp_server_t *s) { return s->transport == T_STDIO ? "stdio" : "http"; }

/* a failed send as normalizeMCPTransportError sees Bun's error */
static void fail_from_send(mcp_server_t *s, const char *err, mcp_fail_t *fail) {
    if (!fail) return;
    const char *e = err ? err : "request failed";
    if (strstr(e, "Connection refused")) /* Bun: code ConnectionRefused */
        mcp_fail_normalize(fail, transport_kind(s), "send", "Unable to connect. Is the computer able to access the url?", "ConnectionRefused");
    else mcp_fail_normalize(fail, transport_kind(s), s->transport == T_STDIO ? "send" : "receive", e, NULL);
}

static json_t *mcp_request_ex(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, char **err,
                              mcp_fail_t *fail);

json_t *mcp_request(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, char **err) {
    return mcp_request_ex(s, method, params, timeout_ms, err, NULL);
}

/* a request bounded by timeout_ms, restarted by progress for its token but never past max_total_ms (MCPRequestDeadline);
 * progress adds _meta.progressToken (the request id) */
static json_t *mcp_request_dl(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, int64_t max_total_ms,
                              bool progress, tool_ctx_t *ectx, char **err, mcp_fail_t *fail);

static json_t *mcp_request_ex(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, char **err,
                              mcp_fail_t *fail) {
    return mcp_request_dl(s, method, params, timeout_ms, timeout_ms, false, NULL, err, fail);
}

static json_t *mcp_request_once(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, int64_t max_total_ms,
                                bool progress, bool elicit, char **err, mcp_fail_t *fail);

static mcp_elicit_hooks_t g_elicit;

void mcp_set_elicit_hooks(const mcp_elicit_hooks_t *h) { g_elicit = *h; }

/* requestWithInput: a 2026-07-28 server may answer tools/call, prompts/get and resources/read with input_required;
 * roots are always supplied, and form elicitations when the request is a tool call `ectx` whose session can show the
 * user a form; each retry is the original request plus this round's answers, asks answered one after another */
static json_t *mcp_request_dl(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, int64_t max_total_ms,
                              bool progress, tool_ctx_t *ectx, char **err, mcp_fail_t *fail) {
    bool mrtr = s->modern && (!strcmp(method, "tools/call") || !strcmp(method, "prompts/get") || !strcmp(method, "resources/read"));
    if (!mrtr) return mcp_request_once(s, method, params, timeout_ms, max_total_ms, progress, false, err, fail);
    bool elicit = ectx && g_elicit.can && g_elicit.ask && g_elicit.can(ectx);
    json_t *orig = params ? params : json_obj();
    for (int round = 0; round < MCP_MAX_ROUND_TRIPS; round++) {
        json_t *attempt = json_clone(orig);
        if (round > 0 && fail) mcp_fail_free(fail);
        json_t *r = mcp_request_once(s, method, attempt, timeout_ms, max_total_ms, progress, elicit, err, fail);
        if (!r) {
            json_free(orig);
            return NULL;
        }
        const char *rt = json_get_str(r, "resultType");
        if (!rt || !strcmp(rt, "complete")) {
            json_free(orig);
            return r;
        }
        if (strcmp(rt, "input_required")) {
            *err = xasprintf("Unsupported MCP result type: %s", rt);
            json_free(r);
            json_free(orig);
            return NULL;
        }
        const json_t *asks = json_get_obj(r, "inputRequests");
        const json_t *state = json_get(r, "requestState");
        if (!asks && !state) {
            *err = xasprintf("MCP server \"%s\" asked for input on %s without saying which", s->name, method);
            json_free(r);
            json_free(orig);
            return NULL;
        }
        json_del(orig, "requestState");
        json_del(orig, "inputResponses");
        if (state) json_set(orig, "requestState", json_clone(state));
        if (asks) {
            json_t *answers = json_obj();
            const char *k;
            json_t *ask;
            json_obj_foreach((json_t *)asks, i, k, ask) {
                const char *asked = json_get_str(ask, "method");
                json_t *a = NULL;
                if (str_eq(asked, "roots/list")) {
                    a = json_obj();
                    json_set(a, "roots", project_roots());
                } else if (elicit && str_eq(asked, "elicitation/create")) {
                    json_t *req = mcp_elicit_decode(s->name, method, json_get(ask, "params"), err);
                    if (req) a = g_elicit.ask(ectx, s->name, req, err);
                    json_free(req);
                } else {
                    *err = xasprintf("MCP server \"%s\" asked for unsupported input \"%s\" on %s", s->name, asked ? asked : "undefined", method);
                }
                if (!a) {
                    json_free(answers);
                    json_free(r);
                    json_free(orig);
                    return NULL;
                }
                json_set(answers, k, a);
            }
            json_set(orig, "inputResponses", answers);
        }
        json_free(r);
    }
    *err = xasprintf("MCP server \"%s\" still asked for input on %s after %d round trips", s->name, method, MCP_MAX_ROUND_TRIPS);
    json_free(orig);
    return NULL;
}

static json_t *mcp_request_once(mcp_server_t *s, const char *method, json_t *params, int64_t timeout_ms, int64_t max_total_ms,
                                bool progress, bool elicit, char **err, mcp_fail_t *fail) {
    *err = NULL;
    pending_t *p = xcalloc(1, sizeof(*p));
    pthread_mutex_lock(&s->mu);
    p->id = ++s->next_id;
    vec_push(&s->pending, p);
    pthread_mutex_unlock(&s->mu);
    json_t *msg = json_obj();
    json_set_str(msg, "jsonrpc", "2.0");
    json_set_int(msg, "id", p->id);
    json_set_str(msg, "method", method);
    if (s->modern) params = with_request_meta_caps(params, elicit);
    if (progress) { /* withProgressToken */
        if (!params) params = json_obj();
        json_t *meta = json_get_obj(params, "_meta");
        if (!meta) {
            meta = json_obj();
            json_set(params, "_meta", meta);
        }
        json_set_int(meta, "progressToken", p->id);
    }
    if (params) json_set(msg, "params", params);
    if (s->transport == T_HTTP && max_total_ms != timeout_ms) {
        /* the response rides in the POST: bounded whole by the cap, and between bytes (progress) by the deadline */
        tl_http_total = max_total_ms > 0 ? max_total_ms + 5000 : 0;
        tl_http_idle = timeout_ms > 0 ? timeout_ms + 5000 : 24 * 3600 * 1000LL;
    }
    int64_t started = mono_ms();
    json_free(tl_status_rpc);
    tl_status_rpc = NULL;
    tl_want_status_rpc = true;
    int rc = send_msg(s, msg, err);
    tl_want_status_rpc = false;
    tl_http_total = tl_http_idle = -1;
    json_free(msg);
    if (rc != 0 && tl_status_rpc) {
        json_t *e = tl_status_rpc;
        tl_status_rpc = NULL;
        free(*err);
        *err = xasprintf("%s (code %lld)", json_get_str(e, "message"), (long long)json_get_int(e, "code", 0));
        mcp_fail_json_rpc(fail, transport_kind(s), e);
        json_free(e);
    } else if (rc != 0) fail_from_send(s, *err, fail);
    json_t *result = NULL;
    pthread_mutex_lock(&s->mu);
    int64_t limit = timeout_ms;
    if (rc == 0) {
        /* streamable HTTP delivers the response inside the POST; stdio/SSE responses arrive on the reader */
        while (!p->done && s->transport != T_HTTP && s->connected && !s->closing && !(s->ext_cancel && *s->ext_cancel)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&s->cv, &s->mu, &ts);
            if (timeout_ms > 0) {
                /* progress restarts the deadline, never past the request's hard cap */
                int64_t base = p->progress_at ? p->progress_at : started, cap = started + max_total_ms;
                int64_t deadline = MIN(base + timeout_ms, cap);
                if (mono_ms() > deadline) {
                    limit = cap < base + timeout_ms ? max_total_ms : timeout_ms;
                    break;
                }
            }
        }
        if (p->done) {
            json_t *e = json_get(p->result, "error");
            if (e) {
                *err = xasprintf("%s (code %lld)", json_get_str(e, "message") ? json_get_str(e, "message") : "error",
                                 (long long)json_get_int(e, "code", 0));
                mcp_fail_json_rpc(fail, transport_kind(s), e);
            } else result = json_take(p->result, "result");
        } else if (s->ext_cancel && *s->ext_cancel) {
            *err = xstrdup("Aborted");
        } else if (s->connected || s->transport == T_HTTP) {
            *err = xasprintf("%s: %s timed out", s->name, method);
            char *m = xasprintf("Request timeout after %lldms", (long long)limit);
            mcp_fail_set(fail, transport_kind(s), "receive", "timeout", false, m, NULL);
            free(m);
            if (s->transport != T_HTTP) { /* sendCancellation: the server need not finish what its caller gave up on */
                json_t *cn = json_obj(), *cp = json_obj();
                json_set_str(cn, "jsonrpc", "2.0");
                json_set_str(cn, "method", "notifications/cancelled");
                json_set_int(cp, "requestId", p->id);
                char *why = xasprintf("Request timed out after %lldms", (long long)limit);
                json_set_str(cp, "reason", why);
                free(why);
                json_set(cn, "params", cp);
                pthread_mutex_unlock(&s->mu);
                char *e2 = NULL;
                send_msg(s, cn, &e2);
                free(e2);
                json_free(cn);
                pthread_mutex_lock(&s->mu);
            }
        } else {
            /* the stdio transport's EOF (with the subprocess exit status): the request was written, so it is never
             * replayed */
            *err = s->eof_error ? xstrdup(s->eof_error) : xasprintf("%s: server disconnected", s->name);
            mcp_fail_set(fail, "stdio", "receive", "eof", false,
                         s->eof_error ? s->eof_error : "MCP subprocess closed stdout before responding", s->eof_code);
        }
    }
    for (size_t i = 0; i < s->pending.n; i++) {
        if (s->pending.v[i] == p) {
            memmove(s->pending.v + i, s->pending.v + i + 1, (s->pending.n - i - 1) * sizeof(void *));
            s->pending.n--;
            break;
        }
    }
    pthread_mutex_unlock(&s->mu);
    json_free(p->result);
    free(p);
    return result;
}

static void notify(mcp_server_t *s, const char *method) {
    json_t *msg = json_obj();
    json_set_str(msg, "jsonrpc", "2.0");
    json_set_str(msg, "method", method);
    char *err = NULL;
    send_msg(s, msg, &err);
    free(err);
    json_free(msg);
}

/* legacy SSE: background GET stream; first "endpoint" event gives the POST url */
typedef struct {
    mcp_server_t *s;
    sse_parser_t sse;
} sse_bg_t;

static int sse_bg_event(void *ud, const char *event, const char *data, size_t len) {
    sse_bg_t *c = ud;
    if (!strcmp(event, "endpoint")) {
        char *ep = xstrndup(data, len);
        char *abs = url_resolve(c->s->url, ep);
        pthread_mutex_lock(&c->s->mu);
        free(c->s->post_url);
        c->s->post_url = abs;
        pthread_cond_broadcast(&c->s->cv);
        pthread_mutex_unlock(&c->s->mu);
        free(ep);
    } else {
        deliver(c->s, json_parse(data, len, NULL));
    }
    return c->s->closing ? 1 : 0;
}

static int sse_bg_data(void *ud, const char *d, size_t n) { return sse_feed(&((sse_bg_t *)ud)->sse, d, n); }

static void *sse_reader(void *p) {
    mcp_server_t *s = p;
    sse_bg_t c = {.s = s};
    sse_init(&c.sse, sse_bg_event, &c);
    http_headers_t h = {0};
    for (size_t i = 0; i < s->headers.n; i++) http_headers_add(&h, s->headers.v[i].name, s->headers.v[i].value);
    http_headers_set(&h, "Accept", "text/event-stream");
    add_oauth(s, &h);
    http_req_t req = {.method = "GET", .url = s->url, .headers = &h, .on_data = sse_bg_data, .ud = &c,
                      .idle_timeout_ms = 24 * 3600 * 1000LL, .cancel = &s->cancel};
    http_resp_t r;
    http_request(&req, &r);
    http_resp_free(&r);
    http_headers_free(&h);
    sse_free(&c.sse);
    pthread_mutex_lock(&s->mu);
    s->connected = false;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* ---------- server lifecycle ---------- */

static mcp_server_t *server_new(const char *name, const json_t *cfg) {
    mcp_server_t *s = xcalloc(1, sizeof(*s));
    s->name = xstrdup(name);
    s->cfg = json_clone(cfg);
    s->refs = 1;
    s->state = S_CONNECTING;
    pthread_mutex_init(&s->mu, NULL);
    pthread_mutex_init(&s->refresh_mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->child.in_fd = s->child.out_fd = s->child.err_fd = -1;
    const char *type = json_get_str(cfg, "type");
    const char *url = json_get_str(cfg, "url");
    if (!url) url = json_get_str(cfg, "serverUrl");
    if (str_eq(type, "sse")) s->transport = T_SSE;
    else if (str_eq(type, "http") || str_eq(type, "streamable-http") || (!json_get_str(cfg, "command") && url)) s->transport = T_HTTP;
    else s->transport = T_STDIO;
    if (url) s->url = xstrdup(url);
    s->no_oauth = json_get_bool(cfg, "_noOAuth", false);
    const char *k;
    json_t *v;
    json_obj_foreach(json_get_obj(cfg, "headers"), i, k, v) if (json_is_str(v)) http_headers_add(&s->headers, k, json_sv(v));
    const char *env_to = env_get("OMP_MCP_TIMEOUT_MS");
    if (!env_to) env_to = env_get("OMC_MCP_TIMEOUT_MS");
    s->timeout_ms = env_to ? strtoll(env_to, NULL, 10) : json_get_int(cfg, "timeout", 30000);
    return s;
}

/* stop the transport: pending requests fail, readers end */
static void server_close(mcp_server_t *s) {
    s->closing = true;
    s->cancel = 1;
    pthread_mutex_lock(&s->mu);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    if (s->child_started) child_kill(&s->child, SIGTERM);
}

static void server_free(mcp_server_t *s) {
    server_close(s);
    if (s->child_started) child_close(&s->child);
    if (s->reader_started) pthread_join(s->reader, NULL);
    if (s->listen_started) pthread_join(s->listen_th, NULL);
    free(s->protocol);
    free(s->eof_error);
    free(s->eof_code);
    json_free(s->cfg);
    json_free(s->tools);
    json_free(s->cached_tools);
    json_free(s->prompts);
    json_free(s->resources);
    json_free(s->templates);
    json_free(s->caps);
    json_free(s->info);
    json_free(s->subscribed);
    http_headers_free(&s->headers);
    free(s->name);
    free(s->url);
    free(s->post_url);
    free(s->session_id);
    free(s->instructions);
    free(s->www_auth);
    free(s->login_unusable);
    free(s->error);
    vec_free(&s->pending);
    pthread_mutex_destroy(&s->mu);
    pthread_mutex_destroy(&s->refresh_mu);
    json_free(s->scoped);
    pthread_cond_destroy(&s->cv);
    free(s);
}

static json_t *list_all(mcp_server_t *s, const char *method, const char *key, char **err_out);

/* serverSupportsResources / serverSupportsPrompts */
static bool cap(mcp_server_t *s, const char *name) { return json_get(s->caps, name) != NULL; }

static void subscribe_uris(mcp_server_t *s, const json_t *uris, bool on) {
    json_t *u;
    json_arr_foreach(uris, i, u) {
        if (!json_is_str(u)) continue;
        json_t *p = json_obj();
        json_set_str(p, "uri", json_sv(u));
        char *err = NULL;
        json_t *r = mcp_request(s, on ? "resources/subscribe" : "resources/unsubscribe", p, s->timeout_ms, &err);
        json_free(r);
        free(err);
    }
}

static json_t *resource_uris(const json_t *resources) {
    json_t *uris = json_arr(), *r;
    json_arr_foreach(resources, i, r) if (json_get_str(r, "uri")) json_push_str(uris, json_get_str(r, "uri"));
    return uris;
}

/* ---------- MCP 2026-07-28 era probe and handshakes (host/peers.ts, legacy-session.ts) ---------- */

/* MCP_LEGACY_INITIALIZE_PARAMS: roots are the only server request answered */
static json_t *legacy_init_params(void) {
    json_t *params = json_obj();
    json_set_str(params, "protocolVersion", MCP_LEGACY_PROTOCOL_VERSION);
    json_set(params, "capabilities", json_parse_str("{\"roots\":{\"listChanged\":false}}"));
    json_t *ci = mcp_client_info();
    json_set(params, "clientInfo", ci);
    return params;
}

/* discoverResultOf: a server/discover answer names its versions and capabilities. A server that does not list this
 * revision is handshake-era, whatever else its discover answer says (omp db6582fc08). */
static bool discover_result(const json_t *r) {
    if (!json_is_obj(json_get(r, "capabilities"))) return false;
    const json_t *v;
    json_arr_foreach(json_get_arr(r, "supportedVersions"), i, v) if (str_eq(json_sv(v), MCP_PROTOCOL_VERSION)) return true;
    return false;
}

/* isModernErrorCode: errors specific to MCP 2026-07-28 (header mismatch, missing capability, unsupported version) */
static bool modern_error_code(int64_t c) { return c == -32020 || c == -32021 || c == -32022; }

enum { ERA_UNKNOWN, ERA_MODERN, ERA_LEGACY };

/* eraOfDiscoverError: the era a failed server/discover names by itself. An unsupported-version error (-32022) means a
 * handshake-era server only when its data.supported (all strings) lists a revision this client speaks there; a missing,
 * malformed or future-only list stays modern (omp ac3b31acb8). */
static int era_of_discover_error(int64_t code, const json_t *data) {
    if (code != -32022) return modern_error_code(code) ? ERA_MODERN : ERA_UNKNOWN;
    static const char *const LEGACY[] = {MCP_LEGACY_PROTOCOL_VERSION, "2025-06-18", "2025-03-26", "2024-11-05"};
    const json_t *sup = json_is_obj(data) ? json_get(data, "supported") : NULL, *v;
    bool all_str = json_is_arr(sup), handshake = false;
    json_arr_foreach((json_t *)sup, i, v) {
        if (!json_is_str(v)) all_str = false;
        for (size_t k = 0; json_is_str(v) && k < ARRAY_LEN(LEGACY); k++) handshake = handshake || str_eq(json_sv(v), LEGACY[k]);
    }
    return all_str && handshake ? ERA_LEGACY : ERA_MODERN;
}

static pending_t *req_start(mcp_server_t *s, const char *method, json_t *params, char **err) {
    pending_t *p = xcalloc(1, sizeof *p);
    pthread_mutex_lock(&s->mu);
    p->id = ++s->next_id;
    vec_push(&s->pending, p);
    pthread_mutex_unlock(&s->mu);
    json_t *msg = json_obj();
    json_set_str(msg, "jsonrpc", "2.0");
    json_set_int(msg, "id", p->id);
    json_set_str(msg, "method", method);
    json_set(msg, "params", params);
    int rc = send_msg(s, msg, err);
    json_free(msg);
    if (rc == 0) return p;
    pthread_mutex_lock(&s->mu);
    for (size_t i = 0; i < s->pending.n; i++)
        if (s->pending.v[i] == p) {
            memmove(s->pending.v + i, s->pending.v + i + 1, (s->pending.n - i - 1) * sizeof(void *));
            s->pending.n--;
            break;
        }
    pthread_mutex_unlock(&s->mu);
    free(p);
    return NULL;
}

static void req_drop(mcp_server_t *s, pending_t *p) {
    if (!p) return;
    pthread_mutex_lock(&s->mu);
    for (size_t i = 0; i < s->pending.n; i++)
        if (s->pending.v[i] == p) {
            memmove(s->pending.v + i, s->pending.v + i + 1, (s->pending.n - i - 1) * sizeof(void *));
            s->pending.n--;
            break;
        }
    pthread_mutex_unlock(&s->mu);
    json_free(p->result);
    free(p);
}

/* wait (s->mu held) until `a` or `b` is done, the transport ends or `deadline` (mono ms, 0: none) passes */
static void wait_either(mcp_server_t *s, pending_t *a, pending_t *b, int64_t deadline) {
    while (!(a && a->done) && !(b && b->done) && s->connected && !s->closing && !(s->ext_cancel && *s->ext_cancel)) {
        if (deadline && mono_ms() >= deadline) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&s->cv, &s->mu, &ts);
    }
}

/* the record of a legacy server's initialize answer; the session's version rides on later HTTP requests */
static int adopt_initialize(mcp_server_t *s, json_t *init, bool send_initialized, char **err) {
    if (!json_get_str(init, "protocolVersion")) {
        *err = xstrdup("MCP server answered initialize without a protocol version");
        return -1;
    }
    char *instr = json_get_str(init, "instructions") && json_get_bool(s->cfg, "instructions", true)
                      ? xstrdup(json_get_str(init, "instructions"))
                      : NULL;
    json_t *scaps = json_get_obj(init, "capabilities") ? json_clone(json_get_obj(init, "capabilities")) : json_obj();
    json_t *info = json_get_obj(init, "serverInfo") ? json_clone(json_get_obj(init, "serverInfo")) : json_obj();
    if (!json_get_str(info, "name")) json_set_str(info, "name", "unknown");
    if (!json_get_str(info, "version")) json_set_str(info, "version", "unknown");
    pthread_mutex_lock(&s->mu);
    s->modern = false;
    free(s->protocol);
    s->protocol = xstrdup(json_get_str(init, "protocolVersion"));
    s->instructions = instr;
    s->caps = scaps;
    s->info = info;
    s->connected = true;
    pthread_mutex_unlock(&s->mu);
    if (send_initialized) notify(s, "notifications/initialized");
    return 0;
}

/* discoverServer: capabilities, instructions and identity from a 2026-07-28 server's discover answer */
static void adopt_discover(mcp_server_t *s, const json_t *d) {
    char *instr = json_get_str(d, "instructions") && json_get_bool(s->cfg, "instructions", true) ? xstrdup(json_get_str(d, "instructions")) : NULL;
    json_t *caps = json_clone(json_get_obj(d, "capabilities"));
    const json_t *si = json_get_obj(json_get_obj(d, "_meta"), "io.modelcontextprotocol/serverInfo");
    json_t *info = json_obj();
    if (json_get_str(si, "name") && json_get_str(si, "version")) {
        json_set_str(info, "name", json_get_str(si, "name"));
        json_set_str(info, "version", json_get_str(si, "version"));
        if (json_get_str(si, "title")) json_set_str(info, "title", json_get_str(si, "title"));
    } else {
        json_set_str(info, "name", s->name);
        json_set_str(info, "version", "unknown");
    }
    pthread_mutex_lock(&s->mu);
    s->modern = true;
    s->instructions = instr;
    s->caps = caps;
    s->info = info;
    s->connected = true;
    pthread_mutex_unlock(&s->mu);
}

/* the subscriptions/listen request of the list-change stream: all three types, whatever the server advertises */
static json_t *listen_msg(mcp_server_t *s) {
    json_t *params = json_obj();
    json_set(params, "notifications", json_parse_str("{\"toolsListChanged\":true,\"promptsListChanged\":true,\"resourcesListChanged\":true}"));
    params = with_request_meta(params);
    json_t *msg = json_obj();
    json_set_str(msg, "jsonrpc", "2.0");
    pthread_mutex_lock(&s->mu);
    json_set_int(msg, "id", ++s->next_id);
    pthread_mutex_unlock(&s->mu);
    json_set_str(msg, "method", "subscriptions/listen");
    json_set(msg, "params", params);
    return msg;
}

/* an HTTP listen stream: the POST's SSE response carries the subscription's notifications until either side ends it */
static void *http_listen_main(void *arg) {
    mcp_server_t *s = arg;
    json_t *msg = listen_msg(s);
    char *err = NULL;
    tl_http_total = 0;
    tl_http_idle = 24 * 3600 * 1000LL;
    http_send(s, msg, &err);
    tl_http_total = tl_http_idle = -1;
    free(err);
    json_free(msg);
    return NULL;
}

/* ConnectionListens.openLists */
static void open_listen(mcp_server_t *s) {
    if (s->transport == T_HTTP) {
        if (pthread_create(&s->listen_th, NULL, http_listen_main, s) == 0) s->listen_started = true;
        return;
    }
    json_t *msg = listen_msg(s); /* stdio: notifications arrive tagged with its id; its answer ends the stream */
    char *err = NULL;
    send_msg(s, msg, &err);
    free(err);
    json_free(msg);
}

/* mcpUpstreams.probe + start: server/discover decides the era; a handshake-era server is opened with initialize */
static int era_handshake(mcp_server_t *s, char **err) {
    *err = NULL;
    int64_t bound = s->timeout_ms > 0 ? s->timeout_ms : 30000; /* PROBE_TIMEOUT_MS when the spec disables its own */
    json_t *discovered = NULL;
    bool modern = false;
    if (s->transport == T_STDIO) {
        /* initialize first: the handshake era requires it as the very first request (strict servers such as rmcp exit
         * on anything else); server/discover, asked only once the handshake is done, names the modern ones */
        int64_t deadline = mono_ms() + bound;
        pending_t *ip = req_start(s, "initialize", legacy_init_params(), err);
        if (!ip) return -1;
        pthread_mutex_lock(&s->mu);
        wait_either(s, ip, NULL, deadline);
        bool i_done = ip->done;
        pthread_mutex_unlock(&s->mu);
        json_t *init = i_done ? json_get(ip->result, "result") : NULL;
        const json_t *ie = i_done ? json_get_obj(ip->result, "error") : NULL;
        if (!ie && json_get_str(init, "protocolVersion")) {
            notify(s, "notifications/initialized"); /* openLegacySession */
            /* a server of both eras answers both; the modern answer wins. One that refuses or ignores the method is
             * classified from the initialize session */
            char *derr = NULL;
            pending_t *dp = req_start(s, "server/discover", with_request_meta(NULL), &derr);
            free(derr);
            if (dp) {
                pthread_mutex_lock(&s->mu);
                wait_either(s, dp, NULL, MIN(deadline, mono_ms() + PROBE_DISCOVER_GRACE_MS));
                bool d_done = dp->done;
                pthread_mutex_unlock(&s->mu);
                const json_t *dr = d_done && !json_get_obj(dp->result, "error") ? json_get(dp->result, "result") : NULL;
                if (discover_result(dr)) {
                    modern = true;
                    discovered = json_clone(dr);
                }
                req_drop(s, dp);
            }
            if (!modern) {
                int rc = adopt_initialize(s, init, false, err);
                req_drop(s, ip);
                return rc;
            }
            req_drop(s, ip);
        } else {
            if (!i_done)
                *err = s->eof_error ? xstrdup(s->eof_error) : xasprintf("MCP server did not answer within %lldms", (long long)bound);
            else if (ie)
                *err = xasprintf("%s (code %lld)", json_get_str(ie, "message") ? json_get_str(ie, "message") : "error",
                                 (long long)json_get_int(ie, "code", 0));
            else
                *err = xstrdup("MCP server answered initialize without a protocol version");
            req_drop(s, ip);
            /* the server refused the legacy handshake: it may be of the 2026-07-28 era alone, so ask its own question
             * before giving up */
            char *derr = NULL;
            pending_t *dp = req_start(s, "server/discover", with_request_meta(NULL), &derr);
            free(derr);
            if (!dp) return -1;
            pthread_mutex_lock(&s->mu);
            wait_either(s, dp, NULL, deadline);
            bool d_done = dp->done;
            pthread_mutex_unlock(&s->mu);
            if (d_done) {
                const json_t *e = json_get_obj(dp->result, "error");
                if (e) modern = era_of_discover_error(json_get_int(e, "code", 0), json_get(e, "data")) == ERA_MODERN;
                else if (discover_result(json_get(dp->result, "result"))) {
                    modern = true;
                    discovered = json_clone(json_get(dp->result, "result"));
                }
            }
            req_drop(s, dp);
            if (!modern) return -1;
        }
    } else if (s->transport == T_HTTP) {
        s->modern = true;
        mcp_fail_t fail = {0};
        json_t *r = mcp_request_ex(s, "server/discover", NULL, bound, err, &fail);
        s->modern = false;
        if (r && discover_result(r)) {
            modern = true;
            discovered = r;
            r = NULL;
        } else if (!r) {
            int era = fail.set && !strcmp(fail.failure, "json_rpc") && fail.code
                          ? era_of_discover_error(strtoll(fail.code, NULL, 10), fail.rpc_data)
                          : ERA_UNKNOWN;
            if (era == ERA_MODERN) modern = true;
            else if (era != ERA_LEGACY) {
                /* anything but a server's own answer or the statuses a handshake-era endpoint gives an unknown POST is
                 * the caller's to see: an auth challenge, an outage. A server that lists a handshake-era revision asked
                 * for the handshake, whatever status carried that. */
                int st = s->http_status;
                /* LEGACY_HTTP_STATUS: rmcp 0.2 answers an unknown method with a plain 415, newer rmcp with 422 (omp 1edd84f85c,
                 * d3d6cae623) */
                bool refused = st ? (st == 400 || st == 404 || st == 405 || st == 415 || st == 422)
                                  : (fail.set && !strcmp(fail.failure, "json_rpc"));
                if (!refused) {
                    mcp_fail_free(&fail);
                    return -1;
                }
            }
        }
        json_free(r);
        mcp_fail_free(&fail);
        if (!modern) {
            free(*err);
            *err = NULL;
            s->http_status = 0;
            pthread_mutex_lock(&s->mu);
            free(s->session_id);
            s->session_id = NULL;
            pthread_mutex_unlock(&s->mu);
        }
    }
    if (modern) {
        free(*err);
        *err = NULL;
        if (!discovered) { /* a modern-only error: ask again, as the client's discoverServer does */
            s->modern = true;
            discovered = mcp_request_ex(s, "server/discover", NULL, bound, err, NULL);
            if (!discovered) return -1;
            if (!json_is_obj(json_get(discovered, "capabilities"))) {
                json_free(discovered);
                *err = xasprintf("MCP server \"%s\" answered server/discover without capabilities", s->name);
                return -1;
            }
        }
        adopt_discover(s, discovered);
        json_free(discovered);
        open_listen(s);
        return 0;
    }
    /* legacy: the initialize handshake (SSE always) */
    json_t *init = mcp_request(s, "initialize", legacy_init_params(), s->timeout_ms, err);
    if (!init) return -1;
    int rc = adopt_initialize(s, init, true, err);
    json_free(init);
    return rc;
}

static int server_connect(mcp_server_t *s) {
    char *err = NULL;
    s->login_polled = false;
    if (s->transport == T_STDIO) {
        const char *cmd = json_get_str(s->cfg, "command");
        if (!cmd) {
            s->error = xstrdup("missing command");
            return -1;
        }
        strvec_t argv = {0};
        strvec_push(&argv, cmd);
        json_t *a;
        json_arr_foreach(json_get_arr(s->cfg, "args"), i, a) if (json_is_str(a)) strvec_push(&argv, json_sv(a));
        vec_push(&argv, NULL);
        strvec_t envv = {0};
        const char *k;
        json_t *v;
        json_obj_foreach(json_get_obj(s->cfg, "env"), i, k, v) if (json_is_str(v)) strvec_push_own(&envv, xasprintf("%s=%s", k, json_sv(v)));
        vec_push(&envv, NULL);
        /* an untrusted project is never where a server starts: `npx` and `python -m` ones load code from there. The server
         * still learns the project from its roots. */
        const char *cwd = json_get_str(s->cfg, "cwd");
        char *base = project_trusted() ? NULL : path_abs(cwd ? cwd : ".", omc_agent_dir());
        int rc = child_spawn((const char *const *)argv.v, base ? base : cwd, (const char *const *)envv.v, false, false, &s->child);
        free(base);
        argv.n--;
        envv.n--;
        strvec_free(&argv);
        strvec_free(&envv);
        if (rc != 0) {
            /* the runtime's spawn error, as omp shows it */
            if (errno == ENOENT) s->error = xasprintf("ENOENT: no such file or directory, posix_spawn '%s'", cmd);
            else if (errno == EACCES) s->error = xasprintf("EACCES: permission denied, posix_spawn '%s'", cmd);
            else s->error = xasprintf("failed to start %s: %s", cmd, strerror(errno));
            return -1;
        }
        s->child_started = true;
        free(s->eof_error); /* how the process before it ended */
        s->eof_error = NULL;
        s->connected = true;
        if (pthread_create(&s->reader, NULL, stdio_reader, s) == 0) s->reader_started = true;
    } else if (s->transport == T_SSE) {
        s->connected = true;
        if (pthread_create(&s->reader, NULL, sse_reader, s) == 0) s->reader_started = true;
        pthread_mutex_lock(&s->mu);
        int64_t deadline = mono_ms() + s->timeout_ms;
        while (!s->post_url && s->connected && !s->closing && mono_ms() < deadline &&
               !(s->ext_cancel && *s->ext_cancel)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        }
        bool ok = s->post_url != NULL;
        pthread_mutex_unlock(&s->mu);
        if (!ok) {
            s->error = xstrdup("SSE endpoint event not received");
            return -1;
        }
    }
    if (era_handshake(s, &err) != 0) {
        s->error = err ? err : xstrdup("initialize failed");
        return -1;
    }
    /* list tools (paginated) */
    json_t *tools = list_all(s, "tools/list", "tools", &err);
    if (!tools) {
        s->error = err ? err : xstrdup("tools/list failed");
        return -1;
    }
    pthread_mutex_lock(&s->mu);
    s->tools = tools;
    pthread_mutex_unlock(&s->mu);
    /* #loadServerResourcesAndPrompts: best-effort resource / prompt catalogs (MCP prompts become slash commands) */
    if (cap(s, "resources")) {
        json_t *res = list_all(s, "resources/list", "resources", NULL);
        json_t *tpl = list_all(s, "resources/templates/list", "resourceTemplates", NULL);
        pthread_mutex_lock(&s->mu);
        s->resources = res ? res : json_arr();
        s->templates = tpl ? tpl : json_arr();
        pthread_mutex_unlock(&s->mu);
    }
    if (cap(s, "prompts")) {
        json_t *pr = list_all(s, "prompts/list", "prompts", NULL);
        pthread_mutex_lock(&s->mu);
        s->prompts = pr ? pr : json_arr();
        pthread_mutex_unlock(&s->mu);
    }
    return 0;
}

/* ---------- manager ---------- */

/* the most recently created live manager serves mcp:// reads from tools */
static pthread_mutex_t g_default_mu = PTHREAD_MUTEX_INITIALIZER;
static mcp_manager_t *g_default;

mcp_manager_t *mcp_manager_new(void) {
    mcp_manager_t *m = xcalloc(1, sizeof(mcp_manager_t));
    pthread_mutex_init(&m->mu, NULL);
    pthread_cond_init(&m->cv, NULL);
    pthread_mutex_lock(&g_default_mu);
    g_default = m;
    pthread_mutex_unlock(&g_default_mu);
    return m;
}

static void bg_enter(mcp_manager_t *m) {
    pthread_mutex_lock(&m->mu);
    m->bg++;
    pthread_mutex_unlock(&m->mu);
}

static void bg_leave(mcp_manager_t *m) {
    pthread_mutex_lock(&m->mu);
    m->bg--;
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
}

void mcp_manager_free(mcp_manager_t *m) {
    if (!m) return;
    pthread_mutex_lock(&g_default_mu);
    if (g_default == m) g_default = NULL;
    pthread_mutex_unlock(&g_default_mu);
    pthread_mutex_lock(&m->mu);
    m->closing = true;
    memset(&m->cb, 0, sizeof m->cb);
    for (size_t i = 0; i < m->servers.n; i++) server_close(m->servers.v[i]);
    /* background connects / refreshes notice the closing transports; give them a moment to finish */
    int64_t deadline = mono_ms() + 3000;
    while (m->bg > 0 && mono_ms() < deadline) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&m->cv, &m->mu, &ts);
    }
    bool busy = m->bg > 0;
    pthread_mutex_unlock(&m->mu);
    for (size_t i = 0; i < m->servers.n; i++) srv_unref(m->servers.v[i]);
    vec_free(&m->servers);
    if (busy) return; /* a stuck thread still references the manager: leak it rather than free under it */
    pthread_mutex_destroy(&m->mu);
    pthread_cond_destroy(&m->cv);
    free(m);
}

void mcp_set_callbacks(mcp_manager_t *m, const mcp_callbacks_t *cb) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    if (cb) m->cb = *cb;
    else memset(&m->cb, 0, sizeof m->cb);
    pthread_mutex_unlock(&m->mu);
}

size_t mcp_server_count(mcp_manager_t *m) {
    if (!m) return 0;
    pthread_mutex_lock(&m->mu);
    size_t n = m->servers.n;
    pthread_mutex_unlock(&m->mu);
    return n;
}

/* a referenced snapshot of the servers (release with snap_free) */
typedef VEC(mcp_server_t *) srv_vec_t;
static void snapshot(mcp_manager_t *m, srv_vec_t *out) {
    memset(out, 0, sizeof *out);
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->servers.n; i++) {
        srv_ref(m->servers.v[i]);
        vec_push(out, m->servers.v[i]);
    }
    pthread_mutex_unlock(&m->mu);
}
static void snap_free(srv_vec_t *v) {
    for (size_t i = 0; i < v->n; i++) srv_unref(v->v[i]);
    vec_free(v);
}

static mcp_server_t *find_ref(mcp_manager_t *m, const char *name) {
    if (!m || !name) return NULL;
    mcp_server_t *s = NULL;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->servers.n && !s; i++)
        if (!strcmp(m->servers.v[i]->name, name)) {
            s = m->servers.v[i];
            srv_ref(s);
        }
    pthread_mutex_unlock(&m->mu);
    return s;
}

static sstate_t sstate(mcp_server_t *s) {
    pthread_mutex_lock(&s->mu);
    sstate_t st = s->state;
    pthread_mutex_unlock(&s->mu);
    return st;
}

static bool ready(mcp_server_t *s) { return sstate(s) == S_READY && s->connected && !s->closing; }

static void fire_tools_changed(mcp_server_t *s) {
    mcp_manager_t *m = s->mgr;
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    mcp_callbacks_t cb = m->cb;
    bool live = !m->closing && !s->closing;
    pthread_mutex_unlock(&m->mu);
    if (live && cb.tools_changed) cb.tools_changed(cb.ud, s->name);
}

static bool cache_on(mcp_manager_t *m) {
    if (!m) return false;
    pthread_mutex_lock(&m->mu);
    bool on = m->tool_cache;
    pthread_mutex_unlock(&m->mu);
    return on;
}

/* toolCache.set after a successful tools/list */
static void cache_tools(mcp_server_t *s) {
    if (!cache_on(s->mgr)) return;
    pthread_mutex_lock(&s->mu);
    json_t *tools = json_clone(s->tools);
    pthread_mutex_unlock(&s->mu);
    mcp_tool_cache_set(s->name, s->cfg, tools);
    json_free(tools);
}

void mcp_set_tool_cache(mcp_manager_t *m, bool on) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    m->tool_cache = on;
    pthread_mutex_unlock(&m->mu);
}

typedef struct {
    mcp_server_t *s;
    pthread_t th;
    volatile bool done;
    bool waited; /* the caller still waits for it (no late tools_changed) */
} conn_job_t;

static void *conn_thread(void *p) {
    conn_job_t *j = p;
    mcp_server_t *s = j->s;
    int rc = server_connect(s);
    if (rc != 0) LOGW("mcp %s: %s", s->name, s->error ? s->error : "failed");
    if (rc == 0) cache_tools(s);
    pthread_mutex_lock(&s->mu);
    s->state = rc == 0 ? S_READY : S_FAILED;
    pthread_cond_broadcast(&s->cv); /* deferred tool calls wait for the connection (waitForConnection) */
    pthread_mutex_unlock(&s->mu);
    /* mcp.notifications: subscribe to the new server's resources */
    if (rc == 0 && s->mgr) {
        pthread_mutex_lock(&s->mgr->mu);
        bool want = s->mgr->notifications;
        pthread_mutex_unlock(&s->mgr->mu);
        json_t *sub = json_get_obj(s->caps, "resources");
        if (want && json_get_bool(sub, "subscribe", false) && s->resources) {
            json_t *uris = resource_uris(s->resources);
            subscribe_uris(s, uris, true);
            pthread_mutex_lock(&s->mu);
            json_free(s->subscribed);
            s->subscribed = uris;
            pthread_mutex_unlock(&s->mu);
        }
    }
    mcp_manager_t *m = s->mgr;
    bool late;
    pthread_mutex_lock(&m->mu);
    late = !j->waited;
    j->done = true;
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    if (late) {
        /* nobody waits any more: the job is ours; announce a late connection */
        if (rc == 0) {
            pthread_mutex_lock(&m->mu);
            mcp_callbacks_t cb = m->cb;
            bool live = !m->closing && !s->closing;
            pthread_mutex_unlock(&m->mu);
            if (live && cb.connected) cb.connected(cb.ud, s->name);
            else fire_tools_changed(s);
        }
        srv_unref(s);
        free(j);
        bg_leave(m);
    }
    return NULL;
}

/* resolveMCPStartupTimeoutMs: the non-blocking discovery window for the initial connections. Startup waits at
 * most this long; servers still connecting finish in the background and announce their tools (omp issue #2100:
 * one unresponsive server used to block startup for the whole request timeout). 0 waits until all settle. */
int64_t mcp_startup_timeout_ms(void) {
    const char *raw = env_get("OMP_MCP_STARTUP_TIMEOUT_MS");
    if (!raw) raw = env_get("OMC_MCP_STARTUP_TIMEOUT_MS");
    if (raw && *raw) {
        char *end;
        double v = strtod(raw, &end);
        if (end != raw && !*end && v >= 0) return (int64_t)v;
        LOGW("Ignoring invalid OMP_MCP_STARTUP_TIMEOUT_MS env value; expected a non-negative number");
    }
    int64_t v = settings_int("mcp.startupTimeoutMs", 250);
    return v < 0 ? 250 : v;
}

/* ---------- tools/call deadlines (timeout.ts resolveMCPRequestDeadline) ---------- */

#define MCP_TOOL_CALL_TIMEOUT_MS 600000LL    /* default tools/call deadline */
#define MCP_TOOL_CALL_MAX_TOTAL_MS 3600000LL /* cap on a default-deadline call that keeps reporting progress */
#define TOOL_TIMEOUT_ARG_MARGIN_MS 30000LL   /* headroom over a tool's own requested wait */

static bool ends_ci(const char *s, const char *suf) {
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && !strcasecmp(s + n - m, suf);
}
static bool ends_cs(const char *s, const char *suf) {
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && !strcmp(s + n - m, suf);
}

/* requestedToolTimeoutMs: the longest wait a call's own arguments ask for (timeout, timeout_ms, timeoutInSeconds,
 * wait_seconds, ...); a bare timeout reads as seconds up to 1000 and as milliseconds above. -1 when none. */
int64_t mcp_requested_tool_timeout_ms(const json_t *args) {
    double longest = -1;
    const char *k;
    json_t *v;
    if (!json_is_obj(args)) return -1;
    json_obj_foreach((json_t *)args, i, k, v) {
        if (!json_is_num(v)) continue;
        double val = v->is_int ? (double)v->u.num.i : v->u.num.d;
        if (!(val > 0) || !isfinite(val)) continue;
        /* TIMEOUT_ARG /^(?:timeout|wait|deadline|max_?wait)/i */
        if (strncasecmp(k, "timeout", 7) && strncasecmp(k, "wait", 4) && strncasecmp(k, "deadline", 8) && strncasecmp(k, "max_wait", 8) &&
            strncasecmp(k, "maxwait", 7))
            continue;
        /* MILLISECONDS_ARG /(?:^|_)ms$|Ms$|_?millis(?:econds)?$/i */
        bool ms = ends_ci(k, "ms") || ends_ci(k, "millis") || ends_ci(k, "milliseconds");
        /* SECONDS_ARG /(?:^|_)(?:s|sec|secs|seconds?)$|Seconds?$|Secs?$/ */
        bool secs = false;
        static const char *const lo[] = {"s", "sec", "secs", "second", "seconds"};
        for (size_t j = 0; j < ARRAY_LEN(lo) && !secs; j++) {
            size_t n = strlen(k), m = strlen(lo[j]);
            secs = ends_cs(k, lo[j]) && (n == m || k[n - m - 1] == '_');
        }
        secs = secs || ends_cs(k, "Second") || ends_cs(k, "Seconds") || ends_cs(k, "Sec") || ends_cs(k, "Secs");
        double out = ms ? val : (secs || val <= 1000) ? val * 1000 : val;
        if (out > longest) longest = out;
    }
    return longest < 0 ? -1 : (int64_t)MIN(longest, 9.0e15);
}

/* the configured timeout (OMP_MCP_TIMEOUT_MS / OMC_MCP_TIMEOUT_MS, else the server's `timeout`): true when set */
static bool configured_timeout(const json_t *cfg, int64_t *out) {
    const char *raw = env_get("OMP_MCP_TIMEOUT_MS");
    if (!raw) raw = env_get("OMC_MCP_TIMEOUT_MS");
    if (raw) {
        char *end;
        char *t = str_trim(raw);
        double v = strtod(t, &end);
        bool ok = *t && !*end && isfinite(v) && v >= 0;
        free(t);
        if (ok) {
            *out = (int64_t)v;
            return true;
        }
    }
    const json_t *c = json_get(cfg, "timeout");
    if (json_is_num(c)) {
        *out = c->is_int ? c->u.num.i : json_d2i(c->u.num.d);
        return true;
    }
    return false;
}

/* resolveMCPRequestDeadline for tools/call: a configured timeout is a hard cap; without one 10 minutes, restarted by
 * progress up to an hour; neither shorter than the wait the call's arguments request */
void mcp_tool_call_deadline(const json_t *cfg, const json_t *args, int64_t *timeout_ms, int64_t *max_total_ms) {
    int64_t configured = 0;
    bool has = configured_timeout(cfg, &configured);
    int64_t base = has ? configured : MCP_TOOL_CALL_TIMEOUT_MS;
    if (base <= 0) {
        *timeout_ms = *max_total_ms = base;
        return;
    }
    int64_t requested = mcp_requested_tool_timeout_ms(args);
    int64_t t = requested < 0 ? base : MAX(base, requested + TOOL_TIMEOUT_ARG_MARGIN_MS);
    *timeout_ms = t;
    *max_total_ms = has ? t : MAX(t, MCP_TOOL_CALL_MAX_TOTAL_MS);
}

/* resolveMCPTimeoutMs: OMP_MCP_TIMEOUT_MS, else 30 s */
int64_t mcp_timeout_ms(void) {
    const char *raw = env_get("OMP_MCP_TIMEOUT_MS");
    if (!raw) raw = env_get("OMC_MCP_TIMEOUT_MS");
    if (raw && *raw) {
        char *end;
        double v = strtod(raw, &end);
        if (end != raw && !*end && v >= 0) return (int64_t)v;
        LOGW("Ignoring invalid OMP_MCP_TIMEOUT_MS env value; expected a non-negative number");
    }
    return 30000;
}

void mcp_wait_startup(mcp_manager_t *m, int64_t timeout_ms) {
    if (!m) return;
    int64_t deadline = mono_ms() + timeout_ms;
    for (;;) {
        srv_vec_t v;
        snapshot(m, &v);
        bool pending = false;
        for (size_t i = 0; i < v.n && !pending; i++) pending = sstate(v.v[i]) == S_CONNECTING;
        snap_free(&v);
        if (!pending || (timeout_ms > 0 && mono_ms() >= deadline)) return;
        usleep(20000);
    }
}

/* start connecting `s` (already in the manager); waits up to timeout_ms (0 = until every job settles). A job
 * still running after the wait finishes on its own. */
static void connect_wait(mcp_manager_t *m, mcp_server_t **srv, size_t n, int64_t timeout_ms) {
    conn_job_t **jobs = xcalloc(n ? n : 1, sizeof(conn_job_t *));
    for (size_t i = 0; i < n; i++) {
        jobs[i] = xcalloc(1, sizeof(conn_job_t));
        jobs[i]->s = srv[i];
        jobs[i]->waited = true;
        srv_ref(srv[i]);
        bg_enter(m);
        if (pthread_create(&jobs[i]->th, NULL, conn_thread, jobs[i]) != 0) {
            pthread_mutex_lock(&srv[i]->mu);
            srv[i]->state = S_FAILED;
            if (!srv[i]->error) srv[i]->error = xstrdup("cannot start connection thread");
            pthread_mutex_unlock(&srv[i]->mu);
            jobs[i]->done = true;
            jobs[i]->th = 0;
        }
    }
    int64_t deadline = mono_ms() + timeout_ms;
    pthread_mutex_lock(&m->mu);
    for (;;) {
        bool all = true;
        for (size_t i = 0; i < n; i++) all = all && jobs[i]->done;
        if (all || (timeout_ms > 0 && mono_ms() >= deadline)) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 20000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&m->cv, &m->mu, &ts);
    }
    bool *finished = xcalloc(n ? n : 1, sizeof(bool));
    pthread_t *owned_th = xcalloc(n ? n : 1, sizeof(pthread_t));
    for (size_t i = 0; i < n; i++) {
        finished[i] = jobs[i]->done;
        if (!finished[i]) {
            owned_th[i] = jobs[i]->th; /* read before handing over: the thread may free the job once it owns it */
            jobs[i]->waited = false;   /* the thread owns the job now */
        }
    }
    pthread_mutex_unlock(&m->mu);
    /* connectServers: a server still pending when the window closes gets its cached tools as DeferredMCPTools */
    bool use_cache = cache_on(m);
    for (size_t i = 0; i < n && use_cache; i++) {
        if (finished[i]) continue;
        json_t *cached = mcp_tool_cache_get(srv[i]->name, srv[i]->cfg);
        if (!cached) continue;
        pthread_mutex_lock(&srv[i]->mu);
        json_free(srv[i]->cached_tools);
        srv[i]->cached_tools = cached;
        pthread_mutex_unlock(&srv[i]->mu);
    }
    for (size_t i = 0; i < n; i++) {
        if (!finished[i]) {
            pthread_detach(owned_th[i]);
            continue;
        }
        if (jobs[i]->th) pthread_join(jobs[i]->th, NULL);
        srv_unref(jobs[i]->s);
        free(jobs[i]);
        bg_leave(m);
    }
    free(finished);
    free(owned_th);
    free(jobs);
}

static void remove_server_locked(mcp_manager_t *m, size_t i) {
    memmove(m->servers.v + i, m->servers.v + i + 1, (m->servers.n - i - 1) * sizeof(void *));
    m->servers.n--;
}

void mcp_connect_all(mcp_manager_t *m, const json_t *config, int64_t timeout_ms) {
    size_t n = json_len(config);
    if (!n || !m) return;
    mcp_server_t **srv = xcalloc(n, sizeof(mcp_server_t *));
    srv_vec_t old = {0};
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < n; i++) {
        const char *name = config->u.obj.keys[i];
        srv[i] = server_new(name, config->u.obj.vals[i]);
        srv[i]->mgr = m;
        for (size_t k = 0; k < m->servers.n; k++)
            if (!strcmp(m->servers.v[k]->name, name)) {
                mcp_server_t *o = m->servers.v[k];
                server_close(o);
                /* deferred tools stay registered until live ones replace them (#replaceServerTools) */
                pthread_mutex_lock(&o->mu);
                if (o->cached_tools && json_equal(o->cfg, srv[i]->cfg)) srv[i]->cached_tools = json_clone(o->cached_tools);
                pthread_mutex_unlock(&o->mu);
                vec_push(&old, o);
                remove_server_locked(m, k);
                break;
            }
        vec_push(&m->servers, srv[i]);
    }
    pthread_mutex_unlock(&m->mu);
    snap_free(&old); /* outside the lock: freeing joins reader threads that may take it */
    connect_wait(m, srv, n, timeout_ms);
    free(srv);
}

mcp_state_t mcp_connect_server(mcp_manager_t *m, const char *name, const json_t *cfg, int64_t timeout_ms) {
    if (!m || !name || !cfg) return MCP_DISCONNECTED;
    json_t *one = json_obj();
    json_set(one, name, json_clone(cfg));
    mcp_connect_all(m, one, timeout_ms);
    json_free(one);
    return mcp_server_state(m, name);
}

mcp_state_t mcp_reconnect_server(mcp_manager_t *m, const char *name, int64_t timeout_ms, char **err) {
    if (err) *err = NULL;
    mcp_server_t *s = find_ref(m, name);
    if (!s) {
        if (err) *err = xasprintf("Server \"%s\" not found", name);
        return MCP_DISCONNECTED;
    }
    json_t *cfg = json_clone(s->cfg);
    srv_unref(s);
    mcp_state_t st = mcp_connect_server(m, name, cfg, timeout_ms);
    json_free(cfg);
    if (st == MCP_DISCONNECTED && err) {
        mcp_server_t *n = find_ref(m, name);
        if (n) {
            pthread_mutex_lock(&n->mu);
            *err = n->error ? xstrdup(n->error) : NULL;
            pthread_mutex_unlock(&n->mu);
            srv_unref(n);
        }
    }
    return st;
}

bool mcp_disconnect_server(mcp_manager_t *m, const char *name) {
    if (!m || !name) return false;
    mcp_server_t *s = NULL;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->servers.n; i++)
        if (!strcmp(m->servers.v[i]->name, name)) {
            s = m->servers.v[i];
            remove_server_locked(m, i);
            break;
        }
    pthread_mutex_unlock(&m->mu);
    if (!s) return false;
    server_close(s);
    srv_unref(s);
    return true;
}

void mcp_disconnect_all(mcp_manager_t *m) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    srv_vec_t all = {0};
    for (size_t i = 0; i < m->servers.n; i++) vec_push(&all, m->servers.v[i]);
    m->servers.n = 0;
    pthread_mutex_unlock(&m->mu);
    for (size_t i = 0; i < all.n; i++) {
        server_close(all.v[i]);
        srv_unref(all.v[i]);
    }
    vec_free(&all);
}

mcp_state_t mcp_server_state(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    if (!s) return MCP_DISCONNECTED;
    sstate_t st = sstate(s);
    mcp_state_t r = st == S_CONNECTING ? MCP_CONNECTING : st == S_READY && s->connected ? MCP_CONNECTED : MCP_DISCONNECTED;
    srv_unref(s);
    return r;
}

char *mcp_login_warning(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    if (!s) return NULL;
    pthread_mutex_lock(&s->mu);
    char *w = s->state == S_READY && s->login_unusable ? xstrdup(s->login_unusable) : NULL;
    pthread_mutex_unlock(&s->mu);
    srv_unref(s);
    return w;
}

bool mcp_has_server(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    srv_unref(s);
    return s != NULL;
}

json_t *mcp_server_names(mcp_manager_t *m) {
    json_t *out = json_arr();
    if (!m) return out;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->servers.n; i++) json_push_str(out, m->servers.v[i]->name);
    pthread_mutex_unlock(&m->mu);
    return out;
}

json_t *mcp_connected_names(mcp_manager_t *m) {
    json_t *out = json_arr();
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++)
        if (ready(v.v[i])) json_push_str(out, v.v[i]->name);
    snap_free(&v);
    return out;
}

json_t *mcp_server_config(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    json_t *c = s ? json_clone(s->cfg) : NULL;
    srv_unref(s);
    return c;
}

/* clone a catalog field of a connected server under its lock */
static json_t *catalog(mcp_manager_t *m, const char *name, size_t off, bool empty_when_null) {
    mcp_server_t *s = find_ref(m, name);
    if (!s) return NULL;
    json_t *out = NULL;
    if (ready(s)) {
        pthread_mutex_lock(&s->mu);
        json_t *f = *(json_t **)((char *)s + off);
        out = f ? json_clone(f) : empty_when_null ? json_arr() : NULL;
        pthread_mutex_unlock(&s->mu);
    }
    srv_unref(s);
    return out;
}

json_t *mcp_server_tools(mcp_manager_t *m, const char *name) { return catalog(m, name, offsetof(mcp_server_t, tools), true); }
json_t *mcp_server_prompts(mcp_manager_t *m, const char *name) { return catalog(m, name, offsetof(mcp_server_t, prompts), true); }
json_t *mcp_server_capabilities(mcp_manager_t *m, const char *name) {
    return catalog(m, name, offsetof(mcp_server_t, caps), false);
}

json_t *mcp_server_resources(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    if (!s) return NULL;
    json_t *out = NULL;
    if (ready(s)) {
        out = json_obj();
        pthread_mutex_lock(&s->mu);
        json_set(out, "resources", s->resources ? json_clone(s->resources) : json_arr());
        json_set(out, "templates", s->templates ? json_clone(s->templates) : json_arr());
        pthread_mutex_unlock(&s->mu);
    }
    srv_unref(s);
    return out;
}

json_t *mcp_subscriptions(mcp_manager_t *m, const char *name) {
    mcp_server_t *s = find_ref(m, name);
    if (!s) return NULL;
    pthread_mutex_lock(&s->mu);
    json_t *out = s->subscribed && json_len(s->subscribed) ? json_clone(s->subscribed) : NULL;
    pthread_mutex_unlock(&s->mu);
    srv_unref(s);
    return out;
}

bool mcp_notifications_enabled(mcp_manager_t *m) {
    if (!m) return false;
    pthread_mutex_lock(&m->mu);
    bool on = m->notifications;
    pthread_mutex_unlock(&m->mu);
    return on;
}

typedef struct {
    mcp_server_t *s;
    bool on;
    json_t *uris;
} sub_job_t;

static void *sub_thread(void *p) {
    sub_job_t *j = p;
    mcp_server_t *s = j->s;
    subscribe_uris(s, j->uris, j->on);
    pthread_mutex_lock(&s->mu);
    json_free(s->subscribed);
    s->subscribed = j->on ? j->uris : NULL;
    pthread_mutex_unlock(&s->mu);
    if (!j->on) json_free(j->uris);
    mcp_manager_t *m = s->mgr;
    srv_unref(s);
    free(j);
    bg_leave(m);
    return NULL;
}

void mcp_set_notifications(mcp_manager_t *m, bool enabled) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    bool was = m->notifications;
    m->notifications = enabled;
    pthread_mutex_unlock(&m->mu);
    if (was == enabled) return;
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!ready(s)) continue;
        json_t *uris = NULL;
        pthread_mutex_lock(&s->mu);
        if (enabled && json_get_bool(json_get_obj(s->caps, "resources"), "subscribe", false) && s->resources)
            uris = resource_uris(s->resources);
        else if (!enabled && s->subscribed)
            uris = json_clone(s->subscribed);
        if (!enabled) {
            json_free(s->subscribed);
            s->subscribed = NULL;
        }
        pthread_mutex_unlock(&s->mu);
        if (!uris) continue;
        sub_job_t *j = xcalloc(1, sizeof *j);
        j->s = s;
        j->on = enabled;
        j->uris = uris;
        srv_ref(s);
        bg_enter(m);
        pthread_t th;
        if (pthread_create(&th, NULL, sub_thread, j) == 0) pthread_detach(th);
        else sub_thread(j);
    }
    snap_free(&v);
}

/* ---------- server notifications (#handleServerNotification) ---------- */

typedef struct {
    mcp_server_t *s;
    char *kind; /* tools / prompts / resources */
} refresh_job_t;

static const char *scope_key(const char *scope) { return scope ? scope : "owner"; }

static bool scope_listed(const json_t *scopes, const char *key) {
    const json_t *x;
    json_arr_foreach(scopes, i, x) if (str_eq(json_sv(x), key)) return true;
    return false;
}

/* #scopeAddedTools: tools the server does not serve yet start visible to no scope */
static void scope_added_tools_locked(mcp_server_t *s, const json_t *tools) {
    const json_t *t, *old;
    json_arr_foreach(tools, i, t) {
        const char *name = json_get_str(t, "name");
        bool known = !name;
        json_arr_foreach(s->tools, k, old) known = known || str_eq(json_get_str(old, "name"), name);
        if (known) continue;
        if (!s->scoped) s->scoped = json_obj();
        json_set(s->scoped, name, json_arr());
    }
}

/* #replaceServerTools: a scoped tool the server stopped serving is forgotten */
static void prune_scoped_locked(mcp_server_t *s, const json_t *tools) {
    for (size_t i = 0; s->scoped && i < s->scoped->u.obj.n;) {
        const char *name = s->scoped->u.obj.keys[i];
        bool present = false;
        const json_t *t;
        json_arr_foreach(tools, k, t) present = present || str_eq(json_get_str(t, "name"), name);
        if (present) i++;
        else json_del(s->scoped, name);
    }
}

static void *refresh_thread(void *p) {
    refresh_job_t *j = p;
    mcp_server_t *s = j->s;
    mcp_manager_t *m = s->mgr;
    if (!strcmp(j->kind, "tools")) {
        pthread_mutex_lock(&s->refresh_mu);
        /* claimed before the request: only a list requested after a call's notice can hold what that call added */
        pthread_mutex_lock(&s->mu);
        bool provoked = s->call_provoked;
        s->call_provoked = false;
        pthread_mutex_unlock(&s->mu);
        json_t *t = list_all(s, "tools/list", "tools", NULL);
        pthread_mutex_lock(&s->mu);
        if (t) {
            if (provoked) scope_added_tools_locked(s, t);
            prune_scoped_locked(s, t);
            json_free(s->tools);
            s->tools = t;
        } else if (provoked) {
            s->call_provoked = true;
        }
        pthread_mutex_unlock(&s->mu);
        if (t) {
            cache_tools(s);
            fire_tools_changed(s);
        }
        pthread_mutex_unlock(&s->refresh_mu);
        pthread_mutex_lock(&s->mu);
        s->tool_refreshes--;
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
    } else if (!strcmp(j->kind, "prompts")) {
        json_t *pr = list_all(s, "prompts/list", "prompts", NULL);
        if (pr) {
            pthread_mutex_lock(&s->mu);
            json_free(s->prompts);
            s->prompts = pr;
            pthread_mutex_unlock(&s->mu);
            pthread_mutex_lock(&m->mu);
            mcp_callbacks_t cb = m->cb;
            bool live = !m->closing && !s->closing;
            pthread_mutex_unlock(&m->mu);
            if (live && cb.prompts_changed) cb.prompts_changed(cb.ud, s->name);
        }
    } else {
        json_t *res = list_all(s, "resources/list", "resources", NULL);
        json_t *tpl = list_all(s, "resources/templates/list", "resourceTemplates", NULL);
        json_t *add = NULL, *drop = NULL;
        pthread_mutex_lock(&m->mu);
        bool notif = m->notifications;
        pthread_mutex_unlock(&m->mu);
        pthread_mutex_lock(&s->mu);
        if (res) {
            json_free(s->resources);
            s->resources = res;
        }
        if (tpl) {
            json_free(s->templates);
            s->templates = tpl;
        }
        /* keep the subscription set in step with the catalog */
        if (res && notif && json_get_bool(json_get_obj(s->caps, "resources"), "subscribe", false)) {
            json_t *now = resource_uris(res), *u;
            drop = json_arr();
            json_arr_foreach(s->subscribed, i, u) {
                bool keep = false;
                json_t *w;
                json_arr_foreach(now, k, w) keep = keep || str_eq(json_sv(u), json_sv(w));
                if (!keep) json_push(drop, json_clone(u));
            }
            add = json_clone(now);
            json_free(s->subscribed);
            s->subscribed = now;
        }
        pthread_mutex_unlock(&s->mu);
        if (drop && json_len(drop)) subscribe_uris(s, drop, false);
        if (add) subscribe_uris(s, add, true);
        json_free(add);
        json_free(drop);
    }
    free(j->kind);
    free(j);
    srv_unref(s);
    bg_leave(m);
    return NULL;
}

static void handle_notification(mcp_server_t *s, const char *method, const json_t *params) {
    if (!s->mgr || s->closing) return;
    const char *kind = NULL;
    if (!strcmp(method, "notifications/tools/list_changed")) kind = "tools";
    else if (!strcmp(method, "notifications/prompts/list_changed")) kind = "prompts";
    else if (!strcmp(method, "notifications/resources/list_changed")) kind = "resources";
    else if (!strcmp(method, "notifications/resources/updated")) {
        const char *uri = json_get_str(params, "uri");
        bool sub = false;
        pthread_mutex_lock(&s->mu);
        json_t *u;
        json_arr_foreach(s->subscribed, i, u) sub = sub || str_eq(json_sv(u), uri);
        pthread_mutex_unlock(&s->mu);
        if (!uri || !sub) return;
        mcp_manager_t *m = s->mgr;
        pthread_mutex_lock(&m->mu);
        mcp_callbacks_t cb = m->cb;
        bool live = !m->closing;
        pthread_mutex_unlock(&m->mu);
        if (live && cb.resource_updated) cb.resource_updated(cb.ud, s->name, uri);
        return;
    }
    if (!kind || sstate(s) != S_READY) return;
    if (!strcmp(kind, "tools")) {
        pthread_mutex_lock(&s->mu);
        /* a change announced during a call belongs to the sessions whose calls see it through */
        if (s->inflight_calls > 0) s->call_provoked = true;
        s->tool_refreshes++; /* before the call's reply can be read: settle_tool_call waits for this refresh */
        pthread_mutex_unlock(&s->mu);
    }
    /* the reader thread delivers responses: refresh on a thread of its own */
    refresh_job_t *j = xcalloc(1, sizeof *j);
    j->s = s;
    j->kind = xstrdup(kind);
    srv_ref(s);
    bg_enter(s->mgr);
    pthread_t th;
    if (pthread_create(&th, NULL, refresh_thread, j) == 0) pthread_detach(th);
    else {
        if (!strcmp(kind, "tools")) {
            pthread_mutex_lock(&s->mu);
            s->tool_refreshes--;
            pthread_mutex_unlock(&s->mu);
        }
        free(j->kind);
        free(j);
        srv_unref(s);
        bg_leave(s->mgr);
    }
}

/* ---------- one-off probe ---------- */

int mcp_probe(const char *name, const json_t *cfg, int64_t timeout_ms, volatile int *cancel, json_t **info, json_t **tools,
              char **err, bool *auth_required, char **www_auth) {
    if (info) *info = NULL;
    if (tools) *tools = NULL;
    if (err) *err = NULL;
    if (auth_required) *auth_required = false;
    if (www_auth) *www_auth = NULL;
    json_t *c = json_clone(cfg);
    expand_tree(c);
    mcp_server_t *s = server_new(name, c);
    json_free(c);
    if (timeout_ms > 0) s->timeout_ms = timeout_ms;
    s->ext_cancel = cancel;
    int rc = server_connect(s);
    if (cancel && *cancel) rc = -1;
    if (rc == 0) {
        if (info) *info = json_clone(s->info);
        if (tools) *tools = json_clone(s->tools);
    } else {
        if (err) *err = xstrdup(cancel && *cancel ? "Aborted" : s->error ? s->error : "connection failed");
        if (auth_required) *auth_required = s->http_status == 401 || s->http_status == 403;
        if (www_auth && s->www_auth) *www_auth = xstrdup(s->www_auth);
    }
    srv_unref(s);
    return rc;
}

json_t *mcp_probe_catalog(const char *name, const json_t *cfg, int64_t timeout_ms, char **err) {
    if (err) *err = NULL;
    json_t *c = json_clone(cfg);
    expand_tree(c);
    mcp_server_t *s = server_new(name, c);
    json_free(c);
    if (timeout_ms > 0) s->timeout_ms = timeout_ms;
    json_t *out = NULL;
    if (server_connect(s) == 0) {
        out = json_obj();
        json_set(out, "info", json_clone(s->info));
        json_set(out, "tools", json_clone(s->tools));
        json_set(out, "resources", s->resources ? json_clone(s->resources) : json_arr());
        json_set(out, "prompts", s->prompts ? json_clone(s->prompts) : json_arr());
    } else if (err) {
        *err = xstrdup(s->error ? s->error : "connection failed");
    }
    srv_unref(s);
    return out;
}

/* ---------- tool bridge ---------- */

static char *sanitize_part(const char *v, const char *fallback) {
    sb_t b = SB_INIT;
    bool us = false;
    for (const char *p = v; *p; p++) {
        char c = (char)tolower((unsigned char)*p);
        if (isalnum((unsigned char)c) || c == '_') {
            if (c == '_') {
                if (!us && b.len) sb_putc(&b, '_');
                us = true;
            } else {
                sb_putc(&b, c);
                us = false;
            }
        } else if (!us && b.len) {
            sb_putc(&b, '_');
            us = true;
        }
    }
    while (b.len && b.s[b.len - 1] == '_') sb_truncate(&b, b.len - 1);
    if (!b.len) {
        sb_free(&b);
        return xstrdup(fallback);
    }
    return sb_detach(&b);
}

char *mcp_tool_name(const char *server, const char *tool) {
    char *s = sanitize_part(server, "server"), *t = sanitize_part(tool, "tool");
    char *prefix = xasprintf("%s_", s);
    const char *tn = str_starts(t, prefix) ? t + strlen(prefix) : t;
    char *name = xasprintf("mcp__%s_%s", s, tn);
    if (strlen(name) > 64) {
        uint64_t h = hash_xx64(name, strlen(name), 0);
        char hs[16];
        int k = 0;
        const char *digits = "0123456789abcdefghijklmnopqrstuvwxyz";
        while (h && k < 8) {
            hs[k++] = digits[h % 36];
            h /= 36;
        }
        hs[k] = 0;
        name[64 - k - 1] = '_';
        memcpy(name + 64 - k, hs, (size_t)k + 1);
    }
    free(prefix);
    free(s);
    free(t);
    return name;
}

/* a discovery provider's id from its display name (`_provider`), as omp's SourceMeta carries both */
static const char *provider_id(const char *name) {
    static const char *const MAP[][2] = {{"OMP", "native"},       {"MCP Config", "mcp-json"}, {"Claude Code", "claude"},
                                         {"OpenCode", "opencode"}, {"OpenAI Codex", "codex"},  {"ACP Client", "acp"}};
    for (size_t i = 0; name && i < ARRAY_LEN(MAP); i++)
        if (!strcmp(MAP[i][0], name)) return MAP[i][1];
    return NULL;
}

/* the bridge names its server: a reconnect / reload replaces the server object, the tool stays valid */
typedef struct {
    mcp_manager_t *m;
    char *server;
    char *tool;
    char *scope; /* the session's view of the manager (NULL: the owning session) */
    json_t *input_schema; /* the tool's inputSchema as the server listed it (owned, may be NULL) */
} bridge_t;

/* schemaAcceptsEmptyString: only a schema that pins "" (an enum, a const, or a non-empty pattern) can make it data, and
 * then it must validate "" as a whole; an unconstrained string cannot tell a placeholder from an intentional clear
 * (omp 351525ffe9, cce9b8edab) */
static bool schema_accepts_empty_string(const json_t *prop) {
    if (!json_is_obj(prop)) return false;
    const json_t *cv = json_get(prop, "const");
    const char *pat = json_get_str(prop, "pattern");
    bool pinned = json_is_arr(json_get(prop, "enum")) || (json_is_str(cv) && !*json_sv(cv)) || (pat && *pat);
    if (!pinned) return false;
    if (pat && *pat) { /* a broken server-supplied pattern fails validation */
        char *rerr = NULL;
        rx_t *rx = rx_compile(pat, 0, &rerr);
        free(rerr);
        bool ok = rx && rx_matches(rx, "");
        rx_free(rx);
        if (!ok) return false;
    }
    json_t *empty = json_str("");
    char *bad = schema_summary(prop, empty);
    json_free(empty);
    free(bad);
    return bad == NULL;
}

/* omitUnusedOptionalArgs: optional properties left as "" (unless the schema pins it) or {} are harness placeholders the
 * server never sees (owned) */
static json_t *omit_unused_optional_args(const json_t *args, const json_t *schema) {
    json_t *out = json_is_obj(args) ? json_clone(args) : json_obj();
    const json_t *props = json_get_obj(schema, "properties"), *req = json_get_arr(schema, "required");
    if (!props) return out;
    for (size_t i = 0; i < out->u.obj.n;) {
        const char *k = out->u.obj.keys[i];
        const json_t *v = out->u.obj.vals[i], *r;
        bool required = false;
        json_arr_foreach((json_t *)req, j, r) if (str_eq(json_sv(r), k)) required = true;
        const json_t *prop = json_get(props, k);
        bool unused = !required && prop &&
                      ((json_is_str(v) && !*json_sv(v) && !schema_accepts_empty_string(prop)) || (json_is_obj(v) && !json_len(v)));
        if (unused) json_del(out, k);
        else i++;
    }
    return out;
}

/* #observeToolCall: a call completes only after the tool refresh it provoked lands, then its session sees every tool
 * the server now serves */
static void settle_tool_call(mcp_server_t *s, const bridge_t *b, tool_ctx_t *ctx) {
    volatile sig_atomic_t *cancel = ctx ? ctx->cancel : NULL;
    int64_t until = mono_ms() + (s->timeout_ms > 0 ? s->timeout_ms : 30000);
    bool granted = false;
    const char *key = scope_key(b->scope);
    pthread_mutex_lock(&s->mu);
    s->inflight_calls--;
    while (s->tool_refreshes > 0 && !(cancel && *cancel) && mono_ms() < until) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s->cv, &s->mu, &ts);
    }
    for (size_t i = 0; s->scoped && i < s->scoped->u.obj.n; i++) {
        json_t *scopes = s->scoped->u.obj.vals[i];
        if (scope_listed(scopes, key)) continue;
        json_push_str(scopes, key);
        granted = true;
    }
    pthread_mutex_unlock(&s->mu);
    if (!granted) return;
    if (ctx && ctx->agent) ctx->agent->mcp_tools_dirty = 1;
    if (!b->scope) fire_tools_changed(s);
}

/* waitForConnection: wait while `s` is still connecting, up to its request timeout or until *cancel */
static void wait_connected(mcp_server_t *s, volatile sig_atomic_t *cancel) {
    int64_t deadline = mono_ms() + (s->timeout_ms > 0 ? s->timeout_ms : 30000);
    pthread_mutex_lock(&s->mu);
    while (s->state == S_CONNECTING && !s->closing && mono_ms() < deadline && !(cancel && *cancel)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&s->cv, &s->mu, &ts);
    }
    pthread_mutex_unlock(&s->mu);
}


/* textCarries: a trimmed text block carries `v` as a verbatim string echo or as JSON deep-equal to it */
static bool text_carries(const char *trimmed, const json_t *parsed, const json_t *v) {
    return (json_is_str(v) && !strcmp(trimmed, json_sv(v))) || (parsed && json_equal(parsed, v));
}

/* structuredContentAlreadyInText (omp 3e2ba2dd2c, 9c44c75c2e): a text block already carries the payload, verbatim
 * or as the MCP SDK's `{result: value}` wrapper for non-object returns (a wrapped list matches item by item) */
static bool structured_in_text(const json_t *sc, const json_t *content) {
    const json_t *wrapped = json_is_obj(sc) && sc->u.obj.n == 1 && !strcmp(sc->u.obj.keys[0], "result") ? sc->u.obj.vals[0] : NULL;
    size_t nb = 0, cap = json_len(content);
    char **trims = cap ? xcalloc(cap, sizeof *trims) : NULL;
    json_t **parsed = cap ? xcalloc(cap, sizeof *parsed) : NULL;
    bool hit = false;
    const json_t *c;
    json_arr_foreach(content, i, c) {
        if (hit || !str_eq(json_get_str(c, "type"), "text")) continue;
        char *t = str_trim(json_get_str(c, "text") ? json_get_str(c, "text") : "");
        json_t *p = json_parse_str(t);
        if (text_carries(t, p, sc) || (wrapped && text_carries(t, p, wrapped))) hit = true;
        trims[nb] = t;
        parsed[nb++] = p;
    }
    if (!hit && json_is_arr(wrapped) && nb > 0 && json_len(wrapped) == nb) {
        hit = true;
        for (size_t i = 0; i < nb && hit; i++) hit = text_carries(trims[i], parsed[i], json_at(wrapped, i));
    }
    for (size_t i = 0; i < nb; i++) {
        free(trims[i]);
        json_free(parsed[i]);
    }
    free(trims);
    free(parsed);
    return hit;
}

static int mcp_tool_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    bridge_t *b = self->ud;
    volatile sig_atomic_t *cancel = ctx ? ctx->cancel : NULL;
    mcp_server_t *s = find_ref(b->m, b->server);
    /* DeferredMCPTool.execute: a server still connecting is waited for; one replaced meanwhile (reconnect, reload)
     * is followed by name; a failed connection gets one reconnect before the call */
    bool reconnected = false;
    for (int pass = 0; s && !ready(s) && pass < 4; pass++) {
        if (sstate(s) == S_CONNECTING) wait_connected(s, cancel);
        if (cancel && *cancel) {
            srv_unref(s);
            tool_result_error(out, "Aborted");
            return 0;
        }
        if (ready(s)) break;
        if (s->closing) {
            srv_unref(s);
            s = find_ref(b->m, b->server);
            continue;
        }
        if (sstate(s) == S_CONNECTING || reconnected) break; /* the wait ran out */
        reconnected = true;
        srv_unref(s);
        char *rerr = NULL;
        mcp_reconnect_server(b->m, b->server, 0, &rerr);
        free(rerr);
        s = find_ref(b->m, b->server);
    }
    if (!s || !ready(s)) {
        const char *e = NULL;
        if (s) pthread_mutex_lock(&s->mu);
        e = s ? s->error : NULL;
        tool_result_error(out, "MCP server %s is not connected%s%s", b->server, e ? ": " : "", e ? e : "");
        if (s) pthread_mutex_unlock(&s->mu);
        srv_unref(s);
        return 0;
    }
    json_t *p = json_obj();
    json_set_str(p, "name", b->tool);
    json_set(p, "arguments", omit_unused_optional_args(args, b->input_schema));
    char *err = NULL;
    pthread_mutex_lock(&s->mu);
    s->inflight_calls++;
    pthread_mutex_unlock(&s->mu);
    mcp_fail_t fail = {0};
    int64_t call_timeout, call_cap;
    mcp_tool_call_deadline(s->cfg, json_get(p, "arguments"), &call_timeout, &call_cap);
    json_t *res = mcp_request_dl(s, "tools/call", json_clone(p), call_timeout, call_cap, true, ctx, &err, &fail);
    settle_tool_call(s, b, ctx);
    if (!res && !(cancel && *cancel) && mcp_fail_reconnectable(&fail)) {
        /* isRetriableConnectionError: a stale connection gets one reconnect and replay */
        srv_unref(s);
        char *rerr = NULL;
        mcp_reconnect_server(b->m, b->server, 0, &rerr);
        free(rerr);
        s = find_ref(b->m, b->server);
        if (s && ready(s)) {
            free(err);
            err = NULL;
            mcp_fail_free(&fail);
            pthread_mutex_lock(&s->mu);
            s->inflight_calls++;
            pthread_mutex_unlock(&s->mu);
            res = mcp_request_dl(s, "tools/call", json_clone(p), call_timeout, call_cap, true, ctx, &err, &fail);
            settle_tool_call(s, b, ctx);
        }
    }
    json_free(p);
    if (!res) {
        if ((cancel && *cancel) || str_eq(err, "Aborted")) tool_result_error(out, "Aborted");
        else if (fail.set) {
            char *m = mcp_format_tool_failure(&fail, b->server, b->tool);
            tool_result_error(out, "%s", m);
            free(m);
        } else {
            mcp_fail_normalize(&fail, s ? transport_kind(s) : "unknown", "protocol", err ? err : "MCP tool call returned no result", NULL);
            char *m = mcp_format_tool_failure(&fail, b->server, b->tool);
            tool_result_error(out, "%s", m);
            free(m);
        }
        mcp_fail_free(&fail);
        free(err);
        srv_unref(s);
        return 0;
    }
    mcp_fail_free(&fail);
    char *s_provider = json_get_str(s->cfg, "_provider") ? xstrdup(json_get_str(s->cfg, "_provider")) : NULL;
    srv_unref(s);
    /* formatMCPContent: text (and resource text) joined with blank lines into one block, images as their own
     * blocks; other item types are dropped; an empty result is one empty text block */
    json_t *rc = json_get_arr(res, "content"), *c;
    sb_t text = SB_INIT;
#define MCP_APPEND(S_)                                                                                    \
    do {                                                                                                  \
        if (text.len) sb_append(&text, "\n\n");                                                           \
        sb_append(&text, (S_));                                                                           \
    } while (0)
#define MCP_FLUSH()                                                                                       \
    do {                                                                                                  \
        if (text.len) tool_result_text(out, text.s);                                                      \
        text.len = 0;                                                                                     \
        if (text.s) text.s[0] = 0;                                                                        \
    } while (0)
    json_arr_foreach(rc, i, c) {
        const char *t = json_get_str(c, "type");
        if (str_eq(t, "text")) MCP_APPEND(json_get_str(c, "text") ? json_get_str(c, "text") : "");
        else if (str_eq(t, "image")) {
            MCP_FLUSH();
            tool_result_image(out, json_get_str(c, "data"), json_get_str(c, "mimeType"));
        } else if (str_eq(t, "resource")) {
            json_t *r = json_get(c, "resource");
            const char *uri = json_get_str(r, "uri") ? json_get_str(r, "uri") : "";
            const char *txt = json_get_str(r, "text");
            char *line = txt && *txt ? xasprintf("[Resource: %s]\n%s", uri, txt) : xasprintf("[Resource: %s]", uri);
            MCP_APPEND(line);
            free(line);
        } else if (str_eq(t, "resource_link")) {
            /* the MIME type in the header, then the title (or name) and description: they tell the model whether the
             * link is worth reading */
            const char *uri = json_get_str(c, "uri") ? json_get_str(c, "uri") : "";
            const char *mime = json_get_str(c, "mimeType"), *desc = json_get_str(c, "description");
            const char *title = json_is_str(json_get(c, "title")) ? json_get_str(c, "title") : json_get_str(c, "name");
            sb_t l = SB_INIT;
            if (mime && *mime) sb_appendf(&l, "[Resource: %s (%s)]", uri, mime);
            else sb_appendf(&l, "[Resource: %s]", uri);
            if (title && *title) sb_appendf(&l, "\n%s", title);
            if (desc && *desc) sb_appendf(&l, "\n%s", desc);
            MCP_APPEND(l.s);
            sb_free(&l);
        }
    }
    MCP_FLUSH();
#undef MCP_APPEND
#undef MCP_FLUSH
    sb_free(&text);
    if (!out->content) tool_result_text(out, "");
    out->is_error = json_get_bool(res, "isError", false);
    if (out->is_error) { /* buildResult: an error result leads with "Error: " */
        json_t *first = json_at(out->content, 0);
        if (str_eq(json_get_str(first, "type"), "text")) {
            char *t = xasprintf("Error: %s", json_get_str(first, "text") ? json_get_str(first, "text") : "");
            json_set_str(first, "text", t);
            free(t);
        } else {
            json_t *e = json_obj();
            json_set_str(e, "type", "text");
            json_set_str(e, "text", "Error:");
            json_arr_insert(out->content, 0, e);
        }
    }
    json_t *sc = json_get(res, "structuredContent");
    if (json_is_obj(sc) && !structured_in_text(sc, rc)) { /* formatStructuredContent: a fenced JSON block */
        char *d = json_dump(sc, 2);
        char *fenced = xasprintf("```json\n%s\n```", d);
        tool_result_text(out, fenced);
        free(fenced);
        free(d);
    }

    /* tool-bridge.ts buildResult: MCPToolDetails */
    out->details = json_obj();
    json_set_str(out->details, "serverName", b->server);
    json_set_str(out->details, "mcpToolName", b->tool);
    if (json_is_bool(json_get(res, "isError"))) json_set(out->details, "isError", json_clone(json_get(res, "isError")));
    if (rc) json_set(out->details, "rawContent", json_clone(rc));
    if (json_get(res, "_meta")) json_set(out->details, "mcpMeta", json_clone(json_get(res, "_meta")));
    const char *pname = s_provider, *pid = provider_id(pname);
    if (pid) json_set_str(out->details, "provider", pid);
    if (pname) json_set_str(out->details, "providerName", pname);
    free(s_provider);
    json_free(res);
    return 0;
}

static void bridge_destroy(agent_tool_t *t) {
    bridge_t *b = t->ud;
    free(b->server);
    free(b->tool);
    free(b->scope);
    json_free(b->input_schema);
    free(b);
}

static int tool_name_cmp(const void *x, const void *y) {
    return strcmp((*(agent_tool_t *const *)x)->name, (*(agent_tool_t *const *)y)->name);
}

void mcp_open_tool_scope(mcp_manager_t *m, const char *scope, const char *seed) {
    if (!m || !scope) return;
    pthread_mutex_lock(&m->mu);
    if (!m->tool_scopes) m->tool_scopes = json_obj();
    bool known = json_get(m->tool_scopes, scope) != NULL;
    if (!known) json_set_bool(m->tool_scopes, scope, true); /* never forgotten: a revived session reopens its own */
    pthread_mutex_unlock(&m->mu);
    if (known) return;
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        pthread_mutex_lock(&s->mu);
        for (size_t k = 0; s->scoped && k < s->scoped->u.obj.n; k++) {
            json_t *scopes = s->scoped->u.obj.vals[k];
            if (scope_listed(scopes, scope_key(seed))) json_push_str(scopes, scope);
        }
        pthread_mutex_unlock(&s->mu);
    }
    snap_free(&v);
}

bool mcp_server_granted(const json_t *allowed, const char *name) {
    if (!allowed) return true;
    const json_t *x;
    json_arr_foreach(allowed, i, x) if (str_eq(json_sv(x), name)) return true;
    return false;
}

int mcp_register_tools(mcp_manager_t *m, agent_t *a) {
    int count = 0;
    VEC(agent_tool_t *) out = {0};
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!mcp_server_granted(a->mcp_servers, s->name)) continue; /* ServerScopedMCPManager.getTools */
        /* MCPTool for a connected server; DeferredMCPTool (the same bridge: the executor waits for the connection)
         * from the cached catalog while it is not */
        bool live = ready(s);
        pthread_mutex_lock(&s->mu);
        json_t *tools = live ? json_clone(s->tools) : s->cached_tools ? json_clone(s->cached_tools) : NULL;
        pthread_mutex_unlock(&s->mu);
        if (!tools) continue;
        json_t *t;
        json_arr_foreach(tools, k, t) {
            const char *tn = json_get_str(t, "name");
            if (!tn) continue;
            /* MCPManager.getTools(scope) */
            pthread_mutex_lock(&s->mu);
            const json_t *scopes = json_get(s->scoped, tn);
            bool visible = !scopes || scope_listed(scopes, scope_key(a->mcp_scope));
            pthread_mutex_unlock(&s->mu);
            if (!visible) continue;
            char *name = mcp_tool_name(s->name, tn);
            /* MCPTool: normalizeSchemaForMCP(inputSchema), then the wire pass every provider applies (toolWireSchema) */
            json_t *schema = json_get_obj(t, "inputSchema"), *params;
            if (schema) {
                json_t *norm = ts_mcp_normalize(schema);
                params = ts_wire_schema(norm);
                json_free(norm);
            } else {
                params = json_parse_str("{\"type\":\"object\",\"properties\":{}}");
            }
            const char *desc = json_get_str(t, "description"); /* MCPTool: tool.description ?? `MCP tool from ${server}` */
            char *d = desc ? xstrdup(desc) : xasprintf("MCP tool from %s", s->name);
            char *label = xasprintf("%s/%s", s->name, tn); /* omp MCPTool label */
            agent_tool_t *at = agent_tool_new(name, label, d, params, mcp_tool_execute);
            free(label);
            /* MCPTool `strict = false`: the server validates, and strict mode makes OpenAI-family models over-fill
             * mutually exclusive optional fields */
            at->strict = TOOL_NOT_STRICT;
            bridge_t *b = xcalloc(1, sizeof(*b));
            b->m = m;
            b->server = xstrdup(s->name);
            b->tool = xstrdup(tn);
            b->scope = a->mcp_scope ? xstrdup(a->mcp_scope) : NULL;
            b->input_schema = schema ? json_clone(schema) : NULL;
            at->ud = b;
            at->destroy = bridge_destroy;
            at->lenient_args = true;
            at->mcp_server = xstrdup(s->name);
            at->mcp_tool = xstrdup(tn);
            at->external = true;
            vec_push(&out, at);
            free(d);
            free(name);
            count++;
        }
        json_free(tools);
    }
    snap_free(&v);
    /* sortMCPToolsByName: a stable total order independent of connection sequence (prompt-cache stability) */
    if (out.n > 1) xqsort(out.v, out.n, sizeof(out.v[0]), tool_name_cmp);
    for (size_t i = 0; i < out.n; i++) agent_add_tool(a, out.v[i]);
    free(out.v);
    return count;
}

int mcp_sync_tools(mcp_manager_t *m, agent_t *a) {
    strvec_t names = {0};
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (str_starts(a->all_tools.v[i]->name, "mcp__")) strvec_push(&names, a->all_tools.v[i]->name);
    pthread_mutex_unlock(&a->mu);
    for (size_t i = 0; i < names.n; i++) agent_remove_tool(a, names.v[i]);
    strvec_free(&names);
    int n = m ? mcp_register_tools(m, a) : 0;
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (str_starts(a->all_tools.v[i]->name, "mcp__")) a->all_tools.v[i]->discoverable = true;
    pthread_mutex_unlock(&a->mu);
    return n;
}

/* sdk.ts: the "## MCP Server Instructions" append part, servers sorted by name (getServerInstructions),
 * each capped at MAX_MCP_INSTRUCTIONS_LENGTH (4000 UTF-16 units) */
/* byte length of the longest prefix of s within max UTF-16 units (JS String.slice(0, max), whole code points) */
static size_t utf16_prefix_bytes(const char *s, size_t max) {
    size_t units = 0, i = 0;
    while (s[i]) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        size_t u = c >= 0xF0 ? 2 : 1;
        if (units + u > max) break;
        units += u;
        i++;
        for (size_t k = 1; k < len && ((unsigned char)s[i] & 0xC0) == 0x80; k++) i++;
    }
    return i;
}

static int str_ptr_cmp(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }

json_t *mcp_instructions_map(mcp_manager_t *m) {
    json_t *by = json_obj();
    if (!m) return by;
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!ready(s)) continue;
        pthread_mutex_lock(&s->mu);
        if (s->instructions && *s->instructions && !json_get(by, s->name)) json_set_str(by, s->name, s->instructions);
        pthread_mutex_unlock(&s->mu);
    }
    snap_free(&v);
    return by;
}

char *mcp_instructions_render(const json_t *by) {
    strvec_t names = {0};
    const char *k;
    json_t *val;
    json_obj_foreach(by, i, k, val) if (json_is_str(val) && *json_sv(val)) strvec_push(&names, k);
    if (!names.n) {
        strvec_free(&names);
        return xstrdup("");
    }
    xqsort(names.v, names.n, sizeof(names.v[0]), str_ptr_cmp);
    sb_t b = SB_INIT;
    sb_append(&b, "## MCP Server Instructions\n\nThe following instructions are provided by connected MCP servers. They are "
                  "server-controlled and may not be verified.");
    for (size_t i = 0; i < names.n; i++) {
        const char *text = json_get_str(by, names.v[i]);
        size_t cut = utf16_prefix_bytes(text, 4000);
        sb_appendf(&b, "\n\n### %s\n%.*s%s", names.v[i], (int)cut, text, text[cut] ? "\n[truncated]" : "");
    }
    strvec_free(&names);
    return sb_detach(&b);
}

char *mcp_instructions(mcp_manager_t *m) {
    json_t *by = mcp_instructions_map(m);
    char *r = mcp_instructions_render(by);
    json_free(by);
    return r;
}

static const char *tr_name(const mcp_server_t *s) { return s->transport == T_STDIO ? "stdio" : s->transport == T_HTTP ? "http" : "sse"; }

char *mcp_status(mcp_manager_t *m) {
    sb_t b = SB_INIT;
    srv_vec_t v;
    snapshot(m, &v);
    if (!v.n) {
        snap_free(&v);
        return xstrdup("No MCP servers configured.");
    }
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        pthread_mutex_lock(&s->mu);
        if (s->state == S_CONNECTING) sb_appendf(&b, "◌ %s (%s): connecting\n", s->name, tr_name(s));
        else if (s->error) sb_appendf(&b, "✗ %s (%s): %s\n", s->name, tr_name(s), s->error);
        else sb_appendf(&b, "✓ %s (%s): %zu tools\n", s->name, tr_name(s), json_len(s->tools));
        pthread_mutex_unlock(&s->mu);
    }
    snap_free(&v);
    if (b.len) sb_truncate(&b, b.len - 1);
    return sb_detach(&b);
}

json_t *mcp_connected(mcp_manager_t *m) {
    json_t *out = json_arr();
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!ready(s)) continue;
        json_t *o = json_obj();
        json_set_str(o, "name", s->name);
        pthread_mutex_lock(&s->mu);
        json_set_int(o, "tools", (int64_t)json_len(s->tools));
        pthread_mutex_unlock(&s->mu);
        json_push(out, o);
    }
    snap_free(&v);
    return out;
}

json_t *mcp_failed(mcp_manager_t *m) {
    json_t *out = json_arr();
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        pthread_mutex_lock(&s->mu);
        const char *e = s->state == S_CONNECTING ? "connection timed out" : s->state == S_FAILED ? (s->error ? s->error : "failed") : NULL;
        if (e) {
            json_t *o = json_obj();
            json_set_str(o, "name", s->name);
            json_set_str(o, "error", e);
            json_set_str(o, "transport", tr_name(s));
            json_push(out, o);
        }
        pthread_mutex_unlock(&s->mu);
    }
    snap_free(&v);
    return out;
}

const char *mcp_config_url(const json_t *cfg) {
    if (json_get_str(cfg, "command")) return NULL;
    const char *u = json_get_str(cfg, "url");
    return u ? u : json_get_str(cfg, "serverUrl");
}

/* ---------- resources (mcp:// internal URLs; port of internal-urls/mcp-protocol.ts) ---------- */

/* match a URI template ({expr} matches any substring); reports literal chars and expression count */
static bool template_match(const char *uri, const char *tpl, size_t *literal, size_t *exprs) {
    *literal = 0;
    *exprs = 0;
    const char *u = uri, *t = tpl;
    const char *star_t = NULL, *star_u = NULL;
    while (*u) {
        if (*t == '{') {
            const char *e = strchr(t, '}');
            if (!e) return false;
            star_t = e + 1;
            star_u = u;
            t = e + 1;
            continue;
        }
        if (*t && *t == *u) {
            t++;
            u++;
            continue;
        }
        if (star_t) {
            t = star_t;
            u = ++star_u;
            continue;
        }
        return false;
    }
    while (*t == '{') {
        const char *e = strchr(t, '}');
        if (!e) return false;
        t = e + 1;
    }
    if (*t) return false;
    for (const char *p = tpl; *p; p++) {
        if (*p == '{') {
            const char *e = strchr(p, '}');
            if (!e) break;
            (*exprs)++;
            p = e;
        } else {
            (*literal)++;
        }
    }
    return true;
}

/* every page of a list method; NULL (and *err_out) when the first page fails */
static json_t *list_all(mcp_server_t *s, const char *method, const char *key, char **err_out) {
    json_t *all = json_arr();
    char *cursor = NULL;
    if (err_out) *err_out = NULL;
    for (int page = 0; page < 50; page++) {
        json_t *p = json_obj();
        if (cursor) json_set_str(p, "cursor", cursor);
        char *err = NULL;
        json_t *res = mcp_request(s, method, p, s->timeout_ms, &err);
        free(cursor);
        cursor = NULL;
        if (!res) {
            if (page == 0 && err_out) {
                *err_out = err;
                err = NULL;
                json_free(all);
                all = NULL;
            }
            free(err);
            break;
        }
        free(err);
        json_t *items = json_get(res, key), *x;
        json_arr_foreach(items, i, x) json_push(all, json_clone(x));
        const char *next = json_get_str(res, "nextCursor");
        if (next && *next) cursor = xstrdup(next);
        json_free(res);
        if (!cursor) break;
    }
    free(cursor);
    return all;
}

mcp_manager_t *mcp_default_manager(void) {
    pthread_mutex_lock(&g_default_mu);
    mcp_manager_t *m = g_default;
    pthread_mutex_unlock(&g_default_mu);
    return m;
}

char *mcp_resource_catalog(mcp_manager_t *m, const json_t *allowed) {
    sb_t b = SB_INIT;
    if (m) {
        mcp_wait_startup(m, 0); /* pending connects settle first */
        srv_vec_t v;
        snapshot(m, &v);
        for (size_t i = 0; i < v.n; i++) {
            mcp_server_t *s = v.v[i];
            if (!ready(s) || !mcp_server_granted(allowed, s->name)) continue;
            json_t *res = list_all(s, "resources/list", "resources", NULL), *x;
            json_arr_foreach(res, k, x) if (json_get_str(x, "uri")) sb_appendf(&b, "%s  %s (%s)", b.len ? "\n" : "", json_get_str(x, "uri"), s->name);
            json_free(res);
            json_t *tpls = list_all(s, "resources/templates/list", "resourceTemplates", NULL);
            json_arr_foreach(tpls, k, x) if (json_get_str(x, "uriTemplate"))
                sb_appendf(&b, "%s  %s (%s, template)", b.len ? "\n" : "", json_get_str(x, "uriTemplate"), s->name);
            json_free(tpls);
        }
        snap_free(&v);
    }
    if (!b.len) sb_append(&b, "  (none)");
    return sb_detach(&b);
}

int mcp_read_resource(mcp_manager_t *m, const char *uri, char **text, char **server, char **err) {
    return mcp_read_resource_ex(m, uri, text, server, NULL, NULL, NULL, NULL, NULL, err);
}

int mcp_read_resource_ex(mcp_manager_t *m, const char *uri, char **text, char **server, unsigned char **bytes, size_t *nbytes,
                         char **mime, tool_ctx_t *ectx, const json_t *allowed, char **err) {
    if (bytes) *bytes = NULL;
    *text = NULL;
    *server = NULL;
    *err = NULL;
    if (!m) {
        *err = xstrdup("No MCP manager available. MCP servers may not be configured.");
        return -1;
    }
    mcp_server_t *target = NULL, *tpl_target = NULL;
    size_t best_lit = 0, best_expr = 0;
    bool have_tpl = false;
    sb_t avail = SB_INIT;
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!ready(s) || !mcp_server_granted(allowed, s->name)) continue;
        json_t *res = list_all(s, "resources/list", "resources", NULL), *x;
        json_arr_foreach(res, k, x) {
            const char *u = json_get_str(x, "uri");
            if (!u) continue;
            sb_appendf(&avail, "  %s (%s)\n", u, s->name);
            if (!target && !strcmp(u, uri)) target = s;
        }
        json_free(res);
        json_t *tpls = list_all(s, "resources/templates/list", "resourceTemplates", NULL);
        json_arr_foreach(tpls, k, x) {
            const char *t = json_get_str(x, "uriTemplate");
            if (!t) continue;
            sb_appendf(&avail, "  %s (%s, template)\n", t, s->name);
            size_t lit, ex;
            if (template_match(uri, t, &lit, &ex) &&
                (!have_tpl || lit > best_lit || (lit == best_lit && ex < best_expr))) {
                have_tpl = true;
                best_lit = lit;
                best_expr = ex;
                tpl_target = s;
            }
        }
        json_free(tpls);
    }
    if (!target) target = tpl_target;
    if (!target) {
        snap_free(&v);
        char *list = sb_detach(&avail);
        size_t ll = strlen(list);
        if (ll && list[ll - 1] == '\n') list[ll - 1] = 0;
        *err = xasprintf("No MCP server has resource \"%s\".\n\nAvailable resources:\n%s", uri, *list ? list : "  (none)");
        free(list);
        return -1;
    }
    char *drop = sb_detach(&avail);
    free(drop);
    json_t *p = json_obj();
    json_set_str(p, "uri", uri);
    char *rerr = NULL;
    json_t *res = mcp_request_dl(target, "resources/read", p, target->timeout_ms, target->timeout_ms, false, ectx, &rerr, NULL);
    if (!res) {
        *err = xasprintf("MCP resource read error: %s", rerr ? rerr : "request failed");
        free(rerr);
        snap_free(&v);
        return -1;
    }
    free(rerr);
    sb_t b = SB_INIT;
    int parts = 0;
    json_t *contents = json_get(res, "contents"), *x;
    /* a lone binary part is the resource's bytes, typed by the server's MIME type (omp 578b47d077) */
    json_t *only = json_len(contents) == 1 ? json_at(contents, 0) : NULL;
    if (bytes && only && !json_get_str(only, "text") && json_get_str(only, "blob") && *json_get_str(only, "blob")) {
        const char *blob = json_get_str(only, "blob");
        size_t n = 0;
        unsigned char *dec = base64_decode(blob, strlen(blob), &n);
        if (dec) {
            *bytes = dec;
            *nbytes = n;
            const char *mt = json_get_str(only, "mimeType");
            *mime = xstrdup(mt ? mt : "application/octet-stream");
            *text = NULL;
            *server = xstrdup(target->name);
            json_free(res);
            sb_free(&b);
            snap_free(&v);
            return 0;
        }
    }
    json_arr_foreach(contents, i, x) {
        const char *t = json_get_str(x, "text");
        const char *blob = json_get_str(x, "blob");
        if (!t && !blob) continue;
        if (parts++) sb_append(&b, "\n---\n");
        if (t) sb_append(&b, t);
        else {
            const char *mt = json_get_str(x, "mimeType");
            sb_appendf(&b, "[Binary content: %s, base64 length %zu]", mt ? mt : "unknown", strlen(blob));
        }
    }
    json_free(res);
    if (!parts) sb_append(&b, "(empty resource)");
    *text = sb_detach(&b);
    *server = xstrdup(target->name);
    snap_free(&v);
    return 0;
}

/* ---------- prompts as slash commands (sdk.ts buildMCPPromptCommands) ---------- */

/* /^[A-Za-z_][A-Za-z0-9_-]*$/ */
static bool argument_name(const char *s) {
    return *s && !isdigit((unsigned char)*s) && *s != '-' &&
           strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == strlen(s);
}

/* prompt-args.ts mapPromptArguments: a `key=value` token lands under its own name when `key` is declared or could be an
 * argument name (a typo stays visible); any other `=` is part of a value (a path, a URL). The positional tokens fill the
 * declared arguments in declaration order, skipping names already set; positionals past the last free one are ignored */
json_t *mcp_map_prompt_arguments(const json_t *declared, const strvec_t *tokens) {
    json_t *named = json_obj();
    strvec_t positional = {0};
    for (size_t i = 0; i < tokens->n; i++) {
        const char *t = tokens->v[i], *eq = strchr(t, '=');
        char *k = eq && eq > t ? xstrndup(t, (size_t)(eq - t)) : NULL;
        bool own = k && argument_name(k);
        for (size_t d = 0; k && !own && d < json_len(declared); d++) own = str_eq(json_get_str(json_at(declared, d), "name"), k);
        if (own) json_set_str(named, k, eq + 1);
        else if (*t) strvec_push(&positional, t);
        free(k);
    }
    size_t slot = 0, nslots = json_len(declared);
    for (size_t i = 0; i < positional.n; i++) {
        const char *name = NULL;
        while (slot < nslots) {
            const char *n = json_get_str(json_at(declared, slot), "name");
            if (n && !json_get(named, n)) {
                name = n;
                break;
            }
            slot++;
        }
        if (!name) break;
        json_set_str(named, name, positional.v[i]);
        slot++;
    }
    strvec_free(&positional);
    return named;
}

char *mcp_prompt_missing(const char *command, const json_t *declared, const json_t *args) {
    sb_t missing = SB_INIT, usage = SB_INIT;
    for (size_t i = 0; i < json_len(declared); i++) {
        const json_t *d = json_at(declared, i);
        const char *name = json_get_str(d, "name") ? json_get_str(d, "name") : "";
        bool required = json_get_bool(d, "required", false);
        const char *v = json_get_str(args, name);
        if (required && !(v && *v)) sb_appendf(&missing, "%s%s", missing.len ? ", " : "", name);
        sb_appendf(&usage, required ? " <%s>" : " [%s=value]", name);
    }
    char *err = missing.len ? xasprintf("Missing required argument(s) for /%s: %s \xE2\x80\x94 usage: /%s%s (positional values or "
                                        "name=value; quote values containing spaces)", command, sb_cstr(&missing), command, sb_cstr(&usage))
                            : NULL;
    sb_free(&missing);
    sb_free(&usage);
    return err;
}

json_t *mcp_prompt_commands(mcp_manager_t *m) {
    json_t *out = json_arr();
    srv_vec_t v;
    snapshot(m, &v);
    for (size_t i = 0; i < v.n; i++) {
        mcp_server_t *s = v.v[i];
        if (!ready(s)) continue;
        pthread_mutex_lock(&s->mu);
        json_t *p;
        json_arr_foreach(s->prompts, k, p) {
            const char *pn = json_get_str(p, "name");
            if (!pn) continue;
            json_t *c = json_obj();
            char *name = xasprintf("%s:%s", s->name, pn);
            json_set_str(c, "name", name);
            free(name);
            const char *d = json_get_str(p, "description");
            char *desc = d ? xstrdup(d) : xasprintf("MCP prompt from %s", s->name);
            json_set_str(c, "description", desc);
            free(desc);
            json_set_str(c, "server", s->name);
            json_set_str(c, "prompt", pn);
            if (json_is_arr(json_get(p, "arguments"))) json_set(c, "arguments", json_clone(json_get(p, "arguments")));
            json_push(out, c);
        }
        pthread_mutex_unlock(&s->mu);
    }
    snap_free(&v);
    return out;
}

char *mcp_run_prompt(mcp_manager_t *m, const char *server, const char *prompt, json_t *args, char **err) {
    *err = NULL;
    mcp_server_t *s = find_ref(m, server);
    if (!s || !ready(s)) {
        srv_unref(s);
        json_free(args);
        return NULL; /* executePrompt: no connection, no result */
    }
    json_t *p = json_obj();
    json_set_str(p, "name", prompt);
    if (args && json_len(args)) json_set(p, "arguments", args);
    else json_free(args);
    json_t *res = mcp_request(s, "prompts/get", p, s->timeout_ms, err);
    srv_unref(s);
    if (!res) return NULL;
    sb_t b = SB_INIT;
    int parts = 0;
    json_t *msg;
    json_arr_foreach(json_get_arr(res, "messages"), i, msg) {
        json_t *content = json_get(msg, "content");
        json_t *one = NULL;
        if (json_is_obj(content)) {
            one = json_arr();
            json_push(one, json_clone(content));
            content = one;
        }
        json_t *item;
        json_arr_foreach(content, k, item) {
            const char *t = json_get_str(item, "type");
            const char *text = NULL;
            if (str_eq(t, "text")) text = json_get_str(item, "text");
            else if (str_eq(t, "resource")) text = json_get_str(json_get(item, "resource"), "text");
            if (!text || (str_eq(t, "resource") && !*text)) continue;
            if (parts++) sb_append(&b, "\n\n");
            sb_append(&b, text);
        }
        json_free(one);
    }
    json_free(res);
    return sb_detach(&b);
}
