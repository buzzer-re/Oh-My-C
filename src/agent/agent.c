#include "agent.h"
#include "ai/ai_images.h"
#include "ai/toolschema.h"
#include "ai/markup_defuse.h"

#include <errno.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- tool results ---------- */

json_t *text_block(const char *text) {
    json_t *b = json_obj();
    json_set_str(b, "type", "text");
    json_set_str(b, "text", text ? text : "");
    return b;
}

json_t *image_block(const char *b64, const char *mime) {
    json_t *b = json_obj();
    json_set_str(b, "type", "image");
    json_set_str(b, "data", b64);
    json_set_str(b, "mimeType", mime ? mime : "image/png");
    return b;
}

void tool_result_text(tool_result_t *r, const char *text) {
    if (!r->content) r->content = json_arr();
    json_push(r->content, text_block(text));
}

void tool_result_textf(tool_result_t *r, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    tool_result_text(r, s);
    free(s);
}

void tool_result_image(tool_result_t *r, const char *b64, const char *mime) {
    if (!r->content) r->content = json_arr();
    json_push(r->content, image_block(b64, mime));
}

void tool_result_error(tool_result_t *r, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    tool_result_text(r, s);
    free(s);
    r->is_error = true;
}

/* agent-loop.ts: a call refused before running carries details {isError, error} */
static void tool_result_validation_error(tool_result_t *r, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    tool_result_text(r, s);
    json_free(r->details);
    r->details = json_obj();
    json_set_bool(r->details, "isError", true);
    json_set_str(r->details, "error", s);
    free(s);
    r->is_error = true;
}

void tool_result_free(tool_result_t *r) {
    json_free(r->content);
    json_free(r->details);
    memset(r, 0, sizeof(*r));
}

char *tool_result_joined_text(const tool_result_t *r) {
    sb_t b = SB_INIT;
    json_t *blk;
    json_arr_foreach(r->content, i, blk) {
        if (str_eq(json_get_str(blk, "type"), "text")) {
            if (b.len) sb_putc(&b, '\n');
            sb_append(&b, json_get_str(blk, "text"));
        }
    }
    return sb_detach(&b);
}

/* ---------- tools ---------- */

agent_tool_t *agent_tool_new(const char *name, const char *label, const char *description, json_t *params,
                             int (*execute)(agent_tool_t *, tool_ctx_t *, const json_t *, tool_result_t *)) {
    agent_tool_t *t = xcalloc(1, sizeof(*t));
    t->name = xstrdup(name);
    t->label = xstrdup(label ? label : name);
    t->description = xstrdup(description ? description : "");
    t->parameters = params ? params : json_parse_str("{\"type\":\"object\",\"properties\":{}}");
    t->execute = execute;
    t->intent_mode = INTENT_REQUIRE;
    return t;
}

void agent_tool_free(agent_tool_t *t) {
    if (!t) return;
    if (t->destroy) t->destroy(t);
    free(t->name);
    free(t->label);
    free(t->description);
    free(t->summary);
    free(t->mcp_server);
    free(t->mcp_tool);
    json_free(t->examples);
    json_free(t->parameters);
    free(t);
}

/* ---------- intent field (`i`) ----------
 * Port of agent-loop.ts injectIntentIntoSchema/extractIntent: every top-level tool schema gets a leading
 * `i: {type: string, description: "concise intent"}` property (required unless the tool opts for optional/omit);
 * the harness strips it before validation/execution and reports it on tool_execution_start. */

/* ---------- tool-result text (agent-loop.ts coerceToolResult) ---------- */

static agent_text_sanitizer_fn g_sanitizer;

void agent_set_text_sanitizer(agent_text_sanitizer_fn fn) { g_sanitizer = fn; }

/* the bytes sanitizeText changes: C0 controls but \t and \n (CR, ESC included), DEL, C1 (U+0080-U+009F), invalid UTF-8 */
static bool needs_sanitize(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    for (; *p; p++) {
        if ((*p < 0x20 && *p != '\t' && *p != '\n') || *p == 0x7F) return true;
        if (*p == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) return true;
    }
    return !utf8_valid(s, (size_t)((const char *)p - s));
}

/* sanitizeText over every text block; true when one changed (content may be NULL) */
static bool sanitize_content(json_t *content) {
    bool changed = false;
    json_t *b;
    json_arr_foreach(content, i, b) {
        const char *t = str_eq(json_get_str(b, "type"), "text") ? json_get_str(b, "text") : NULL;
        if (!t || !needs_sanitize(t)) continue;
        size_t n = 0;
        json_set(b, "text", json_str_own(g_sanitizer(t, strlen(t), &n)));
        changed = true;
    }
    return changed;
}

/* a result the tool returned, including one it flags as an error, is coerced; a thrown error (omc's detail-less error
 * result: blocked, invalid arguments, aborted, a tool's own failure) is not, so it keeps its text */
static void sanitize_result(tool_result_t *r) {
    if (g_sanitizer && r && !(r->is_error && !r->details)) sanitize_content(r->content);
}

static int g_intent_tracing = -1; /* -1 = unset: follows the interactive host (omp intentTracingActive) */
static bool g_interactive_host;

void agent_set_intent_tracing(bool on) { g_intent_tracing = on ? 1 : 0; }
void agent_reset_intent_tracing(void) { g_intent_tracing = -1; }
void agent_set_interactive_host(bool on) { g_interactive_host = on; }

bool agent_intent_tracing(void) {
    if (g_intent_tracing == 0 || (g_intent_tracing < 0 && !g_interactive_host)) return false;
    const char *no = getenv("PI_NO_INTENT");
    if (no && !strcmp(no, "1")) return false;
    no = getenv("OMC_NO_INTENT");
    if (no && !strcmp(no, "1")) return false;
    return true;
}

static bool props_have(const json_t *schema, const char *name, int depth) {
    if (!json_is_obj(schema) || depth > 16) return false;
    json_t *props = json_get_obj(schema, "properties");
    if (props && json_get(props, name)) return true;
    static const char *const UNIONS[] = {"anyOf", "oneOf", "allOf"};
    for (size_t u = 0; u < 3; u++) {
        json_t *arr = json_get_arr(schema, UNIONS[u]), *v;
        json_arr_foreach(arr, i, v) if (props_have(v, name, depth + 1)) return true;
    }
    return false;
}

bool schema_declares_property(const json_t *schema, const char *name) { return props_have(schema, name, 0); }

static json_t *inject_intent(const json_t *schema, int mode, int depth) {
    json_t *out = json_clone(schema);
    if (!json_is_obj(out) || depth > 8) return out;
    json_t *props = json_get_obj(out, "properties");
    if (!props) {
        static const char *const UNIONS[] = {"anyOf", "oneOf"};
        for (size_t u = 0; u < 2; u++) {
            json_t *arr = json_get_arr(out, UNIONS[u]);
            if (!arr) continue;
            for (size_t i = 0; i < json_len(arr); i++) {
                json_t *alt = json_arr_remove(arr, i);
                json_arr_insert(arr, i, inject_intent(alt, mode, depth + 1));
                json_free(alt);
            }
            return out;
        }
    }
    json_t *np = json_obj();
    json_t *ip = json_obj();
    json_set_str(ip, "type", "string");
    json_set_str(ip, "description", "concise intent");
    json_set(np, INTENT_FIELD, ip);
    const char *k;
    json_t *v;
    json_obj_foreach(props, i, k, v) json_set(np, k, json_clone(v));
    json_set(out, "properties", np); /* replaces in place (keeps key position) or appends */
    if (mode == INTENT_REQUIRE) {
        json_t *req = json_get_arr(out, "required");
        if (req) json_push_str(req, INTENT_FIELD);
        else {
            req = json_arr();
            json_push_str(req, INTENT_FIELD);
            json_set(out, "required", req);
        }
    }
    return out;
}

json_t *agent_schema_inject_intent(const json_t *schema, int mode) { return inject_intent(schema, mode, 0); }

/* ---------- tool examples (port of ai/dialect/examples.ts + rendering.ts pyCall) ---------- */

static void py_string(sb_t *b, const char *s) {
    sb_putc(b, '"');
    for (; *s; s++) {
        switch (*s) {
        case '\\': sb_append(b, "\\\\"); break;
        case '"': sb_append(b, "\\\""); break;
        case '\n': sb_append(b, "\\n"); break;
        case '\r': sb_append(b, "\\r"); break;
        case '\t': sb_append(b, "\\t"); break;
        default: sb_putc(b, *s);
        }
    }
    sb_putc(b, '"');
}

static void py_value(sb_t *b, const json_t *v) {
    if (!v || json_is_null(v)) sb_append(b, "None");
    else if (json_is_bool(v)) sb_append(b, v->u.b ? "True" : "False");
    else if (json_is_num(v)) {
        char *n = json_dump(v, 0);
        sb_append(b, n);
        free(n);
    } else if (json_is_str(v)) py_string(b, json_sv(v));
    else if (json_is_arr(v)) {
        sb_putc(b, '[');
        json_t *e;
        json_arr_foreach(v, i, e) {
            if (i) sb_append(b, ", ");
            py_value(b, e);
        }
        sb_putc(b, ']');
    } else if (json_is_obj(v)) {
        sb_putc(b, '{');
        const char *k;
        json_t *e;
        json_obj_foreach(v, i, k, e) {
            if (i) sb_append(b, ", ");
            py_string(b, k);
            sb_append(b, ": ");
            py_value(b, e);
        }
        sb_putc(b, '}');
    }
}

static void py_arg_value(sb_t *b, const json_t *v) {
    const char *s = json_sv(v);
    if (s && strchr(s, '\n')) {
        size_t n = strlen(s);
        bool fence_safe = !strstr(s, "\"\"\"") && s[0] != '"' && s[n - 1] != '"' && s[n - 1] != '\\';
        if (fence_safe) {
            sb_appendf(b, "\"\"\"%s\"\"\"", s);
            return;
        }
    }
    py_value(b, v);
}

/* rendering.ts pyCall: name(key=value, ...) */
static void py_call(sb_t *b, const char *tool, const json_t *args, const char *intent_field) {
    sb_appendf(b, "%s(", tool);
    bool first = true;
    if (intent_field) {
        sb_appendf(b, "%s=\"…\"", intent_field);
        first = false;
    }
    const char *k;
    json_t *v;
    json_obj_foreach(args, i, k, v) {
        sb_appendf(b, "%s%s=", first ? "" : ", ", k);
        py_arg_value(b, v);
        first = false;
    }
    sb_putc(b, ')');
}

/* examples.ts renderToolExamplesJsdoc: `@example "caption"` + the call (bare sole string payload) */
static void jsdoc_call(sb_t *b, const char *tool, const json_t *args) {
    if (json_len(args) == 1 && json_is_str(args->u.obj.vals[0])) sb_append(b, json_sv(args->u.obj.vals[0]));
    else py_call(b, tool, args, NULL);
}

char *agent_tool_examples_jsdoc(const agent_tool_t *t) {
    if (!json_len(t->examples)) return NULL;
    sb_t b = SB_INIT;
    json_t *ex;
    json_arr_foreach(t->examples, i, ex) {
        if (i) sb_putc(&b, '\n');
        const char *cap = json_get_str(ex, "caption");
        if (cap) {
            char *q = json_quote(cap);
            sb_appendf(&b, "@example %s", q);
            free(q);
        } else sb_append(&b, "@example");
        if (json_get(ex, "call")) {
            sb_putc(&b, '\n');
            jsdoc_call(&b, t->name, json_get(ex, "call"));
        } else if (json_get(ex, "good")) {
            sb_append(&b, "\nWRONG:\n");
            jsdoc_call(&b, t->name, json_get(ex, "bad"));
            sb_append(&b, "\nRIGHT:\n");
            jsdoc_call(&b, t->name, json_get(ex, "good"));
        } else if (json_get_str(ex, "note") && *json_get_str(ex, "note")) {
            sb_appendf(&b, "\n%s", json_get_str(ex, "note"));
        }
    }
    return sb_detach(&b);
}

static void render_example_call(sb_t *b, const char *tool, const json_t *args, const char *intent_field) {
    if (json_len(args) == 1 && json_is_str(args->u.obj.vals[0])) {
        if (intent_field) sb_appendf(b, "<example %s=\"…\">\n", intent_field);
        else sb_append(b, "<example>\n");
        sb_append(b, json_sv(args->u.obj.vals[0]));
        sb_append(b, "\n</example>");
        return;
    }
    sb_append(b, "<example>\n");
    py_call(b, tool, args, intent_field);
    sb_append(b, "\n</example>");
}

static char *render_tool_examples(const agent_tool_t *t, const char *intent_field) {
    if (!json_len(t->examples)) return NULL;
    sb_t b = SB_INIT;
    sb_append(&b, "<examples>\n");
    json_t *ex;
    json_arr_foreach(t->examples, i, ex) {
        if (i) sb_putc(&b, '\n');
        const char *cap = json_get_str(ex, "caption");
        sb_t head = SB_INIT;
        if (cap) sb_appendf(&head, "# %s\n", cap);
        if (json_get(ex, "call")) {
            sb_append(&b, head.s ? head.s : "");
            render_example_call(&b, t->name, json_get(ex, "call"), intent_field);
        } else if (json_get(ex, "good")) {
            sb_append(&b, head.s ? head.s : "");
            sb_append(&b, "WRONG:\n");
            render_example_call(&b, t->name, json_get(ex, "bad"), intent_field);
            sb_append(&b, "\nRIGHT:\n");
            render_example_call(&b, t->name, json_get(ex, "good"), intent_field);
        } else {
            if (head.len) sb_appendn(&b, head.s, head.len - 1); /* trimEnd */
            const char *note = json_get_str(ex, "note");
            if (note) sb_appendf(&b, "\n%s", note);
        }
        sb_free(&head);
    }
    sb_append(&b, "\n</examples>");
    return sb_detach(&b);
}

/* `omp render-system --tool-prompts` (render-system-cli.ts toolPrompts over context-usage toolSchemaFragments with
 * displayIndent 2): a `# Tool: <name>` heading over the description, the wire parameter schema (indented JSON) and the
 * rendered examples, a blank line apart */
char *agent_tool_prompt(const agent_tool_t *t) {
    sb_t b = SB_INIT;
    sb_appendf(&b, "# Tool: %s", t->name);
    if (t->description) sb_appendf(&b, "\n\n%s", t->description);
    json_t *schema = t->parameters ? ts_wire_schema(t->parameters) : NULL;
    if (!schema) schema = json_obj();
    char *js = json_dump(schema, 2);
    sb_appendf(&b, "\n\n%s", js);
    free(js);
    json_free(schema);
    char *ex = render_tool_examples(t, NULL);
    if (ex) sb_appendf(&b, "\n\n%s", ex);
    free(ex);
    return sb_detach(&b);
}

json_t *agent_tool_wire(const agent_tool_t *t) {
    json_t *o = json_obj();
    json_set_str(o, "name", t->name);
    bool intent = agent_intent_tracing() && t->intent_mode != INTENT_OMIT &&
                  !schema_declares_property(t->parameters, INTENT_FIELD);
    char *ex = render_tool_examples(t, intent ? INTENT_FIELD : NULL);
    if (ex) {
        json_set(o, "description", json_str_own(xasprintf("%s\n\n%s", t->description ? t->description : "", ex)));
        free(ex);
    } else {
        json_set_str(o, "description", t->description);
    }
    if (intent)
        json_set(o, "parameters", inject_intent(t->parameters, t->intent_mode, 0));
    else
        json_set(o, "parameters", json_clone(t->parameters));
    if (t->strict) json_set_bool(o, "strict", t->strict > 0);
    return o;
}

/* Strip a harness `i` from args (unless the schema owns it). Returns the trimmed intent (owned) or NULL;
 * *too_long is set when the value exceeds INTENT_MAX_LENGTH. */
static char *extract_intent(const agent_tool_t *tool, json_t *args, size_t *too_long) {
    *too_long = 0;
    if (!agent_intent_tracing() || !json_is_obj(args)) return NULL;
    if (tool && schema_declares_property(tool->parameters, INTENT_FIELD)) return NULL;
    json_t *iv = json_take(args, INTENT_FIELD);
    if (!iv) return NULL;
    char *r = NULL;
    if (json_is_str(iv)) {
        char *t = str_trim(json_sv(iv));
        size_t n = strlen(t);
        while (n && t[n - 1] == '.') t[--n] = 0; /* /\s*\.+$/ */
        char *t2 = str_trim(t);
        free(t);
        size_t cps = utf8_strlen(t2);
        if (cps > INTENT_MAX_LENGTH) *too_long = cps;
        if (*t2) r = t2;
        else free(t2);
    }
    json_free(iv);
    return r;
}

/* ---------- messages ---------- */

json_t *msg_user_content(json_t *content) {
    json_t *m = json_obj();
    json_set_str(m, "role", "user");
    json_set(m, "content", content);
    json_set_int(m, "timestamp", now_ms());
    return m;
}

json_t *msg_user_typed(json_t *content) {
    json_t *m = json_obj();
    json_set_str(m, "role", "user");
    json_set(m, "content", content);
    json_set_str(m, "attribution", "user");
    json_set_int(m, "timestamp", now_ms());
    return m;
}

json_t *msg_user_text(const char *text) {
    json_t *c = json_arr();
    json_push(c, text_block(text));
    return msg_user_content(c);
}

json_t *msg_developer_text(const char *text) {
    json_t *m = json_obj();
    json_set_str(m, "role", "developer");
    json_t *c = json_arr();
    json_push(c, text_block(text));
    json_set(m, "content", c);
    json_set_int(m, "timestamp", now_ms());
    return m;
}

json_t *msg_tool_result(const char *id, const char *name, const tool_result_t *r) {
    json_t *m = json_obj();
    json_set_str(m, "role", "toolResult");
    json_set_str(m, "toolCallId", id);
    json_set_str(m, "toolName", name);
    json_set(m, "content", r->content ? json_clone(r->content) : json_arr());
    /* a failed call (omp: the tool threw) carries empty details */
    if (r->details) json_set(m, "details", json_clone(r->details));
    else if (r->is_error) json_set(m, "details", json_obj());
    json_set_bool(m, "isError", r->is_error);
    if (r->useless && !r->is_error) json_set_bool(m, "useless", true);
    if (r->noop && !r->is_error) json_set_bool(m, "noop", true);
    json_set_int(m, "timestamp", now_ms());
    return m;
}

/* wait.ts isOnlyCallOfTurn: `tool_call_id` is the only tool call of the latest assistant message in context (a call
 * that is not there, e.g. one from an eval cell, counts as not alone) */
bool agent_tool_call_alone(agent_t *a, const char *tool_call_id) {
    if (!a || !tool_call_id) return false;
    bool r = false;
    pthread_mutex_lock(&a->mu);
    for (size_t i = json_len(a->messages); i-- > 0;) {
        const json_t *m = json_at(a->messages, i);
        if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
        size_t calls = 0;
        bool found = false;
        json_t *b;
        json_arr_foreach(json_get(m, "content"), k, b) {
            if (!str_eq(json_get_str(b, "type"), "toolCall")) continue;
            calls++;
            found |= str_eq(json_get_str(b, "id"), tool_call_id);
        }
        r = found && calls == 1;
        break;
    }
    pthread_mutex_unlock(&a->mu);
    return r;
}

const json_t *last_assistant(const json_t *messages) {
    for (size_t i = json_len(messages); i > 0; i--) {
        json_t *m = json_at(messages, i - 1);
        if (str_eq(json_get_str(m, "role"), "assistant")) return m;
    }
    return NULL;
}

/* replay-policy.ts PROVIDER_ERROR_NOT_EXECUTED_TEXT: the model-facing text of a provider-error placeholder (the
 * provider's error, details.upstreamError, stays in the session for the UI) */
static const char PROVIDER_ERROR_NOT_EXECUTED_TEXT[] =
    "Tool call was not executed because the provider stream ended with an error before the tool could run.";

json_t *agent_provider_replay_msg(const json_t *msg) {
    const char *role = json_get_str(msg, "role");
    if (str_eq(role, "assistant")) {
        /* isProviderRefusalMessage */
        const char *sd = json_get_str(json_get_obj(msg, "stopDetails"), "type");
        bool refusal = str_eq(json_get_str(msg, "stopReason"), "error") && (str_eq(sd, "refusal") || str_eq(sd, "sensitive"));
        return refusal ? AGENT_REPLAY_DROP : NULL;
    }
    if (!str_eq(role, "toolResult")) return NULL;
    /* isProviderErrorPlaceholder: replaying a refusal explanation feeds the classifier its own verdict */
    const json_t *d = json_get_obj(msg, "details");
    if (!json_get_bool(d, "__synthetic", false) || !str_eq(json_get_str(d, "source"), "assistant_stop_error")) return NULL;
    json_t *r = json_clone(msg);
    json_t *c = json_arr();
    json_push(c, text_block(PROVIDER_ERROR_NOT_EXECUTED_TEXT));
    json_set(r, "content", c);
    return r;
}

json_t *agent_provider_replay(const json_t *messages) {
    json_t *out = NULL, *m;
    json_arr_foreach((json_t *)messages, i, m) {
        json_t *r = agent_provider_replay_msg(m);
        if (!r && !out) continue;
        if (!out) {
            out = json_arr();
            for (size_t k = 0; k < i; k++) json_push(out, json_clone(json_at(messages, k)));
        }
        if (r == AGENT_REPLAY_DROP) continue;
        json_push(out, r ? r : json_clone(m));
    }
    return out;
}

/* ---------- events ---------- */

static const char *ev_names[] = {"agent_start",   "agent_end",      "turn_start",           "turn_end",
                                 "message_start", "message_update", "message_end",          "tool_execution_start",
                                 "tool_execution_update", "tool_execution_end"};

const char *agent_event_name(agent_event_type_t t) { return ev_names[t]; }

static json_t *result_json(const tool_result_t *r) {
    json_t *o = json_obj();
    json_set(o, "content", r && r->content ? json_clone(r->content) : json_arr());
    /* AgentToolResult {content, details}; the error flag rides on the event (isError) */
    if (r && r->details) json_set(o, "details", json_clone(r->details));
    else if (r && r->is_error) json_set(o, "details", json_obj());
    return o;
}

/* AIError.create(Flag.UserInterrupt) / create(Flag.Abort) (packages/ai/src/error/flags.ts; Class = 0x1000) */
#define AIE_ID_USER_INTERRUPT (0x4000000 | 0x1000)
#define AIE_ID_ABORT (0x8000000 | 0x1000)
#define AIE_ID_SILENT_ABORT (0x2000000 | 0x1000)

/* agent-loop.ts emitAbortedAssistantMessage leaves errorId unset for a user interrupt (classify(reason) is 0); the
 * session stamps UserInterrupt on the message_end copy only, so turn_end / agent_end carry the loop's own object */
static json_t *loop_copy(const json_t *m) {
    json_t *c = json_clone(m);
    if (str_eq(json_get_str(c, "role"), "assistant") && str_eq(json_get_str(c, "stopReason"), "aborted") &&
        (str_eq(json_get_str(c, "errorMessage"), AGENT_USER_INTERRUPT_LABEL) || str_eq(json_get_str(c, "errorMessage"), AGENT_KILL_LABEL)) &&
        json_get_int(c, "errorId", 0) == AIE_ID_USER_INTERRUPT)
        json_del(c, "errorId");
    return c;
}

json_t *agent_event_to_json(const agent_event_t *ev) {
    json_t *o = json_obj();
    json_set_str(o, "type", agent_event_name(ev->type));
    switch (ev->type) {
    case AGENT_EV_AGENT_START: /* agentLoopContinue: a resumed tool batch names its calls */
        if (ev->messages) json_set(o, "resumedToolCallIds", json_clone(ev->messages));
        break;
    case AGENT_EV_AGENT_END: {
        json_t *ms = json_arr();
        json_t *m;
        json_arr_foreach(ev->messages, i, m) json_push(ms, loop_copy(m));
        json_set(o, "messages", ms);
        break;
    }
    case AGENT_EV_TURN_END:
        json_set(o, "message", ev->message ? loop_copy(ev->message) : json_clone(NULL));
        json_set(o, "toolResults", ev->tool_results ? json_clone(ev->tool_results) : json_arr());
        break;
    case AGENT_EV_MESSAGE_START:
    case AGENT_EV_MESSAGE_END: json_set(o, "message", json_clone(ev->message)); break;
    case AGENT_EV_MESSAGE_UPDATE: {
        if (ev->ai) {
            json_t *ae = json_obj();
            json_set_str(ae, "type", ai_event_name(ev->ai->type));
            if (ev->ai->content_index >= 0) json_set_int(ae, "contentIndex", ev->ai->content_index);
            if (ev->ai->delta) json_set(ae, "delta", json_strn(ev->ai->delta, ev->ai->delta_len));
            if (ev->ai->type == AI_EV_TEXT_END) json_set_str(ae, "content", json_get_str(ev->ai->block, "text"));
            if (ev->ai->type == AI_EV_THINKING_END) json_set_str(ae, "content", json_get_str(ev->ai->block, "thinking"));
            if (ev->ai->type == AI_EV_TOOLCALL_END) json_set(ae, "toolCall", json_clone(ev->ai->block));
            /* omp: the accumulated snapshot rides along as `partial` (RPC "delta" projection drops it) */
            if (ev->message) json_set(ae, "partial", json_clone(ev->message));
            json_set(o, "assistantMessageEvent", ae);
        }
        json_set(o, "message", json_clone(ev->message)); /* omp key order: assistantMessageEvent, message */
        break;
    }
    case AGENT_EV_TOOL_START:
        json_set_str(o, "toolCallId", ev->tool_call_id);
        json_set_str(o, "toolName", ev->tool_name);
        json_set(o, "args", ev->args ? json_clone(ev->args) : json_obj());
        if (ev->intent) json_set_str(o, "intent", ev->intent);
        break;
    case AGENT_EV_TOOL_UPDATE:
        json_set_str(o, "toolCallId", ev->tool_call_id);
        json_set_str(o, "toolName", ev->tool_name);
        json_set(o, "args", ev->args ? json_clone(ev->args) : json_obj());
        json_set(o, "partialResult", result_json(ev->result));
        break;
    case AGENT_EV_TOOL_END:
        json_set_str(o, "toolCallId", ev->tool_call_id);
        json_set_str(o, "toolName", ev->tool_name);
        json_set(o, "result", result_json(ev->result));
        /* agent-loop.ts: a tool that failed marks its result too; a call refused before running carries details instead */
        if (ev->is_error && !json_get_bool(json_get(o, "result") ? json_get(json_get(o, "result"), "details") : NULL, "isError", false))
            json_set_bool(json_get(o, "result"), "isError", true);
        json_set_bool(o, "isError", ev->is_error);
        break;
    default: break;
    }
    return o;
}

static void emit(agent_t *a, const agent_event_t *ev) {
    pthread_mutex_lock(&a->ev_mu);
    for (size_t i = 0; i < a->listeners.n; i++) a->listeners.v[i].fn(a->listeners.v[i].ud, ev);
    pthread_mutex_unlock(&a->ev_mu);
}

static void emit_simple(agent_t *a, agent_event_type_t t) {
    agent_event_t ev = {.type = t};
    emit(a, &ev);
}

static void emit_message(agent_t *a, agent_event_type_t t, const json_t *msg) {
    agent_event_t ev = {.type = t, .message = msg};
    emit(a, &ev);
}

/* ---------- agent ---------- */

agent_t *agent_new(void) {
    agent_t *a = xcalloc(1, sizeof(*a));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&a->mu, &attr);
    pthread_mutex_init(&a->ev_mu, &attr);
    pthread_mutexattr_destroy(&attr);
    a->messages = json_arr();
    a->system_prompt = json_arr();
    a->steering = json_arr();
    a->follow_up = json_arr();
    a->asides = json_arr();
    ai_stream_opts_init(&a->base_opts);
    return a;
}

void agent_free(agent_t *a) {
    if (!a) return;
    free(a->mcp_scope);
    json_free(a->mcp_servers);
    for (size_t i = 0; i < a->all_tools.n; i++) agent_tool_free(a->all_tools.v[i]);
    vec_free(&a->all_tools);
    vec_free(&a->tools);
    vec_free(&a->listeners);
    json_free(a->messages);
    json_free(a->system_prompt);
    json_free(a->wire_tools);
    free(a->wire_key);
    json_free(a->steering);
    json_free(a->follow_up);
    json_free(a->asides);
    json_free(a->tool_context);
    free(a->interrupt_reason);
    free(a->api_key);
    free(a->session_id);
    pthread_mutex_destroy(&a->mu);
    pthread_mutex_destroy(&a->ev_mu);
    free(a);
}

void agent_set_model(agent_t *a, const ai_model_t *m) {
    pthread_mutex_lock(&a->mu);
    a->model = m;
    pthread_mutex_unlock(&a->mu);
}

void agent_set_system_prompt(agent_t *a, const char *prompt) {
    json_t *arr = json_arr();
    if (prompt) json_push_str(arr, prompt);
    agent_set_system_prompt_parts(a, arr);
}

void agent_set_system_prompt_parts(agent_t *a, json_t *parts) {
    pthread_mutex_lock(&a->mu);
    json_free(a->system_prompt);
    a->system_prompt = parts ? parts : json_arr();
    pthread_mutex_unlock(&a->mu);
}

/* getUpstreamPin's singleRoutingOnly: the one upstream an aggregator routing pins */
static const char *single_routing_only(const json_t *routing) {
    const json_t *only = json_get_arr(routing, "only");
    if (json_len(only) != 1 || !json_is_str(json_at(only, 0)) || !*json_sv(json_at(only, 0))) return NULL;
    return json_sv(json_at(only, 0));
}

char *agent_model_key(const ai_model_t *m, size_t *len) {
    const char *pin = NULL;
    if (m->compat && json_get(m->compat, "vercelGatewayRouting"))
        pin = single_routing_only(json_get(m->compat, "vercelGatewayRouting"));
    else if (m->compat && json_get(m->compat, "openRouterRouting"))
        pin = single_routing_only(json_get(m->compat, "openRouterRouting"));
    sb_t b = SB_INIT;
    sb_append(&b, m->provider ? m->provider : "");
    sb_putc(&b, 0);
    sb_append(&b, m->id ? m->id : "");
    sb_putc(&b, 0);
    if (pin) sb_append(&b, pin);
    *len = b.len;
    return sb_detach(&b);
}

json_t *agent_live_wire_tools(agent_t *a) {
    json_t *tools = json_arr();
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->tools.n; i++) json_push(tools, agent_tool_wire(a->tools.v[i]));
    pthread_mutex_unlock(&a->mu);
    return tools;
}

json_t *agent_request_tools(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    json_t *r = NULL;
    if (a->wire_tools && a->model) {
        size_t n;
        char *key = agent_model_key(a->model, &n);
        if (n == a->wire_key_len && !memcmp(key, a->wire_key, n)) r = json_clone(a->wire_tools);
        free(key);
    }
    if (!r) r = agent_live_wire_tools(a);
    pthread_mutex_unlock(&a->mu);
    return r;
}

void agent_set_wire_tools(agent_t *a, json_t *tools, const char *key, size_t key_len) {
    pthread_mutex_lock(&a->mu);
    json_free(a->wire_tools);
    free(a->wire_key);
    a->wire_tools = tools;
    a->wire_key = NULL;
    if (tools) {
        a->wire_key = xmalloc(key_len + 1);
        memcpy(a->wire_key, key, key_len);
        a->wire_key[key_len] = 0;
    }
    a->wire_key_len = tools ? key_len : 0;
    pthread_mutex_unlock(&a->mu);
}

void agent_add_tool(agent_t *a, agent_tool_t *t) {
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n; i++) {
        if (strcmp(a->all_tools.v[i]->name, t->name) == 0) {
            /* replace */
            agent_tool_t *old = a->all_tools.v[i];
            a->all_tools.v[i] = t;
            for (size_t k = 0; k < a->tools.n; k++)
                if (a->tools.v[k] == old) a->tools.v[k] = t;
            agent_tool_free(old);
            pthread_mutex_unlock(&a->mu);
            return;
        }
    }
    vec_push(&a->all_tools, t);
    if (!t->hidden) vec_push(&a->tools, t);
    pthread_mutex_unlock(&a->mu);
}

agent_tool_t *agent_find_tool(agent_t *a, const char *name) {
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (strcmp(a->all_tools.v[i]->name, name) == 0) return a->all_tools.v[i];
    return NULL;
}

/* resolveToolForCall: the tool a model's call names, among the advertised tools, else a mounted tool command by its
 * exact name (resolveToolCommandTool); a hidden or deselected tool stays unreachable (`propose` while it is a bash
 * command answers `Tool propose not found`, like omp) */
static agent_tool_t *find_call_tool(agent_t *a, const char *name) {
    agent_tool_t *t = agent_find_tool(a, name);
    if (!t || t->mounted) return t;
    pthread_mutex_lock(&a->mu);
    bool advertised = false;
    for (size_t i = 0; i < a->tools.n && !advertised; i++) advertised = a->tools.v[i] == t;
    pthread_mutex_unlock(&a->mu);
    return advertised ? t : NULL;
}

void agent_remove_tool(agent_t *a, const char *name) {
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (strcmp(t->name, name) != 0) continue;
        for (size_t k = 0; k < a->tools.n; k++) {
            if (a->tools.v[k] == t) {
                memmove(a->tools.v + k, a->tools.v + k + 1, (a->tools.n - k - 1) * sizeof(void *));
                a->tools.n--;
                break;
            }
        }
        memmove(a->all_tools.v + i, a->all_tools.v + i + 1, (a->all_tools.n - i - 1) * sizeof(void *));
        a->all_tools.n--;
        agent_tool_free(t);
        break;
    }
    pthread_mutex_unlock(&a->mu);
}

void agent_set_active_tools(agent_t *a, const strvec_t *names) {
    pthread_mutex_lock(&a->mu);
    a->tools.n = 0;
    for (size_t i = 0; i < a->all_tools.n; i++) {
        agent_tool_t *t = a->all_tools.v[i];
        if (names ? strvec_contains(names, t->name) : !t->hidden) vec_push(&a->tools, t);
    }
    pthread_mutex_unlock(&a->mu);
}

void agent_subscribe(agent_t *a, agent_listener_fn fn, void *ud) {
    pthread_mutex_lock(&a->ev_mu);
    __typeof__(a->listeners.v[0]) l = {fn, ud};
    vec_push(&a->listeners, l);
    pthread_mutex_unlock(&a->ev_mu);
}

void agent_unsubscribe(agent_t *a, agent_listener_fn fn, void *ud) {
    pthread_mutex_lock(&a->ev_mu);
    for (size_t i = 0; i < a->listeners.n; i++) {
        if (a->listeners.v[i].fn == fn && a->listeners.v[i].ud == ud) {
            memmove(a->listeners.v + i, a->listeners.v + i + 1, (a->listeners.n - i - 1) * sizeof(a->listeners.v[0]));
            a->listeners.n--;
            break;
        }
    }
    pthread_mutex_unlock(&a->ev_mu);
}

void agent_replace_messages(agent_t *a, json_t *messages) {
    pthread_mutex_lock(&a->mu);
    json_free(a->messages);
    a->messages = messages ? messages : json_arr();
    pthread_mutex_unlock(&a->mu);
}

void agent_append_message(agent_t *a, json_t *msg) {
    pthread_mutex_lock(&a->mu);
    json_push(a->messages, msg);
    pthread_mutex_unlock(&a->mu);
}

void agent_abort(agent_t *a) { a->cancel = 1; }
void agent_abort_user(agent_t *a) {
    a->abort_user = 1;
    a->cancel = 1;
}
void agent_abort_kill(agent_t *a) {
    if (!a->abort_user) a->abort_user = 2; /* a person's interrupt already under way keeps its label */
    a->cancel = 1;
}
void agent_abort_next_silently(agent_t *a) { a->silent_abort_next = 1; }
void agent_abort_reason(agent_t *a, const char *reason) {
    a->abort_reason = reason;
    a->cancel = 1;
}
void agent_abort_silently(agent_t *a) {
    a->abort_silent = 1;
    a->cancel = 1;
}

void agent_detach_tools(agent_t *a) {
    if (!a || !a->in_batch || a->cancel) return;
    pthread_mutex_lock(&a->mu);
    a->batch_soft = a->batch_detach = true;
    if (!a->batch_source) a->batch_source = "user";
    pthread_mutex_unlock(&a->mu);
    /* the tools poll the signal; give them the head start JS listeners get from a synchronous dispatch */
    for (int i = 0; i < 50 && a->in_batch; i++) sleep_ms(5);
}

void agent_abort_deliver_queued(agent_t *a) {
    agent_detach_tools(a); /* interrupt-and-send backgrounds running tools (omp 79ed8f2d32) */
    a->deliver_queued = 1;
    a->abort_user = 1; /* abort({reason: USER_INTERRUPT_LABEL, deliverQueuedMessages: true}) */
    a->cancel = 1;
}

bool agent_take_forced_delivery(agent_t *a) {
    if (!a->deliver_queued) return false;
    a->deliver_queued = 0;
    /* #promoteForcedFollowUps: the steering mode's boundary poll picks them up; they stay unmarked */
    bool moved = false;
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < json_len(a->follow_up);) {
        if (agent_msg_user_authored(json_at(a->follow_up, i))) {
            json_push(a->steering, json_arr_remove(a->follow_up, i));
            moved = true;
        } else i++;
    }
    pthread_mutex_unlock(&a->mu);
    if (moved) agent_queue_changed(a);
    return true;
}

void agent_queue_changed(agent_t *a) {
    if (a->hooks.queue_changed) a->hooks.queue_changed(a->hooks.ud, a);
}

void agent_steer(agent_t *a, json_t *msg) {
    /* omp AgentSession.steer: user input delivered mid-run is marked so the model sees it as an interjection */
    if (agent_msg_user_authored(msg) && !json_get(msg, "steering")) {
        json_set_bool(msg, "steering", true);
        /* omp's key order (session JSONL): {role, content, steering, attribution, timestamp} */
        static const char *const tail[] = {"attribution", "timestamp"};
        for (size_t i = 0; i < 2; i++) {
            json_t *v = json_get(msg, tail[i]);
            if (!v) continue;
            v = json_clone(v);
            json_del(msg, tail[i]);
            json_set(msg, tail[i], v);
        }
    }
    pthread_mutex_lock(&a->mu);
    json_push(a->steering, msg);
    pthread_mutex_unlock(&a->mu);
    agent_queue_changed(a);
}

void agent_follow_up(agent_t *a, json_t *msg) {
    pthread_mutex_lock(&a->mu);
    json_push(a->follow_up, msg);
    pthread_mutex_unlock(&a->mu);
    agent_queue_changed(a);
}

void agent_aside(agent_t *a, json_t *msg) {
    pthread_mutex_lock(&a->mu);
    json_push(a->asides, msg);
    pthread_mutex_unlock(&a->mu);
}

bool agent_silent_abort(const json_t *m) {
    return str_eq(json_get_str(m, "errorMessage"), "__omp.silent_abort__") || json_get_int(m, "errorId", 0) == AIE_ID_SILENT_ABORT;
}

bool agent_rule_abort(const json_t *m) {
    const char *why = json_get_str(m, "errorMessage");
    return why && str_starts(why, "TTSR matched ") && agent_silent_abort(m);
}

void agent_add_tool_context(agent_t *a, const char *tool_call_id, const char *text) {
    json_t *e = json_obj();
    json_set_str(e, "id", tool_call_id);
    json_set_str(e, "text", text);
    pthread_mutex_lock(&a->mu);
    if (!a->tool_context) a->tool_context = json_arr();
    json_push(a->tool_context, e);
    pthread_mutex_unlock(&a->mu);
}

json_t *agent_take_records(agent_t *a, bool (*is_record)(const json_t *msg), bool (*wakes)(const json_t *msg)) {
    json_t *out = json_arr();
    pthread_mutex_lock(&a->mu);
    json_t *queues[2] = {a->steering, a->asides};
    bool any = !wakes;
    for (int q = 0; q < 2 && !any; q++)
        for (size_t i = 0; i < json_len(queues[q]) && !any; i++) {
            const json_t *m = json_at(queues[q], i);
            any = is_record(m) && wakes(m);
        }
    bool steering_changed = false;
    if (any)
        for (int q = 0; q < 2; q++)
            for (size_t i = 0; i < json_len(queues[q]);) {
                if (is_record(json_at(queues[q], i))) {
                    json_push(out, json_arr_remove(queues[q], i));
                    steering_changed |= q == 0;
                } else i++;
            }
    pthread_mutex_unlock(&a->mu);
    if (steering_changed) agent_queue_changed(a);
    return out;
}

json_t *agent_peek_records(agent_t *a, bool (*is_record)(const json_t *msg), bool (*matches)(const json_t *msg)) {
    json_t *out = json_arr();
    pthread_mutex_lock(&a->mu);
    json_t *queues[2] = {a->steering, a->asides};
    for (int q = 0; q < 2; q++)
        for (size_t i = 0; i < json_len(queues[q]); i++) {
            const json_t *m = json_at(queues[q], i);
            if (is_record(m) && (!matches || matches(m))) json_push(out, json_clone(m));
        }
    pthread_mutex_unlock(&a->mu);
    return out;
}

void agent_clear_queues(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    json_free(a->steering);
    json_free(a->follow_up);
    json_free(a->asides);
    a->steering = json_arr();
    a->follow_up = json_arr();
    a->asides = json_arr();
    pthread_mutex_unlock(&a->mu);
    agent_queue_changed(a);
}

bool agent_is_running(agent_t *a) { return a->running; }

bool agent_msg_user_authored(const json_t *msg) {
    return str_eq(json_get_str(msg, "role"), "user") && !json_get_bool(msg, "synthetic", false) &&
           !str_eq(json_get_str(msg, "attribution"), "agent");
}

char *agent_queued_text(const json_t *msg) {
    /* a queued /skill: invocation shows its chip text (queueChipText), never the expanded skill body */
    const char *chip = json_get_str(json_get(msg, "details"), "prompt");
    if (chip && str_eq(json_get_str(msg, "customType"), "skill-prompt")) return xstrdup(chip);
    const json_t *c = json_get(msg, "content");
    if (json_is_str(c)) return xstrdup(json_sv(c));
    const json_t *b;
    bool image = false;
    json_arr_foreach(c, i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "text")) return xstrdup(json_get_str(b, "text") ? json_get_str(b, "text") : "");
        if (str_eq(t, "image")) image = true;
    }
    return xstrdup(image ? "[Image]" : "");
}

void agent_queue_texts(agent_t *a, strvec_t *steering, strvec_t *follow_up) {
    pthread_mutex_lock(&a->mu);
    const json_t *m;
    if (steering) json_arr_foreach(a->steering, i, m) if (agent_msg_user_authored(m)) strvec_push_own(steering, agent_queued_text(m));
    if (follow_up) json_arr_foreach(a->follow_up, i, m) if (agent_msg_user_authored(m)) strvec_push_own(follow_up, agent_queued_text(m));
    pthread_mutex_unlock(&a->mu);
}

json_t *agent_pop_last_queued_ex(agent_t *a, bool *follow_up) {
    json_t *out = NULL;
    pthread_mutex_lock(&a->mu);
    json_t *queues[2] = {a->steering, a->follow_up};
    for (int q = 0; q < 2 && !out; q++) {
        for (size_t i = json_len(queues[q]); i > 0; i--) {
            if (agent_msg_user_authored(json_at(queues[q], i - 1))) {
                out = json_arr_remove(queues[q], i - 1);
                if (follow_up) *follow_up = q == 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&a->mu);
    return out;
}

json_t *agent_pop_last_queued(agent_t *a) { return agent_pop_last_queued_ex(a, NULL); }

json_t *agent_take_user_queued(agent_t *a) {
    json_t *r = json_obj();
    pthread_mutex_lock(&a->mu);
    json_t *queues[2] = {a->steering, a->follow_up};
    const char *keys[2] = {"steering", "followUp"};
    for (int q = 0; q < 2; q++) {
        json_t *taken = json_arr();
        for (size_t i = 0; i < json_len(queues[q]);) {
            if (agent_msg_user_authored(json_at(queues[q], i))) json_push(taken, json_arr_remove(queues[q], i));
            else i++;
        }
        json_set(r, keys[q], taken);
    }
    pthread_mutex_unlock(&a->mu);
    return r;
}

size_t agent_queued_count(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    size_t n = json_len(a->steering) + json_len(a->follow_up);
    pthread_mutex_unlock(&a->mu);
    return n;
}

bool agent_has_interruptible_input(agent_t *a) {
    bool r = false;
    pthread_mutex_lock(&a->mu);
    json_t *queues[] = {a->steering, a->follow_up}, *m;
    for (int q = 0; q < 2 && !r; q++) json_arr_foreach(queues[q], i, m) if (agent_msg_user_authored(m)) r = true;
    pthread_mutex_unlock(&a->mu);
    return r;
}

size_t agent_steering_count(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    size_t n = json_len(a->steering);
    pthread_mutex_unlock(&a->mu);
    return n;
}

void agent_prioritize_steering(agent_t *a, size_t from) {
    pthread_mutex_lock(&a->mu);
    size_t n = json_len(a->steering);
    for (size_t i = from, at = 0; i < n; i++, at++) json_arr_insert(a->steering, at, json_arr_remove(a->steering, i));
    pthread_mutex_unlock(&a->mu);
}

bool agent_steering_has(agent_t *a, const json_t *msg) {
    pthread_mutex_lock(&a->mu);
    bool r = false;
    for (size_t i = 0; i < json_len(a->steering) && !r; i++) r = json_at(a->steering, i) == msg;
    pthread_mutex_unlock(&a->mu);
    return r;
}

const json_t *agent_steering_at(agent_t *a, size_t i) {
    pthread_mutex_lock(&a->mu);
    const json_t *m = json_at(a->steering, i);
    pthread_mutex_unlock(&a->mu);
    return m;
}

/* Dequeue per mode: everything ("all") or the head message ("one-at-a-time", omp's default). */
static json_t *take_queue(agent_t *a, json_t **q) {
    pthread_mutex_lock(&a->mu);
    json_t *out;
    bool all = q == &a->steering ? a->steer_all : a->follow_up_all;
    if (all || json_len(*q) <= 1) {
        out = *q;
        *q = json_arr();
    } else {
        out = json_arr();
        json_push(out, json_arr_remove(*q, 0));
    }
    pthread_mutex_unlock(&a->mu);
    if (!json_len(out)) {
        json_free(out);
        return NULL;
    }
    agent_queue_changed(a);
    return out;
}

/* every queued aside (omp polls them at each step boundary; they have no one-at-a-time mode) */
static json_t *take_asides(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    json_t *out = NULL;
    if (json_len(a->asides)) {
        out = a->asides;
        a->asides = json_arr();
    }
    pthread_mutex_unlock(&a->mu);
    return out;
}

/* agent-loop.ts steeringQueueState over the messages the next boundary takes (the head in one-at-a-time mode, all of
 * them otherwise): any user-attributed message wins, then user-role messages not attributed to an agent; agent-authored
 * steering is "agent", anything else (advisories, hidden directives) "system". A peer's IRC record (customType "irc"),
 * which omp queues apart from steering, counts only when no steering is queued: "irc". Caller holds mu; NULL: nothing. */
static const char *steering_source_locked(agent_t *a) {
    size_t n = json_len(a->steering), seen = 0;
    bool agent = false, irc = false;
    for (size_t i = 0; i < n; i++) {
        const json_t *m = json_at(a->steering, i);
        if (str_eq(json_get_str(m, "customType"), "irc")) {
            irc = true;
            continue;
        }
        if (!a->steer_all && seen == 1) break;
        seen++;
        const char *attribution = json_get_str(m, "attribution");
        if (str_eq(attribution, "user")) return "user";
        if (!str_eq(json_get_str(m, "role"), "user")) continue;
        if (!str_eq(attribution, "agent")) return "user";
        agent = true;
    }
    if (seen) return agent ? "agent" : "system";
    return irc ? "irc" : NULL;
}

static bool irc_queued_locked(agent_t *a) {
    const json_t *m;
    json_arr_foreach(a->steering, i, m) if (str_eq(json_get_str(m, "customType"), "irc")) return true;
    return false;
}

/* agent-loop.ts checkSteering / checkAsideInterrupts (non-consuming peeks while a tool batch runs): the first queued
 * steering fixes the interrupt's source (a peer interrupt only when nothing triggered yet), and outside interruptMode
 * "wait" either raises the cooperative steering signal. interruptMode is the user's steering preference: a queued peer
 * IRC raises it in "wait" mode too, also after a steer already triggered (omp df36fba00b). Latched until the batch
 * ends. Caller holds mu. */
static void check_steering_locked(agent_t *a) {
    if (a->cancel) return;
    const char *src = steering_source_locked(a);
    if (!src) return;
    if (str_eq(src, "irc")) {
        if (!a->batch_source) a->batch_source = src;
    } else if (!a->batch_steered) {
        a->batch_steered = true;
        a->batch_source = src;
    }
    if (!a->interrupt_wait || irc_queued_locked(a)) a->batch_soft = true;
}

bool agent_tool_steering_signal(agent_t *a) {
    if (!a) return false;
    pthread_mutex_lock(&a->mu);
    check_steering_locked(a);
    bool r = a->batch_soft;
    pthread_mutex_unlock(&a->mu);
    return r;
}

bool agent_tool_detach_signal(agent_t *a) {
    if (!a) return false;
    pthread_mutex_lock(&a->mu);
    bool r = a->batch_detach;
    pthread_mutex_unlock(&a->mu);
    return r;
}

const char *agent_tool_interrupt_source(agent_t *a) {
    if (!a) return NULL;
    pthread_mutex_lock(&a->mu);
    check_steering_locked(a);
    const char *r = a->batch_source;
    pthread_mutex_unlock(&a->mu);
    return r;
}

bool agent_tool_interrupted(agent_t *a) {
    if (!a) return false;
    pthread_mutex_lock(&a->mu);
    check_steering_locked(a);
    bool r = a->batch_source != NULL;
    pthread_mutex_unlock(&a->mu);
    return r;
}

static void batch_interrupt_reset(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    a->batch_source = NULL;
    a->batch_steered = a->batch_soft = a->batch_detach = false;
    pthread_mutex_unlock(&a->mu);
}

/* agent-loop.ts createSkippedToolResult: an interruptible tool the interrupt preempted (`started`: it was running) */
void agent_skipped_tool_result(tool_result_t *r, const char *source, bool started) {
    const char *reason = "pending steering message", *blocker = "queued message";
    if (str_eq(source, "user")) reason = "queued user message", blocker = "queued message";
    else if (str_eq(source, "agent")) reason = "pending parent steering message", blocker = "steering message";
    else if (str_eq(source, "system")) reason = "pending system advisory", blocker = "advisory";
    else if (str_eq(source, "irc")) reason = "pending peer interrupt", blocker = "interrupt";
    else if (str_eq(source, "aside")) reason = "a queued aside message", blocker = "aside";
    else if (str_eq(source, "background"))
        reason = "a queued background completion (job or supervised process)", blocker = "completion notice";
    tool_result_free(r);
    *r = (tool_result_t){0};
    tool_result_textf(r,
                      "Skipped due to %s. Do not count this skipped result as completed work or verification. After the %s "
                      "is handled on the next step, retry the skipped tool if it is still needed.",
                      reason, blocker);
    r->is_error = true;
    r->details = json_obj();
    if (started) {
        json_set_bool(r->details, "__interrupted", true);
        json_set_str(r->details, "source", "interrupt_skipped");
        json_set_str(r->details, "execution", "started");
    } else {
        json_set_bool(r->details, "__synthetic", true);
        json_set_str(r->details, "source", "interrupt_skipped");
        json_set_bool(r->details, "executed", false);
    }
}

/* adds message to history and to the run list, emitting start/end */
static void add_message(agent_t *a, json_t *run_msgs, json_t *msg) {
    emit_message(a, AGENT_EV_MESSAGE_START, msg);
    pthread_mutex_lock(&a->mu);
    json_push(a->messages, msg);
    pthread_mutex_unlock(&a->mu);
    json_push(run_msgs, json_clone(msg));
    emit_message(a, AGENT_EV_MESSAGE_END, msg);
}


static void user_interrupt_label(agent_t *a, json_t *msg) {
    json_set_str(msg, "errorMessage", a->abort_user == 2 ? AGENT_KILL_LABEL : AGENT_USER_INTERRUPT_LABEL);
    json_set_int(msg, "errorId", AIE_ID_USER_INTERRUPT);
}

/* agent-loop.ts endAbortedBeforeModel -> emitAbortedAssistantMessage(null): the run was aborted after a tool batch,
 * before its next model call; an empty aborted assistant turn closes it (the "aborted boundary" that
 * TurnRecovery.retry looks behind for the failed batch) */
static json_t *aborted_boundary(agent_t *a) {
    json_t *m = ai_error_message(a->model, "aborted", a->abort_silent ? "__omp.silent_abort__"
                                                      : a->abort_user == 2 ? AGENT_KILL_LABEL
                                                      : a->abort_user ? AGENT_USER_INTERRUPT_LABEL
                                                      : a->abort_reason ? a->abort_reason
                                                                        : "Request was aborted");
    int64_t ts = json_get_int(m, "timestamp", now_ms());
    json_del(m, "timestamp");
    /* errorId: Abort for the default text, else classify(reason) || undefined (0 for the reasons omc passes: the
     * interrupted-turn label a SIGTERM / SIGHUP cuts a turn off with) */
    if (a->abort_silent || a->abort_user || !a->abort_reason)
        json_set_int(m, "errorId", a->abort_silent ? AIE_ID_SILENT_ABORT : a->abort_user ? AIE_ID_USER_INTERRUPT : AIE_ID_ABORT);
    json_set_int(m, "timestamp", ts);
    return m;
}

/* ---------- streaming ---------- */

typedef struct {
    agent_t *a;
    bool started;
    int abort_requested;
    json_t *cursor_results; /* cursor-agent: tool results the provider resolved during the stream */
    strvec_t completed;     /* ids of the tool calls that reached toolcall_end before an abort (completedToolCallIds) */
} stream_ud_t;

/* agent-loop.ts retainCompletedToolCalls: only tool calls that reached `toolcall_end` survive an abort or error
 * (partial arguments are unsafe to keep and can carry incomplete provider ids); dropping one records the
 * stream_interrupted_after_content stop detail */
static void retain_completed_tool_calls(json_t *msg, const strvec_t *completed) {
    const char *stop = json_get_str(msg, "stopReason");
    if (!str_eq(stop, "error") && !str_eq(stop, "aborted")) return;
    json_t *content = json_get(msg, "content");
    json_t *kept = json_arr();
    bool dropped = false;
    json_t *b;
    json_arr_foreach(content, i, b) {
        if (str_eq(json_get_str(b, "type"), "toolCall") && !strvec_contains(completed, json_get_str(b, "id") ? json_get_str(b, "id") : "")) {
            dropped = true;
            continue;
        }
        json_push(kept, json_clone(b));
    }
    if (!dropped) {
        json_free(kept);
        return;
    }
    json_set(msg, "content", kept);
    json_t *sd = json_get_obj(msg, "stopDetails");
    if (str_eq(json_get_str(sd, "type"), "stream_interrupted_after_content")) return;
    json_t *nsd = json_obj();
    json_set_str(nsd, "type", "stream_interrupted_after_content");
    const char *cat = json_get_str(sd, "type");
    json_set(nsd, "category", cat ? json_str(cat) : json_null());
    const char *expl = json_get_str(sd, "explanation");
    if (!expl) expl = json_get_str(msg, "errorMessage");
    json_set(nsd, "explanation", expl ? json_str(expl) : json_null());
    json_set(msg, "stopDetails", nsd);
}

static json_t *cursor_bridge_run(void *ud, const char *id, const char *name, const json_t *args);
static json_t *cursor_bridge_run_quiet(void *ud, const char *id, const char *name, const json_t *args);
static void cursor_bridge_edit_end(void *ud, const json_t *tr);
static void cursor_bridge_result(void *ud, json_t *tool_result);

static void on_ai_event(void *ud, const ai_event_t *ev) {
    stream_ud_t *s = ud;
    agent_t *a = s->a;
    /* omp's providers push `start` once the response is accepted; omc's push it before the request. Held until the
     * first content, so a request that fails outright has one message_start carrying the final error (stream_assistant) */
    if (ev->type == AI_EV_START) return;
    if (ev->type == AI_EV_DONE || ev->type == AI_EV_ERROR) return; /* message_end emitted by caller */
    /* agent-loop.ts: the abort race ends the stream at once; nothing the provider pushes afterwards reaches the
     * transcript (finishAbortedStream commits the partial as it stood) */
    if (a->cancel) return;
    if (ev->type == AI_EV_TOOLCALL_END) strvec_push(&s->completed, json_get_str(ev->block, "id") ? json_get_str(ev->block, "id") : "");
    if (!s->started) {
        s->started = true;
        json_t *head = json_clone(ev->partial); /* the message as `start` saw it: nothing streamed yet */
        json_set(head, "content", json_arr());
        emit_message(a, AGENT_EV_MESSAGE_START, head);
        json_free(head);
    }
    agent_event_t ae = {.type = AGENT_EV_MESSAGE_UPDATE, .message = ev->partial, .ai = ev};
    emit(a, &ae);
    if (a->hooks.on_stream_delta && !s->abort_requested &&
        (ev->type == AI_EV_TEXT_DELTA || ev->type == AI_EV_TEXT_END || ev->type == AI_EV_THINKING_DELTA || ev->type == AI_EV_TOOLCALL_DELTA ||
         ev->type == AI_EV_TEXT_START || ev->type == AI_EV_THINKING_START || ev->type == AI_EV_THINKING_END ||
         ev->type == AI_EV_TOOLCALL_START || ev->type == AI_EV_TOOLCALL_END)) {
        int r = a->hooks.on_stream_delta(a->hooks.ud, a, ev);
        if (r) {
            s->abort_requested = r;
            a->cancel = 1;
        }
    }
}

char *agent_request_edit_payload_tool(agent_t *a, const json_t *tools) {
    char *name = NULL;
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->tools.n && !name; i++) {
        const agent_tool_t *t = a->tools.v[i];
        if (!t->edit_payload) continue;
        json_t *w;
        json_arr_foreach((json_t *)tools, k, w) if (str_eq(json_get_str(w, "name"), t->name)) name = xstrdup(t->name);
    }
    pthread_mutex_unlock(&a->mu);
    return name;
}

static json_t *stream_assistant(agent_t *a, int *ttsr_abort, json_t **cursor_results) {
    json_t *ctx_msgs = NULL;
    if (a->hooks.before_request) a->hooks.before_request(a->hooks.ud, a);
    pthread_mutex_lock(&a->mu);
    json_t *snapshot = json_clone(a->messages);
    pthread_mutex_unlock(&a->mu);
    if (a->hooks.transform_context) {
        json_t *t = a->hooks.transform_context(a->hooks.ud, a, snapshot);
        if (t) {
            json_free(snapshot);
            snapshot = t;
        }
    }
    ai_stream_opts_t opts = a->base_opts;
    opts.api_key = a->api_key;
    opts.session_id = a->session_id;
    opts.provider_session_state = true;
    opts.reasoning = model_clamp_effort(a->model, a->thinking);
    opts.cancel = &a->cancel;
    if (a->hooks.prepare_request) a->hooks.prepare_request(a->hooks.ud, a, &opts);
    if (a->hooks.prepare_context) {
        json_t *t = a->hooks.prepare_context(a->hooks.ud, a, &opts, snapshot);
        if (t) {
            json_free(snapshot);
            snapshot = t;
        }
    }
    pthread_mutex_lock(&a->mu);
    json_t *tools = agent_request_tools(a); /* the committed tool head, not the live getters */
    json_t *sys = json_clone(a->system_prompt);
    pthread_mutex_unlock(&a->mu);
    /* provider-boundary image policy (omp transformProviderContext): count/byte budgets, STB WebP rewrite,
     * undecodable images degraded to text; the session history itself is never modified */
    if (a->hooks.prepare_images) a->hooks.prepare_images(a->hooks.ud, a, snapshot, sys, tools);
    else ai_prepare_context_images(snapshot, a->model, sys, tools, NULL);
    ctx_msgs = ai_transform_messages(snapshot, a->model);
    json_free(snapshot);

    char *edit_payload_tool = agent_request_edit_payload_tool(a, tools);
    a->req_edit_payload = edit_payload_tool != NULL;
    ai_context_t ctx = {.system_prompt = sys,
                        .messages = ctx_msgs,
                        .tools = json_len(tools) ? tools : NULL,
                        .edit_payload_tool = edit_payload_tool};

    stream_ud_t s = {.a = a, .cursor_results = json_arr()};
    /* Cursor runs its tools through exec frames mid-stream; they execute here as local tools */
    ai_cursor_exec_t bridge = {.run = cursor_bridge_run, .result = cursor_bridge_result, .run_quiet = cursor_bridge_run_quiet,
                               .edit_end = cursor_bridge_edit_end, .ud = &s};
    if (a->model->api && strcmp(a->model->api, "cursor-agent") == 0 && !opts.cursor_exec) opts.cursor_exec = &bridge;
    bool silent = a->silent_abort_next;
    if (silent) {
        a->silent_abort_next = 0;
        a->cancel = 1;
    }
    if (a->hooks.on_request) a->hooks.on_request(a->hooks.ud, a, a->model, &ctx, &opts);
    json_t *msg = ai_stream(a->model, &ctx, &opts, on_ai_event, &s);
    if ((silent || a->abort_silent) && str_eq(json_get_str(msg, "stopReason"), "aborted")) {
        /* SILENT_ABORT_MARKER + AIError.create(AIError.Flag.SilentAbort) */
        json_set_str(msg, "errorMessage", "__omp.silent_abort__");
        json_set_int(msg, "errorId", AIE_ID_SILENT_ABORT);
    }
    if (silent) a->cancel = 0; /* internal transition: later side requests must not inherit the abort */
    else if (a->abort_user && !a->abort_silent && str_eq(json_get_str(msg, "stopReason"), "aborted") &&
             (!json_get_str(msg, "errorMessage") || str_eq(json_get_str(msg, "errorMessage"), "Request was aborted")))
        user_interrupt_label(a, msg); /* abortReasonText: the caller's reason, classified UserInterrupt */
    else if (a->abort_reason && !a->abort_silent && str_eq(json_get_str(msg, "stopReason"), "aborted") &&
             (!json_get_str(msg, "errorMessage") || str_eq(json_get_str(msg, "errorMessage"), "Request was aborted"))) {
        json_set_str(msg, "errorMessage", a->abort_reason); /* abortReasonText: the caller's reason */
        json_del(msg, "errorId");                           /* classify(reason) || undefined */
    }
    if (a->cancel && !silent && str_eq(json_get_str(msg, "stopReason"), "aborted")) {
        /* finishAbortedStream commits the streaming partial: the provider's closing timings never land on it */
        json_del(msg, "duration");
        json_del(msg, "ttft");
    }
    retain_completed_tool_calls(msg, &s.completed);
    strvec_free(&s.completed);
    if (a->hooks.finalize_error && str_eq(json_get_str(msg, "stopReason"), "error")) a->hooks.finalize_error(a->hooks.ud, a, msg);
    if (!s.started) emit_message(a, AGENT_EV_MESSAGE_START, msg);
    *ttsr_abort = s.abort_requested;
    *cursor_results = s.cursor_results;
    free(edit_payload_tool);
    json_free(ctx_msgs);
    json_free(tools);
    json_free(sys);
    return msg;
}

/* ---------- process-wide pause gate (pause.ts) ---------- */

static pthread_mutex_t g_pause_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pause_cv = PTHREAD_COND_INITIALIZER;
static bool g_paused;
static int64_t g_paused_at;
static int g_live_loops; /* running loops not parked */

bool agent_pause_gate_pause(void) {
    pthread_mutex_lock(&g_pause_mu);
    bool ok = !g_paused;
    if (ok) {
        g_paused = true;
        g_paused_at = now_ms();
    }
    pthread_mutex_unlock(&g_pause_mu);
    return ok;
}

int64_t agent_pause_gate_resume(void) {
    pthread_mutex_lock(&g_pause_mu);
    int64_t held = -1;
    if (g_paused) {
        g_paused = false;
        held = now_ms() - g_paused_at;
        g_paused_at = 0;
        pthread_cond_broadcast(&g_pause_cv);
    }
    pthread_mutex_unlock(&g_pause_mu);
    return held;
}

bool agent_pause_gate_paused(void) {
    pthread_mutex_lock(&g_pause_mu);
    bool p = g_paused;
    pthread_mutex_unlock(&g_pause_mu);
    return p;
}

int64_t agent_pause_gate_paused_at(void) {
    pthread_mutex_lock(&g_pause_mu);
    int64_t t = g_paused ? g_paused_at : 0;
    pthread_mutex_unlock(&g_pause_mu);
    return t;
}

int agent_unsettled_loops(void) {
    pthread_mutex_lock(&g_pause_mu);
    int n = g_live_loops;
    pthread_mutex_unlock(&g_pause_mu);
    return n;
}

static void live_loops_add(int d) {
    pthread_mutex_lock(&g_pause_mu);
    g_live_loops += d;
    pthread_mutex_unlock(&g_pause_mu);
}

/* waitUntilResumed: park while the gate is engaged; the run's cancel releases only this wait. The loop counts
 * as settled while any of its waits (turn boundary or a not-yet-started tool) is parked. */
static void pause_park(agent_t *a) {
    pthread_mutex_lock(&g_pause_mu);
    if (!g_paused || a->cancel) {
        pthread_mutex_unlock(&g_pause_mu);
        return;
    }
    bool first = a->pause_parked++ == 0;
    if (first) g_live_loops--;
    if (first && a->hooks.pause_change) { /* the loop reached a safe pause boundary */
        pthread_mutex_unlock(&g_pause_mu);
        a->hooks.pause_change(a->hooks.ud, a, true);
        pthread_mutex_lock(&g_pause_mu);
    }
    while (g_paused && !a->cancel) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_pause_cv, &g_pause_mu, &ts);
    }
    bool last = --a->pause_parked == 0;
    if (last) g_live_loops++;
    pthread_mutex_unlock(&g_pause_mu);
    if (last && a->hooks.pause_change) a->hooks.pause_change(a->hooks.ud, a, false); /* work resumes */
}

/* ---------- tool execution ---------- */

typedef struct {
    agent_t *a;
    const json_t *call;
    agent_tool_t *tool;
    json_t *args;
    tool_result_t res;
    tool_ctx_t ctx;
    volatile sig_atomic_t cancel;
    pthread_t th;
    bool skip;
    bool quiet;            /* no tool events (a Cursor edit's materialization frames) */
    char *refused;         /* why the host's bridged_call hook refused a call run mid-stream (owned) */
    char *intent;          /* extracted `i` (owned) */
    size_t intent_too_long; /* >0: length of an over-long `i` (tool not run) */
    tool_effect_t effect;  /* resolveToolEffect, fixed before the batch starts */
    json_t *eff_args;      /* the arguments later calls of the batch see (owned, never changed while it runs) */
    bool settled;          /* finished (under the batch's mu) */
    int64_t ended_at;      /* when it finished: its result's timestamp, never after what a listener of its end notes */
} tool_job_t;

/* one assistant message's tool calls: they start together and each waits only on the earlier calls it depends on
 * (agent-loop.ts executeToolCalls `earlierSettled`) */
struct tool_batch {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    tool_job_t **jobs;
    size_t n;
    /* emitToolResult + flushResultMessages run as one step under `emit_mu`, like omp's single-threaded loop: a call's
     * tool_execution_end is followed by the result messages it releases */
    pthread_mutex_t emit_mu;
    json_t *run_msgs, *results_out;
    size_t flushed;
};

bool tool_effect_waits_for(tool_effect_t later, tool_effect_t earlier) {
    return later == TOOL_EFFECT_WRITE || earlier == TOOL_EFFECT_WRITE ||
           (later == TOOL_EFFECT_READ && earlier == TOOL_EFFECT_EXEC);
}

/* resolveToolEffect: the tool's declared effect, else its approval tier asked with the call's arguments, else exec;
 * an unknown tool runs nothing (read). omc's `exclusive` host tools count as writes. */
static tool_effect_t resolve_tool_effect(agent_t *a, agent_tool_t *t, const json_t *args) {
    if (!t) return TOOL_EFFECT_READ;
    if (t->exclusive) return TOOL_EFFECT_WRITE;
    if (t->effect) return t->effect;
    tool_effect_t e = a->hooks.tool_effect ? a->hooks.tool_effect(a->hooks.ud, a, t, args) : TOOL_EFFECT_UNSET;
    return e ? e : TOOL_EFFECT_EXEC;
}

bool tool_ctx_wait_earlier(tool_ctx_t *ctx, tool_earlier_match_fn match, void *ud) {
    struct tool_batch *b = ctx ? ctx->batch : NULL;
    if (!b || !ctx->batch_index) return true;
    size_t n = ctx->batch_index;
    bool *need = xcalloc(n, sizeof(bool)), any = false;
    for (size_t k = 0; k < n; k++) {
        tool_job_t *e = b->jobs[k];
        tool_earlier_t c = {.id = json_get_str(e->call, "id"), .name = json_get_str(e->call, "name"), .tool = e->tool,
                            .args = e->eff_args, .effect = e->effect};
        need[k] = match(&c, ud);
        any |= need[k];
    }
    bool ok = true;
    pthread_mutex_lock(&b->mu);
    for (size_t k = 0; any && k < n && ok; k++) {
        while (need[k] && !b->jobs[k]->settled) {
            if (ctx->cancel && *ctx->cancel) {
                ok = false;
                break;
            }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&b->cv, &b->mu, &ts);
        }
    }
    pthread_mutex_unlock(&b->mu);
    free(need);
    return ok;
}

static bool match_every(const tool_earlier_t *call, void *ud) {
    (void)call;
    (void)ud;
    return true;
}

static void tool_update_cb(tool_ctx_t *ctx, const tool_result_t *partial) {
    tool_job_t *j = (tool_job_t *)((char *)ctx - offsetof(tool_job_t, ctx));
    if (j->quiet) return;
    /* every partial result is coerced (its text sanitized) before tool_execution_update carries it */
    tool_result_t clean = {0};
    bool dirty = false;
    json_t *b;
    if (g_sanitizer && partial)
        json_arr_foreach(partial->content, i, b) {
            const char *t = str_eq(json_get_str(b, "type"), "text") ? json_get_str(b, "text") : NULL;
            dirty = dirty || (t && needs_sanitize(t));
        }
    if (dirty) {
        clean = *partial;
        clean.content = json_clone(partial->content);
        sanitize_content(clean.content);
    }
    agent_event_t ev = {.type = AGENT_EV_TOOL_UPDATE, .tool_call_id = ctx->tool_call_id, .tool_name = ctx->tool_name,
                        .args = j->args, .result = dirty ? &clean : partial};
    emit(j->a, &ev);
    if (dirty) json_free(clean.content);
}

/* agent-loop.ts formatToolNotFoundMessage / suggestToolNames: `Tool <name> not found`, plus the tools whose name is a
 * tail of it (the last `__` and `_` segments, at least 3 chars, longest first): advertised tools, then mounted tool
 * commands. Advisory only; it never selects a tool. */
static char *tool_not_found_message(agent_t *a, const char *name) {
    strvec_t cand = {0}, seg = {0}, match = {0};
    pthread_mutex_lock(&a->mu);
    for (size_t i = 0; i < a->tools.n; i++) strvec_push(&cand, a->tools.v[i]->name);
    for (size_t i = 0; i < a->all_tools.n; i++)
        if (a->all_tools.v[i]->mounted) strvec_push(&cand, a->all_tools.v[i]->name);
    pthread_mutex_unlock(&a->mu);
    static const char *const bounds[] = {"__", "_"};
    for (size_t b = 0; b < 2 && cand.n; b++) {
        const char *hit = NULL;
        for (const char *q = strstr(name, bounds[b]); q; q = strstr(q + 1, bounds[b])) hit = q; /* lastIndexOf */
        if (!hit) continue;
        const char *tail = hit + strlen(bounds[b]);
        if (strlen(tail) >= 3 && !strvec_contains(&seg, tail)) strvec_push(&seg, tail);
    }
    for (size_t i = 1; i < seg.n; i++) /* longest tail first (stable) */
        for (size_t k = i; k > 0 && strlen(seg.v[k]) > strlen(seg.v[k - 1]); k--) {
            char *t = seg.v[k];
            seg.v[k] = seg.v[k - 1];
            seg.v[k - 1] = t;
        }
    for (size_t i = 0; i < seg.n; i++)
        for (size_t k = 0; k < cand.n; k++) {
            const char *c = cand.v[k];
            if (!strcmp(c, name) || strvec_contains(&match, c)) continue;
            size_t cl = strlen(c), sl = strlen(seg.v[i]);
            if (!strcmp(c, seg.v[i]) || (cl > sl && c[cl - sl - 1] == '_' && !strcmp(c + cl - sl, seg.v[i])))
                strvec_push(&match, c);
        }
    char *out;
    if (!match.n) out = xasprintf("Tool %s not found", name);
    else if (match.n == 1) out = xasprintf("Tool %s not found. Did you mean %s?", name, match.v[0]);
    else {
        sb_t b = {0};
        for (size_t i = 0; i < match.n && i < 3; i++) sb_appendf(&b, "%s%s", i ? ", " : "", match.v[i]);
        out = xasprintf("Tool %s not found. Closest available: %s", name, b.s);
        sb_free(&b);
    }
    strvec_free(&cand);
    strvec_free(&seg);
    strvec_free(&match);
    return out;
}

static void run_tool(tool_job_t *j) {
    agent_t *a = j->a;
    if (!j->skip) pause_park(a); /* tools already running are unaffected (pausing never aborts) */
    const char *name = json_get_str(j->call, "name");
    const char *id = json_get_str(j->call, "id");
    agent_event_t st = {.type = AGENT_EV_TOOL_START, .tool_call_id = id, .tool_name = name, .args = j->args,
                        .intent = j->intent};
    if (!j->quiet) emit(a, &st);
    if (j->skip) {
        pthread_mutex_lock(&a->mu);
        const char *src = a->batch_source;
        pthread_mutex_unlock(&a->mu);
        agent_skipped_tool_result(&j->res, src, false);
    } else if (!j->tool) {
        char *msg = tool_not_found_message(a, name ? name : "(null)");
        tool_result_validation_error(&j->res, "%s", msg);
        free(msg);
    } else if (a->cancel) { /* abortBeforeToolExecution: the run ended before this call could start */
        tool_result_error(&j->res, "Tool execution was aborted");
    } else if (j->refused) {
        tool_result_error(&j->res, "%s", j->refused);
    } else if (j->intent_too_long) {
        tool_result_error(&j->res,
                          "`%s` is a short intent label (at most %d chars); the value you sent is %zu chars. The tool was "
                          "not run. Put that content in the tool's own parameters and retry with a brief `%s`.",
                          INTENT_FIELD, INTENT_MAX_LENGTH, j->intent_too_long, INTENT_FIELD);
    } else {
        char *reason = NULL;
        tool_gate_t gate = TOOL_ALLOW;
        if (a->hooks.before_tool) gate = a->hooks.before_tool(a->hooks.ud, a, j->call, &reason);
        if (gate == TOOL_BLOCK) {
            tool_result_error(&j->res, "%s", reason ? reason : "Tool call was blocked");
        } else {
            /* omp validateToolArguments: normalized/coerced args replace the call's; a lenient tool gets its raw
             * args when they still fail */
            char *recv = NULL;
            /* arguments that never parsed are never handed to a tool, a lenient one included */
            const char *parse_error = json_get_str(j->args, "__parseError"), *raw_json = json_get_str(j->args, "__rawJson");
            char *verr = parse_error ? NULL : schema_validate_args(j->tool->parameters, j->args, &recv);
            if (verr && j->tool->lenient_args) {
                free(verr);
                verr = NULL;
            }
            if (parse_error) {
                tool_result_validation_error(&j->res,
                                             "Validation failed for tool \"%s\": Tool call arguments are not valid JSON.\nParse "
                                             "Error: %s\nRaw JSON:\n%s",
                                             name, parse_error, raw_json ? raw_json : "");
            } else if (verr) {
                tool_result_validation_error(&j->res, "Validation failed for tool \"%s\":\n%s\n\nReceived arguments:\n%s", name, verr, recv);
                free(recv);
                free(verr);
            } else if (a->hooks.approve_tool &&
                       a->hooks.approve_tool(a->hooks.ud, a, j->call, j->args, NULL, &reason) == TOOL_BLOCK) {
                free(recv);
                tool_result_error(&j->res, "%s", reason ? reason : "Tool call was blocked");
            } else {
                free(recv);
                j->ctx.agent = a;
                j->ctx.tool_call_id = id;
                j->ctx.tool_name = name;
                j->ctx.cancel = &a->cancel;
                j->ctx.update = tool_update_cb;
                j->ctx.app = a->app;
                j->ctx.intent = j->intent;
                /* an omc `exclusive` host tool follows every earlier call of its batch */
                if (!j->tool->exclusive || tool_ctx_wait_earlier(&j->ctx, match_every, NULL))
                    j->tool->execute(j->tool, &j->ctx, j->args, &j->res);
                if (a->cancel && !j->res.content) tool_result_error(&j->res, "Tool execution was aborted");
                /* coerceToolResult: the result's text is sanitized where it enters the loop, so the events, the history
                 * and the session file all carry the clean text */
                sanitize_result(&j->res);
                /* an interruptible tool the interrupt cut short with an error (not an external abort) reads as skipped;
                 * a handler of the interrupt (wait) reports its own wake */
                if (j->tool->interruptible && !j->tool->handles_tool_interrupt && j->res.is_error && !a->cancel) {
                    pthread_mutex_lock(&a->mu);
                    const char *src = a->batch_source;
                    pthread_mutex_unlock(&a->mu);
                    if (src) agent_skipped_tool_result(&j->res, src, true);
                }
            }
        }
        free(reason);
        if (a->hooks.after_tool) a->hooks.after_tool(a->hooks.ud, a, j->call, &j->res);
    }
    if (!j->res.content) j->res.content = json_arr();
    j->ended_at = now_ms();
    agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = id, .tool_name = name, .result = &j->res,
                        .is_error = j->res.is_error};
    if (!j->quiet && !j->ctx.batch) emit(a, &en); /* a batch call's end goes out with its results (run_tool_settle) */
}

/* agent-loop.ts flushResultMessages: a tool's result message joins the history (message_start/end) as soon as it and
 * every call before it have results, in batch order */
static void flush_tool_results(agent_t *a, json_t *run_msgs, json_t *results_out, tool_job_t **jobs, size_t *flushed,
                               size_t upto) {
    for (; *flushed < upto; ++*flushed) {
        tool_job_t *j = jobs[*flushed];
        if (!j->res.content) tool_result_error(&j->res, "Tool execution was aborted");
        json_t *m = msg_tool_result(json_get_str(j->call, "id"), json_get_str(j->call, "name"), &j->res);
        json_set_int(m, "timestamp", j->ended_at);
        json_push(results_out, json_clone(m));
        add_message(a, run_msgs, m);
    }
}

/* runTool(...).finally: the call's tool_execution_end and the result messages it releases go out, then it settles and
 * the calls waiting on it go on */
static void run_tool_settle(tool_job_t *j) {
    run_tool(j);
    struct tool_batch *b = j->ctx.batch;
    agent_t *a = j->a;
    pthread_mutex_lock(&b->emit_mu);
    agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = json_get_str(j->call, "id"),
                        .tool_name = json_get_str(j->call, "name"), .result = &j->res, .is_error = j->res.is_error};
    emit(a, &en);
    pthread_mutex_lock(&b->mu);
    j->settled = true;
    size_t upto = b->flushed;
    while (upto < b->n && b->jobs[upto]->settled) upto++;
    pthread_mutex_unlock(&b->mu);
    flush_tool_results(a, b->run_msgs, b->results_out, b->jobs, &b->flushed, upto);
    pthread_mutex_unlock(&b->emit_mu);
    pthread_mutex_lock(&a->mu);
    check_steering_locked(a); /* the post-tool steering probe */
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_lock(&b->mu);
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mu);
}

static void *tool_thread(void *p) {
    run_tool_settle(p);
    return NULL;
}

/* ---------- cursor-agent exec bridge (omp coding-agent cursor.ts CursorExecHandlers) ---------- */

static json_t *cursor_unavailable(agent_t *a, const char *id, const char *name) {
    sb_t names = SB_INIT;
    pthread_mutex_lock(&a->mu);
    size_t n = a->tools.n;
    for (size_t i = 0; i < n && i < 12; i++) sb_appendf(&names, "%s%s", i ? ", " : "", a->tools.v[i]->name);
    pthread_mutex_unlock(&a->mu);
    char *extra = n > 12 ? xasprintf(" and %zu more", n - 12) : xstrdup("");
    tool_result_t r = {0};
    tool_result_textf(&r, "Tool \"%s\" not available to this agent; calling it again fails the same way. Use one of: %s%s.",
                      name, names.len ? names.s : "none", extra);
    r.is_error = true;
    r.details = json_obj();
    json_t *m = msg_tool_result(id, name, &r);
    tool_result_free(&r);
    free(extra);
    sb_free(&names);
    return m;
}

/* Cursor's native delete frame removes the file directly (no registry tool backs it) */
static json_t *cursor_delete(agent_t *a, const char *id, const json_t *args) {
    const char *path = json_get_str(args, "path");
    agent_event_t st = {.type = AGENT_EV_TOOL_START, .tool_call_id = id, .tool_name = "delete", .args = args};
    emit(a, &st);
    tool_result_t r = {0};
    json_t *call = json_obj();
    json_set_str(call, "type", "toolCall");
    json_set_str(call, "id", id);
    json_set_str(call, "name", "delete");
    json_set(call, "arguments", json_clone(args));
    char *reason = NULL;
    if (a->hooks.before_tool && a->hooks.before_tool(a->hooks.ud, a, call, &reason) == TOOL_BLOCK) {
        tool_result_error(&r, "%s", reason ? reason : "Tool call was blocked");
    } else {
        struct stat sbuf;
        if (!path || stat(path, &sbuf) != 0) {
            tool_result_error(&r, "File not found: %s", path ? path : "");
        } else if (!S_ISREG(sbuf.st_mode)) {
            tool_result_error(&r, "Path is not a file: %s", path);
        } else if (unlink(path) != 0) {
            tool_result_error(&r, "%s", strerror(errno));
        } else {
            if (sbuf.st_size) tool_result_textf(&r, "Deleted %s (%lld bytes)", path, (long long)sbuf.st_size);
            else tool_result_textf(&r, "Deleted %s", path);
            r.details = json_obj();
            json_set_int(r.details, "fileSize", (int64_t)sbuf.st_size);
        }
    }
    free(reason);
    json_free(call);
    if (r.is_error && !r.details) r.details = json_obj();
    agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = id, .tool_name = "delete", .result = &r,
                        .is_error = r.is_error};
    emit(a, &en);
    json_t *m = msg_tool_result(id, "delete", &r);
    tool_result_free(&r);
    return m;
}

static json_t *cursor_bridge_run_as(void *ud, const char *id, const char *name, const json_t *args, bool quiet) {
    stream_ud_t *s = ud;
    agent_t *a = s->a;
    agent_tool_t *tool = agent_find_tool(a, name);
    if (!tool && strcmp(name, "delete") == 0) return cursor_delete(a, id, args);
    if (!tool) return cursor_unavailable(a, id, name);
    tool_job_t j = {.quiet = quiet};
    json_t *call = json_obj();
    json_set_str(call, "type", "toolCall");
    json_set_str(call, "id", id);
    json_set_str(call, "name", name);
    json_set(call, "arguments", json_is_obj(args) ? json_clone(args) : json_obj());
    j.a = a;
    j.call = call;
    j.tool = tool;
    j.args = json_is_obj(args) ? json_clone(args) : json_obj();
    /* it runs before the response is complete, so message_ready comes too late for it */
    if (a->hooks.bridged_call && a->hooks.bridged_call(a->hooks.ud, a, call, &j.refused) && !j.refused) j.refused = xstrdup("Tool call was blocked");
    run_tool(&j);
    free(j.refused);
    json_t *m = msg_tool_result(id, name, &j.res);
    json_set_int(m, "timestamp", j.ended_at);
    tool_result_free(&j.res);
    json_free(j.args);
    json_free(call);
    return m;
}

static json_t *cursor_bridge_run(void *ud, const char *id, const char *name, const json_t *args) {
    return cursor_bridge_run_as(ud, id, name, args, false);
}

static json_t *cursor_bridge_run_quiet(void *ud, const char *id, const char *name, const json_t *args) {
    return cursor_bridge_run_as(ud, id, name, args, true);
}

/* CursorExecHandlers editSettled / materializeEdit: the edit card's tool_execution_end */
static void cursor_bridge_edit_end(void *ud, const json_t *tr) {
    stream_ud_t *s = ud;
    tool_result_t r = {.content = json_get(tr, "content"), .details = json_get(tr, "details"),
                       .is_error = json_get_bool(tr, "isError", false)};
    agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = json_get_str(tr, "toolCallId"),
                        .tool_name = json_get_str(tr, "toolName"), .result = &r, .is_error = r.is_error};
    emit(s->a, &en);
}

static void cursor_bridge_result(void *ud, json_t *tool_result) {
    stream_ud_t *s = ud;
    /* a re-dispatched call (same id) keeps only its newest result */
    const char *id = json_get_str(tool_result, "toolCallId");
    for (size_t i = 0; i < json_len(s->cursor_results); i++) {
        if (str_eq(json_get_str(json_at(s->cursor_results, i), "toolCallId"), id)) {
            json_free(json_arr_remove(s->cursor_results, i));
            break;
        }
    }
    json_push(s->cursor_results, tool_result);
}

static bool resolved_call(const json_t *resolved, const char *id) {
    json_t *r;
    json_arr_foreach(resolved, i, r) if (str_eq(json_get_str(r, "toolCallId"), id)) return true;
    return false;
}

/* true when some tool of the batch began executing */
static bool execute_tools(agent_t *a, json_t *run_msgs, const json_t *assistant, json_t *results_out,
                          const json_t *resolved, json_t *unresolved_out) {
    json_t *content = json_get(assistant, "content");
    VEC(tool_job_t *) jobs = {0};
    json_t *blk;
    json_arr_foreach(content, i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "toolCall")) continue;
        if (resolved_call(resolved, json_get_str(blk, "id"))) continue;
        tool_job_t *j = xcalloc(1, sizeof(*j));
        j->a = a;
        j->call = blk;
        const char *name = json_get_str(blk, "name");
        j->tool = name ? find_call_tool(a, name) : NULL;
        if (!j->tool && unresolved_out) json_push_str(unresolved_out, json_get_str(blk, "id") ? json_get_str(blk, "id") : "");
        json_t *args = json_get(blk, "arguments");
        j->args = json_is_obj(args) ? json_clone(args) : json_obj();
        j->intent = extract_intent(j->tool, j->args, &j->intent_too_long);
        vec_push(&jobs, j);
    }
    batch_interrupt_reset(a);
    a->in_batch = 1;
    if (a->cancel) {
        for (size_t k = 0; k < jobs.n; k++) {
            tool_result_error(&jobs.v[k]->res, "Tool execution was aborted");
            jobs.v[k]->ended_at = now_ms();
            agent_event_t st = {.type = AGENT_EV_TOOL_START, .tool_call_id = json_get_str(jobs.v[k]->call, "id"),
                                .tool_name = json_get_str(jobs.v[k]->call, "name"), .args = jobs.v[k]->args};
            emit(a, &st);
            agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = st.tool_call_id, .tool_name = st.tool_name,
                                .result = &jobs.v[k]->res, .is_error = true};
            emit(a, &en);
        }
        size_t flushed = 0;
        flush_tool_results(a, run_msgs, results_out, jobs.v, &flushed, jobs.n);
    } else {
        /* agent-loop.ts runTool: an interrupt already pending when the batch starts preempts only interruptible tools
         * that don't drain the wake themselves; every other emitted call runs (#10439) and the steer injects at the
         * batch boundary */
        pthread_mutex_lock(&a->mu);
        check_steering_locked(a);
        bool interrupted = a->batch_source != NULL;
        pthread_mutex_unlock(&a->mu);
        struct tool_batch b = {.jobs = jobs.v, .n = jobs.n, .run_msgs = run_msgs, .results_out = results_out};
        pthread_mutex_init(&b.mu, NULL);
        pthread_mutex_init(&b.emit_mu, NULL);
        pthread_cond_init(&b.cv, NULL);
        /* every call starts at once; one whose result depends on an earlier call's effect waits for it through
         * tool_ctx_wait_earlier. Effects come from the arguments before any call runs. */
        for (size_t k = 0; k < jobs.n; k++) {
            tool_job_t *j = jobs.v[k];
            if (interrupted && j->tool && j->tool->interruptible && !j->tool->handles_tool_interrupt) j->skip = true;
            j->eff_args = json_clone(j->args);
            j->effect = resolve_tool_effect(a, j->tool, j->eff_args);
            j->ctx.batch = &b;
            j->ctx.batch_index = k;
        }
        if (jobs.n == 1) {
            run_tool_settle(jobs.v[0]);
        } else {
            /* a call that can't get a thread runs here: the calls it may wait on have all started */
            for (size_t k = 0; k < jobs.n; k++) {
                if (pthread_create(&jobs.v[k]->th, NULL, tool_thread, jobs.v[k]) != 0) {
                    jobs.v[k]->th = 0;
                    run_tool_settle(jobs.v[k]);
                }
            }
        }
        for (size_t k = 0; k < jobs.n; k++)
            if (jobs.v[k]->th) pthread_join(jobs.v[k]->th, NULL);
        pthread_cond_destroy(&b.cv);
        pthread_mutex_destroy(&b.emit_mu);
        pthread_mutex_destroy(&b.mu);
    }
    bool started = false;
    for (size_t k = 0; k < jobs.n; k++) {
        tool_job_t *j = jobs.v[k];
        started |= j->ctx.agent != NULL; /* its context is filled right before `execute` */
        tool_result_free(&j->res);
        json_free(j->args);
        json_free(j->eff_args);
        free(j->intent);
        free(j);
    }
    vec_free(&jobs);
    a->in_batch = 0;
    batch_interrupt_reset(a);
    return started;
}

/* ---------- loop ---------- */

/* agent-loop.ts createAbortedToolResult: each tool call of a turn that ended in error or aborted, or was cut at the output
 * limit, gets a synthetic result (the call never ran), emitted like a tool execution; the caller adds them to the history */
static json_t *failed_turn_results(agent_t *a, const json_t *assistant, const json_t *cursor_results) {
    const char *stop = json_get_str(assistant, "stopReason");
    const char *err = json_get_str(assistant, "errorMessage");
    bool aborted = str_eq(stop, "aborted"), cut = str_eq(stop, "length");
    json_t *out = NULL;
    json_t *blk;
    json_arr_foreach(json_get(assistant, "content"), i, blk) {
        const char *id = json_get_str(blk, "id");
        if (!str_eq(json_get_str(blk, "type"), "toolCall") || resolved_call(cursor_results, id)) continue;
        const char *base = aborted ? "Tool execution was aborted"
                           : cut   ? "Tool call was not executed because the assistant hit its output token limit (stop_reason: "
                                     "length) before the arguments could complete; the recorded arguments are truncated and "
                                     "unsafe to run. Do NOT retry by re-emitting the same large payload \xe2\x80\x94 split the work into "
                                     "several smaller tool calls (e.g. for `write`/`edit`, write the first chunk then append the "
                                     "rest with subsequent `edit` insert ops, or break the file into multiple `write` targets)"
                                   : "Tool call was not executed because the provider stream ended with an error before the "
                                     "tool could run";
        tool_result_t r = {.content = json_arr(), .details = json_obj(), .is_error = true};
        char *txt = err && !cut ? xasprintf("%s: %s", base, err) : xasprintf("%s.", base);
        json_push(r.content, text_block(txt));
        free(txt);
        json_set_bool(r.details, "__synthetic", true);
        json_set_str(r.details, "source", aborted ? "assistant_stop_aborted" : cut ? "assistant_stop_length" : "assistant_stop_error");
        json_set_bool(r.details, "executed", false);
        if (!aborted && !cut && err) json_set_str(r.details, "upstreamError", err);
        const char *name = json_get_str(blk, "name");
        agent_event_t st = {.type = AGENT_EV_TOOL_START, .tool_call_id = id, .tool_name = name,
                            .args = json_get(blk, "arguments")};
        emit(a, &st);
        agent_event_t en = {.type = AGENT_EV_TOOL_END, .tool_call_id = id, .tool_name = name, .result = &r, .is_error = true};
        emit(a, &en);
        json_t *m = msg_tool_result(id ? id : "", name ? name : "", &r);
        emit_message(a, AGENT_EV_MESSAGE_START, m);
        emit_message(a, AGENT_EV_MESSAGE_END, m);
        if (!out) out = json_arr();
        json_push(out, m);
        tool_result_free(&r);
    }
    return out;
}

/* injectExecutionAdditionalContext: what was reported beside the turn's tool results follows them in one developer
 * message (joinAdditionalContext: in call order, blank and repeated texts left out) */
static void add_tool_context(agent_t *a, json_t *run_msgs, const json_t *results) {
    pthread_mutex_lock(&a->mu);
    json_t *entries = a->tool_context;
    a->tool_context = NULL;
    pthread_mutex_unlock(&a->mu);
    if (!entries) return;
    strvec_t texts = {0};
    const json_t *r, *e;
    json_arr_foreach(results, i, r) json_arr_foreach(entries, k, e) {
        const char *text = json_get_str(e, "text");
        if (str_eq(json_get_str(e, "id"), json_get_str(r, "toolCallId")) && text[strspn(text, " \t\r\n")] && !strvec_contains(&texts, text))
            strvec_push(&texts, text);
    }
    json_free(entries);
    if (texts.n) {
        char *joined = strvec_join(&texts, "\n\n");
        json_t *m = msg_developer_text(joined);
        json_set_str(m, "attribution", "agent");
        add_message(a, run_msgs, m);
        free(joined);
    }
    strvec_free(&texts);
}

/* the queued messages a turn boundary takes open the next turn, which starts before they are emitted; `follow_ups` too
 * when the run would otherwise end. False when there are none. */
static bool deliver_queued(agent_t *a, json_t *run_msgs, bool follow_ups) {
    json_t *queues[3] = {take_queue(a, &a->steering), take_asides(a), follow_ups ? take_queue(a, &a->follow_up) : NULL}, *m;
    if (!queues[0] && !queues[1] && !queues[2]) return false;
    emit_simple(a, AGENT_EV_TURN_START);
    for (int q = 0; q < 3; q++) {
        json_arr_foreach(queues[q], i, m) add_message(a, run_msgs, json_clone(m));
        json_free(queues[q]);
    }
    return true;
}

/* agent-loop.ts unpairedToolCallTail: a continue whose history ends in an assistant turn with runnable tool calls
 * (AgentSession.retry stripped the failed results of that batch) resumes by executing them; display-only rows
 * (excludeFromContext) after it do not change the tail (lastContextMessage, omp 1090a56490). Owned clone or NULL. */
static json_t *unpaired_tool_call_tail(agent_t *a) {
    pthread_mutex_lock(&a->mu);
    size_t n = json_len(a->messages);
    while (n && json_get_bool(json_at(a->messages, n - 1), "excludeFromContext", false)) n--;
    const json_t *tail = n ? json_at(a->messages, n - 1) : NULL;
    const char *stop = json_get_str(tail, "stopReason");
    bool runnable = false;
    if (str_eq(json_get_str(tail, "role"), "assistant") && (str_eq(stop, "toolUse") || str_eq(stop, "stop"))) {
        const json_t *b;
        json_arr_foreach(json_get_arr(tail, "content"), i, b) runnable |= str_eq(json_get_str(b, "type"), "toolCall");
    }
    json_t *r = runnable ? json_clone(tail) : NULL;
    pthread_mutex_unlock(&a->mu);
    return r;
}

/* endAbortedBeforeModel: the closing aborted turn of a run stopped between a tool batch and its next model call */
static void end_aborted_before_model(agent_t *a, json_t *run_msgs) {
    emit_simple(a, AGENT_EV_TURN_START);
    json_t *m = aborted_boundary(a);
    /* the errorId is the session's finalize at message_end: message_start carries the bare abort */
    json_t *start = json_clone(m);
    json_del(start, "errorId");
    emit_message(a, AGENT_EV_MESSAGE_START, start);
    json_free(start);
    pthread_mutex_lock(&a->mu);
    json_push(a->messages, m);
    pthread_mutex_unlock(&a->mu);
    json_push(run_msgs, json_clone(m));
    emit_message(a, AGENT_EV_MESSAGE_END, m);
    agent_event_t te = {.type = AGENT_EV_TURN_END, .message = m, .tool_results = NULL};
    emit(a, &te);
}

static void run_loop(agent_t *a, json_t *new_messages, bool poll_steering) {
    a->running = true;
    a->cancel = 0;
    a->abort_user = 0;
    a->abort_silent = 0;
    a->abort_reason = NULL;
    a->run_started_mono = mono_ms();
    live_loops_add(1);
    json_t *run_msgs = json_arr();
    json_t *resume = new_messages ? NULL : unpaired_tool_call_tail(a);
    json_t *resumed_ids = NULL;
    if (resume) {
        resumed_ids = json_arr();
        const json_t *b;
        json_arr_foreach(json_get_arr(resume, "content"), i, b) if (str_eq(json_get_str(b, "type"), "toolCall"))
            json_push(resumed_ids, json_str(json_get_str(b, "id") ? json_get_str(b, "id") : ""));
    }
    agent_event_t as = {.type = AGENT_EV_AGENT_START, .messages = resumed_ids};
    emit(a, &as);
    json_free(resumed_ids);
    json_t *m;
    /* agent-loop.ts runLoop: the first turn opens before its input messages are emitted */
    bool turn_open = false;
    json_t *early = poll_steering ? take_queue(a, &a->steering) : NULL;
    if (json_len(new_messages) || early) {
        emit_simple(a, AGENT_EV_TURN_START);
        turn_open = true;
    }
    if (new_messages) {
        json_arr_foreach(new_messages, i, m) add_message(a, run_msgs, json_clone(m));
    }
    /* steering typed while the run was starting joins its first turn (agent-loop.ts) */
    if (early) {
        json_arr_foreach(early, i, m) add_message(a, run_msgs, json_clone(m));
        json_free(early);
    }
    int turns = 0;
    int retry_attempt = 0;
    int paused_continuations = 0; /* MAX_PAUSED_TURN_CONTINUATIONS (agent-loop.ts) */
    /* consecutive re-samples after a `length` turn whose calls were cut, at most MAX_CUT_TOOL_CALL_CONTINUATIONS: a model that
     * keeps overrunning its output bound would spin the loop. A tool that began executing, new input, or visible output in a
     * reply without a call resets it */
    int cut_continuations = 0;
    bool stop_run = false;
    if (resume) {
        /* runLoop: run the resumed batch before the first model call; the loop then goes on with its fresh results */
        if (!turn_open) emit_simple(a, AGENT_EV_TURN_START);
        turn_open = false;
        json_t *results = json_arr();
        execute_tools(a, run_msgs, resume, results, NULL, NULL);
        add_tool_context(a, run_msgs, results);
        agent_event_t te = {.type = AGENT_EV_TURN_END, .message = resume, .tool_results = results};
        emit(a, &te);
        json_free(results);
        json_free(resume);
        if (a->cancel) {
            end_aborted_before_model(a, run_msgs);
            stop_run = true;
        }
    }
    while (!stop_run) {
        if (a->hooks.before_model_call && a->hooks.before_model_call(a->hooks.ud, a)) break;
        pause_park(a); /* the turn boundary: park while /pause holds the process */
        if (!turn_open) emit_simple(a, AGENT_EV_TURN_START);
        turn_open = false;
        int ttsr = 0;
        json_t *cursor_results = NULL;
        json_t *assistant = stream_assistant(a, &ttsr, &cursor_results);
        model_perf_record_message(assistant); /* per-model t/s + TTFT (omp recordModelPerf at message_end) */
        if (!ttsr && a->hooks.transform_assistant) a->hooks.transform_assistant(a->hooks.ud, a, assistant);
        /* restoreReply: the visible text restored once every recovery that reads it has run */
        md_restore_reply_text(assistant, a->model, a->req_edit_payload);
        if (!ttsr && a->hooks.message_ready && a->hooks.message_ready(a->hooks.ud, a, assistant)) {
            json_set_str(assistant, "stopReason", "aborted");
            ttsr = 1;
        }
        if (ttsr) { /* control flow, not a failure: the reason stays on the message, the silent-abort class draws nothing */
            json_set_str(assistant, "errorMessage", a->interrupt_reason ? a->interrupt_reason : "Request was aborted");
            json_set_int(assistant, "errorId", AIE_ID_SILENT_ABORT);
        }
        const char *stop = json_get_str(assistant, "stopReason");
        bool failed = stop && (strcmp(stop, "error") == 0 || strcmp(stop, "aborted") == 0);
        json_t *synth = NULL; /* synthetic results of a failed or cut turn's calls: emitted, not yet in the history */
        int outcome = AGENT_RETRY_NONE;
        json_t *append = NULL;
        if (ttsr && a->hooks.should_retry) {
            /* stream deliberately aborted by a rule: let the hook inject and retry */
            emit_message(a, AGENT_EV_MESSAGE_END, assistant);
            a->cancel = 0;
            outcome = a->hooks.should_retry(a->hooks.ud, a, assistant, -1, &append);
            if (outcome == AGENT_RETRY_REPLAY) {
                json_free(append);
                json_free(assistant);
                json_free(cursor_results);
                agent_event_t te = {.type = AGENT_EV_TURN_END, .message = NULL, .tool_results = NULL};
                emit(a, &te);
                continue;
            }
            synth = failed_turn_results(a, assistant, cursor_results);
        } else if (failed && !a->cancel && a->hooks.should_retry) {
            /* the failed attempt ends before the retry policy runs (its notices follow it, as in omp) */
            emit_message(a, AGENT_EV_MESSAGE_END, assistant);
            synth = failed_turn_results(a, assistant, cursor_results);
            outcome = a->hooks.should_retry(a->hooks.ud, a, assistant, retry_attempt, &append);
            if (outcome == AGENT_RETRY_REPLAY) {
                retry_attempt++;
                json_free(append);
                json_free(synth);
                json_free(assistant);
                json_free(cursor_results);
                continue;
            }
            if (outcome == AGENT_RETRY_PRESERVE) retry_attempt++;
        } else {
            emit_message(a, AGENT_EV_MESSAGE_END, assistant);
            /* only a turn that ended on its own runs its calls: those cut at the output limit have truncated arguments */
            if (failed || str_eq(stop, "length")) synth = failed_turn_results(a, assistant, cursor_results);
        }
        bool preserved = outcome == AGENT_RETRY_PRESERVE || outcome == AGENT_RETRY_CONTINUE;
        /* the session stamps completedAt on the message_end snapshot it persists; the live history keeps the
         * provider's message (omp: agent state and the message_end event are separate snapshots) */
        json_del(assistant, "completedAt");
        if (!preserved) retry_attempt = 0;
        pthread_mutex_lock(&a->mu);
        json_push(a->messages, assistant);
        pthread_mutex_unlock(&a->mu);
        json_push(run_msgs, json_clone(assistant));
        json_t *results = json_arr();
        /* results of calls Cursor resolved mid-stream follow the assistant message */
        json_t *cr;
        json_arr_foreach(cursor_results, i, cr) {
            json_push(results, json_clone(cr));
            add_message(a, run_msgs, json_clone(cr));
        }
        json_arr_foreach(synth, i, cr) {
            json_push(results, json_clone(cr));
            pthread_mutex_lock(&a->mu);
            json_push(a->messages, json_clone(cr));
            pthread_mutex_unlock(&a->mu);
            json_push(run_msgs, json_clone(cr));
        }
        json_free(synth);
        if (preserved) {
            /* the failed turn stays in context (its calls carry `executed: false` results) and the run goes on */
            json_free(cursor_results);
            agent_event_t te = {.type = AGENT_EV_TURN_END, .message = assistant, .tool_results = results};
            emit(a, &te);
            json_free(results);
            if (append) { /* Agent.appendMessage: joins the context without message events (not persisted) */
                json_push(run_msgs, json_clone(append));
                pthread_mutex_lock(&a->mu);
                json_push(a->messages, append);
                pthread_mutex_unlock(&a->mu);
            }
            if (a->cancel) break;
            continue;
        }
        json_free(append);
        bool has_tools = false, visible = false;
        json_t *blk;
        json_arr_foreach(json_get(assistant, "content"), i, blk) {
            const char *bt = json_get_str(blk, "type"), *tx = str_eq(bt, "text") ? json_get_str(blk, "text") : NULL;
            if (str_eq(bt, "toolCall") && !resolved_call(cursor_results, json_get_str(blk, "id"))) has_tools = true;
            if (str_eq(bt, "image") || (tx && tx[strspn(tx, " \t\n\r\f\v")])) visible = true;
        }
        if (!has_tools && visible) cut_continuations = 0;
        bool cut = has_tools && str_eq(stop, "length");
        json_t *unresolved = NULL;
        if (!failed && has_tools && !cut) {
            unresolved = json_arr();
            if (execute_tools(a, run_msgs, assistant, results, cursor_results, unresolved)) cut_continuations = 0;
        }
        json_free(cursor_results);
        add_tool_context(a, run_msgs, results);
        agent_event_t te = {.type = AGENT_EV_TURN_END, .message = assistant, .tool_results = results, .unresolved_ids = unresolved};
        emit(a, &te);
        json_free(unresolved);
        json_free(results);
        turns++;
        if (!failed && has_tools && a->cancel) end_aborted_before_model(a, run_msgs); /* the batch was stopped */
        if (failed || a->cancel) break;
        if (a->max_turns && turns >= a->max_turns) break;
        if (deliver_queued(a, run_msgs, false)) {
            turn_open = true;
            cut_continuations = 0;
            continue;
        }
        if (has_tools && !(cut && cut_continuations >= 3)) {
            if (cut) cut_continuations++;
            paused_continuations = 0;
            if (a->hooks.turn_boundary && !a->cancel) a->hooks.turn_boundary(a->hooks.ud, a, assistant);
            continue;
        }
        /* non-terminal stop (stopDetails.type pause_turn): re-sample so the provider continues the turn */
        if (!failed && str_eq(json_get_str(assistant, "stopReason"), "stop") &&
            str_eq(json_get_str(json_get_obj(assistant, "stopDetails"), "type"), "pause_turn") && paused_continuations < 8) {
            paused_continuations++;
            continue;
        }
        if (a->hooks.before_yield) a->hooks.before_yield(a->hooks.ud, a);
        if (a->cancel || !deliver_queued(a, run_msgs, true)) break;
        turn_open = true;
        cut_continuations = 0;
    }
    /* IrcBridge.flushPending: asides that missed their step boundary (an aborted or capped run) still reach the transcript */
    json_t *late = take_asides(a);
    if (late) {
        json_arr_foreach(late, i, m) add_message(a, run_msgs, json_clone(m));
        json_free(late);
    }
    agent_event_t ee = {.type = AGENT_EV_AGENT_END, .messages = run_msgs};
    a->silent_abort_next = 0;
    a->running = false;
    live_loops_add(-1);
    emit(a, &ee);
    json_free(run_msgs);
}

int agent_prompt(agent_t *a, json_t *new_messages) {
    if (a->running) {
        json_free(new_messages);
        return -1;
    }
    if (!a->model) {
        json_free(new_messages);
        return -1;
    }
    run_loop(a, new_messages, true);
    json_free(new_messages);
    return 0;
}

int agent_run_queued(agent_t *a) {
    if (a->running || !a->model) return -1;
    json_t *q = take_queue(a, &a->steering);
    if (!q) q = take_queue(a, &a->follow_up);
    if (!q) return -1;
    run_loop(a, q, false);
    json_free(q);
    return 0;
}

int agent_continue(agent_t *a) {
    if (a->running || !a->model) return -1;
    run_loop(a, NULL, false);
    return 0;
}

