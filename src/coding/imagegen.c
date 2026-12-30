/* imagegen.c - generating and editing images for eval's `media.image` (port of tools/media-image.ts and the ai/images
 * transports omc has: openai-images (OpenAI / xAI), openrouter-images, google-generative-ai, and the hosted Responses
 * image tool, openai-responses and openai-codex-responses). The candidates are the `image` role chain: explicit entries,
 * the session model's imageModel and the session model itself when it carries the hosted tool, then the role defaults. */
#include "coding/imagegen.h"

#include "config/auth.h"
#include "config/model_resolver.h"
#include "config/settings.h"
#include "core/fs.h"
#include "img/img.h"
#include "net/http.h"
#include "ai/provider_openai.h"
#include "prompt/template.h"
#include "tools/tools.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>

/* MAX_FAILURE_REASON_CHARS: one provider failure as the exhausted-chain error quotes it: whitespace collapsed, cut to 300
 * UTF-16 units (pi-utils truncate, `…`), its closing period dropped (the list adds its own). A gateway's HTML error page
 * must not reach the model whole. */
static char *failure_reason(const char *msg) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = msg ? msg : ""; *p; p++) {
        if (isspace((unsigned char)*p)) sp = true;
        else {
            if (sp && b.len) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *p);
        }
    }
    char *t = sb_detach(&b);
    size_t units = 0, cut = 0, n = strlen(t);
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)t[i];
        size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        size_t u = len == 4 ? 2 : 1;
        if (units + u <= 299) cut = i + len;
        units += u;
        i += len;
    }
    if (units > 300) {
        t[cut] = 0;
        char *x = xasprintf("%s…", t);
        free(t);
        t = x;
    }
    size_t l = strlen(t);
    if (l && t[l - 1] == '.') t[l - 1] = 0;
    return t;
}

#define IMAGE_TIMEOUT_MS (3 * 60 * 1000)
#define MAX_IMAGE_SIZE (35 * 1024 * 1024)
#define XAI_MAX_EDIT_IMAGES 3

typedef struct {
    char *data, *mime, *size, *quality; /* owned */
} gen_image_t;

typedef struct {
    gen_image_t *v;
    size_t n, cap;
    char *text;  /* owned or NULL */
    char *model; /* the model that ran (owned or NULL) */
    int64_t input_tokens, output_tokens;
    double cost;
} gen_result_t;

static void gen_result_free(gen_result_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].data), free(r->v[i].mime), free(r->v[i].size), free(r->v[i].quality);
    free(r->v);
    free(r->text);
    free(r->model);
    memset(r, 0, sizeof *r);
}

/* ---------- prompt / inputs ---------- */

static void strip_trailing_punct(sb_t *b, const char *s) {
    size_t n = strlen(s);
    while (n && strchr(".!,;:", s[n - 1])) n--;
    sb_appendn(b, s, n);
}

/* assemblePrompt */
static char *assemble_prompt(const json_t *args) {
    sb_t subj = SB_INIT;
    sb_append(&subj, json_get_str(args, "subject") ? json_get_str(args, "subject") : "");
    if (json_get_str(args, "action")) sb_appendf(&subj, ", %s", json_get_str(args, "action"));
    if (json_get_str(args, "scene")) sb_appendf(&subj, ", %s", json_get_str(args, "scene"));
    const char *parts[4] = {sb_cstr(&subj), json_get_str(args, "composition"), json_get_str(args, "lighting"),
                            json_get_str(args, "style")};
    sb_t b = SB_INIT;
    bool first = true;
    for (size_t i = 0; i < 4; i++) {
        if (i && !parts[i]) continue;
        if (!first) sb_append(&b, ". ");
        strip_trailing_punct(&b, parts[i]);
        first = false;
    }
    sb_putc(&b, '.');
    if (json_get_str(args, "text") && *json_get_str(args, "text")) sb_appendf(&b, "\n\nText: %s", json_get_str(args, "text"));
    const json_t *ch = json_get_arr(args, "changes"), *c;
    if (json_len(ch)) {
        sb_append(&b, "\n\nChanges:");
        json_arr_foreach(ch, i, c) sb_appendf(&b, "\n- %s", json_sv(c) ? json_sv(c) : "");
    }
    sb_free(&subj);
    return sb_detach(&b);
}

/* {data, mimeType} (owned json) of image bytes, or NULL + *err (owned) */
static json_t *image_input(const void *raw, size_t n, const char *name, char **err) {
    img_meta_t meta;
    if (!img_sniff(raw, n, &meta) || !img_fmt_mime(meta.fmt)) {
        *err = xasprintf("Unsupported image type: %s", name);
        return NULL;
    }
    json_t *r = json_obj();
    json_set(r, "data", json_str_own(base64_encode(raw, n)));
    json_set_str(r, "mimeType", img_fmt_mime(meta.fmt));
    return r;
}

/* fetchImageFromUrl */
static json_t *fetch_input(const char *url, volatile sig_atomic_t *cancel, char **err) {
    http_req_t rq = {.method = "GET", .url = url, .timeout_ms = IMAGE_TIMEOUT_MS, .max_body = MAX_IMAGE_SIZE + 1, .cancel = cancel};
    http_resp_t rs = {0};
    json_t *r = NULL;
    if (http_request(&rq, &rs) != 0 || rs.error) *err = xasprintf("Could not fetch image %s: %s", url, rs.error ? rs.error : "request failed");
    else if (rs.status < 200 || rs.status >= 300) *err = xasprintf("Could not fetch image %s: HTTP %d", url, rs.status);
    else if (rs.body_len > MAX_IMAGE_SIZE) *err = xasprintf("Image URL too large: %s", url);
    else r = image_input(rs.body, rs.body_len, url, err);
    http_resp_free(&rs);
    return r;
}

/* loadImageFromPath */
static json_t *load_input(tool_env_t *env, const char *path, char **err) {
    char *abs = tool_resolve_path(env, path);
    struct stat st;
    json_t *r = NULL;
    if (stat(abs, &st) != 0) *err = xasprintf("Image file not found: %s", path);
    else if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
        *err = xasprintf("Cannot load '%s': it is a %s, not a regular file or directory.", path,
                         S_ISFIFO(st.st_mode) ? "FIFO" : S_ISSOCK(st.st_mode) ? "socket" : S_ISCHR(st.st_mode) ? "character device" : "block device");
    else if (st.st_size > MAX_IMAGE_SIZE) *err = xasprintf("Image file too large: %s", path);
    else {
        size_t n = 0;
        char *raw = fs_read_limit(abs, MAX_IMAGE_SIZE + 1, &n, NULL);
        if (!raw) *err = xasprintf("Image file not found: %s", path);
        else if (n > MAX_IMAGE_SIZE) *err = xasprintf("Image file too large: %s", path);
        else r = image_input(raw, n, path, err);
        free(raw);
    }
    free(abs);
    return r;
}

/* resolveInputImage ({path} | {url} | {data, mime_type?}): {data, mimeType} (owned json) or NULL + *err */
static json_t *resolve_input(tool_env_t *env, const json_t *in, volatile sig_atomic_t *cancel, char **err) {
    const char *path = json_get_str(in, "path"), *data = json_get_str(in, "data"), *url = json_get_str(in, "url");
    if (!url && path && (!strncasecmp(path, "http://", 7) || !strncasecmp(path, "https://", 8))) url = path;
    if (url) return fetch_input(url, cancel, err);
    if (path && *path) return load_input(env, path, err);
    if (!data || !*data) {
        *err = xstrdup("images entries must include either path or data.");
        return NULL;
    }
    char *t = str_trim(data), *payload = t, *dmime = NULL;
    if (str_starts(t, "data:")) { /* ^data:([^;]+);base64,(.+)$ */
        const char *semi = strchr(t + 5, ';');
        if (semi && semi > t + 5 && str_starts(semi, ";base64,") && semi[8]) {
            dmime = xstrndup(t + 5, (size_t)(semi - t - 5));
            payload = (char *)semi + 8;
        }
    }
    json_t *r = NULL;
    const char *m = dmime ? dmime : json_get_str(in, "mime_type");
    if (!m || !*m) *err = xstrdup("mime_type is required when providing raw base64 data.");
    else if (!*payload) *err = xstrdup("Image data is empty.");
    else {
        r = json_obj();
        json_set_str(r, "data", payload);
        json_set_str(r, "mimeType", m);
    }
    free(dmime);
    free(t);
    return r;
}

/* ---------- transports ---------- */

/* errorMessage: detail / error.message of a JSON body, else the raw text */
static char *error_message(const char *body) {
    json_t *j = json_parse(body ? body : "", body ? strlen(body) : 0, NULL);
    const char *d = json_get_str(j, "detail");
    if (!d) d = json_get_str(json_get_obj(j, "error"), "message");
    char *r = xstrdup(d ? d : body ? body : "");
    json_free(j);
    return r;
}

static void model_headers(const ai_model_t *m, http_headers_t *h) {
    const char *k;
    json_t *v;
    json_obj_foreach(m->headers, i, k, v) if (json_sv(v)) http_headers_set(h, k, json_sv(v));
}

static char *base_url(const ai_model_t *m, char **err) {
    if (!m->base_url || !*m->base_url) {
        *err = xasprintf("Image model %s/%s has no base URL", m->provider, m->id);
        return NULL;
    }
    char *u = xstrdup(m->base_url);
    size_t n = strlen(u);
    while (n && u[n - 1] == '/') u[--n] = 0;
    return u;
}

/* one generation request (ImageGenerationRequest) */
typedef struct {
    char *prompt;       /* owned */
    json_t *inputs;     /* owned [{data, mimeType}] */
    const char *aspect, *size;
    int count;
    const char *session_id;
    volatile sig_atomic_t *cancel;
} gen_req_t;

/* one POST; returns the parsed JSON body, or NULL with *err (*http_status > 0 for a provider HTTP error) */
static json_t *post(const ai_model_t *m, const char *url, const char *key, const char *ctype, const char *body, size_t len,
                    bool google, volatile sig_atomic_t *cancel, int *http_status, char **err) {
    http_headers_t h = {0};
    model_headers(m, &h);
    if (google) {
        http_headers_set(&h, "Content-Type", "application/json");
        http_headers_set(&h, "x-goog-api-key", key);
    } else {
        char *auth = xasprintf("Bearer %s", key);
        http_headers_set(&h, "Authorization", auth);
        free(auth);
        if (ctype) http_headers_set(&h, "Content-Type", ctype);
        http_headers_set(&h, "User-Agent", OMC_NAME "/" OMC_VERSION);
    }
    http_req_t rq = {.method = "POST", .url = url, .headers = &h, .body = body, .body_len = len, .timeout_ms = IMAGE_TIMEOUT_MS,
                     .cancel = cancel};
    http_resp_t rs = {0};
    json_t *out = NULL;
    *http_status = 0;
    if (http_request(&rq, &rs) != 0 || rs.error) {
        *err = xstrdup(rs.error ? rs.error : "image request failed");
    } else if (rs.status < 200 || rs.status >= 300) {
        char *msg = error_message(rs.body);
        *err = xasprintf("%s/%s image request failed (%d): %s", m->provider, m->id, rs.status, msg);
        free(msg);
        *http_status = rs.status;
    } else {
        out = json_parse(rs.body ? rs.body : "", rs.body_len, NULL);
        if (!out) *err = xstrdup(google ? "Gemini image API returned malformed JSON" : "Image API returned malformed JSON");
    }
    http_resp_free(&rs);
    http_headers_free(&h);
    return out;
}

static void push_image(gen_result_t *r, const char *data, const char *mime) {
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 4;
        r->v = xrealloc(r->v, r->cap * sizeof(*r->v));
    }
    r->v[r->n++] = (gen_image_t){xstrdup(data), xstrdup(mime), NULL, NULL};
}

static char *sniff_b64(const char *b64, const char *fallback) {
    char head[65];
    snprintf(head, sizeof head, "%s", b64);
    size_t n = 0;
    unsigned char *raw = base64_decode(head, strlen(head) & ~(size_t)3, &n);
    img_meta_t meta;
    const char *mime = raw && img_sniff(raw, n, &meta) ? img_fmt_mime(meta.fmt) : NULL;
    free(raw);
    return xstrdup(mime ? mime : fallback);
}

/* decodeImageResponse: {data: [{b64_json|url, media_type?}], usage?} */
static int decode_images(json_t *v, gen_result_t *r, int *http_status, char **err) {
    if (!json_is_obj(v)) {
        *err = xstrdup("Image API returned a malformed response");
        return -1;
    }
    const json_t *data = json_get(v, "data"), *it;
    if (!json_is_arr(data)) {
        *err = xstrdup("Image API response is missing data");
        return -1;
    }
    json_arr_foreach(data, i, it) {
        const char *b64 = json_get_str(it, "b64_json"), *url = json_get_str(it, "url");
        if (b64 && *b64) {
            const char *mt = json_get_str(it, "media_type"); /* OpenRouter; xAI names it `mime_type` */
            if (!mt) mt = json_get_str(it, "mime_type");
            char *mime = mt ? xstrdup(mt) : sniff_b64(b64, "image/png");
            push_image(r, b64, mime);
            free(mime);
        } else if (url && *url) { /* imageFromUrl */
            http_resp_t rs = {0};
            if (http_get(url, NULL, IMAGE_TIMEOUT_MS, &rs) != 0 || rs.error) {
                *err = xstrdup(rs.error ? rs.error : "Image download failed");
                http_resp_free(&rs);
                return -1;
            }
            if (rs.status < 200 || rs.status >= 300) {
                *err = xasprintf("Image download failed (%d): %s", rs.status, rs.body ? rs.body : "");
                *http_status = rs.status;
                http_resp_free(&rs);
                return -1;
            }
            const char *ct = http_headers_get(&rs.headers, "content-type");
            char *mime = ct ? xstrndup(ct, strcspn(ct, ";")) : NULL;
            if (!mime || !str_starts(mime, "image/")) {
                *err = xasprintf("Image URL returned unsupported content type: %s", mime ? mime : "missing");
                free(mime);
                http_resp_free(&rs);
                return -1;
            }
            char *b = base64_encode(rs.body, rs.body_len);
            push_image(r, b, mime);
            free(b), free(mime);
            http_resp_free(&rs);
        }
    }
    const json_t *u = json_get_obj(v, "usage");
    r->input_tokens = json_get_int(u, "input_tokens", 0) ? json_get_int(u, "input_tokens", 0) : json_get_int(u, "prompt_tokens", 0);
    r->output_tokens =
        json_get_int(u, "output_tokens", 0) ? json_get_int(u, "output_tokens", 0) : json_get_int(u, "completion_tokens", 0);
    r->cost = json_get_num(u, "cost", 0);
    return 0;
}

/* atRequestedSize: providers treat the size as a hint, so a different one is resampled to the requested WIDTHxHEIGHT
 * (JPEG stays JPEG at quality 92, anything else becomes PNG); the image then reports the requested size. Owned "WxH -> requested"
 * when it was resampled, else NULL */
static char *at_requested_size(gen_image_t *gi, const char *requested) {
    char *resampled = NULL;
    int w = 0, h = 0;
    if (sscanf(requested, "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0) return NULL;
    size_t n = 0;
    unsigned char *bytes = base64_decode(gi->data, strlen(gi->data), &n);
    img_t im = {0};
    char *err = NULL;
    if (bytes && img_decode(bytes, n, &im, NULL, &err) == 0) {
        if (im.w != w || im.h != h) {
            img_t rs = {0};
            if (img_resize(&im, w, h, &rs) == 0) {
                bool jpeg = str_eq(gi->mime, "image/jpeg");
                size_t len = 0;
                uint8_t *enc = jpeg ? img_jpeg_encode(&rs, 92, &len) : img_png_encode(&rs, 6, &len);
                if (enc) {
                    free(gi->data);
                    gi->data = base64_encode(enc, len);
                    free(gi->mime);
                    gi->mime = xstrdup(jpeg ? "image/jpeg" : "image/png");
                    free(enc);
                    resampled = xasprintf("%dx%d -> %s", im.w, im.h, requested);
                }
                img_free(&rs);
            }
        }
        img_free(&im);
        free(gi->size);
        gi->size = xstrdup(requested);
    }
    free(err);
    free(bytes);
    return resampled;
}

/* resolveOpenAIImageSize */
static const char *openai_size(const char *aspect, const char *size) {
    if (size) return size;
    if (!aspect) return NULL;
    if (!strcmp(aspect, "1:1")) return "1024x1024";
    if (!strcmp(aspect, "2:3") || !strcmp(aspect, "3:4") || !strcmp(aspect, "9:16")) return "1024x1536";
    if (!strcmp(aspect, "3:2") || !strcmp(aspect, "4:3") || !strcmp(aspect, "16:9")) return "1536x1024";
    return NULL;
}

static char *data_url(const json_t *img) {
    return xasprintf("data:%s;base64,%s", json_get_str(img, "mimeType"), json_get_str(img, "data"));
}

static bool is_gpt_image(const ai_model_t *m) {
    const json_t *id = json_get_obj(m->raw, "identity");
    if (id) return str_eq(json_get_str(id, "family"), "gpt-image");
    return str_starts(m->id, "gpt-image");
}

static const char *wire_id(const ai_model_t *m) {
    const char *r = json_get_str(m->raw, "requestModelId");
    return r ? r : m->id;
}

static int gen_openai(const ai_model_t *m, const char *key, const gen_req_t *q, gen_result_t *r, int *st, char **err) {
    const char *prompt = q->prompt, *aspect = q->aspect, *size_in = q->size;
    const json_t *inputs = q->inputs;
    const char *size = openai_size(aspect, size_in);
    bool gpt = is_gpt_image(m);
    bool xai = str_eq(m->provider, "xai") || str_eq(m->provider, "xai-oauth");
    json_t *gen = json_obj();
    json_set_str(gen, "model", wire_id(m));
    json_set_str(gen, "prompt", prompt);
    if (xai) {
        json_set_str(gen, "aspect_ratio", aspect ? aspect : "1:1");
        json_set_str(gen, "resolution", !size_in || !strcmp(size_in, "1024x1024") ? "1k" : "2k");
        json_set_int(gen, "n", q->count);
        if (!gpt) json_set_str(gen, "response_format", "b64_json");
    } else {
        json_set_int(gen, "n", q->count);
        if (!gpt) json_set_str(gen, "response_format", "b64_json");
        if (size) json_set_str(gen, "size", size);
    }
    /* provider-specific body params (e.g. `watermark: false` for SenseNova) ride the same `compat.extraBody` knob chat
     * transports honor (omp d820e9f73b) */
    const json_t *extra = model_compat_get(m, "extraBody");
    const char *ek;
    json_t *ev;
    json_obj_foreach(extra, ei, ek, ev) json_set(gen, ek, json_clone(ev));
    size_t ninputs = json_len(inputs);
    if (xai && ninputs > XAI_MAX_EDIT_IMAGES) {
        *err = xasprintf("%s image edits accept up to %d reference images; got %zu", m->provider, XAI_MAX_EDIT_IMAGES, ninputs);
        json_free(gen);
        return -1;
    }
    char *base = base_url(m, err);
    if (!base) {
        json_free(gen);
        return -1;
    }
    json_t *resp = NULL;
    if (!ninputs) {
        char *url = xasprintf("%s/images/generations", base);
        char *body = json_dump(gen, 0);
        resp = post(m, url, key, "application/json", body, strlen(body), false, q->cancel, st, err);
        free(body), free(url);
    } else {
        json_t *edit = json_clone(gen);
        json_t *refs = json_arr(), *img;
        json_arr_foreach(inputs, i, img) {
            json_t *ref = json_obj();
            /* OpenAI-compatible JSON edits take images[].image_url (omp 86518ca29a); xAI typed references */
            if (!xai) {
                json_set(ref, "image_url", json_str_own(data_url(img)));
            } else {
                json_set_str(ref, "type", "image_url");
                json_set(ref, "url", json_str_own(data_url(img)));
            }
            json_push(refs, ref);
        }
        if (!xai) json_set(edit, "images", refs);
        else if (json_len(refs) == 1) {
            json_set(edit, "image", json_clone(json_at(refs, 0)));
            json_free(refs);
        } else json_set(edit, "images", refs);
        char *url = xasprintf("%s/images/edits", base);
        if (str_eq(m->provider, "openai")) { /* multipart edit with raw bytes */
            char boundary[48];
            char *sf = snowflake_next();
            snprintf(boundary, sizeof boundary, "----omcformdata%s", sf);
            free(sf);
            sb_t b = SB_INIT;
            json_t *fields = json_obj();
            json_set_str(fields, "model", wire_id(m));
            json_set_str(fields, "prompt", prompt);
            json_set(fields, "n", json_str_own(xasprintf("%d", q->count)));
            if (!gpt) json_set_str(fields, "response_format", "b64_json");
            if (size) json_set_str(fields, "size", size);
            /* multipart carries scalars only; nested values stay on the JSON routes */
            json_obj_foreach(extra, ei, ek, ev) {
                if (json_is_str(ev)) json_set_str(fields, ek, json_sv(ev));
                else if (json_is_num(ev) || json_is_bool(ev)) json_set(fields, ek, json_str_own(json_dump_js(ev)));
            }
            json_t *fv;
            const char *fk;
            json_obj_foreach(fields, fi, fk, fv)
                sb_appendf(&b, "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n", boundary, fk, json_sv(fv));
            json_free(fields);
            /* a repeated scalar `image` is rejected as duplicate_parameter: several inputs use `image[]` */
            const char *field = json_len(inputs) == 1 ? "image" : "image[]";
            json_arr_foreach(inputs, i, img) {
                size_t n = 0;
                const char *d = json_get_str(img, "data");
                unsigned char *raw = base64_decode(d, strlen(d), &n);
                sb_appendf(&b, "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"image\"\r\nContent-Type: %s\r\n\r\n",
                           boundary, field, json_get_str(img, "mimeType"));
                sb_appendn(&b, (const char *)raw, n);
                sb_append(&b, "\r\n");
                free(raw);
            }
            sb_appendf(&b, "--%s--\r\n", boundary);
            char *ct = xasprintf("multipart/form-data; boundary=%s", boundary);
            resp = post(m, url, key, ct, b.s, b.len, false, q->cancel, st, err);
            free(ct);
            sb_free(&b);
        } else {
            char *body = json_dump(edit, 0);
            resp = post(m, url, key, "application/json", body, strlen(body), false, q->cancel, st, err);
            free(body);
        }
        if (!resp && *st == 404) { /* edits endpoint missing: the generations route takes the references */
            free(*err);
            *err = NULL;
            *st = 0;
            char *gu = xasprintf("%s/images/generations", base);
            char *body = json_dump(edit, 0);
            resp = post(m, gu, key, "application/json", body, strlen(body), false, q->cancel, st, err);
            free(body), free(gu);
        }
        free(url);
        json_free(edit);
    }
    free(base);
    json_free(gen);
    if (!resp) return -1;
    int rc = decode_images(resp, r, st, err);
    json_free(resp);
    return rc;
}

static int gen_openrouter(const ai_model_t *m, const char *key, const gen_req_t *q, gen_result_t *r, int *st, char **err) {
    const char *prompt = q->prompt, *aspect = q->aspect, *size = q->size;
    const json_t *inputs = q->inputs;
    json_t *body = json_obj(), *img;
    json_set_str(body, "model", wire_id(m));
    json_set_str(body, "prompt", prompt);
    json_set_int(body, "n", q->count);
    json_set_str(body, "response_format", "b64_json");
    if (aspect) json_set_str(body, "aspect_ratio", aspect);
    if (size) json_set_str(body, "image_size", size);
    if (json_len(inputs)) {
        json_t *refs = json_arr();
        json_arr_foreach(inputs, i, img) {
            json_t *ref = json_obj(), *iu = json_obj();
            json_set_str(ref, "type", "image_url");
            json_set(iu, "url", json_str_own(data_url(img)));
            json_set(ref, "image_url", iu);
            json_push(refs, ref);
        }
        json_set(body, "input_references", refs);
    }
    char *base = base_url(m, err);
    if (!base) {
        json_free(body);
        return -1;
    }
    char *url = xasprintf("%s/images", base);
    char *s = json_dump(body, 0);
    json_t *resp = post(m, url, key, "application/json", s, strlen(s), false, q->cancel, st, err);
    free(s), free(url), free(base);
    json_free(body);
    if (!resp) return -1;
    int rc = decode_images(resp, r, st, err);
    json_free(resp);
    return rc;
}

static int gen_google(const ai_model_t *m, const char *key, const gen_req_t *q, gen_result_t *r, int *st, char **err) {
    const char *prompt = q->prompt, *aspect = q->aspect, *size = q->size;
    const json_t *inputs = q->inputs;
    json_t *body = json_obj(), *contents = json_arr(), *turn = json_obj(), *parts = json_arr(), *img;
    json_arr_foreach(inputs, i, img) {
        json_t *p = json_obj(), *inl = json_obj();
        json_set_str(inl, "data", json_get_str(img, "data"));
        json_set_str(inl, "mimeType", json_get_str(img, "mimeType"));
        json_set(p, "inlineData", inl);
        json_push(parts, p);
    }
    json_t *tp = json_obj();
    json_set_str(tp, "text", prompt);
    json_push(parts, tp);
    json_set_str(turn, "role", "user");
    json_set(turn, "parts", parts);
    json_push(contents, turn);
    json_set(body, "contents", contents);
    json_t *gc = json_obj(), *mods = json_arr();
    json_push_str(mods, "IMAGE");
    json_set(gc, "responseModalities", mods);
    if (aspect || size) {
        json_t *ic = json_obj();
        if (aspect) json_set_str(ic, "aspectRatio", aspect);
        if (size) json_set_str(ic, "imageSize", size);
        json_set(gc, "imageConfig", ic);
    }
    json_set_int(gc, "candidateCount", q->count);
    json_set(body, "generationConfig", gc);
    char *base = base_url(m, err);
    if (!base) {
        json_free(body);
        return -1;
    }
    char *enc = url_encode(wire_id(m));
    char *url = xasprintf("%s/models/%s:generateContent", base, enc);
    char *s = json_dump(body, 0);
    json_t *resp = post(m, url, key, NULL, s, strlen(s), true, q->cancel, st, err);
    free(s), free(url), free(enc), free(base);
    json_free(body);
    if (!resp) return -1;
    /* geminiImageResult */
    sb_t text = SB_INIT;
    const json_t *c, *p;
    json_arr_foreach(json_get_arr(resp, "candidates"), i, c) {
        bool first = true;
        json_arr_foreach(json_get_arr(json_get_obj(c, "content"), "parts"), k, p) {
            const char *t = json_get_str(p, "text");
            if (t && *t) {
                if (!first) sb_putc(&text, '\n');
                sb_append(&text, t);
                first = false;
            }
            const json_t *inl = json_get_obj(p, "inlineData");
            if (json_get_str(inl, "data") && *json_get_str(inl, "data") && json_get_str(inl, "mimeType"))
                push_image(r, json_get_str(inl, "data"), json_get_str(inl, "mimeType"));
        }
    }
    char *t = str_trim(sb_cstr(&text));
    sb_free(&text);
    if (*t) r->text = t;
    else free(t);
    const json_t *u = json_get_obj(resp, "usageMetadata");
    r->input_tokens = json_get_int(u, "promptTokenCount", 0);
    r->output_tokens = json_get_int(u, "candidatesTokenCount", 0);
    json_free(resp);
    return 0;
}

/* parseSse: the Responses object a streamed run ends with; its output falls back to the items streamed. NULL + *err */
static json_t *hosted_sse(const char *body, char **err) {
    json_t *done = NULL, *items = json_arr();
    strvec_t lines = str_split(body ? body : "", "\n");
    for (size_t i = 0; i < lines.n && !*err; i++) {
        if (!str_starts(lines.v[i], "data:")) continue;
        json_t *ev = json_parse(lines.v[i] + 5, strlen(lines.v[i] + 5), NULL);
        const char *t = json_get_str(ev, "type");
        const char *why = NULL;
        if (str_eq(t, "error")) {
            why = json_get_str(json_get_obj(ev, "error"), "message");
            if (!why) why = json_get_str(ev, "message");
            *err = xstrdup(why ? why : "OpenAI image request failed");
        } else if (str_eq(t, "response.failed")) {
            why = json_get_str(json_get_obj(json_get_obj(ev, "response"), "error"), "message");
            *err = xstrdup(why ? why : "OpenAI image request failed");
        } else if (str_eq(t, "response.output_item.done") && json_get_obj(ev, "item")) {
            json_push(items, json_take(ev, "item"));
        } else if ((str_eq(t, "response.completed") || str_eq(t, "response.done")) && json_get_obj(ev, "response")) {
            json_free(done);
            done = json_take(ev, "response");
        }
        json_free(ev);
    }
    strvec_free(&lines);
    if (*err) {
        json_free(done);
        json_free(items);
        return NULL;
    }
    if (!done) done = json_obj();
    if (json_len(json_get_arr(done, "output"))) json_free(items);
    else json_set(done, "output", items);
    return done;
}

/* collectResponse */
static void hosted_collect(const json_t *v, gen_result_t *r) {
    sb_t text = SB_INIT;
    const json_t *o, *p, *tl;
    json_arr_foreach(json_get_arr(v, "output"), i, o) {
        const char *ty = json_get_str(o, "type"), *res = json_get_str(o, "result");
        if (str_eq(ty, "image_generation_call") && res && *res) {
            char *mime = sniff_b64(res, "image/webp");
            push_image(r, res, mime);
            free(mime);
            if (json_get_str(o, "size")) r->v[r->n - 1].size = xstrdup(json_get_str(o, "size"));
            if (json_get_str(o, "quality")) r->v[r->n - 1].quality = xstrdup(json_get_str(o, "quality"));
        }
        if (str_eq(ty, "message")) json_arr_foreach(json_get_arr(o, "content"), k, p) {
                const char *pt = json_get_str(p, "type");
                const char *t = str_eq(pt, "output_text") ? json_get_str(p, "text") : str_eq(pt, "refusal") ? json_get_str(p, "refusal") : NULL;
                if (t && *t) sb_appendf(&text, "%s%s", text.len ? "\n" : "", t);
            }
    }
    char *t = str_trim(sb_cstr(&text));
    sb_free(&text);
    if (*t) r->text = t;
    else free(t);
    json_arr_foreach(json_get_arr(v, "tools"), i, tl) if (!r->model && str_eq(json_get_str(tl, "type"), "image_generation") &&
                                                          json_get_str(tl, "model")) r->model = xstrdup(json_get_str(tl, "model"));
    const json_t *u = json_get_obj(v, "usage");
    r->input_tokens = json_get_int(u, "input_tokens", 0);
    r->output_tokens = json_get_int(u, "output_tokens", 0);
}

/* withCodexFormatDirective: the Codex backend ignores the requested size, so the prompt spells the shape out (owned) */
static char *codex_prompt(const gen_req_t *q) {
    int w = 0, h = 0, end = 0;
    bool px = q->size && sscanf(q->size, "%dx%d%n", &w, &h, &end) == 2 && !q->size[end];
    if (!px && !(q->aspect && sscanf(q->aspect, "%d:%d%n", &w, &h, &end) == 2 && !q->aspect[end])) return xstrdup(q->prompt);
    json_t *ctx = json_obj();
    json_set_str(ctx, "prompt", q->prompt);
    json_set_str(ctx, "shape", w == h ? "square" : w > h ? "landscape" : "portrait");
    json_set_int(ctx, "width", w);
    json_set_int(ctx, "height", h);
    json_set_bool(ctx, "pixels", px);
    char *t = prompt_render("ai/images/codex-format-directive.md", ctx), *r = str_trim(t);
    free(t);
    json_free(ctx);
    return r;
}

/* openai-hosted.ts generateHostedImage over an openai-responses (JSON) or openai-codex-responses (SSE) carrier */
static int gen_hosted(const ai_model_t *m, const ai_model_t *carrier, const char *key, const gen_req_t *q, gen_result_t *r,
                      int *st, char **err) {
    bool codex = str_eq(carrier->api, "openai-codex-responses");
    json_t *content = json_arr(), *img;
    json_t *tp = json_obj();
    json_set_str(tp, "type", "input_text");
    json_set(tp, "text", codex ? json_str_own(codex_prompt(q)) : json_str(q->prompt));
    json_push(content, tp);
    json_arr_foreach(q->inputs, i, img) {
        json_t *ii = json_obj();
        json_set_str(ii, "type", "input_image");
        json_set_str(ii, "detail", "auto");
        json_set(ii, "image_url", json_str_own(data_url(img)));
        json_push(content, ii);
    }
    const char *size = openai_size(q->aspect, q->size);
    json_t *tool = json_obj();
    json_set_str(tool, "type", "image_generation");
    json_set_str(tool, "action", json_len(content) > 1 ? "edit" : "generate");
    json_set_str(tool, "output_format", "webp");
    if (size) json_set_str(tool, "size", size);
    if (str_eq(m->api, "openai-responses") && str_eq(json_get_str(m->raw, "kind"), "image")) json_set_str(tool, "model", wire_id(m));
    json_t *body = json_obj(), *input = json_arr(), *turn = json_obj(), *tools = json_arr(), *tc = json_obj();
    json_set_str(body, "model", wire_id(carrier));
    json_set_str(turn, "role", "user");
    json_set(turn, "content", content);
    json_push(input, turn);
    json_set(body, "input", input);
    json_push(tools, tool);
    json_set(body, "tools", tools);
    json_set_str(tc, "type", "image_generation");
    json_set(body, "tool_choice", tc);
    json_set_bool(body, "store", false);
    if (codex) {
        json_set_str(body, "instructions", "You are an AI image generator. Generate images based on user descriptions. Focus on "
                                           "creating high-quality, visually appealing images that match the user's request.");
        json_set_bool(body, "stream", true);
    }
    char *url;
    if (codex) url = oair_url(carrier);
    else {
        char *base = xstrdup(carrier->base_url && *carrier->base_url ? carrier->base_url : "https://api.openai.com/v1");
        size_t bl = strlen(base);
        while (bl && base[bl - 1] == '/') base[--bl] = 0;
        url = xasprintf("%s/responses", base);
        free(base);
    }
    http_headers_t h = {0};
    model_headers(carrier, &h);
    http_headers_set(&h, "Content-Type", "application/json");
    char *auth = xasprintf("Bearer %s", key);
    http_headers_set(&h, "Authorization", auth);
    free(auth);
    const char *sh = model_compat_str(carrier, "sessionHeader");
    if (sh && q->session_id && !http_headers_get(&h, sh)) http_headers_set(&h, sh, q->session_id);
    if (codex) {
        http_headers_del(&h, "x-api-key");
        char *acc = oair_codex_account_id(key);
        if (acc) http_headers_set(&h, "chatgpt-account-id", acc);
        free(acc);
        http_headers_set(&h, "originator", "omp");
        http_headers_set(&h, "User-Agent", OMC_NAME "/" OMC_VERSION);
        if (q->session_id) http_headers_set(&h, "session-id", q->session_id);
    }
    char *s = json_dump(body, 0);
    json_free(body);
    http_req_t rq = {.method = "POST", .url = url, .headers = &h, .body = s, .body_len = strlen(s), .timeout_ms = IMAGE_TIMEOUT_MS,
                     .cancel = q->cancel};
    http_resp_t rs = {0};
    int rc = -1;
    if (http_request(&rq, &rs) != 0 || rs.error) *err = xstrdup(rs.error ? rs.error : "OpenAI image request failed");
    else if (rs.status < 200 || rs.status >= 300) {
        char *msg = error_message(rs.body);
        *err = xasprintf("OpenAI image request failed (%d): %s", rs.status, msg);
        free(msg);
        *st = rs.status;
    } else {
        const char *ct = http_headers_get(&rs.headers, "content-type");
        bool sse = codex || (ct && strstr(ct, "text/event-stream"));
        json_t *v = sse ? hosted_sse(rs.body, err) : json_parse(rs.body ? rs.body : "", rs.body_len, NULL);
        const json_t *e = sse ? NULL : json_get_obj(v, "error");
        if (e) *err = xstrdup(json_get_str(e, "message") ? json_get_str(e, "message") : "OpenAI image request failed");
        else if (!sse && !json_is_arr(json_get(v, "output"))) *err = xstrdup("OpenAI image request returned a malformed response");
        else if (v) {
            hosted_collect(v, r);
            rc = 0;
        }
        json_free(v);
    }
    http_resp_free(&rs);
    http_headers_free(&h);
    free(s);
    free(url);
    return rc;
}

/* ---------- candidates ---------- */

static bool hosted_image(const ai_model_t *m) { return json_get_bool(m->raw, "hostedImage", false); }

static bool responses_api(const char *api) { return str_eq(api, "openai-responses") || str_eq(api, "openai-codex-responses"); }

static bool image_api(const char *api) { /* IMAGE_GENERATION_APIS, but for antigravity-acp */
    return str_eq(api, "openai-images") || str_eq(api, "openrouter-images") || str_eq(api, "google-generative-ai") ||
           responses_api(api);
}

/* resolveHostedImageCarrier: the session model when it carries the hosted tool on the same provider, else the
 * cheapest available hosted-image model there */
static const ai_model_t *hosted_carrier(const ai_model_t *selected, const ai_model_t *active) {
    if (active && str_eq(active->provider, selected->provider) && hosted_image(active)) return active;
    mr_pool_t avail = {0};
    mr_pool_available(&avail, "all");
    const ai_model_t *best = NULL;
    for (size_t i = 0; i < avail.n; i++) {
        const ai_model_t *m = avail.v[i];
        if (!str_eq(m->provider, selected->provider) || !hosted_image(m)) continue;
        if (!best || m->cost_input < best->cost_input) best = m;
    }
    mr_pool_free(&avail);
    return best;
}

typedef VEC(const ai_model_t *) model_vec_t;

static void push_unique(model_vec_t *v, const ai_model_t *m) {
    if (!m) return;
    for (size_t i = 0; i < v->n; i++)
        if (str_eq(v->v[i]->provider, m->provider) && str_eq(v->v[i]->id, m->id)) return;
    vec_push(v, m);
}

/* defaultImageCandidates: the role's explicit entries, the session model's `imageModel` and itself when it carries the
 * hosted tool, then the rest of the built-in chain */
static void default_candidates(const ai_model_t *sm, const mr_pool_t *pool, model_vec_t *out) {
    mr_chain_t chain = {0};
    mr_role_chain("image", pool, &chain);
    for (size_t i = 0; i < chain.n; i++)
        if (chain.v[i].explicit_) push_unique(out, chain.v[i].model);
    const char *im = sm ? json_get_str(sm->raw, "imageModel") : NULL;
    if (im) {
        const ai_model_t *t = strchr(im, '/') ? mr_resolve_string(im, pool) : NULL;
        if (!t) {
            char *q = xasprintf("%s/%s", sm->provider, im);
            t = mr_resolve_string(q, pool);
            free(q);
        }
        push_unique(out, t);
    }
    if (sm && hosted_image(sm)) push_unique(out, sm);
    for (size_t i = 0; i < chain.n; i++)
        if (!chain.v[i].explicit_) push_unique(out, chain.v[i].model);
    mr_chain_free(&chain);
}

/* models.offline: only the session's own provider may be asked */
static bool offline_refused(const ai_model_t *m, const ai_model_t *session) {
    return settings_bool("models.offline", false) && (!session || !str_eq(m->provider, session->provider));
}

static bool usable(const ai_model_t *m, const ai_model_t *session) {
    if (offline_refused(m, session) || !image_api(m->api) || !auth_has_credentials(m->provider)) return false;
    return !responses_api(m->api) || hosted_image(m) || hosted_carrier(m, session);
}

const char *imagegen_availability(const ai_model_t *session) {
    mr_pool_t pool = {0};
    mr_pool_role(&pool, "image");
    model_vec_t cands = {0};
    default_candidates(session, &pool, &cands);
    const char *r = NULL;
    for (size_t i = 0; i < cands.n && !r; i++)
        if (usable(cands.v[i], session)) r = "default";
    for (size_t i = 0; i < pool.n && !r; i++)
        if (usable(pool.v[i], session)) r = "explicit";
    vec_free(&cands);
    mr_pool_free(&pool);
    return r;
}

/* ---------- output files ---------- */

static const char *image_ext(const char *mime) {
    return str_eq(mime, "image/jpeg") ? ".jpg" : str_eq(mime, "image/gif") ? ".gif" : str_eq(mime, "image/webp") ? ".webp" : ".png";
}

/* normalizeImageFormat: the mime type `png`, `jpg`/`jpeg` or `webp` (also `image/…`, `.…`) names, else NULL */
static const char *format_mime(const char *value) {
    char *t = value ? str_trim(value) : NULL;
    const char *p = t, *r = NULL;
    if (p) {
        if (!strncasecmp(p, "image/", 6)) p += 6;
        if (*p == '.') p++;
        r = !strcasecmp(p, "jpg") || !strcasecmp(p, "jpeg") ? "image/jpeg"
            : !strcasecmp(p, "png")                         ? "image/png"
            : !strcasecmp(p, "webp")                        ? "image/webp"
                                                            : NULL;
    }
    free(t);
    return r;
}

/* encodeGeneratedImage: the image as `mime` (JPEG and WebP at quality 92); left as it is when it does not decode */
static void encode_as(gen_image_t *gi, const char *mime) {
    if (str_eq(gi->mime, mime)) return;
    size_t n = 0, len = 0;
    unsigned char *bytes = base64_decode(gi->data, strlen(gi->data), &n);
    img_t im = {0};
    if (bytes && img_decode(bytes, n, &im, NULL, NULL) == 0) {
        uint8_t *enc = str_eq(mime, "image/jpeg")   ? img_jpeg_encode(&im, 92, &len)
                       : str_eq(mime, "image/webp") ? img_webp_encode(&im, 92, &len)
                                                    : img_png_encode(&im, 6, &len);
        if (enc) {
            free(gi->data);
            gi->data = base64_encode(enc, len);
            free(gi->mime);
            gi->mime = xstrdup(mime);
            free(enc);
        }
        img_free(&im);
    }
    free(bytes);
}

/* freePath: `stem + ext` in `dir`, numbered when that file exists (owned) */
static char *free_path(const char *dir, const char *stem, const char *ext) {
    for (int n = 1;; n++) {
        char *name = n == 1 ? xasprintf("%s%s", stem, ext) : xasprintf("%s-%d%s", stem, n, ext);
        char *p = path_join(dir, name);
        free(name);
        if (!fs_exists(p)) return p;
        free(p);
    }
}

/* mediaDestination for output number `index` (owned): no `out`: `omc-media/<call>/image.<ext>` in the temporary directory;
 * a directory: the same names in it, never over a file there; a file: the first output takes it with the extension of what
 * the model returned, the rest are numbered next to it */
static char *destination(tool_env_t *env, const char *out, const char *call, size_t index, const char *ext) {
    char *target;
    if (out) target = tool_resolve_path(env, out);
    else {
        char *safe = xstrdup(call);
        for (char *p = safe; *p; p++)
            if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') *p = '_';
        target = xasprintf("%s/omc-media/%s", fs_tmp_root(), safe);
        free(safe);
    }
    size_t ol = out ? strlen(out) : 0;
    char *r;
    if (!out || out[ol - 1] == '/' || out[ol - 1] == '\\' || fs_is_dir(target)) {
        r = free_path(target, "image", ext);
    } else {
        /* isGeneratedMediaExtension: any other suffix is part of the name */
        static const char *const known[] = {".mp4", ".webm", ".mov", ".mkv", ".mp3", ".wav", ".m4a", ".ogg", ".flac", ".aac",
                                            ".png", ".jpg", ".webp", ".gif", ".svg", ".glb", ".gltf", ".obj", ".stl", ".ply",
                                            ".usdz", ".zip", ".json", ".srt", ".txt", ".jpeg", ".fbx", ".mtl", ".vtt"};
        char *dir = path_dirname(target);
        const char *base = path_basename(target), *have = path_ext(target);
        size_t bl = strlen(base);
        for (size_t i = 0; i < ARRAY_LEN(known); i++)
            if (!strcasecmp(have, known[i])) {
                bl -= strlen(have);
                break;
            }
        char *stem = xstrndup(base, bl);
        if (index > 0) {
            char *s2 = xasprintf("%s-%zu", stem, index + 1);
            r = free_path(dir, s2, ext);
            free(s2);
        } else if (!strcasecmp(have, ext) || (str_eq(ext, ".jpg") && !strcasecmp(have, ".jpeg"))) {
            r = xstrdup(target);
        } else {
            r = free_path(dir, stem, ext);
        }
        free(stem);
        free(dir);
    }
    free(target);
    return r;
}

/* buildToolResult: the images at the requested size and format, saved; fills *out or returns false with *err */
static bool save_result(app_t *a, const ai_model_t *m, gen_result_t *res, const json_t *params, const char *call,
                        imagegen_out_t *out, char **err) {
    const char *ran = res->model ? res->model : m->id;
    if (!res->n) {
        *err = xasprintf("%s/%s returned no image.%s%s", m->provider, ran, res->text ? "\n\n" : "", res->text ? res->text : "");
        return false;
    }
    const char *path = json_get_str(params, "output_path"), *size = json_get_str(params, "image_size");
    const char *fmt = format_mime(json_get_str(params, "output_format"));
    if (!fmt && path) fmt = format_mime(path_ext(path));
    sb_t t = SB_INIT;
    sb_appendf(&t, "Provider: %s\n", m->provider);
    if (str_eq(ran, m->id)) sb_appendf(&t, "Model: %s\n", ran);
    else sb_appendf(&t, "Model: %s (catalog entry %s/%s)\n", ran, m->provider, m->id);
    sb_appendf(&t, "Generated %zu image(s):", res->n);
    for (size_t i = 0; i < res->n; i++) {
        gen_image_t *gi = &res->v[i];
        char *resampled = size ? at_requested_size(gi, size) : NULL;
        if (resampled) strvec_push_own(&out->adjustments, xasprintf("size: resampled %s", resampled));
        free(resampled);
        if (fmt) encode_as(gi, fmt);
        size_t n = 0;
        unsigned char *raw = base64_decode(gi->data, strlen(gi->data), &n);
        char *file = destination(a->env, path, call, i, image_ext(gi->mime)), *dir = path_dirname(file);
        fs_mkdir_p(dir, 0755);
        free(dir);
        bool ok = raw && fs_write_atomic(file, raw, n, 0644) == 0;
        free(raw);
        if (!ok) {
            *err = xasprintf("Cannot write %s: %s", file, strerror(errno));
            free(file);
            sb_free(&t);
            return false;
        }
        sb_appendf(&t, "\n  %s", file);
        if (gi->size || gi->quality)
            sb_appendf(&t, " (%s%s%s%s)", gi->size ? gi->size : "", gi->size && gi->quality ? ", " : "",
                       gi->quality ? "quality " : "", gi->quality ? gi->quality : "");
        strvec_push_own(&out->paths, file);
    }
    if (res->text) sb_appendf(&t, "\n\n%s", res->text);
    out->text = sb_detach(&t);
    out->reply = res->text;
    res->text = NULL;
    out->provider = xstrdup(m->provider);
    out->model = xstrdup(ran);
    return true;
}

static json_t *usage_json(const gen_result_t *res) {
    json_t *u = json_obj(), *cost = json_obj();
    json_set_int(u, "input", res->input_tokens);
    json_set_int(u, "output", res->output_tokens);
    json_set_int(u, "cacheRead", 0);
    json_set_int(u, "cacheWrite", 0);
    json_set_int(u, "totalTokens", res->input_tokens + res->output_tokens);
    json_set_int(cost, "input", 0), json_set_int(cost, "output", 0), json_set_int(cost, "cacheRead", 0);
    json_set_int(cost, "cacheWrite", 0);
    json_set_num(cost, "total", res->cost);
    json_set(u, "cost", cost);
    return u;
}

void imagegen_out_free(imagegen_out_t *o) {
    free(o->text), free(o->reply), free(o->provider), free(o->model);
    strvec_free(&o->paths);
    strvec_free(&o->adjustments);
    json_free(o->usage);
}

bool imagegen_run(app_t *a, const json_t *params, const char *call, volatile sig_atomic_t *cancel, imagegen_out_t *out, char **err) {
    memset(out, 0, sizeof *out);
    const ai_model_t *session = a->model;
    mr_pool_t pool = {0};
    mr_pool_role(&pool, "image");
    model_vec_t cands = {0};
    const char *sel = json_get_str(params, "model");
    if (sel) {
        const ai_model_t *m = mr_resolve_string(sel, &pool);
        if (!m) {
            *err = xasprintf("Image model selector did not match an available image model: %s", sel);
            mr_pool_free(&pool);
            return false;
        }
        vec_push(&cands, m);
    } else default_candidates(session, &pool, &cands);
    gen_req_t q = {.prompt = assemble_prompt(params), .aspect = json_get_str(params, "aspect_ratio"),
                   .size = json_get_str(params, "image_size"), .count = (int)json_get_int(params, "count", 1),
                   .session_id = a->agent ? a->agent->session_id : NULL, .cancel = cancel};
    sb_t skipped = SB_INIT, failures = SB_INIT;
    bool ok = false;
    for (size_t i = 0; i < cands.n && !ok && !*err; i++) {
        const ai_model_t *m = cands.v[i], *carrier = NULL;
        const char *sep = skipped.len ? ", " : "";
        if (offline_refused(m, session)) {
            sb_appendf(&skipped, "%s%s/%s (offline provider restriction)", sep, m->provider, m->id);
            continue;
        }
        if (!image_api(m->api)) {
            sb_appendf(&skipped, "%s%s/%s (unsupported %s)", sep, m->provider, m->id, m->api);
            continue;
        }
        char *key = app_api_key_for(m);
        if (!key || !*key) {
            sb_appendf(&skipped, "%s%s/%s (credentials unavailable)", sep, m->provider, m->id);
            free(key);
            continue;
        }
        if (responses_api(m->api)) {
            /* the carrier shares the model's provider, so its key too */
            carrier = hosted_image(m) ? m : hosted_carrier(m, session);
            if (!carrier) {
                sb_appendf(&skipped, "%s%s/%s (hosted chat carrier unavailable)", sep, m->provider, m->id);
                free(key);
                continue;
            }
        }
        if (!q.inputs) {
            q.inputs = json_arr();
            const json_t *in;
            json_arr_foreach(json_get_arr(params, "images"), k, in) {
                json_t *img = resolve_input(a->env, in, cancel, err);
                if (!img) break;
                json_push(q.inputs, img);
            }
        }
        gen_result_t res = {0};
        int st = 0;
        if (!*err) {
            int64_t t0 = mono_ms();
            int rc = carrier                               ? gen_hosted(m, carrier, key, &q, &res, &st, err)
                     : str_eq(m->api, "openai-images")     ? gen_openai(m, key, &q, &res, &st, err)
                     : str_eq(m->api, "openrouter-images") ? gen_openrouter(m, key, &q, &res, &st, err)
                                                           : gen_google(m, key, &q, &res, &st, err);
            if (rc == 0) {
                out->usage = usage_json(&res);
                json_t *msg = json_obj(); /* journalCompletion: the reply's usage in the session totals */
                json_set_str(msg, "api", m->api);
                json_set_str(msg, "provider", m->provider);
                json_set_str(msg, "model", res.model ? res.model : m->id);
                json_set(msg, "usage", json_clone(out->usage));
                json_set_str(msg, "stopReason", "stop");
                json_set_int(msg, "duration", mono_ms() - t0);
                app_journal_completion(a, "image-gen", "image", msg, NULL, false, NULL);
                json_free(msg);
                ok = save_result(a, m, &res, params, call, out, err);
            } else if (cancel && *cancel) {
                free(*err);
                *err = xstrdup("Operation aborted");
            } else if (st > 0) { /* ProviderHttpError: try the next candidate */
                char *reason = failure_reason(*err);
                sb_appendf(&failures, "%s%s", failures.len ? "; " : "", reason);
                free(reason);
                free(*err);
                *err = NULL;
            }
        }
        free(key);
        gen_result_free(&res);
    }
    if (!ok && !*err) {
        sb_t att = SB_INIT;
        for (size_t i = 0; i < cands.n; i++) sb_appendf(&att, "%s%s/%s", i ? ", " : "", cands.v[i]->provider, cands.v[i]->id);
        *err = xasprintf("Image generation exhausted the resolved image chain%s%s.%s%s%s%s%s%s", att.len ? ": " : "", sb_cstr(&att),
                         failures.len ? " Failures: " : "", sb_cstr(&failures), failures.len ? "." : "",
                         skipped.len ? " Skipped: " : "", sb_cstr(&skipped), skipped.len ? "." : "");
        sb_free(&att);
    }
    free(q.prompt);
    json_free(q.inputs);
    sb_free(&skipped);
    sb_free(&failures);
    vec_free(&cands);
    mr_pool_free(&pool);
    if (!ok) {
        imagegen_out_free(out);
        memset(out, 0, sizeof *out);
    }
    return ok;
}
