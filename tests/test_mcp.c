/* test_mcp.c - WP-18 MCP / SSH management: server-name and config validation, the mcp.json writer
 * (add / update / remove / disabledServers, `$schema` first), the ssh.json writer, the /mcp and /ssh registry
 * entries (no Smithery verbs advertised), and the manager lifecycle against tests/e2e/mock_mcp.py
 * (connect, state, catalogs, reconnect, disconnect, one-off probes). */
#include "coding/slashcmd.h"
#include "core/fs.h"
#include "mcp/mcp.h"
#include "mcp/mcperr.h"
#include "tools/tools.h"
#include "ui/mcpint.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static void test_validation(void) {
    CHECK(!mcp_validate_server_name("github"));
    CHECK(!mcp_validate_server_name("MaaS Slack"));
    CHECK(!mcp_validate_server_name("a.b:c-d_e"));
    CHECK(str_eq(mcp_validate_server_name(""), "Server name cannot be empty"));
    CHECK(mcp_validate_server_name("two  spaces") != NULL);
    CHECK(mcp_validate_server_name(" lead") != NULL);
    CHECK(mcp_validate_server_name("trail ") != NULL);
    CHECK(mcp_validate_server_name("bad!") != NULL);
    char longname[120];
    memset(longname, 'a', 101);
    longname[101] = 0;
    CHECK(str_eq(mcp_validate_server_name(longname), "Server name is too long (max 100 characters)"));

    json_t *c = json_parse_str("{\"type\":\"stdio\"}");
    char *e = mcp_validate_server_config("x", c);
    CHECK(e && str_eq(e, "Server \"x\": stdio server requires \"command\" field"));
    free(e);
    json_free(c);
    c = json_parse_str("{\"type\":\"sse\",\"url\":\"http://a\"}");
    CHECK(!mcp_validate_server_config("x", c));
    json_free(c);
    c = json_parse_str("{\"type\":\"ws\"}");
    e = mcp_validate_server_config("x", c);
    CHECK(e && strstr(e, "unknown server type \"ws\""));
    free(e);
    json_free(c);

    CHECK(!ssh_validate_host_name("box-1.lan"));
    CHECK(str_eq(ssh_validate_host_name("a b"), "Host name can only contain letters, numbers, dash, underscore, and dot"));
}

static void test_config_writer(const char *dir) {
    char *path = mcp_config_path("project", dir), *err = NULL;
    CHECK(str_ends(path, "/.omc/mcp.json"));
    json_t *c = mcp_config_read(path, &err);
    CHECK(c && json_is_obj(json_get(c, "mcpServers")) && !json_len(json_get(c, "mcpServers")));
    json_free(c);
    json_t *srv = json_parse_str("{\"type\":\"stdio\",\"command\":\"npx\",\"args\":[\"-y\"]}");
    CHECK(mcp_config_add(path, "one", srv, &err) == 0);
    CHECK(mcp_config_add(path, "one", srv, &err) != 0 && strstr(err, "Server \"one\" already exists in"));
    free(err);
    CHECK(mcp_config_add(path, "bad!", srv, &err) != 0 && strstr(err, "Server name can only contain"));
    free(err);
    size_t n;
    char *text = fs_read(path, &n);
    CHECK(text && str_starts(text, "{\n  \"$schema\": \"https://raw.githubusercontent.com/can1357/oh-my-pi/main/"));
    CHECK(text && strstr(text, "\"one\": {\n      \"type\": \"stdio\",\n      \"command\": \"npx\""));
    free(text);
    json_set_bool(srv, "enabled", false);
    CHECK(mcp_config_update(path, "one", srv, &err) == 0);
    c = mcp_config_read(path, &err);
    CHECK(!json_get_bool(json_get_obj(json_get_obj(c, "mcpServers"), "one"), "enabled", true));
    json_free(c);
    CHECK(mcp_config_set_disabled(path, "zed", true, &err) == 0);
    CHECK(mcp_config_set_disabled(path, "alpha", true, &err) == 0);
    json_t *d = mcp_config_disabled(path);
    CHECK(json_len(d) == 2 && str_eq(json_sv(json_at(d, 0)), "alpha")); /* sorted like Array.from(set).sort() */
    json_free(d);
    CHECK(mcp_config_set_disabled(path, "alpha", false, &err) == 0 && mcp_config_set_disabled(path, "zed", false, &err) == 0);
    c = mcp_config_read(path, &err);
    CHECK(!json_get(c, "disabledServers")); /* an empty list is removed */
    json_free(c);
    CHECK(mcp_config_remove(path, "one", &err) == 0);
    CHECK(mcp_config_remove(path, "one", &err) != 0 && strstr(err, "Server \"one\" not found in"));
    free(err);
    /* findMcpServerForAuth: project entry, then the standalone .mcp.json */
    CHECK(mcp_config_add(path, "proj", srv, &err) == 0);
    char *sp = path_join(dir, ".mcp.json");
    const char *legacy = "{\"mcpServers\":{\"legacy\":{\"url\":\"http://x\"}}}";
    fs_write(sp, legacy, strlen(legacy));
    char *fp = NULL;
    const char *scope = NULL;
    json_t *cfg = NULL;
    bool disc = true;
    CHECK(mcp_find_server("proj", dir, NULL, true, &fp, &scope, &cfg, &disc) == 0 && str_eq(scope, "project") && !disc &&
          str_eq(fp, path));
    free(fp), json_free(cfg);
    CHECK(mcp_find_server("legacy", dir, NULL, true, &fp, &scope, &cfg, &disc) == 0 && str_eq(fp, sp));
    free(fp), json_free(cfg);
    CHECK(mcp_find_server("legacy", dir, NULL, false, &fp, &scope, &cfg, &disc) != 0); /* mcp.enableProjectConfig off */
    CHECK(mcp_find_server("nope", dir, NULL, true, &fp, &scope, &cfg, &disc) != 0);
    free(sp);
    json_free(srv);
    free(path);
}

static void test_ssh_writer(const char *dir) {
    char *path = ssh_config_path("project", dir), *err = NULL;
    CHECK(str_ends(path, "/.omc/ssh.json"));
    json_t *h = json_parse_str("{\"host\":\"10.0.0.5\",\"port\":2222}");
    CHECK(ssh_config_add(path, "box", h, &err) == 0);
    CHECK(ssh_config_add(path, "box", h, &err) != 0 && strstr(err, "Host \"box\" already exists in"));
    free(err);
    json_t *empty = json_parse_str("{\"host\":\"\"}");
    CHECK(ssh_config_add(path, "e", empty, &err) != 0 && str_eq(err, "Host address cannot be empty"));
    free(err);
    json_free(empty);
    size_t n;
    char *text = fs_read(path, &n);
    CHECK(text && str_eq(text, "{\n  \"hosts\": {\n    \"box\": {\n      \"host\": \"10.0.0.5\",\n      \"port\": 2222\n    }\n  }\n}"));
    free(text);
    CHECK(ssh_config_remove(path, "box", &err) == 0);
    CHECK(ssh_config_remove(path, "box", &err) != 0 && strstr(err, "Host \"box\" not found in"));
    free(err);
    json_free(h);
    free(path);
}

static void test_registry(void) {
    const slash_cmd_t *m = slash_lookup("mcp"), *s = slash_lookup("ssh");
    CHECK(m && s && m->tui && s->tui && m->handle && s->handle && m->allow_args);
    bool smithery = false, reauth = false;
    for (size_t i = 0; m && i < m->nsubs; i++) {
        smithery |= str_starts(m->subs[i].name, "smithery");
        reauth |= str_eq(m->subs[i].name, "reauth");
    }
    CHECK(!smithery && reauth && m->nsubs == 14);
    CHECK(s && s->nsubs == 4 && str_eq(s->subs[0].name, "add"));
}

static void test_manager(void) {
    if (access("tests/e2e/mock_mcp.py", R_OK) != 0) return;
    json_t *cfg = json_parse_str("{\"command\":\"python3\",\"args\":[\"-I\",\"tests/e2e/mock_mcp.py\",\"--full\"]}");
    mcp_manager_t *m = mcp_manager_new();
    CHECK(mcp_server_state(m, "mock") == MCP_DISCONNECTED);
    CHECK(mcp_connect_server(m, "mock", cfg, 20000) == MCP_CONNECTED);
    json_t *tools = mcp_server_tools(m, "mock");
    CHECK(json_len(tools) == 2);
    json_free(tools);
    json_t *res = mcp_server_resources(m, "mock");
    CHECK(str_eq(json_get_str(json_at(json_get_arr(res, "resources"), 0), "uri"), "mem://notes"));
    CHECK(str_eq(json_get_str(json_at(json_get_arr(res, "templates"), 0), "uriTemplate"), "mem://item/{id}"));
    json_free(res);
    json_t *pr = mcp_server_prompts(m, "mock");
    CHECK(json_len(pr) == 2);
    json_free(pr);
    json_t *caps = mcp_server_capabilities(m, "mock");
    CHECK(json_get_bool(json_get_obj(caps, "resources"), "subscribe", false));
    json_free(caps);
    mcp_set_notifications(m, true);
    for (int i = 0; i < 100; i++) {
        json_t *sub = mcp_subscriptions(m, "mock");
        bool ok = json_len(sub) == 1;
        json_free(sub);
        if (ok) break;
        usleep(20000);
    }
    json_t *sub = mcp_subscriptions(m, "mock");
    CHECK(json_len(sub) == 1 && str_eq(json_sv(json_at(sub, 0)), "mem://notes"));
    json_free(sub);
    char *err = NULL;
    CHECK(mcp_reconnect_server(m, "mock", 20000, &err) == MCP_CONNECTED);
    free(err);
    json_t *names = mcp_connected_names(m);
    CHECK(json_len(names) == 1);
    json_free(names);
    CHECK(mcp_disconnect_server(m, "mock") && !mcp_has_server(m, "mock"));
    CHECK(mcp_reconnect_server(m, "mock", 1000, &err) == MCP_DISCONNECTED && err && strstr(err, "not found"));
    free(err);
    /* one-off probes */
    json_t *info = NULL;
    tools = NULL;
    CHECK(mcp_probe("p", cfg, 20000, NULL, &info, &tools, &err, NULL, NULL) == 0 && str_eq(json_get_str(info, "name"), "mock") &&
          json_len(tools) == 2);
    json_free(info), json_free(tools);
    json_t *cat = mcp_probe_catalog("p", cfg, 20000, &err);
    CHECK(cat && json_len(json_get_arr(cat, "resources")) == 1 && json_len(json_get_arr(cat, "prompts")) == 2);
    json_free(cat);
    json_t *bad = json_parse_str("{\"command\":\"/nonexistent/omc-no-such-binary\"}");
    bool auth = true;
    CHECK(mcp_probe("p", bad, 2000, NULL, NULL, NULL, &err, &auth, NULL) != 0 && err && !auth);
    free(err);
    json_free(bad);
    mcp_manager_free(m);
    json_free(cfg);
}

/* MCPToolCache (<agentDir>/mcp-tool-cache.json) and DeferredMCPTools: a server still connecting when the startup
 * window closes gets its cached tools; a call waits for the connection; the live tools replace them */
static void test_tool_cache(const char *dir) {
    json_t *c1 = json_parse_str("{\"command\":\"python3\",\"args\":[\"-I\",\"x.py\"],\"env\":{\"B\":\"2\",\"A\":\"1\"}}");
    json_t *c2 = json_parse_str("{\"env\":{\"A\":\"1\",\"B\":\"2\"},\"args\":[\"-I\",\"x.py\"],\"command\":\"python3\",\"_source\":\"/a/mcp.json\"}");
    json_t *c3 = json_parse_str("{\"command\":\"python3\",\"args\":[\"-I\",\"y.py\"],\"env\":{\"B\":\"2\",\"A\":\"1\"}}");
    char *h1 = mcp_tool_cache_hash(c1), *h2 = mcp_tool_cache_hash(c2), *h3 = mcp_tool_cache_hash(c3);
    CHECK(strlen(h1) == 64 && str_eq(h1, h2) && !str_eq(h1, h3)); /* stable key order; omc "_" annotations ignored */
    free(h1), free(h2), free(h3);
    CHECK(mcp_tool_cache_get("srv", c1) == NULL);
    json_t *tools = json_parse_str("[{\"name\":\"t1\",\"inputSchema\":{\"type\":\"object\"}}]");
    mcp_tool_cache_set("srv", c1, tools);
    json_t *got = mcp_tool_cache_get("srv", c2);
    CHECK(json_equal(got, tools));
    json_free(got);
    CHECK(mcp_tool_cache_get("srv", c3) == NULL); /* config changed */
    CHECK(mcp_tool_cache_get("other", c1) == NULL);
    char *path = xasprintf("%s/agent/mcp-tool-cache.json", dir);
    size_t n = 0;
    char *txt = fs_read(path, &n);
    json_t *file = txt ? json_parse_str(txt) : NULL;
    json_t *e = json_get_obj(file, "srv");
    CHECK(json_get_int(e, "version", 0) == 1 && json_get_int(e, "expiresAt", 0) > 1700000000);
    /* expired / other versions miss; expired entries are pruned on the next write */
    json_set_int(e, "expiresAt", 1);
    char *d = json_dump(file, 0);
    fs_write(path, d, strlen(d));
    free(d), free(txt);
    CHECK(mcp_tool_cache_get("srv", c1) == NULL);
    mcp_tool_cache_set("srv2", c1, tools);
    txt = fs_read(path, &n);
    json_free(file);
    file = txt ? json_parse_str(txt) : NULL;
    CHECK(file && !json_get(file, "srv") && json_get(file, "srv2"));
    json_free(file), free(txt);
    json_free(tools), json_free(c1), json_free(c2), json_free(c3);

    if (access("tests/e2e/mock_mcp.py", R_OK) != 0) {
        free(path);
        return;
    }
    json_t *cfg = json_parse_str("{\"command\":\"python3\",\"args\":[\"-I\",\"tests/e2e/mock_mcp.py\",\"--startup-delay=1.5\"]}");
    /* the cached catalog is older than the server's: echo_text plus a tool the server no longer has */
    json_t *cached = json_parse_str("[{\"name\":\"echo_text\",\"description\":\"Echo text back\",\"inputSchema\":{\"type\":\"object\","
                                    "\"properties\":{\"text\":{\"type\":\"string\"}}}},{\"name\":\"old_tool\"}]");
    mcp_tool_cache_set("slow", cfg, cached);
    json_free(cached);
    /* without the cache a pending server has no tools */
    mcp_manager_t *m0 = mcp_manager_new();
    CHECK(mcp_connect_server(m0, "slow", cfg, 100) == MCP_CONNECTING);
    agent_t *a0 = agent_new();
    CHECK(mcp_register_tools(m0, a0) == 0);
    agent_free(a0);
    mcp_manager_free(m0);

    mcp_manager_t *m = mcp_manager_new();
    mcp_set_tool_cache(m, true);
    int64_t t0 = mono_ms();
    CHECK(mcp_connect_server(m, "slow", cfg, 100) == MCP_CONNECTING);
    CHECK(mono_ms() - t0 < 1000);
    agent_t *a = agent_new();
    CHECK(mcp_sync_tools(m, a) == 2);
    agent_tool_t *echo = agent_find_tool(a, "mcp__slow_echo_text"), *old = agent_find_tool(a, "mcp__slow_old_tool");
    CHECK(echo && old && echo->discoverable);
    if (echo && old) { /* MCPTool: the server's description (else "MCP tool from <server>"), its schema, `strict: false` */
        json_t *we = agent_tool_wire(echo), *wo = agent_tool_wire(old);
        char *de = json_dump(we, 0), *dd = json_dump(wo, 0);
        CHECK(str_eq(de, "{\"name\":\"mcp__slow_echo_text\",\"description\":\"Echo text back\",\"parameters\":{\"type\":"
                         "\"object\",\"properties\":{\"text\":{\"type\":\"string\"}}},\"strict\":false}"));
        CHECK(str_eq(dd, "{\"name\":\"mcp__slow_old_tool\",\"description\":\"MCP tool from slow\",\"parameters\":{\"type\":"
                         "\"object\",\"properties\":{}},\"strict\":false}"));
        free(de);
        free(dd);
        json_free(we);
        json_free(wo);
    }
    if (echo) { /* the deferred call waits for the connection, then runs */
        tool_ctx_t ctx = {0};
        tool_result_t out = {0};
        json_t *args = json_parse_str("{\"text\":\"later\"}");
        echo->execute(echo, &ctx, args, &out);
        char *res = tool_result_joined_text(&out);
        CHECK(!out.is_error && str_eq(res, "mcp echo: later") && mono_ms() - t0 >= 1000);
        free(res);
        tool_result_free(&out);
        json_free(args);
    }
    CHECK(mcp_server_state(m, "slow") == MCP_CONNECTED);
    /* #replaceServerTools: the live catalog replaces the deferred one, and is cached */
    CHECK(mcp_sync_tools(m, a) == 1 && agent_find_tool(a, "mcp__slow_echo_text") && !agent_find_tool(a, "mcp__slow_old_tool"));
    json_t *now = mcp_tool_cache_get("slow", cfg);
    CHECK(json_len(now) == 1 && str_eq(json_get_str(json_at(now, 0), "name"), "echo_text"));
    json_free(now);
    agent_free(a);
    mcp_manager_free(m);
    json_free(cfg);
    free(path);
}

/* prompt-args.ts mapPromptArguments */
static void test_prompt_args(void) {
    json_t *decl = json_parse_str("[{\"name\":\"path\"},{\"name\":\"mode\"},{\"name\":\"__proto__\"}]");
    strvec_t t = {0};
    strvec_push(&t, "mode=fast");
    strvec_push(&t, "src/app.ts");
    strvec_push(&t, "");
    strvec_push(&t, "x");
    strvec_push(&t, "extra");
    strvec_push(&t, "=lead");
    json_t *m = mcp_map_prompt_arguments(decl, &t);
    char *s = json_dump(m, 0);
    CHECK(str_eq(s, "{\"mode\":\"fast\",\"path\":\"src/app.ts\",\"__proto__\":\"x\"}"));
    free(s);
    json_free(m);
    strvec_free(&t);
    strvec_push(&t, "only");
    m = mcp_map_prompt_arguments(NULL, &t);
    CHECK(json_len(m) == 0);
    json_free(m);
    strvec_free(&t);
    json_free(decl);
}

/* omp mcp/errors.ts: sanitizeDiagnosticText, serializeData bounds, normalizeMCPTransportError, formatMCPToolFailure */
static void test_failure_diagnostics(void) {
    char *s = mcp_sanitize_diag("auth Bearer abc.def-1 and Basic dXNlcg== ok; challenge Bearer realm=\"x\", url ?api_key=K&x=1 "
                                "password: hunter2, token=t0k}",
                                1000);
    /* (the query rule leaves "&x=1", then the key=value rule takes "api_key=" up to the space, as in JS) */
    CHECK(!strcmp(s, "auth Bearer [redacted] and Basic [redacted] ok; challenge Bearer realm=\"x\", url ?api_key=[redacted] "
                     "password: [redacted], token=[redacted]}"));
    free(s);
    s = mcp_sanitize_diag("ECONNRESET: The socket connection was closed unexpectedly. For more information, pass `verbose: true` "
                          "in the second argument to fetch()",
                          1000);
    CHECK(!strcmp(s, "ECONNRESET: The socket connection was closed unexpectedly."));
    free(s);
    mcp_fail_t f = {0};
    mcp_fail_normalize(&f, "http", "receive", s = xstrdup("ECONNRESET: The socket connection was closed unexpectedly."), NULL);
    free(s);
    CHECK(!strcmp(f.failure, "reset") && f.retryable && mcp_fail_reconnectable(&f));
    mcp_fail_normalize(&f, "http", "receive", "HTTP 503: unavailable", NULL);
    CHECK(!strcmp(f.failure, "http_status") && f.retryable && !strcmp(f.code, "503") && mcp_fail_reconnectable(&f));
    mcp_fail_normalize(&f, "http", "receive", "HTTP 401: nope", NULL);
    CHECK(!strcmp(f.failure, "http_status") && !f.retryable && !mcp_fail_reconnectable(&f));
    char *t = mcp_format_tool_failure(&f, "srv", "tl");
    CHECK(!strcmp(t, "MCP failure\nserver: srv\ntool: tl\ntransport: http\nstage: receive\nfailure: http_status\nretryable: no\n"
                     "message: HTTP 401: nope\ncode: 401\nnext: Check the MCP endpoint and authentication configuration."));
    free(t);
    mcp_fail_normalize(&f, "stdio", "send", "Unable to connect. Is the computer able to access the url?", "ConnectionRefused");
    CHECK(!strcmp(f.failure, "connect") && !strcmp(f.stage, "connect") && f.retryable);
    mcp_fail_normalize(&f, "stdio", "receive", "Unexpected end of JSON input", NULL);
    CHECK(!strcmp(f.failure, "malformed_response") && !strcmp(f.stage, "decode"));
    /* data over 2000 characters becomes a bounded {truncated, preview} object; secrets and depth are cut */
    json_t *d = json_parse_str("{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":{\"g\":1}}}}}},\"Authorization\":\"x\",\"traceId\":\"t-1\"}");
    char *ser = mcp_serialize_data(d);
    CHECK(ser && !strcmp(ser, "{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":\"[truncated]\"}}}}},\"Authorization\":\"[redacted]\",\"traceId\":\"t-1\"}"));
    free(ser);
    char *tid = mcp_find_trace_id(d, 0);
    CHECK(tid && !strcmp(tid, "t-1"));
    free(tid);
    json_free(d);
    d = json_arr();
    for (int i = 0; i < 30; i++) json_push_str(d, "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789");
    ser = mcp_serialize_data(d);
    CHECK(ser && strlen(ser) <= 2000 && !strncmp(ser, "{\"truncated\":true,\"preview\":\"[\\\"0123", 34));
    free(ser);
    json_free(d);
    mcp_fail_free(&f);
}

/* timeout.ts resolveMCPRequestDeadline for tools/call and requestedToolTimeoutMs (omp e86bc4fe6e) */
static void test_tool_call_deadlines(void) {
    unsetenv("OMP_MCP_TIMEOUT_MS");
    unsetenv("OMC_MCP_TIMEOUT_MS");
    int64_t t, cap;
    json_t *none = json_parse_str("{}"), *cfg45 = json_parse_str("{\"timeout\":45000}"), *cfg30 = json_parse_str("{\"timeout\":30000}");
    mcp_tool_call_deadline(none, none, &t, &cap);
    CHECK(t == 600000 && cap == 3600000);
    mcp_tool_call_deadline(cfg45, none, &t, &cap);
    CHECK(t == 45000 && cap == 45000);
    static const struct { const char *args; int64_t want; } v[] = {
        {"{\"timeout\":1500000}", 1530000}, {"{\"timeoutInSeconds\":120}", 150000}, {"{\"wait_seconds\":45}", 75000},
        {"{\"timeout_ms\":90000}", 120000}, {"{\"timeout\":5}", 35000}, {"{\"limit\":999999}", 30000}};
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        json_t *a = json_parse_str(v[i].args);
        mcp_tool_call_deadline(cfg30, a, &t, &cap);
        if (t != v[i].want) fprintf(stderr, "deadline %s: %lld\n", v[i].args, (long long)t);
        CHECK(t == v[i].want);
        json_free(a);
    }
    setenv("OMP_MCP_TIMEOUT_MS", "2000", 1);
    mcp_tool_call_deadline(none, none, &t, &cap);
    CHECK(t == 2000 && cap == 2000);
    unsetenv("OMP_MCP_TIMEOUT_MS");
    json_free(none), json_free(cfg45), json_free(cfg30);
}

/* mcp-auth.ts urlRows: every wrapped chunk links to the full URL under one OSC 8 id (omp a14b0208fc); no links when the
 * terminal draws none */
static void test_auth_link(void) {
    const char *url = "https://mcp.example.com/oauth/authorize?response_type=code&client_id=abc&state=0123456789abcdef";
    strvec_t rows = {0};
    mcpui_auth_link_rows(url, NULL, 40, true, &rows);
    CHECK(rows.n >= 4);
    char *want = NULL;
    size_t chunks = 0;
    for (size_t i = 3; i < rows.n; i++) {
        const char *o = strstr(rows.v[i], "\x1b]8;id=");
        CHECK(o != NULL);
        if (!o) continue;
        const char *semi = strchr(o + 8, ';');
        char *head = semi ? xstrndup(o, (size_t)(semi - o)) : xstrdup(o);
        if (!want) want = xstrdup(head);
        CHECK(!strcmp(head, want));
        CHECK(semi && !strncmp(semi + 1, url, strlen(url)));
        free(head);
        chunks++;
    }
    CHECK(chunks >= 2);
    CHECK(strstr(rows.v[1], "\x1b]8;;https://mcp.example.com/") != NULL);
    free(want);
    strvec_free(&rows);
    strvec_t plain = {0};
    mcpui_auth_link_rows(url, NULL, 40, false, &plain);
    for (size_t i = 0; i < plain.n; i++) CHECK(!strstr(plain.v[i], "\x1b]8;"));
    strvec_free(&plain);
}

int main(void) {
    test_auth_link();
    test_failure_diagnostics();
    test_tool_call_deadlines();
    char tmpl[] = "/tmp/omc-test-mcp-XXXXXX";
    const char *tmp = getenv("TMPDIR");
    char *dir_t = tmp ? xasprintf("%s/omc-test-mcp-XXXXXX", tmp) : xstrdup(tmpl);
    char *dir = mkdtemp(dir_t);
    if (!dir) return 1;
    char *agent_dir = xasprintf("%s/agent", dir); /* before anything reads omc_agent_dir() */
    setenv("OMC_CODING_AGENT_DIR", agent_dir, 1);
    free(agent_dir);
    test_tool_cache(dir);
    test_validation();
    test_prompt_args();
    test_config_writer(dir);
    test_ssh_writer(dir);
    test_registry();
    test_manager();
    char *rm = xasprintf("rm -rf '%s'", dir);
    if (system(rm) != 0) {}
    free(rm);
    free(dir_t);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
