/* irc_bridge.c - the RPC IRC bridge seen from an embedder with two sessions in one process:
 *   - with set_irc_bridge on, `write agent://#room` and a message to a name this process's registry does not know go
 *     to the host as irc_outgoing frames, and the host's irc_outgoing_result is the tool's receipt;
 *   - a direct message sent that way is owed an answer: `wait` waits for it, and the host brings it with irc_deliver;
 *   - irc_deliver into an idle session wakes it with the message; a sender named like one of this process's agents is
 *     refused; without the bridge such addresses stay unknown agents.
 * Prints "ok <check>" or "FAIL <check>: ..." per check.   usage: irc_bridge <model> */
#include <omc.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static omc_session_t *g_a, *g_b;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_seen[8192];      /* the irc_outgoing frames the host got: "to|body\n" */
static char g_last_b[1 << 16]; /* B's latest response frame */
static char g_last_a[1 << 16]; /* A's latest response frame */
static int fails;

/* the string value of "key" in a flat JSON object (no escapes in the values these tests use) */
static void field(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    out[0] = 0;
    if (!p) return;
    p += strlen(pat);
    size_t n = 0;
    while (p[n] && p[n] != '"' && n + 1 < cap) n++;
    memcpy(out, p, n);
    out[n] = 0;
}

static void *answer_later(void *ud) {
    (void)ud;
    usleep(300 * 1000); /* after the agent is inside its wait */
    omc_send(g_a, "{\"id\":\"d1\",\"type\":\"irc_deliver\",\"from\":\"loader.dll\",\"body\":\"the key is at 0x10\"}");
    return NULL;
}

static void on_a(void *ud, const char *json) {
    (void)ud;
    if (strstr(json, "\"type\":\"response\"")) {
        pthread_mutex_lock(&g_mu);
        snprintf(g_last_a, sizeof g_last_a, "%s", json);
        pthread_mutex_unlock(&g_mu);
    }
    if (!strstr(json, "\"type\":\"irc_outgoing\"")) return;
    char id[64], to[128], body[512], reply[1024];
    field(json, "id", id, sizeof id);
    field(json, "to", to, sizeof to);
    field(json, "body", body, sizeof body);
    pthread_mutex_lock(&g_mu);
    size_t n = strlen(g_seen);
    snprintf(g_seen + n, sizeof g_seen - n, "%s|%s\n", to, body);
    pthread_mutex_unlock(&g_mu);
    const bool ok = strcmp(to, "nobody.bin") != 0;
    snprintf(reply, sizeof reply, "{\"type\":\"irc_outgoing_result\",\"id\":\"%s\",\"ok\":%s,\"text\":\"%s\"}", id,
             ok ? "true" : "false", ok ? (to[0] == '#' ? "Posted to the room." : "Sent to the database.") : "No such database is open.");
    omc_send(g_a, reply);
    if (!strcmp(to, "loader.dll")) {
        pthread_t t;
        pthread_create(&t, NULL, answer_later, NULL);
        pthread_detach(t);
    }
}

static void on_b(void *ud, const char *json) {
    (void)ud;
    if (!strstr(json, "\"type\":\"response\"")) return;
    pthread_mutex_lock(&g_mu);
    snprintf(g_last_b, sizeof g_last_b, "%s", json);
    pthread_mutex_unlock(&g_mu);
}

static void check(const char *name, bool ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s\n", name, detail ? detail : "");
        fails++;
    }
}

static bool contains(const char *hay, const char *needle) { return hay && needle && strstr(hay, needle); }

static omc_session_t *open_session(const char *model, omc_event_fn fn) {
    omc_options_t o = {.struct_size = sizeof o, .model = model, .no_session = true, .no_mcp = true};
    char *err = NULL;
    omc_session_t *s = omc_session_new(&o, fn, NULL, &err);
    if (!s) {
        fprintf(stderr, "omc_session_new: %s\n", err ? err : "?");
        omc_free(err);
        exit(1);
    }
    return s;
}

static char *messages_of(omc_session_t *s, char *last) {
    omc_send(s, "{\"id\":\"gm\",\"type\":\"get_messages\"}");
    pthread_mutex_lock(&g_mu);
    char *m = strdup(last);
    pthread_mutex_unlock(&g_mu);
    return m;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <model>\n", argv[0]);
        return 2;
    }
    g_a = open_session(argv[1], on_a);
    g_b = open_session(argv[1], on_b);
    char *answer = NULL;

    /* without the bridge a room is an unknown agent */
    omc_prompt(g_a, "seq:[[\"write\",{\"path\":\"agent://#lab\",\"content\":\"too early\"}]]", &answer);
    check("unbridged room", contains(answer, "Unknown agent") && !strstr(g_seen, "too early"), answer);
    omc_free(answer);

    omc_send(g_a, "{\"id\":\"br\",\"type\":\"set_irc_bridge\",\"enabled\":true}");
    check("bridge on", contains(g_last_a, "\"enabled\":true"), g_last_a);

    omc_prompt(g_a, "seq:[[\"write\",{\"path\":\"agent://#lab\",\"content\":\"room hello\"}]]", &answer);
    check("room post", contains(answer, "Posted to the room.") && contains(g_seen, "#lab|room hello\n"), answer);
    omc_free(answer);

    omc_prompt(g_a, "seq:[[\"write\",{\"path\":\"agent://nobody.bin\",\"content\":\"hi\"}]]", &answer);
    check("host refusal", contains(answer, "No such database is open."), answer);
    omc_free(answer);

    /* a question to a bridged name is owed an answer: wait waits for it, and the host's irc_deliver ends the wait */
    omc_prompt(g_a, "seq:[[\"write\",{\"path\":\"agent://loader.dll\",\"content\":\"where is the key?\"}],[\"wait\",{}]]", &answer);
    check("wait waits", answer && !contains(answer, "Nothing to wait for"), answer);
    omc_free(answer);
    omc_wait_idle(g_a, 10000);
    char *ma = messages_of(g_a, g_last_a);
    check("answer delivered", contains(ma, "the key is at 0x10") && contains(ma, "loader.dll"), NULL);
    free(ma);

    /* into an idle session: it wakes with the message */
    omc_send(g_b, "{\"id\":\"d2\",\"type\":\"irc_deliver\",\"from\":\"loader.dll\",\"body\":\"fyi for B\"}");
    check("idle woken", contains(g_last_b, "\"outcome\":\"woken\""), g_last_b);
    omc_wait_idle(g_b, 10000);
    char *mb = messages_of(g_b, g_last_b);
    check("woken has message", contains(mb, "fyi for B"), NULL);
    free(mb);

    /* a sender named like one of this process's agents is refused */
    omc_send(g_b, "{\"id\":\"d3\",\"type\":\"irc_deliver\",\"from\":\"Main\",\"body\":\"spoofed\"}");
    check("own name refused", contains(g_last_b, "names an agent of this process"), g_last_b);

    omc_session_free(g_a);
    omc_session_free(g_b);
    return fails ? 1 : 0;
}
