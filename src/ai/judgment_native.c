/* judgment_native.c - native judgment APIs (port of omp packages/ai/src/judgment/{native,systemone}.ts): catalog
 * judge models whose API answers typed questions directly instead of through a chat transcript.
 *   typesafe              POST {baseUrl}/v1/systemone      {state, model, questions[, assets]}
 *   openrouter-decisions  POST {baseUrl}/decisions         same body, images as image_url parts in state
 *   openai-decisions      POST {baseUrl}/decisions         openai-decisions.ts: questions as an array, translated both ways
 *   workers-ai-systemone  POST {baseUrl with account}/{model}  {state, model: last segment, questions[, images]},
 *                         answers inside Cloudflare's {result, success, errors} envelope (or unwrapped, from a proxy
 *                         baseUrl without `<account>`)
 *   liquid-systemone      POST {baseUrl}/decisions/v1/systemone  {state, model, questions[, images: data URLs]}
 *   nace-systemone        POST {baseUrl}/v1/systemone      the liquid body, media data URLs in text described
 *   subq-systemone        POST {baseUrl without /v1}/v1/systemone  {state, model, questions[, images: {mediaType,
 *                         base64}]} (SubQ Snap)
 *   google-decisions      POST {baseUrl}/decisions         google-decisions.ts: `input`, positional `q<i>` questions,
 *                         x-goog-api-key */
#define _GNU_SOURCE
#include "judgment_native.h"

#include "net/http.h"

#include <ctype.h>
#include <strings.h>

#define JUDGE_TIMEOUT_MS 10000
#define JUDGE_ATTEMPTS 3

bool ai_is_judgment_api(const char *api) {
    return str_eq(api, "typesafe") || str_eq(api, "openrouter-decisions") || str_eq(api, "openai-decisions") ||
           str_eq(api, "workers-ai-systemone") || str_eq(api, "google-decisions") || str_eq(api, "liquid-systemone") ||
           str_eq(api, "nace-systemone") || str_eq(api, "subq-systemone") || str_eq(api, "ollama-systemone");
}

static bool mime_ch(char c) { return isalnum((unsigned char)c) || (c && strchr("!#$&^_.+-", c)); }
static bool b64url_ch(char c) { return isalnum((unsigned char)c) || c == '+' || c == '/' || c == '=' || c == '_' || c == '-'; }

/* MEDIA_DATA_URL at p: `data:((?:image|audio|video)/<subtype>|application/pdf)(?:;[^;,\s]*)*;base64,[A-Za-z0-9+/=_-]*`
 * (case-insensitive). Returns the end, with the type span in *t / *tn; NULL when no match starts at p. */
static const char *media_data_url_at(const char *p, const char **t, size_t *tn) {
    if (strncasecmp(p, "data:", 5) != 0) return NULL;
    const char *q = p + 5, *ty = q;
    if (!strncasecmp(q, "application/pdf", 15)) q += 15;
    else {
        size_t k = !strncasecmp(q, "image/", 6) || !strncasecmp(q, "audio/", 6) || !strncasecmp(q, "video/", 6) ? 6 : 0;
        if (!k || !isalnum((unsigned char)q[k])) return NULL;
        q += k;
        while (mime_ch(*q)) q++;
    }
    *t = ty;
    *tn = (size_t)(q - ty);
    /* (?:;[^;,\s]*)*;base64, : the parameter list must end in ;base64, (backtracking over the parameters) */
    const char *r = q;
    for (;;) {
        if (*r != ';') return NULL;
        if (!strncasecmp(r, ";base64,", 8)) {
            r += 8;
            while (b64url_ch(*r)) r++;
            return r;
        }
        r++;
        while (*r && *r != ';' && *r != ',' && !isspace((unsigned char)*r)) r++;
    }
}

/* describeMediaDataUrls: each media data URL in the strings (never the keys) becomes `[<type> base64 data URL]`;
 * Drex rejects any text holding one (422 `is media (image/png data URL)`). Owned clone. */
static json_t *describe_media_data_urls(const json_t *v) {
    if (json_is_str(v)) {
        const char *s = json_sv(v);
        if (!str_istr(s, "data:")) return json_clone(v);
        sb_t b = SB_INIT;
        for (const char *p = s; *p;) {
            const char *t;
            size_t tn;
            const char *e = media_data_url_at(p, &t, &tn);
            if (e) {
                sb_appendf(&b, "[%.*s base64 data URL]", (int)tn, t);
                p = e;
            } else {
                sb_putc(&b, *p++);
            }
        }
        return json_str_own(sb_detach(&b));
    }
    if (json_is_arr(v)) {
        json_t *out = json_arr(), *it;
        json_arr_foreach(v, i, it) json_push(out, describe_media_data_urls(it));
        return out;
    }
    if (json_is_obj(v)) {
        json_t *out = json_obj(), *it;
        const char *k;
        json_obj_foreach(v, i, k, it) json_set(out, k, describe_media_data_urls(it));
        return out;
    }
    return json_clone(v);
}

/* google-decisions.ts encodeQuestion: positional keys, noul criteria as {true,false}_description, choice nulls as "";
 * NULL with *err for a box question */
static json_t *gdecisions_question(const char *id, const json_t *q, char **err) {
    const char *type = json_get_str(q, "type");
    json_t *o = json_obj();
    json_set_str(o, "type", type ? type : "");
    if (json_get(q, "instructions")) json_set(o, "instructions", json_clone(json_get(q, "instructions")));
    const json_t *crit = json_get(q, "criteria");
    if (str_eq(type, "noul")) {
        const json_t *yes = json_get(crit, "true"), *no = json_get(crit, "false");
        if (yes || no) {
            json_t *c = json_obj();
            if (yes) json_set(c, "true_description", json_clone(yes));
            if (no) json_set(c, "false_description", json_clone(no));
            json_set(o, "criteria", c);
        }
    } else if (str_eq(type, "choice")) {
        json_t *c = json_obj(), *cv;
        const char *opt;
        json_obj_foreach(crit, i, opt, cv) json_set(c, opt, json_is_null(cv) || !cv ? json_str("") : json_clone(cv));
        json_set(o, "criteria", c);
    } else if (str_eq(type, "score")) {
        if (crit) json_set(o, "criteria", json_clone(crit));
    } else {
        *err = xasprintf("Gemini Decisions has no box question type (question \"%s\")", id);
        json_free(o);
        return NULL;
    }
    return o;
}

/* google-decisions.ts decode: answers read back by position into a System One shaped response, in place */
static void gdecisions_decode(json_t *resp, const json_t *questions) {
    const json_t *ans = json_get_obj(resp, "answers");
    json_t *out = json_obj();
    size_t idx = 0;
    const char *id;
    json_t *q;
    json_obj_foreach(questions, i, id, q) {
        char key[32];
        snprintf(key, sizeof key, "q%zu", idx++);
        const json_t *e = json_get_obj(ans, key);
        const char *ty = json_get_str(e, "type");
        json_t *a = NULL;
        if (str_eq(ty, "noul") && json_is_num(json_get(e, "noul"))) {
            a = json_obj();
            json_set_str(a, "type", "noul");
            json_set(a, "noul", json_clone(json_get(e, "noul")));
        } else if ((str_eq(ty, "choice") || str_eq(ty, "score")) && json_is_obj(json_get(e, "probabilities")) &&
                   json_is_num(json_get(e, "confidence")) &&
                   (str_eq(ty, "choice") ? json_is_str(json_get(e, "choice")) : json_is_num(json_get(e, "score")))) {
            bool numbers = true;
            json_t *pv;
            const char *pk;
            json_obj_foreach(json_get(e, "probabilities"), k, pk, pv) numbers = numbers && json_is_num(pv);
            if (numbers) {
                a = json_obj();
                json_set_str(a, "type", ty);
                json_set(a, ty, json_clone(json_get(e, ty)));
                json_set(a, "probabilities", json_clone(json_get(e, "probabilities")));
                json_set(a, "confidence", json_clone(json_get(e, "confidence")));
            }
        }
        if (a) json_set(out, id, a);
    }
    json_set(resp, "answers", out);
    const json_t *u = json_get_obj(resp, "usage");
    json_t *usage = json_obj();
    if (json_is_num(json_get(u, "total_input_tokens"))) json_set(usage, "input_tokens", json_clone(json_get(u, "total_input_tokens")));
    if (json_is_num(json_get(u, "total_output_tokens"))) json_set(usage, "output_tokens", json_clone(json_get(u, "total_output_tokens")));
    json_set(resp, "usage", usage);
    json_del(resp, "model");
}

static bool model_has_image_input(const ai_model_t *m) { return m->input_image; }

/* stateWithImages: arrays gain the items, objects under the first free __omp_judgment_images[_N] key, a string root
 * becomes [state, ...items] */
static json_t *state_with_images(const json_t *state, json_t *items) {
    json_t *out;
    if (json_is_arr(state)) {
        out = json_clone(state);
        json_t *it;
        json_arr_foreach(items, i, it) json_push(out, json_clone(it));
    } else if (json_is_obj(state)) {
        out = json_clone(state);
        char *key = xstrdup("__omp_judgment_images");
        for (int n = 1; json_get(out, key); n++) {
            free(key);
            key = xasprintf("__omp_judgment_images_%d", n);
        }
        json_set(out, key, json_clone(items));
        free(key);
    } else {
        out = json_arr();
        json_push(out, json_clone(state));
        json_t *it;
        json_arr_foreach(items, i, it) json_push(out, json_clone(it));
    }
    return out;
}

static char *data_url(const json_t *img) {
    return xasprintf("data:%s;base64,%s", json_get_str(img, "mimeType") ? json_get_str(img, "mimeType") : "image/png",
                     json_get_str(img, "data") ? json_get_str(img, "data") : "");
}

/* bifrostGatewayRoute (omp 461b73d3b0 / 154c464187): "<provider>/<model>" a Bifrost gateway reports serving the request
 * with in place of `sent` (routing headers that echo `sent`, a different model), else NULL. Owned. */
static char *bifrost_route(const http_headers_t *h, const char *sent) {
    const char *rq_model = http_headers_get(h, "x-bifrost-routing-info-requested-model");
    const char *prov = http_headers_get(h, "x-bifrost-routing-info-provider");
    const char *model = http_headers_get(h, "x-bifrost-routing-info-model");
    if (!rq_model || !*rq_model || !prov || !*prov || !model || !*model || !strcmp(model, rq_model)) return NULL;
    const char *rq_prov = http_headers_get(h, "x-bifrost-routing-info-requested-provider");
    char *echo = rq_prov && *rq_prov ? xasprintf("%s/%s", rq_prov, rq_model) : xstrdup(rq_model);
    bool same = str_eq(echo, sent);
    free(echo);
    return same ? xasprintf("%s/%s", prov, model) : NULL;
}

/* servedCatalogModel: the priced catalog model behind a route: the gateway-qualified id under the requested model's
 * provider, then under `bifrost`, then the plain upstream `<provider>/<model>`; NULL when none is priced */
static const ai_model_t *served_catalog_model(const ai_model_t *requested, const char *route) {
    const char *slash = strchr(route, '/');
    char *up_prov = slash ? xstrndup(route, (size_t)(slash - route)) : NULL;
    const ai_model_t *cands[3] = {catalog_find(requested->provider, route), catalog_find("bifrost", route),
                                  up_prov ? catalog_find(up_prov, slash + 1) : NULL};
    free(up_prov);
    for (int i = 0; i < 3; i++)
        if (cands[i] && (cands[i]->cost_input > 0 || cands[i]->cost_output > 0)) return cands[i];
    return NULL;
}

static double usage_num(const json_t *u, const char *k, double def) {
    json_t *v = json_get(u, k);
    return json_is_num(v) ? (v->is_int ? (double)v->u.num.i : v->u.num.d) : def;
}

/* judgment-bridge.ts: callers speak `bool`, the wires `noul` (owned copy) */
static json_t *wire_questions(const json_t *questions) {
    json_t *w = json_clone(questions);
    const char *id;
    json_t *q;
    json_obj_foreach(w, i, id, q) if (str_eq(json_get_str(q, "type"), "bool")) json_set_str(q, "type", "noul");
    return w;
}

/* needsQuestionKeys: an id outside /^[A-Za-z0-9_-]{1,64}$/ (which every OpenRouter decision model and Ollama Cloud take;
 * Gemini Decision rejects any other) makes the questions travel under their positions `q<i>` (omp 2aa9bec994) */
static bool needs_question_keys(const json_t *questions) {
    const char *id;
    json_t *q;
    json_obj_foreach(questions, i, id, q) {
        size_t n = strlen(id);
        bool ok = n >= 1 && n <= 64;
        for (const char *p = id; *p && ok; p++) ok = isalnum((unsigned char)*p) || *p == '_' || *p == '-';
        if (!ok) return true;
    }
    return false;
}

/* portableQuestions: `wire` (owned) re-keyed by position when an id is not portable */
static json_t *portable_questions(const json_t *questions, json_t *wire) {
    if (!needs_question_keys(questions)) return wire;
    json_t *keyed = json_obj();
    const char *id;
    json_t *q;
    json_obj_foreach(wire, i, id, q) {
        char k[24];
        snprintf(k, sizeof k, "q%zu", i);
        json_set(keyed, k, json_clone(q));
    }
    json_free(wire);
    return keyed;
}

/* openai-decisions.ts encodeQuestion; NULL with *err for a box question, which the route has no type for */
static json_t *decisions_question(const char *name, const json_t *q, char **err) {
    const char *type = json_get_str(q, "type");
    const char *instr = json_get_str(q, "instructions");
    const json_t *crit = json_get(q, "criteria");
    json_t *o = json_obj();
    if (str_eq(type, "noul")) {
        json_set_str(o, "type", "predicate");
        json_set_str(o, "name", name);
        const char *yes = json_get_str(crit, "true"), *no = json_get_str(crit, "false");
        sb_t b = SB_INIT;
        sb_append(&b, instr ? instr : "");
        if (json_is_obj(crit)) { /* openai-decisions-predicate.md */
            if (yes && *yes) sb_appendf(&b, "\n\nTrue means: %s", yes);
            if (no && *no) sb_appendf(&b, "\n\nFalse means: %s", no);
        }
        json_set(o, "instructions", json_str_own(sb_detach(&b)));
    } else if (str_eq(type, "choice")) {
        json_set_str(o, "type", "choice");
        json_set_str(o, "name", name);
        json_set_str(o, "instructions", instr ? instr : "");
        json_t *choices = json_arr();
        const char *value;
        json_t *d;
        json_obj_foreach(crit, i, value, d) {
            json_t *c = json_obj();
            json_set_str(c, "value", value);
            if (json_is_str(d)) json_set_str(c, "description", json_sv(d));
            json_push(choices, c);
        }
        json_set(o, "choices", choices);
    } else if (str_eq(type, "score")) {
        json_set_str(o, "type", "score");
        json_set_str(o, "name", name);
        json_set_str(o, "instructions", instr ? instr : "");
        json_t *levels = json_arr(), *l;
        json_arr_foreach(crit, i, l) {
            json_t *lv = json_obj();
            json_set_str(lv, "label", json_sv(l) ? json_sv(l) : "");
            json_push(levels, lv);
        }
        json_set(o, "levels", levels);
    } else {
        *err = xasprintf("OpenAI Decisions has no %s question type (question \"%s\")", type ? type : "?", name);
        json_free(o);
        return NULL;
    }
    return o;
}

/* openai-decisions.ts probabilityMap: `[{value, probability}]` keyed by the stringified value; NULL when malformed */
static json_t *decisions_probabilities(const json_t *v) {
    if (!json_is_arr(v)) return NULL;
    json_t *map = json_obj(), *e;
    json_arr_foreach(v, i, e) {
        const json_t *val = json_get(e, "value");
        if (!json_is_num(json_get(e, "probability")) || !val || json_is_null(val) || json_is_obj(val) || json_is_arr(val)) {
            json_free(map);
            return NULL;
        }
        char *key = json_is_str(val) ? xstrdup(json_sv(val)) : json_dump(val, 0);
        json_set(map, key, json_clone(json_get(e, "probability")));
        free(key);
    }
    return map;
}

/* openai-decisions.ts decode: the route's answers array as the System One answers object, in place. A refused or
 * malformed answer stays missing, which the caller reports for its question. */
static void decisions_decode(json_t *resp) {
    json_t *arr = json_get_arr(resp, "answers");
    json_t *answers = json_obj(), *e;
    json_arr_foreach(arr, i, e) {
        const char *name = json_get_str(e, "name"), *type = json_get_str(e, "type");
        if (!name) continue;
        json_t *a = NULL;
        if (str_eq(type, "predicate") && json_is_num(json_get(e, "probability"))) {
            a = json_obj();
            json_set_str(a, "type", "noul");
            json_set(a, "noul", json_clone(json_get(e, "probability")));
        } else if (str_eq(type, "choice") || str_eq(type, "score")) {
            json_t *p = decisions_probabilities(json_get(e, "probabilities"));
            const json_t *v = json_get(e, type);
            bool ok = p && json_is_num(json_get(e, "confidence")) && (str_eq(type, "choice") ? (json_is_str(v) || json_is_bool(v)) : json_is_num(v));
            if (ok) {
                a = json_obj();
                json_set_str(a, "type", type);
                if (str_eq(type, "choice")) json_set(a, "choice", json_is_str(v) ? json_clone(v) : json_str_own(json_dump(v, 0)));
                else json_set(a, "score", json_clone(v));
                json_set(a, "probabilities", p);
                json_set(a, "confidence", json_clone(json_get(e, "confidence")));
            } else {
                json_free(p);
            }
        }
        if (a) json_set(answers, name, a);
    }
    json_set(resp, "answers", answers);
}

/* OpenAIHttpError.parseEnvelope's code (the error envelope's `code`, else `type`) is upstream_credentials_exhausted */
static bool gateway_credentials_exhausted(const char *body) {
    json_t *j = body ? json_parse_str(body) : NULL;
    const json_t *e = json_get_obj(j, "error");
    const json_t *src = e ? e : j;
    const char *code = json_get_str(src, "code") ? json_get_str(src, "code") : json_get_str(src, "type");
    bool r = str_eq(code, "upstream_credentials_exhausted");
    json_free(j);
    return r;
}

json_t *ai_native_judge(const ai_model_t *m, const char *key, const json_t *state, const json_t *questions,
                        const json_t *images, volatile sig_atomic_t *cancel, double *cost, int64_t tokens[2], char **model_out, char **err) {
    json_t *wire_q = wire_questions(questions);
    *err = NULL;
    if (model_out) *model_out = NULL;
    const char *api = m->api;
    const char *wire_model = json_get_str(m->raw, "requestModelId") ? json_get_str(m->raw, "requestModelId") : m->id;
    char *label = xasprintf("%s/%s", m->provider, wire_model);
    char *base = xstrdup(m->base_url ? m->base_url : "");
    for (size_t n = strlen(base); n > 0 && base[n - 1] == '/';) base[--n] = 0;
    bool want_images = json_len(images) > 0;
    if (want_images && !model_has_image_input(m)) {
        *err = xasprintf("Native judgment backend %s does not support image inputs", label);
        json_free(wire_q);
        free(label);
        free(base);
        return NULL;
    }
    /* target + body */
    char *url = NULL, *token = NULL, *route = NULL; /* route: a Bifrost-reported served model */
    bool portable = false; /* the questions travel under their positions (portableQuestions) */
    json_t *body = json_obj();
    http_headers_t h = {0};
    if (json_is_obj(m->headers)) {
        const char *k;
        json_t *v;
        json_obj_foreach(m->headers, i, k, v) if (json_is_str(v)) http_headers_set(&h, k, json_sv(v));
    }
    if (str_eq(api, "workers-ai-systemone")) {
        char *tok = NULL, *acct = NULL, *gw = NULL;
        bool ok = ai_cloudflare_credential(key, &tok, &acct, &gw);
        free(gw);
        const char *a = acct ? acct : env_get("CLOUDFLARE_ACCOUNT_ID");
        char *at = a ? str_trim(a) : NULL;
        /* an account id is needed only for a baseUrl with the `<account>` placeholder; a proxy route without it takes
         * the key as is (omp 6c37390c77, bd1b08be0a) */
        if (!strstr(base, "<account>")) {
            url = xasprintf("%s/%s", base, wire_model);
            token = xstrdup(ok && tok ? tok : key);
        } else if (!at || !*at) {
            *err = xstrdup("Cloudflare account ID is required: log in to Cloudflare Workers AI again or set CLOUDFLARE_ACCOUNT_ID");
        } else {
            sb_t b = SB_INIT;
            const char *ph = strstr(base, "<account>");
            if (ph) {
                sb_appendn(&b, base, (size_t)(ph - base));
                sb_append(&b, at);
                sb_append(&b, ph + strlen("<account>"));
            } else {
                sb_append(&b, base);
            }
            sb_appendf(&b, "/%s", wire_model);
            url = sb_detach(&b);
            token = xstrdup(ok && tok ? tok : key);
        }
        free(at);
        free(tok);
        free(acct);
        json_set(body, "state", json_clone(state));
        const char *slash = strrchr(wire_model, '/');
        json_set_str(body, "model", slash ? slash + 1 : wire_model);
        json_set(body, "questions", json_clone(wire_q));
        if (want_images) {
            json_t *arr = json_arr(), *img;
            json_arr_foreach(images, i, img) {
                char *d = data_url(img);
                json_push_str(arr, d);
                free(d);
            }
            json_set(body, "images", arr);
        }
    } else if (str_eq(api, "openai-decisions")) {
        url = xasprintf("%s/decisions", base);
        token = xstrdup(key);
        char *st = json_is_str(state) ? xstrdup(json_sv(state)) : json_dump(state, 0);
        json_set_str(body, "model", wire_model);
        if (want_images) {
            json_t *in = json_arr(), *msg = json_obj(), *parts = json_arr(), *txt = json_obj(), *img;
            json_set_str(txt, "type", "input_text");
            json_set_str(txt, "text", st);
            json_push(parts, txt);
            json_arr_foreach(images, i, img) {
                json_t *p = json_obj();
                char *d = data_url(img);
                json_set_str(p, "type", "input_image");
                json_set_str(p, "image_url", d);
                free(d);
                const char *det = json_get_str(img, "detail");
                if (det) json_set_str(p, "detail", det);
                json_push(parts, p);
            }
            json_set_str(msg, "role", "user");
            json_set(msg, "content", parts);
            json_push(in, msg);
            json_set(body, "input", in);
        } else {
            json_set_str(body, "input", st);
        }
        free(st);
        json_t *qs = json_arr();
        const char *qn;
        json_t *qv;
        json_obj_foreach(wire_q, qi, qn, qv) {
            json_t *eq = decisions_question(qn, qv, err);
            if (!eq) break;
            json_push(qs, eq);
        }
        json_set(body, "questions", qs);
    } else if (str_eq(api, "google-decisions")) {
        /* Gemini Decisions: `input` text (JSON serialized) plus image blocks, positional question keys, the key in
         * x-goog-api-key */
        url = xasprintf("%s/decisions", base);
        token = xstrdup(key);
        char *st = json_is_str(state) ? xstrdup(json_sv(state)) : json_dump(state, 0);
        json_set_str(body, "model", wire_model);
        if (want_images) {
            json_t *in = json_arr(), *txt = json_obj(), *img;
            json_set_str(txt, "type", "text");
            json_set_str(txt, "text", st);
            json_push(in, txt);
            json_arr_foreach(images, i, img) {
                json_t *p = json_obj();
                json_set_str(p, "type", "image");
                json_set_str(p, "data", json_get_str(img, "data") ? json_get_str(img, "data") : "");
                json_set_str(p, "mime_type", json_get_str(img, "mimeType") ? json_get_str(img, "mimeType") : "image/png");
                json_push(in, p);
            }
            json_set(body, "input", in);
        } else {
            json_set_str(body, "input", st);
        }
        free(st);
        json_t *qs = json_obj();
        size_t qi = 0;
        const char *qn;
        json_t *qv;
        json_obj_foreach(wire_q, qx, qn, qv) {
            json_t *eq = gdecisions_question(qn, qv, err);
            if (!eq) break;
            char qk[32];
            snprintf(qk, sizeof qk, "q%zu", qi++);
            json_set(qs, qk, eq);
        }
        json_set(body, "questions", qs);
    } else if (str_eq(api, "liquid-systemone") || str_eq(api, "nace-systemone")) {
        /* Liquid AI `{base}/decisions/v1/systemone`, Nace Drex `{base}/v1/systemone`: the verbatim body plus a
         * top-level array of image data URLs; Drex also gets every media data URL in its text described */
        bool nace = str_eq(api, "nace-systemone");
        url = xasprintf(nace ? "%s/v1/systemone" : "%s/decisions/v1/systemone", base);
        token = xstrdup(key);
        json_set(body, "state", nace ? describe_media_data_urls(state) : json_clone(state));
        json_set_str(body, "model", wire_model);
        json_set(body, "questions", nace ? describe_media_data_urls(wire_q) : json_clone(wire_q));
        if (want_images) {
            json_t *arr = json_arr(), *img;
            json_arr_foreach(images, i, img) {
                char *d = data_url(img);
                json_push_str(arr, d);
                free(d);
            }
            json_set(body, "images", arr);
        }
    } else if (str_eq(api, "subq-systemone")) {
        /* subqSystemOneBaseUrl: a base URL override names the chat endpoint, which Snap rows inherit: post beside its
         * `/v1`, not under it */
        size_t bl = strlen(base);
        if (bl >= 3 && !strcmp(base + bl - 3, "/v1")) base[bl - 3] = 0;
        url = xasprintf("%s/v1/systemone", *base ? base : "https://api.subq.ai");
        token = xstrdup(key);
        json_set(body, "state", json_clone(state));
        json_set_str(body, "model", wire_model);
        json_set(body, "questions", json_clone(wire_q));
        if (want_images) {
            json_t *arr = json_arr(), *img;
            json_arr_foreach(images, i, img) {
                json_t *o = json_obj();
                char *mt = str_lower(json_get_str(img, "mimeType") ? json_get_str(img, "mimeType") : "");
                json_set_str(o, "mediaType", mt);
                free(mt);
                json_set_str(o, "base64", json_get_str(img, "data") ? json_get_str(img, "data") : "");
                json_push(arr, o);
            }
            json_set(body, "images", arr);
        }
    } else if (str_eq(api, "ollama-systemone")) {
        portable = needs_question_keys(questions);
        /* ollamaWire: System One at the server root's /v1 (a base naming the OpenAI `/v1` or native `/api` root drops
         * it), images as bare base64 (Ollama takes no data URLs) */
        if (str_ends(base, "/v1")) base[strlen(base) - 3] = 0;
        else if (str_ends(base, "/api")) base[strlen(base) - 4] = 0;
        url = xasprintf("%s/v1/systemone", base);
        token = xstrdup(key);
        json_set(body, "state", json_clone(state));
        json_set_str(body, "model", wire_model);
        json_set(body, "questions", portable_questions(questions, json_clone(wire_q)));
        if (want_images) {
            json_t *arr = json_arr(), *img;
            json_arr_foreach(images, i, img) json_push_str(arr, json_get_str(img, "data") ? json_get_str(img, "data") : "");
            json_set(body, "images", arr);
        }
    } else if (str_eq(api, "openrouter-decisions")) {
        url = xasprintf("%s/decisions", base);
        token = xstrdup(key);
        /* images follow the state as parts of an array, the one placement every model reads (Gemini Decision rejects
         * parts nested in an object) */
        json_t *st = !want_images || json_is_arr(state) ? json_clone(state) : json_arr(), *img;
        if (want_images && !json_is_arr(state)) json_push(st, json_clone(state));
        json_arr_foreach(images, i, img) {
            json_t *p = json_obj(), *iu = json_obj();
            char *d = data_url(img);
            json_set_str(iu, "url", d);
            free(d);
            const char *det = json_get_str(img, "detail");
            if (det) json_set_str(iu, "detail", str_eq(det, "original") ? "auto" : det);
            json_set_str(p, "type", "image_url");
            json_set(p, "image_url", iu);
            json_push(st, p);
        }
        json_set(body, "state", st);
        json_set_str(body, "model", wire_model);
        portable = needs_question_keys(questions);
        json_set(body, "questions", portable_questions(questions, json_clone(wire_q)));
    } else {
        url = xasprintf("%s/v1/systemone", base);
        token = xstrdup(key);
        json_t *assets = want_images ? json_obj() : NULL, *refs = json_arr(), *img;
        json_arr_foreach(images, i, img) {
            char *ref = uuid_v4();
            json_t *a = json_obj();
            const char *mt = json_get_str(img, "mimeType");
            json_set_str(a, "type", "image");
            json_set_str(a, "format", mt && !strcasecmp(mt, "image/png") ? "png" : "jpeg");
            json_set_str(a, "data_base64", json_get_str(img, "data") ? json_get_str(img, "data") : "");
            json_set(assets, ref, a);
            json_push_str(refs, ref);
            free(ref);
        }
        json_set(body, "state", want_images ? state_with_images(state, refs) : json_clone(state));
        json_free(refs);
        json_set_str(body, "model", wire_model);
        json_set(body, "questions", json_clone(wire_q));
        if (assets) {
            json_set(body, "assets", assets);
            http_headers_set(&h, "TypeSafe-Danger-Zone-Images", "true");
        }
    }
    if (str_eq(api, "openrouter-decisions")) {
        /* openRouterDecisionsBody: the configured compat in the chat vocabulary, merged over the encoded body */
        const json_t *cfg = json_get_obj(m->raw, "compatConfig");
        const json_t *routing = json_get(cfg, "openRouterRouting");
        if (json_is_obj(routing)) json_set(body, "provider", json_clone(routing));
        const json_t *extra = json_get_obj(cfg, "extraBody");
        const char *ek;
        json_t *ev;
        json_obj_foreach(extra, xi, ek, ev) json_set(body, ek, json_clone(ev));
    }
    json_t *answers = NULL;
    if (!*err) {
        if (str_eq(api, "google-decisions")) {
            http_headers_set(&h, "x-goog-api-key", token ? token : "");
        } else {
            char *auth = xasprintf("Bearer %s", token ? token : "");
            http_headers_set(&h, "Authorization", auth);
            free(auth);
        }
        http_headers_set(&h, "Accept", "application/json");
        http_headers_set(&h, "Content-Type", "application/json");
        if (!http_headers_get(&h, "User-Agent")) http_headers_set(&h, "User-Agent", OMC_NAME "/" OMC_VERSION);
        char *payload = json_dump(body, 0);
        char *u = ai_rewrite_url(url);
        json_t *resp = NULL;
        for (int attempt = 0; attempt < JUDGE_ATTEMPTS && !*err && !resp; attempt++) {
            if (cancel && *cancel) {
                *err = xstrdup("judgment aborted");
                break;
            }
            http_req_t req = {.method = "POST", .url = u, .headers = &h, .body = payload, .body_len = strlen(payload),
                              .timeout_ms = JUDGE_TIMEOUT_MS, .cancel = cancel};
            http_resp_t r;
            int rc = http_request(&req, &r);
            bool last = attempt + 1 >= JUDGE_ATTEMPTS;
            if (rc != 0) {
                if (last || (cancel && *cancel)) *err = xasprintf("%s request failed: %s", label, r.error ? r.error : "network error");
            } else if (r.status >= 200 && r.status < 300) {
                resp = json_parse_str(r.body ? r.body : "");
                if (!resp) *err = xasprintf("%s returned a malformed judgment response", label);
                free(route);
                route = bifrost_route(&r.headers, wire_model);
            } else {
                /* isGatewayCredentialsExhausted: a gateway's 502 upstream_credentials_exhausted (every upstream key
                 * for the provider and model failed) cannot succeed until the gateway's keys change */
                bool transient = (r.status == 408 || r.status == 429 || r.status >= 500) &&
                                 !(r.status == 502 && gateway_credentials_exhausted(r.body));
                if (!transient || last) *err = xasprintf("%s API error (%d): %s", label, r.status, r.body ? r.body : "");
            }
            http_resp_free(&r);
            if (!resp && !*err) sleep_ms(MIN(500LL << attempt, 5000));
        }
        free(u);
        free(payload);
        if (resp) {
            if (str_eq(api, "openai-decisions") && json_get_arr(resp, "answers")) decisions_decode(resp);
            if (str_eq(api, "google-decisions") && json_get_obj(resp, "answers")) gdecisions_decode(resp, wire_q);
            /* Cloudflare's {result, success, errors} envelope, or the unwrapped System One body a proxy returns */
            const json_t *res = resp;
            if (str_eq(api, "workers-ai-systemone") && json_get_obj(json_get_obj(resp, "result"), "answers")) res = json_get(resp, "result");
            const json_t *ans = json_get_obj(res, "answers");
            const json_t *usage = json_get_obj(res, "usage");
            double in = usage_num(usage, "input_tokens", 0), out = usage_num(usage, "output_tokens", 0);
            double c = usage_num(usage, "cost", -1);
            /* an unbilled answer a gateway served with another model is priced at that model's rates */
            const ai_model_t *served = route ? served_catalog_model(m, route) : NULL;
            double priced = c >= 0 ? c : in * (served ? served : m)->cost_input / 1e6;
            if (!json_is_obj(res) || !ans) {
                *err = xasprintf("%s returned a malformed judgment response", label);
            } else {
                answers = json_obj();
                const char *qid;
                json_t *q;
                json_obj_foreach(questions, i, qid, q) {
                    const char *type = json_get_str(q, "type");
                    bool is_bool = str_eq(type, "bool");
                    char pk[24];
                    snprintf(pk, sizeof pk, "q%zu", i);
                    json_t *a = json_get(ans, portable ? pk : qid); /* decodePortable: back under the caller's ids */
                    if (json_is_obj(a) && str_eq(json_get_str(a, "type"), "refusal")) { /* OpenRouter's declined question */
                        *err = xasprintf("%s refused to answer question \"%s\"", label, qid);
                        break;
                    }
                    if (!json_is_obj(a) || !str_eq(json_get_str(a, "type"), is_bool ? "noul" : type)) {
                        *err = xasprintf("%s response is missing a \"%s\" answer for question \"%s\"", label, type ? type : "?", qid);
                        break;
                    }
                    /* wires forward `noul` verbatim; a value outside [0, 1] must not be taken as an answer (omp 994c6e4f55) */
                    const json_t *nv = json_get(a, "noul");
                    if (str_eq(json_get_str(a, "type"), "noul") && !(json_is_num(nv) && nv->u.num.d >= 0 && nv->u.num.d <= 1)) {
                        char *v = !nv ? xstrdup("undefined") : json_is_str(nv) ? xstrdup(json_sv(nv)) : json_dump(nv, 0);
                        *err = xasprintf("%s response has an out-of-range \"noul\" answer for question \"%s\": %s", label, qid, v);
                        free(v);
                        break;
                    }
                    json_t *ac = json_clone(a);
                    if (is_bool) {
                        json_set_str(ac, "type", "bool");
                        json_set(ac, "bool", json_clone(json_get(a, "noul")));
                        json_del(ac, "noul");
                    }
                    json_set(answers, qid, ac);
                }
                if (*err) {
                    json_free(answers);
                    answers = NULL;
                    /* a rejected response was still billed: its usage is reported with the failure */
                    if (cost && (in + out > 0 || c > 0)) *cost += priced;
                } else {
                    if (cost) *cost += priced;
                    if (tokens) {
                        tokens[0] = (int64_t)in;
                        tokens[1] = (int64_t)out;
                    }
                    if (model_out) {
                        const char *rm = json_get_str(res, "model");
                        *model_out = xasprintf("%s/%s", m->provider, rm ? rm : wire_model);
                    }
                }
            }
            json_free(resp);
        }
    }
    http_headers_free(&h);
    json_free(body);
    json_free(wire_q);
    free(route);
    free(url);
    free(token);
    free(label);
    free(base);
    return answers;
}
