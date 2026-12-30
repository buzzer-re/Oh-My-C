#include "coding/texttools.h"

#include <ctype.h>
#include <string.h>

#include "ai/ai_images.h"
#include "ai/compat_detect.h"
#include "config/settings.h"
#include "core/fs.h"
#include "tui/ansi.h"

#define KEEP_OFF "Keep off (recommended)"
#define ENABLE "Dangerously enable for this model (saved)"
#define PREVIEW_WIDTH 240
#define PREVIEW_ROWS 8

static const char RISK[] =
    "Anything the model reads (a file, a web page, an image) can get it to write out a tool call, and omp cannot tell that "
    "from a call it meant to make. If enabled, such calls from this model run like any other, under your approval mode, in "
    "this and every later session.";

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static strvec_t g_asked;   /* models asked about */
static strvec_t g_noticed; /* attempts shown, so a repeated one is reported once */
static strvec_t g_native;  /* models known to make native calls, so each is stored once */

/* key in tools.textToolCallModels: whether native calls work depends on the host too */
static char *model_key(const ai_model_t *m) { return xasprintf("%s/%s", m->provider, m->id); }

/* hasKnownNativeToolCalls: a host contract, so a custom baseUrl under the same provider id does not count */
static bool known_native(const ai_model_t *m) {
    const json_t *v = compat_catalog_policy(m->provider, m->api, m->id, "nativeToolCalls");
    return json_is_bool(v) && v->u.b && (str_empty(m->base_url) || ai_catalog_endpoint_url(m, m->base_url));
}

/* the model's own entry: -1 none, else whether it allows */
static int own_entry(const char *key) {
    json_t *models = settings_operator_get("tools.textToolCallModels");
    const json_t *e = json_get(models, key);
    int r = !e || json_is_null(e) ? -1 : json_is_bool(e) && e->u.b;
    json_free(models);
    return r;
}

bool text_tools_allowed(const ai_model_t *m) {
    if (!m || known_native(m)) return false;
    char *key = model_key(m);
    int own = own_entry(key);
    free(key);
    if (own >= 0) return own;
    json_t *v = settings_operator_get("tools.textToolCalls");
    bool on = json_is_bool(v) && v->u.b;
    json_free(v);
    return on;
}

/* tools.textToolCalls set in a layer the operator owns */
static bool configured(void) {
    static const char *const layers[] = {"runtime", "env", "overlay", "global"};
    for (size_t i = 0; i < ARRAY_LEN(layers); i++) {
        json_t *v = settings_layer_get(layers[i], "tools.textToolCalls");
        if (!v) continue;
        json_free(v);
        return true;
    }
    return false;
}

/* ---------- models that made a native call (omp keeps them in agent.db) ---------- */

static json_t *native_load(char **path) {
    *path = omc_agent_path("native-tool-calls.json");
    size_t n = 0;
    char *text = fs_read(*path, &n);
    json_t *j = text ? json_parse(text, n, NULL) : NULL;
    free(text);
    if (json_is_obj(j)) return j;
    json_free(j);
    return json_obj();
}

/* stores (`known`) or forgets `key`; call with g_mu held */
static void native_store(const char *key, bool known) {
    char *path;
    json_t *j = native_load(&path);
    if (known != (json_get(j, key) != NULL)) {
        if (known) json_set_bool(j, key, true);
        else json_del(j, key);
        char *s = json_dump(j, 0);
        fs_write_atomic(path, s, strlen(s), 0600);
        free(s);
    }
    json_free(j);
    free(path);
}

static bool made_native_call(const char *key) {
    pthread_mutex_lock(&g_mu);
    bool r = strvec_contains(&g_native, key);
    if (!r) {
        char *path;
        json_t *j = native_load(&path);
        r = json_get(j, key) != NULL;
        json_free(j);
        free(path);
        if (r) strvec_push(&g_native, key);
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void text_tools_note_native(const ai_model_t *m) {
    char *key = model_key(m);
    pthread_mutex_lock(&g_mu);
    if (!strvec_contains(&g_native, key)) {
        strvec_push(&g_native, key);
        native_store(key, true);
    }
    pthread_mutex_unlock(&g_mu);
    free(key);
}

static void drop(strvec_t *v, const char *key) {
    for (size_t i = v->n; i-- > 0;) {
        if (strcmp(v->v[i], key)) continue;
        free(v->v[i]);
        memmove(v->v + i, v->v + i + 1, (v->n - i - 1) * sizeof *v->v);
        v->n--;
    }
}

/* allows or refuses `key` for good; -1 forgets all that is stored about it */
static void set_entry(const char *key, int allowed) {
    settings_set_global_entry("tools.textToolCallModels", key, allowed < 0 ? NULL : json_bool(allowed != 0));
    if (allowed >= 0) return;
    pthread_mutex_lock(&g_mu);
    drop(&g_asked, key);
    drop(&g_native, key);
    native_store(key, false);
    pthread_mutex_unlock(&g_mu);
}

/* ---------- texts ---------- */

/* model-written text on one inert row (owned) */
static char *preview(const char *text, size_t n) {
    char *raw = xstrndup(text, n), *clean = tui_strip_ansi(raw);
    sb_t b = SB_INIT;
    for (const unsigned char *p = (const unsigned char *)clean; *p; p++) {
        if (*p > ' ' && *p != 0x7f) sb_putc(&b, (char)*p);
        else if (b.len && b.s[b.len - 1] != ' ') sb_putc(&b, ' ');
    }
    if (b.len && b.s[b.len - 1] == ' ') sb_truncate(&b, b.len - 1);
    char *out = tui_truncate_to_width(sb_cstr(&b), PREVIEW_WIDTH, NULL);
    sb_free(&b);
    free(clean);
    free(raw);
    return out;
}

static char *describe_edit(const char *key, const char *written) {
    char *name = preview(key, strlen(key));
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s tried to edit files by writing plain text. Nothing was changed.", name);
    free(name);
    int rows = 0;
    for (const char *p = written;; rows++) {
        size_t n = strcspn(p, "\n");
        if (rows < PREVIEW_ROWS) {
            char *row = preview(p, n);
            sb_appendf(&b, "\n    %s", row);
            free(row);
        }
        if (!p[n]) break;
        p += n + 1;
    }
    if (++rows > PREVIEW_ROWS) sb_appendf(&b, "\n    … %d more", rows - PREVIEW_ROWS);
    return sb_detach(&b);
}

static char *status(const ai_model_t *m) {
    char *key = model_key(m), *shown = preview(key, strlen(key)), *r;
    if (known_native(m)) {
        r = xasprintf("Text tool calls for %s: off. This host supports regular tool calls, so they cannot be turned on.", shown);
    } else {
        char *state = xasprintf("Text tool calls for %s: %s", shown, text_tools_allowed(m) ? "on (dangerous)" : "off");
        if (own_entry(key) >= 0) r = xasprintf("%s, set for this model.", state);
        else if (configured()) r = xasprintf("%s, from tools.textToolCalls.", state);
        else if (made_native_call(key)) r = xasprintf("%s. It makes regular tool calls, so it does not need them.", state);
        else r = xasprintf("%s.", state);
        free(state);
    }
    free(shown);
    free(key);
    return r;
}

char *text_tools_command(const ai_model_t *m, const char *arg, bool *failed) {
    *failed = false;
    if (!m) {
        *failed = true;
        return xstrdup("No model selected.");
    }
    bool on = str_eq(arg, "on"), off = str_eq(arg, "off"), reset = str_eq(arg, "reset");
    if (!on && !off && !reset && !str_empty(arg) && !str_eq(arg, "status")) return NULL;
    if (on && known_native(m)) *failed = true;
    else if (on || off || reset) {
        char *key = model_key(m);
        set_entry(key, reset ? -1 : on);
        free(key);
    }
    return status(m);
}

/* ---------- the question ---------- */

/* shows `question` in the host's question dialog; whether ENABLE was picked. A dialog may settle on its highlighted option
 * when it times out; that is no consent. */
static bool ask_enable(tool_env_t *env, const char *question) {
    json_t *qs = json_arr(), *q = json_obj(), *opts = json_arr();
    json_set_str(q, "id", "textTools");
    json_set_str(q, "question", question);
    json_set_str(q, "blockedKind", "permission");
    json_set_int(q, "timeoutMs", 5 * 60000); /* ANSWER_TIMEOUT_MS */
    static const char *const OPTIONS[][2] = {{KEEP_OFF, "Refuse such calls; do not ask again this session."},
                                             {ENABLE, "Saved for every session; undo with /text-tools off."}};
    for (size_t i = 0; i < ARRAY_LEN(OPTIONS); i++) {
        json_t *o = json_obj();
        json_set_str(o, "label", OPTIONS[i][0]);
        json_set_str(o, "description", OPTIONS[i][1]);
        json_push(opts, o);
    }
    json_set(q, "options", opts);
    json_set_int(q, "recommended", 0);
    json_push(qs, q);
    json_t *ans = env->ui.ask(env->ui.ud, qs);
    bool enable = false;
    const json_t *x;
    json_arr_foreach(json_get_arr(ans, "__results"), i, x) {
        if (str_eq(json_get_str(x, "id"), "textTools") && !json_get_bool(x, "timedOut", false))
            enable = str_eq(json_sv(json_at(json_get_arr(x, "selectedOptions"), 0)), ENABLE);
    }
    json_free(ans);
    json_free(qs);
    return enable;
}

bool text_tools_ask_edit(app_t *a, const ai_model_t *m, const char *written) {
    if (known_native(m)) return false;
    if (text_tools_allowed(m)) return true;
    char *key = model_key(m);
    if (a->agent->cancel || configured() || own_entry(key) >= 0 || made_native_call(key)) {
        free(key);
        return false;
    }
    char *attempt = describe_edit(key, written);
    pthread_mutex_lock(&g_mu);
    bool ask = a->env && a->env->ui.ask && !strvec_contains(&g_asked, key);
    bool shown = strvec_contains(&g_noticed, attempt);
    if (ask) strvec_push(&g_asked, key);
    if (!shown) strvec_push(&g_noticed, attempt);
    pthread_mutex_unlock(&g_mu);
    if (ask) {
        char *question = xasprintf("Dangerously enable in-band text tool calls?\n\n%s\n\n%s", attempt, RISK);
        if (ask_enable(a->env, question)) set_entry(key, 1);
        else if (a->agent->cancel) { /* closed by an interrupt, not answered: the question is still open */
            pthread_mutex_lock(&g_mu);
            drop(&g_asked, key);
            pthread_mutex_unlock(&g_mu);
        }
        free(question);
    } else if (!shown) {
        app_notice_src(a, "warning", "text-tool-calls",
                   "%s\nIf you trust everything this model reads, allow it with /text-tools on (tools.textToolCallModels). Injected "
                   "text could then run tools.",
                   attempt);
    }
    free(attempt);
    free(key);
    return text_tools_allowed(m);
}
