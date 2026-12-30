/* markup_defuse.c - see markup_defuse.h. Each opener is upstream's regex pair `head(?=ZWSP*tail)` written out as a
 * head and a tail matcher; a pass scans left to right like the global regex replace. */
#include "ai/markup_defuse.h"

#include "ai/leaked_thinking.h"

#include <ctype.h>

#define ZWSP "\xe2\x80\x8b"
#define BAR "\xef\xbd\x9c"   /* ｜ U+FF5C */
#define LOWB "\xe2\x96\x81"  /* ▁ U+2581 */

typedef enum {
    K_LIT,          /* literal head, literal tail */
    K_DSML_BAR,     /* [｜|] (?=DSML[｜|]) */
    K_DS_TEMPLATE,  /* < (?=(?:｜(?:names)｜?|(?:names)｜)>) */
    K_ENC_TOKEN,    /* < (?=｜[A-Za-z0-9_.｜▁\u200b]{1,64}｜>) */
    K_MOVED_BAR,    /* (?<=<)｜ (?=[A-Za-z0-9_.｜▁]{1,64}｜>) */
    K_MOVED_DSML,   /* <\/? (?=[｜|]DSML[｜|]) */
    K_EDIT,         /* @@ (?=:(?:open|find|repn?|before|after)\b) */
    K_EDIT_EXCERPT, /* (?<!(?<![^\n])\\*)@@, same tail */
} kind_t;

typedef struct {
    kind_t k;
    const char *head, *tail;
} op_t;

#define LIT(h, t) {K_LIT, h, t}

/* dialect/thinking.ts THINKING_MARKUP: literalOpeners over every reasoning open and the implied `</think>` close (the
 * rendered harmony analysis open holds the bare one past its start, so it is left out) */
static const op_t THINKING[] = {
    LIT("<", "think>"),    LIT("<", "thinking>"), LIT("<", "scratchpad>"), LIT("`", "``thinking\n"),
    LIT("<", "|channel>thought\n"), LIT("<", "|channel|>analysis<|message|>"), LIT("<", "/think>"),
};

/* dialect/kimi.ts markup: literalOpeners([...TOKENS_THINK, THINK_CLOSE, RESULT_OPEN]) */
static const op_t KIMI[] = {
    LIT("<", "|tool_calls_section_begin|>"), LIT("<", "|tool_calls_section_end|>"), LIT("<", "|tool_call_begin|>"),
    LIT("<", "|tool_call_end|>"), LIT("<", "|tool_call_argument_begin|>"), LIT("<", "think>"), LIT("<", "/think>"),
    LIT("<", "|im_system|>"),
};

/* dialect/qwen-xml.ts QWEN_XML_MARKUP */
static const op_t QWEN[] = {LIT("<", "tool_calls>"), LIT("<", "tool_call>")};

/* dialect/deepseek.ts DEEPSEEK_MARKUP: the DSML bar, the outside-state literal tokens (DSML ones aside), every template
 * token spelling, and whatever else has the encoder's token shape */
static const op_t DEEPSEEK[] = {
    {K_DSML_BAR, NULL, NULL},
    LIT("<", BAR "tool" LOWB "calls" LOWB "begin" BAR ">"),
    LIT("<", BAR "tool" LOWB "calls" LOWB "end" BAR ">"),
    LIT("<", BAR "tool" LOWB "call" LOWB "begin" BAR ">"),
    LIT("<", "think>"),
    LIT("<", "/think>"),
    LIT("<", BAR "begin" LOWB "of" LOWB "sentence" BAR ">"),
    LIT("<", BAR "end" LOWB "of" LOWB "sentence" BAR ">"),
    LIT("<", BAR LOWB "pad" LOWB BAR ">"),
    LIT("<", BAR "User" BAR ">"),
    LIT("<", BAR "Assistant" BAR ">"),
    LIT("<", "|EOT|>"),
    LIT("<", BAR "search" LOWB "begin" BAR ">"),
    LIT("<", BAR "search" LOWB "end" BAR ">"),
    LIT("<", BAR "fim" LOWB "hole" BAR ">"),
    LIT("<", BAR "fim" LOWB "begin" BAR ">"),
    LIT("<", BAR "fim" LOWB "end" BAR ">"),
    LIT("<", BAR "tool" LOWB "outputs" LOWB "begin" BAR ">"),
    LIT("<", BAR "tool" LOWB "outputs" LOWB "end" BAR ">"),
    LIT("<", BAR "tool" LOWB "output" LOWB "begin" BAR ">"),
    LIT("<", BAR "tool" LOWB "output" LOWB "end" BAR ">"),
    {K_DS_TEMPLATE, "<", NULL},
    {K_ENC_TOKEN, "<", NULL},
};

/* DEEPSEEK_ENCODER_MARKUP: any fullwidth-bar `<｜…｜>` token and the bare `｜DSML｜` token */
static const op_t ENCODER[] = {{K_ENC_TOKEN, "<", NULL}, LIT(BAR, "DSML" BAR)};

/* DEEPSEEK_MOVED_MARKUP: where DeepSeek puts the space back when it copies defused markup; restored, never written */
static const op_t MOVED[] = {{K_MOVED_BAR, BAR, NULL}, {K_MOVED_DSML, NULL, NULL}};

static const op_t EDIT_PAYLOAD = {K_EDIT, "@@", NULL};
static const op_t EDIT_PAYLOAD_EXCERPT = {K_EDIT_EXCERPT, "@@", NULL};

/* the template names the scanner acts on outside a call (TEMPLATE_TOKEN_KEYS ∩ OUTSIDE_TEMPLATE_TOKENS); `_` matches
 * `▁` or `_` */
static const char *const DS_NAMES[] = {
    "tool_calls_begin", "tool_calls_end", "tool_call_begin", "begin_of_sentence", "end_of_sentence", "User",
    "Assistant", "search_begin", "search_end", "fim_hole", "fim_begin", "fim_end", "tool_outputs_begin",
    "tool_outputs_end", "tool_output_begin", "tool_output_end",
};

static bool starts(const char *p, const char *lit) { return strncmp(p, lit, strlen(lit)) == 0; }
static bool is_zwsp(const char *p) { return starts(p, ZWSP); }
static bool ascii_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* one `_` of a template name: `▁` or `_`; returns bytes or 0 */
static const char *match_name(const char *p, const char *name) {
    for (; *name; name++) {
        if (*name == '_') {
            if (*p == '_') p++;
            else if (starts(p, LOWB)) p += 3;
            else return NULL;
        } else if (*p == *name) {
            p++;
        } else {
            return NULL;
        }
    }
    return p;
}

static const char *match_any_name(const char *p) {
    for (size_t i = 0; i < ARRAY_LEN(DS_NAMES); i++) {
        const char *e = match_name(p, DS_NAMES[i]);
        if (e) return e;
    }
    return NULL;
}

/* [A-Za-z0-9_.｜▁(\u200b)]{1,64}｜>, counted in code points; the class holds the bar, so any run ending at `｜>` */
static bool token_body(const char *p, bool zwsp) {
    for (int k = 0;; k++) {
        if (k >= 1 && starts(p, BAR ">")) return true;
        if (k == 64) return false;
        if (isalnum((unsigned char)*p) || *p == '_' || *p == '.') p++;
        else if (starts(p, BAR) || starts(p, LOWB) || (zwsp && starts(p, ZWSP))) p += 3;
        else return false;
    }
}

static bool dsml_bar_tail(const char *p) { return starts(p, "DSML") && (starts(p + 4, BAR) || p[4] == '|'); }

static bool edit_tail(const char *p) {
    if (*p != ':') return false;
    p++;
    size_t n = 0;
    while (ascii_word(p[n])) n++;
    static const char *const verbs[] = {"open", "find", "rep", "repn", "before", "after"};
    for (size_t i = 0; i < ARRAY_LEN(verbs); i++)
        if (n == strlen(verbs[i]) && !strncmp(p, verbs[i], n)) return true;
    return false;
}

static size_t head_at(const op_t *o, const char *t, size_t i) {
    const char *p = t + i;
    switch (o->k) {
    case K_LIT:
    case K_DS_TEMPLATE:
    case K_ENC_TOKEN:
    case K_EDIT:
        return starts(p, o->head) ? strlen(o->head) : 0;
    case K_DSML_BAR:
        return starts(p, BAR) ? 3 : *p == '|' ? 1 : 0;
    case K_MOVED_BAR:
        return i > 0 && t[i - 1] == '<' && starts(p, BAR) ? 3 : 0;
    case K_MOVED_DSML:
        return *p != '<' ? 0 : p[1] == '/' ? 2 : 1;
    case K_EDIT_EXCERPT: {
        if (!starts(p, "@@")) return 0;
        size_t j = i;
        while (j > 0 && t[j - 1] == '\\') j--;
        return j == 0 || t[j - 1] == '\n' ? 0 : 2;
    }
    }
    return 0;
}

static bool tail_at(const op_t *o, const char *p) {
    switch (o->k) {
    case K_LIT:
        return starts(p, o->tail);
    case K_DSML_BAR:
        return dsml_bar_tail(p);
    case K_DS_TEMPLATE: {
        if (starts(p, BAR)) {
            const char *e = match_any_name(p + 3);
            if (!e) return false;
            if (starts(e, BAR)) e += 3;
            return *e == '>';
        }
        const char *e = match_any_name(p);
        return e && starts(e, BAR ">");
    }
    case K_ENC_TOKEN:
        return starts(p, BAR) && token_body(p + 3, true);
    case K_MOVED_BAR:
        return token_body(p, false);
    case K_MOVED_DSML:
        return (starts(p, BAR) || *p == '|') && dsml_bar_tail(p + (*p == '|' ? 1 : 3));
    case K_EDIT:
    case K_EDIT_EXCERPT:
        return edit_tail(p);
    }
    return false;
}

/* one compiled defuser: the openers it writes, then the moved spellings it only restores */
typedef struct {
    const op_t *v[48];
    int live, n;
} set_t;

static void set_add(set_t *s, const op_t *ops, size_t n) {
    for (size_t i = 0; i < n; i++) s->v[s->n++] = &ops[i];
}

/* bytes a head can start with: `<`, `` ` ``, `|`, `@`, and the lead byte of `｜` */
static bool head_lead(unsigned char c) { return c == '<' || c == '`' || c == '|' || c == '@' || c == 0xEF; }

/* the global replace of `head(?=ZWSP*tail)` with head+ZWSP (defuse), or of `head ZWSP(?=ZWSP*tail)` with head
 * (restore); owned, NULL when nothing matched */
static char *pass(const set_t *s, const char *t, bool restore) {
    if (!s || !s->live || !t) return NULL;
    if (restore && !strstr(t, ZWSP)) return NULL;
    int nops = restore ? s->n : s->live;
    sb_t out = SB_INIT;
    size_t last = 0, i = 0;
    bool any = false;
    while (t[i]) {
        if (!head_lead((unsigned char)t[i])) {
            i++;
            continue;
        }
        bool hit = false;
        for (int k = 0; k < nops && !hit; k++) {
            const op_t *o = s->v[k];
            size_t h = head_at(o, t, i);
            if (!h) continue;
            const char *q = t + i + h;
            if (restore) {
                if (!is_zwsp(q)) continue;
                q += 3;
            }
            while (is_zwsp(q)) q += 3;
            if (!tail_at(o, q)) continue;
            sb_appendn(&out, t + last, i + h - last);
            if (restore) {
                last = i + h + 3;
            } else {
                sb_append(&out, ZWSP);
                last = i + h;
            }
            i = last;
            hit = any = true;
        }
        if (!hit) i++;
    }
    if (!any) {
        sb_free(&out);
        return NULL;
    }
    sb_append(&out, t + last);
    return sb_detach(&out);
}

/* ---------- layers (defusersFor) ---------- */

typedef struct {
    bool thinking;                                  /* replayed reasoning is defused too (encoder hosts) */
    set_t content, instructions, edit_calls, edit_results;
} layer_t;

/* the catalog's call grammar (replyCallGrammar): `dsml`, `kimi` or `qwen`; NULL for `thinking` or none */
static const char *call_grammar(const ai_model_t *m) {
    const char *p = json_sv(model_compat_get(m, "streamMarkupHealingPattern"));
    return p && (!strcmp(p, "dsml") || !strcmp(p, "kimi") || !strcmp(p, "qwen")) ? p : NULL;
}

bool md_writes_tool_calls_as_text(const ai_model_t *m, bool text_tool_calls) {
    if (!text_tool_calls || !m) return false;
    const json_t *st = m->raw ? json_get(m->raw, "supportsTools") : NULL;
    return (json_is_bool(st) && !st->u.b) || call_grammar(m) != NULL;
}

static bool layer_for(const ai_model_t *m, bool edit_payload, layer_t *L) {
    memset(L, 0, sizeof *L);
    const char *pattern = m ? call_grammar(m) : NULL;
    bool reasoning = m && !ai_reaches_official_endpoint(m);
    bool encoder = m && json_truthy(model_compat_get(m, "neutralizeDeepseekSpecialTokens"));
    if (!pattern && !reasoning && !encoder && !edit_payload) return false;
    set_t markup = {0};
    if (pattern && !strcmp(pattern, "dsml")) set_add(&markup, DEEPSEEK, ARRAY_LEN(DEEPSEEK));
    else if (pattern && !strcmp(pattern, "kimi")) set_add(&markup, KIMI, ARRAY_LEN(KIMI));
    else if (pattern) set_add(&markup, QWEN, ARRAY_LEN(QWEN));
    if (reasoning) set_add(&markup, THINKING, ARRAY_LEN(THINKING));
    if (encoder) set_add(&markup, ENCODER, ARRAY_LEN(ENCODER));
    bool moved = (pattern && !strcmp(pattern, "dsml")) || encoder;
    bool calls_are_text = pattern != NULL; /* no in-band dialect in omc */
    L->thinking = encoder;
    /* compile(openers, moved): with no opener nothing is written or restored (UNCHANGED) */
    set_t *sets[] = {&L->instructions, &L->content, &L->edit_results};
    for (int k = 0; k < 3; k++) {
        set_t *s = sets[k];
        *s = markup;
        if (s == &L->content && (calls_are_text || edit_payload)) s->v[s->n++] = &EDIT_PAYLOAD;
        if (s == &L->edit_results) s->v[s->n++] = &EDIT_PAYLOAD_EXCERPT;
        s->live = s->n;
        if (s->live && moved) set_add(s, MOVED, ARRAY_LEN(MOVED));
    }
    L->edit_calls = L->instructions;
    return true;
}

/* ---------- messages ---------- */

/* transformValue: every string, object keys included; in probe mode (`apply` false) only reports a change */
static bool map_value(json_t *v, const set_t *s, bool restore, bool apply) {
    if (!v) return false;
    bool changed = false;
    if (json_is_str(v)) {
        char *r = pass(s, v->u.str.s, restore);
        if (!r) return false;
        if (apply) {
            free(v->u.str.s);
            v->u.str.s = r;
            v->u.str.len = strlen(r);
        } else {
            free(r);
        }
        return true;
    }
    if (json_is_arr(v)) {
        for (size_t i = 0; i < v->u.arr.n; i++) {
            if (map_value(v->u.arr.items[i], s, restore, apply)) {
                changed = true;
                if (!apply) return true;
            }
        }
    } else if (json_is_obj(v)) {
        for (size_t i = 0; i < v->u.obj.n; i++) {
            char *k = pass(s, v->u.obj.keys[i], restore);
            if (k) {
                changed = true;
                if (!apply) {
                    free(k);
                    return true;
                }
                free(v->u.obj.keys[i]);
                v->u.obj.keys[i] = k;
            }
            if (map_value(v->u.obj.vals[i], s, restore, apply)) {
                changed = true;
                if (!apply) return true;
            }
        }
    }
    return changed;
}

/* isRefused: a call whose arguments never parsed carries its own `__parseError` diagnostic */
static bool refused_call(const json_t *block) {
    const json_t *args = json_get(block, "arguments");
    return json_is_obj(args) && json_get(args, "__parseError") != NULL;
}

static bool in_list(const strvec_t *ids, const char *id) {
    for (size_t i = 0; id && i < ids->n; i++)
        if (!strcmp(ids->v[i], id)) return true;
    return false;
}

/* ---------- signed turns (omp e052424fe5) ---------- */

/* whether `message` carries reasoning a host signed, which it may check against the rest of the turn */
static bool is_signed(const json_t *message) {
    json_t *b;
    json_arr_foreach(json_get_arr(message, "content"), i, b) {
        const char *type = json_get_str(b, "type"), *sig = json_get_str(b, "thinkingSignature");
        if (str_eq(type, "redactedThinking")) return true;
        if (str_eq(type, "thinking") && sig && sig[strspn(sig, " \t\r\n")]) return true;
    }
    return false;
}

/* bytes of the UTF-8 character at `s`, and its length in UTF-16 units (the offsets omp stores) */
static size_t char_units(const char *s, int64_t *units) {
    unsigned char c = (unsigned char)*s;
    size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    *units += n == 4 ? 2 : 1;
    return strnlen(s, n);
}

static int64_t units_of(const char *s) {
    int64_t u = 0;
    while (*s) s += char_units(s, &u);
    return u;
}

/* spacesTakenOut: the spaces `restored` lacks of `written`, the text it was restored from (RestoredMarkup) */
static json_t *spaces_taken_out(const char *written, const char *restored) {
    json_t *o = json_obj(), *offsets = json_arr();
    int64_t to = 0;
    while (*written) {
        int64_t from = 0;
        size_t n = char_units(written, &from);
        if (!strncmp(written, restored, n)) {
            restored += n;
            to += from;
        } else {
            json_push(offsets, json_int(to));
        }
        written += n;
    }
    json_set_int(o, "length", to);
    json_set(o, "offsets", offsets);
    return o;
}

/* writtenText of a signed turn's text block: as the model wrote it, or defused in full when it was rewritten since what it
 * copied was restored. True when that differs from the stored text. */
static bool written_text(json_t *block, const set_t *map, bool apply) {
    const json_t *rm = json_get_obj(block, "restoredMarkup");
    json_t *text = json_get(block, "text");
    if (!rm || !json_is_str(text)) return false;
    if (json_get_int(rm, "length", -1) != units_of(text->u.str.s)) return map_value(text, map, false, apply);
    const json_t *offsets = json_get_arr(rm, "offsets");
    if (!json_len(offsets)) return false;
    if (!apply) return true;
    sb_t out = SB_INIT;
    size_t k = 0;
    int64_t at = 0;
    for (const char *s = text->u.str.s;;) {
        for (; k < json_len(offsets) && (int64_t)json_at(offsets, k)->u.num.d <= at; k++) sb_append(&out, ZWSP);
        if (!*s) break;
        size_t n = char_units(s, &at);
        sb_appendn(&out, s, n);
        s += n;
    }
    json_set(block, "text", json_str_own(sb_detach(&out)));
    return true;
}

/* defuseMessage over `msg` in place (`apply`) or as a probe. The text of a turn signed for Anthropic Messages, replayed to
 * that API, stays as written: a host may bind the signature to it. */
static bool defuse_message(json_t *msg, const layer_t *L, const ai_model_t *target, const char *edit_tool, const strvec_t *refused,
                           bool apply) {
    const char *role = json_get_str(msg, "role");
    bool tool_result = str_eq(role, "toolResult");
    if (tool_result && in_list(refused, json_get_str(msg, "toolCallId"))) return false;
    const set_t *map = tool_result && edit_tool && str_eq(json_get_str(msg, "toolName"), edit_tool) ? &L->edit_results
                                                                                                   : &L->content;
    json_t *content = json_get(msg, "content");
    if (json_is_str(content)) return map_value(content, map, false, apply);
    bool signed_turn = str_eq(role, "assistant") && str_eq(target->api, "anthropic-messages") &&
                       str_eq(json_get_str(msg, "api"), target->api) && is_signed(msg);
    bool changed = false;
    json_t *b;
    json_arr_foreach(content, i, b) {
        const char *type = json_get_str(b, "type");
        bool c = false;
        if (str_eq(type, "text")) {
            c = signed_turn ? written_text(b, map, apply) : map_value(json_get(b, "text"), map, false, apply);
        } else if (str_eq(type, "toolCall")) {
            if (refused_call(b)) continue;
            const set_t *cm = edit_tool && str_eq(json_get_str(b, "name"), edit_tool) ? &L->edit_calls : map;
            c = map_value(json_get(b, "arguments"), cm, false, apply);
        } else if (str_eq(type, "thinking") && L->thinking) {
            c = map_value(json_get(b, "thinking"), map, false, apply);
        }
        if (c) {
            changed = true;
            if (!apply) return true;
        }
    }
    return changed;
}

struct md_wire {
    layer_t layer;
    const char *edit_tool;
    json_t *sys_view, *msg_view; /* borrowed items except the ones in `owned` */
    VEC(json_t *) owned;
    VEC(const json_t *) restored;
};

/* an array of borrowed items, with `replacement` at `i` (owned by the wire) */
static json_t *view_of(md_wire_t *w, json_t **view, const json_t *src, size_t i, json_t *replacement) {
    if (!*view) {
        *view = json_arr();
        for (size_t k = 0; k < src->u.arr.n; k++) json_push(*view, src->u.arr.items[k]);
    }
    (*view)->u.arr.items[i] = replacement;
    vec_push(&w->owned, replacement);
    return *view;
}

static void view_free(json_t *view) {
    if (!view) return;
    view->u.arr.n = 0; /* the items are borrowed or freed through `owned` */
    json_free(view);
}

md_wire_t *md_wire_defuse(const ai_model_t *m, const ai_context_t *in, ai_context_t *out) {
    *out = *in;
    if (in->markup_defused || !m || str_eq(m->api, "cursor-agent")) return NULL;
    layer_t L;
    if (!layer_for(m, in->edit_payload_tool != NULL, &L)) return NULL;
    md_wire_t *w = xcalloc(1, sizeof *w);
    w->layer = L;
    w->edit_tool = in->edit_payload_tool;
    out->markup_defused = true;
    if (json_is_arr(in->system_prompt)) {
        for (size_t i = 0; i < in->system_prompt->u.arr.n; i++) {
            const json_t *s = in->system_prompt->u.arr.items[i];
            char *r = json_is_str(s) ? pass(&L.instructions, s->u.str.s, false) : NULL;
            if (r) view_of(w, &w->sys_view, in->system_prompt, i, json_str_own(r));
        }
    }
    strvec_t refused = {0};
    json_t *msg, *b;
    json_arr_foreach(in->messages, i, msg) {
        if (!str_eq(json_get_str(msg, "role"), "assistant")) continue;
        json_arr_foreach(json_get_arr(msg, "content"), j, b) {
            if (str_eq(json_get_str(b, "type"), "toolCall") && refused_call(b) && json_get_str(b, "id"))
                strvec_push(&refused, json_get_str(b, "id"));
        }
    }
    json_arr_foreach(in->messages, i, msg) {
        if (!defuse_message(msg, &L, m, w->edit_tool, &refused, false)) continue;
        json_t *copy = json_clone(msg);
        defuse_message(copy, &L, m, w->edit_tool, &refused, true);
        view_of(w, &w->msg_view, in->messages, i, copy);
    }
    strvec_free(&refused);
    /* shown nothing defused, the model can copy nothing that needs restoring */
    if (!w->sys_view && !w->msg_view) {
        free(w);
        return NULL;
    }
    if (w->sys_view) out->system_prompt = w->sys_view;
    if (w->msg_view) out->messages = w->msg_view;
    return w;
}

void md_wire_restore_call(md_wire_t *w, json_t *tool_call) {
    if (!w || !tool_call) return;
    for (size_t i = 0; i < w->restored.n; i++)
        if (w->restored.v[i] == tool_call) return;
    vec_push(&w->restored, tool_call);
    const set_t *s = w->edit_tool && str_eq(json_get_str(tool_call, "name"), w->edit_tool) ? &w->layer.edit_calls
                                                                                           : &w->layer.content;
    map_value(json_get(tool_call, "arguments"), s, true, true);
}

void md_wire_restore_message(md_wire_t *w, json_t *message) {
    json_t *b;
    if (w) json_arr_foreach(json_get_arr(message, "content"), i, b) {
            if (str_eq(json_get_str(b, "type"), "toolCall")) md_wire_restore_call(w, b);
        }
}

void md_wire_free(md_wire_t *w) {
    if (!w) return;
    view_free(w->sys_view);
    view_free(w->msg_view);
    for (size_t i = 0; i < w->owned.n; i++) json_free(w->owned.v[i]);
    vec_free(&w->owned);
    vec_free(&w->restored);
    free(w);
}

void md_restore_reply_text(json_t *message, const ai_model_t *m, bool edit_payload) {
    layer_t L;
    if (!m || str_eq(m->api, "cursor-agent") || !layer_for(m, edit_payload, &L)) return;
    bool signed_turn = str_eq(m->api, "anthropic-messages") && is_signed(message);
    json_t *b;
    json_arr_foreach(json_get_arr(message, "content"), i, b) {
        const char *written = str_eq(json_get_str(b, "type"), "text") ? json_get_str(b, "text") : NULL;
        char *restored = written ? pass(&L.content, written, true) : NULL;
        if (!restored) continue;
        if (signed_turn) json_set(b, "restoredMarkup", spaces_taken_out(written, restored));
        json_set(b, "text", json_str_own(restored));
    }
}

char *md_restore_edit_payload(const char *text, const ai_model_t *m) {
    layer_t L;
    return layer_for(m, true, &L) ? pass(&L.edit_calls, text, true) : NULL;
}

static const set_t *named_set(const layer_t *L, const char *name) {
    if (str_eq(name, "instructions")) return &L->instructions;
    if (str_eq(name, "editResults")) return &L->edit_results;
    if (str_eq(name, "editCalls")) return &L->edit_calls;
    return &L->content;
}

char *md_defuse_text(const ai_model_t *m, bool edit_payload, const char *layer, const char *text) {
    layer_t L;
    return layer_for(m, edit_payload, &L) ? pass(named_set(&L, layer), text, false) : NULL;
}

char *md_restore_text(const ai_model_t *m, bool edit_payload, const char *layer, const char *text) {
    layer_t L;
    return layer_for(m, edit_payload, &L) ? pass(named_set(&L, layer), text, true) : NULL;
}
