/* omc_set_tls and omc_reload_models: process-wide settings that apply without restarting.
 *   - TLS: a local HTTPS server with a certificate from its own CA is refused, trusted once the CA is set, refused
 *     again when it is unset (pooled connections of the old trust set are not reused), and reached without
 *     verification only for a host named insecure. Needs openssl and python3 (skipped without them).
 *   - Models: a models.yml rewritten after the catalog loaded is applied by omc_reload_models: the new model appears,
 *     the removed one retires. Before the first session the call only records the discovery switch.
 *   - Reloads while other threads read the catalog, as an embedder's sessions do while its settings are saved. Built
 *     with ASan (`make OPT="-O1 -g -fsanitize=address" ...`) any read of freed catalog memory fails the run.
 * The parts that run a server (TLS, discovery) are POSIX-only: Windows has its own TLS layer (src/plat/win/tls.c). */
#include "../include/omc.h"
#include "ai/ai.h"
#include "core/fs.h"
#include "net/http.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

#ifndef _WIN32
static int get_status(const char *url, char **err) {
    http_resp_t r;
    int rc = http_get(url, NULL, 8000, &r);
    int status = rc == 0 ? r.status : -1;
    if (err) *err = r.error ? xstrdup(r.error) : NULL;
    http_resp_free(&r);
    return status;
}

static const char *SERVER_PY =
    "import http.server, ssl, sys\n"
    "class H(http.server.BaseHTTPRequestHandler):\n"
    "    protocol_version = 'HTTP/1.1'\n"
    "    def log_message(self, *a): pass\n"
    "    def do_GET(self):\n"
    "        b = b'ok'\n"
    "        self.send_response(200); self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)\n"
    "s = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)\n"
    "c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(sys.argv[1], sys.argv[2])\n"
    "s.socket = c.wrap_socket(s.socket, server_side=True)\n"
    "print(s.server_address[1], flush=True)\n"
    "s.serve_forever()\n";

static void test_tls(const char *root) {
    char cmd[4096];
    snprintf(cmd, sizeof cmd,
             "cd '%s' && openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem -days 2 -subj /CN=omc-test-ca "
             ">/dev/null 2>&1 && openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr -subj /CN=localhost "
             ">/dev/null 2>&1 && printf 'subjectAltName=DNS:localhost\\n' > ext && openssl x509 -req -in srv.csr -CA ca.pem "
             "-CAkey ca.key -CAcreateserial -out srv.pem -days 2 -extfile ext >/dev/null 2>&1",
             root);
    if (system(cmd) != 0) {
        printf("skip tls (no openssl)\n");
        return;
    }
    char *py = path_join(root, "srv.py"), *crt = path_join(root, "srv.pem"), *key = path_join(root, "srv.key"),
         *ca = path_join(root, "ca.pem");
    fs_write(py, SERVER_PY, strlen(SERVER_PY));
    int out[2];
    if (pipe(out) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1);
        close(out[0]);
        execlp("python3", "python3", py, crt, key, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    char portbuf[16] = {0};
    ssize_t n = read(out[0], portbuf, sizeof portbuf - 1);
    if (n <= 0) {
        printf("skip tls (no python3)\n");
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        return;
    }
    int port = atoi(portbuf);
    char url[128];
    snprintf(url, sizeof url, "https://localhost:%d/", port);

    char *err = NULL;
    CHECK(get_status(url, &err) == -1); /* its own CA: not trusted */
    CHECK(err && strstr(err, "certificate"));
    free(err);
    CHECK(omc_set_tls(ca, NULL) == 0);
    CHECK(get_status(url, NULL) == 200);
    CHECK(get_status(url, NULL) == 200); /* the pooled connection */
    CHECK(omc_set_tls(NULL, NULL) == 0); /* the CA is gone: the pooled connection must not be reused */
    CHECK(get_status(url, NULL) == -1);
    CHECK(omc_set_tls("", "example.org, LOCALHOST") == 0); /* hosts match ignoring case */
    CHECK(get_status(url, NULL) == 200);
    CHECK(omc_set_tls(NULL, "example.org") == 0);
    CHECK(get_status(url, NULL) == -1);
    CHECK(omc_set_tls(ca, NULL) == 0);
    CHECK(get_status(url, NULL) == 200);

    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    close(out[0]);
    free(py);
    free(crt);
    free(key);
    free(ca);
}
#endif

static void write_models(const char *agent, const char *model) {
    char *p = path_join(agent, "models.yml");
    char body[512];
    snprintf(body, sizeof body,
             "providers:\n  live-test:\n    baseUrl: http://127.0.0.1:9/v1\n    api: openai-completions\n    apiKey: k\n"
             "    models:\n      - id: %s\n",
             model);
    fs_write(p, body, strlen(body));
    free(p);
}

#ifndef _WIN32
static const char *LMSTUDIO_PY =
    "import http.server, json\n"
    "class H(http.server.BaseHTTPRequestHandler):\n"
    "    protocol_version = 'HTTP/1.1'\n"
    "    def log_message(self, *a): pass\n"
    "    def do_GET(self):\n"
    "        b = json.dumps({'data': [{'id': 'fake-local'}]}).encode() if self.path == '/v1/models' else b'{}'\n"
    "        self.send_response(200); self.send_header('Content-Type', 'application/json')\n"
    "        self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)\n"
    "s = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)\n"
    "print(s.server_address[1], flush=True)\n"
    "s.serve_forever()\n";
#endif

static atomic_bool g_stop;
static atomic_long g_saw_headers, g_saw_stress; /* the readers met the data the reloads change */

static void *catalog_reader(void *ud) {
    (void)ud;
    size_t seen = 0;
    while (!atomic_load(&g_stop)) {
        for (size_t i = 0, n = catalog_count(); i < n; i++) {
            const ai_model_t *m = catalog_at(i);
            if (!m) continue;
            seen += strlen(m->id) + strlen(m->provider);
            seen += catalog_model_available(m);
            const char *b = json_get_str(m->raw, "baseUrl");
            if (b) seen += strlen(b);
            if (!strncmp(m->provider, "stress", 6)) atomic_fetch_add(&g_saw_stress, 1);
        }
        const ai_model_t *f = catalog_find("stress", "m0");
        if (f) seen += strlen(f->id) + (json_get_bool(f->raw, "gone", false) ? 1 : 0);
        json_t *info = catalog_provider_info("stress");
        if (info) {
            const char *h = json_get_str(json_get_obj(info, "headers"), "X-Round");
            const char *k = json_get_str(info, "configApiKey");
            seen += (h ? strlen(h) : 0) + (k ? strlen(k) : 0);
            if (h) atomic_fetch_add(&g_saw_headers, 1);
        }
    }
    return (void *)seen;
}

/* a provider's info only, the tightest loop: the object a reload replaces is read while it is being replaced */
static void *info_reader(void *ud) {
    (void)ud;
    size_t seen = 0;
    while (!atomic_load(&g_stop)) {
        json_t *info = catalog_provider_info("stress");
        const char *h = json_get_str(json_get_obj(info, "headers"), "X-Round");
        if (h) {
            seen += strlen(h);
            atomic_fetch_add(&g_saw_headers, 1);
        }
        json_t *odd = catalog_provider_info("stress-1");
        seen += json_get_str(odd, "id") != NULL;
    }
    return (void *)seen;
}

/* models come and go, a provider's address, headers and key change, providers appear and leave */
static void stress_reload(const char *agent) {
    char *p = path_join(agent, "models.yml");
    pthread_t th[6];
    atomic_store(&g_stop, false);
    for (int i = 0; i < 6; i++) pthread_create(&th[i], NULL, i < 3 ? catalog_reader : info_reader, NULL);
    for (int round = 0; round < 400; round++) {
        char body[1024];
        int n = snprintf(body, sizeof body,
                         "providers:\n  stress:\n    baseUrl: http://127.0.0.1:9/v%d\n    api: openai-completions\n"
                         "    apiKey: k%d\n    headers:\n      X-Round: \"%d\"\n    models:\n",
                         round % 3, round, round);
        for (int k = 0; k < 1 + round % 5; k++) n += snprintf(body + n, sizeof body - (size_t)n, "      - id: m%d\n", (round + k) % 7);
        if (round % 2)
            n += snprintf(body + n, sizeof body - (size_t)n, "  stress-%d:\n    baseUrl: http://127.0.0.1:9\n    models:\n      - id: x\n",
                          round);
        fs_write(p, body, (size_t)n);
        omc_reload_models(false);
    }
    atomic_store(&g_stop, true);
    for (int i = 0; i < 6; i++) pthread_join(th[i], NULL);
    write_models(agent, "second");
    omc_reload_models(false);
    CHECK(catalog_find("live-test", "second") != NULL);
    CHECK(atomic_load(&g_saw_stress) > 0 && atomic_load(&g_saw_headers) > 0);
    printf("stress: %ld model reads, %ld header reads\n", atomic_load(&g_saw_stress), atomic_load(&g_saw_headers));
    CHECK(!catalog_model_available(catalog_find("stress", "m0")));
    free(p);
}

static void test_models(const char *root) {
    char *agent = path_join(root, "agent");
    fs_mkdir_p(agent, 0700);
    setenv("OMC_CODING_AGENT_DIR", agent, 1);
    setenv("OMC_NO_LOCAL_DISCOVERY", "1", 1);
    write_models(agent, "first");
    /* before any session: nothing loads, the call only records the switch */
    CHECK(omc_reload_models(false) == 0);

    char *work = path_join(root, "work");
    fs_mkdir_p(work, 0700);
    omc_options_t o = {.struct_size = sizeof o, .cwd = work, .agent_dir = agent, .model = "live-test/first", .no_session = true,
                       .no_tools = true, .no_context_files = true, .no_skills = true, .no_rules = true, .no_mcp = true};
    char *error = NULL;
    omc_session_t *s = omc_session_new(&o, NULL, NULL, &error);
    CHECK(s != NULL);
    if (error) fprintf(stderr, "session: %s\n", error);
    omc_free(error);
    CHECK(catalog_find("live-test", "first") != NULL);
    CHECK(catalog_find("live-test", "second") == NULL);

    /* rewritten with the same modification time (a file system with coarse times), then reloaded */
    char *yml = path_join(agent, "models.yml");
    struct stat before;
    CHECK(stat(yml, &before) == 0);
    write_models(agent, "second");
    struct timespec times[2] = {before.st_atim, before.st_mtim};
    CHECK(utimensat(AT_FDCWD, yml, times, 0) == 0);
    free(yml);
    CHECK(omc_reload_models(false) == 0);
    CHECK(catalog_find("live-test", "second") != NULL);
    CHECK(catalog_find("live-test", "first") == NULL);

#ifndef _WIN32
    /* discovery turned on live (OMC_NO_LOCAL_DISCOVERY stays set: the switch wins), then off */
    int out[2];
    if (pipe(out) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            dup2(out[1], 1);
            close(out[0]);
            execlp("python3", "python3", "-c", LMSTUDIO_PY, (char *)NULL);
            _exit(127);
        }
        close(out[1]);
        char portbuf[16] = {0};
        if (read(out[0], portbuf, sizeof portbuf - 1) > 0) {
            char base[64];
            snprintf(base, sizeof base, "http://127.0.0.1:%d/v1", atoi(portbuf));
            setenv("LM_STUDIO_BASE_URL", base, 1);
            setenv("OLLAMA_BASE_URL", "http://127.0.0.1:9", 1); /* nothing listens: no real local server is probed */
            setenv("LLAMA_CPP_BASE_URL", "http://127.0.0.1:9", 1);
            CHECK(!catalog_model_available(catalog_find("lm-studio", "fake-local")));
            CHECK(omc_reload_models(true) == 1);
            CHECK(catalog_model_available(catalog_find("lm-studio", "fake-local")));
            CHECK(omc_reload_models(false) == 0); /* retired: get_available_models drops it */
            CHECK(!catalog_model_available(catalog_find("lm-studio", "fake-local")));
            CHECK(catalog_find("live-test", "second") != NULL); /* configured models stay */
        } else {
            printf("skip discovery (no python3)\n");
        }
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        close(out[0]);
    }
#endif
    stress_reload(agent);
    if (s) omc_session_free(s);
    free(work);
    free(agent);
}

int main(void) {
    char tmpl[512];
    char *tmpd = path_normalize(getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    snprintf(tmpl, sizeof tmpl, "%s/omc-live-settings-XXXXXX", tmpd);
    free(tmpd);
    char *root = mkdtemp(tmpl);
    if (!root) return 1;
    unsetenv("OMC_EXTRA_CA_CERTS");
    unsetenv("NODE_EXTRA_CA_CERTS");
    unsetenv("SSL_CERT_FILE");
    unsetenv("OMC_INSECURE_TLS");
#ifndef _WIN32
    test_tls(root);
#endif
    test_models(root);
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0) fails++;
    printf("live settings: %s\n", fails ? "FAIL" : "ok");
    return fails ? 1 : 0;
}
