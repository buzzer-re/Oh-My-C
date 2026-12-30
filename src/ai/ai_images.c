/* ai_images.c - model-aware image policy at the provider boundary. See ai_images.h. */
#include "ai/ai_images.h"
#include "img/imgpipe.h"
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <strings.h>

/* the provider boundary reads images.noAutoResize like omp's sdk transform; weak so the image tests link without config */
extern bool settings_bool(const char *path, bool def) __attribute__((weak));
extern int64_t settings_int(const char *path, int64_t def) __attribute__((weak));

/* ---------- model policy ---------- */

static const char *raw_str(const ai_model_t *m, const char *key) { return m && m->raw ? json_get_str(m->raw, key) : NULL; }

bool ai_model_lacks_webp(const ai_model_t *m) {
    if (!m) return false;
    const char *dec = raw_str(m, "imageInputDecoder");
    if (str_eq(dec, "stb")) return true;
    static const char *const prov[] = {"ollama", "ollama-cloud", "llama.cpp", "lm-studio", "local-server"};
    for (size_t i = 0; i < sizeof prov / sizeof *prov; i++)
        if (str_eq(m->provider, prov[i])) return true;
    return str_eq(m->api, "ollama-chat");
}

bool ai_is_claude_model(const char *id) { return id && str_istr(id, "claude") != NULL; }

/* "claude-opus-4-6" -> 4.6, "claude-3-7-sonnet-2025..." -> 3.7, "claude-sonnet-4" -> 4, "claude-opus-45" -> 45 */
double ai_claude_revision(const char *id) {
    if (!id) return 0;
    const char *p = str_istr(id, "claude");
    p = p ? p + 6 : id;
    while (*p) {
        if (isdigit((unsigned char)*p) && (p == id || !isalnum((unsigned char)p[-1]))) {
            const char *q = p;
            long major = 0;
            int nd = 0;
            while (isdigit((unsigned char)*q) && nd < 9) major = major * 10 + (*q++ - '0'), nd++;
            if (nd >= 6) return 0; /* a date stamp, not a revision */
            double rev = (double)major;
            if ((*q == '-' || *q == '.') && isdigit((unsigned char)q[1])) {
                const char *r = q + 1;
                int md = 0;
                long minor = 0;
                while (isdigit((unsigned char)r[md]) && md < 9) minor = minor * 10 + (r[md] - '0'), md++;
                if (md <= 2) rev += minor / (md == 1 ? 10.0 : 100.0);
            }
            return rev;
        }
        p++;
    }
    return 0;
}

static bool host_is(const char *url, const char *host) {
    if (!url || !*url) return false;
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    size_t n = strlen(host);
    return !strncasecmp(s, host, n) && (s[n] == '\0' || s[n] == '/' || s[n] == ':');
}

/* compat_detect.c / catalog.c; weak so the provider unit tests link without the catalog */
extern const json_t *compat_catalog_policy(const char *provider, const char *api, const char *id, const char *key)
    __attribute__((weak));
extern const char *catalog_bundled_host(const char *provider) __attribute__((weak));

static const json_t *policy(const ai_model_t *m, const char *key) {
    return compat_catalog_policy ? compat_catalog_policy(m->provider, m->api, m->id, key) : NULL;
}

/* a positive integer catalog policy value, else -1 */
static int64_t policy_int(const ai_model_t *m, const char *key) {
    const json_t *v = policy(m, key);
    if (!json_is_num(v)) return -1;
    int64_t n = v->is_int ? v->u.num.i : (int64_t)v->u.num.d;
    return n > 0 ? n : -1;
}

bool ai_catalog_endpoint_url(const ai_model_t *m, const char *url) {
    if (!url || strncasecmp(url, "https://", 8)) return false;
    const char *h = url + 8;
    size_t n = strcspn(h, "/:?#");
    const char *bundled = catalog_bundled_host ? catalog_bundled_host(m->provider) : NULL;
    if (bundled && strlen(bundled) == n && !strncasecmp(h, bundled, n)) return true;
    const json_t *x;
    json_arr_foreach(policy(m, "endpointHosts"), i, x) {
        const char *eh = json_sv(x);
        if (eh && strlen(eh) == n && !strncasecmp(h, eh, n)) return true;
    }
    return false;
}

bool ai_reaches_budgeted_host(const ai_model_t *m) {
    if (!m) return false;
    /* catalog-endpoint-budgets: an unset baseUrl or the provider's own catalog endpoint (omp 083190ae65: OpenRouter's
     * Muse rows) */
    const json_t *ceb = policy(m, "catalogEndpointBudgets");
    if (json_is_bool(ceb) && ceb->u.b && !str_eq(m->provider, "deepseek"))
        return !m->base_url || !*m->base_url || ai_catalog_endpoint_url(m, m->base_url);
    if (str_eq(m->provider, "deepseek")) /* catalog-endpoint-budgets: unset baseUrl or the catalog host */
        return !m->base_url || !*m->base_url || host_is(m->base_url, "api.deepseek.com");
    if (str_eq(m->provider, "anthropic") && str_eq(m->api, "anthropic-messages")) {
        const char *env = getenv("ANTHROPIC_BASE_URL");
        const char *url = env && *env ? env : m->base_url;
        return !url || !*url || host_is(url, "api.anthropic.com");
    }
    return model_compat_bool(m, "officialEndpoint", false);
}

static int g_fallback_image_budget = 5; /* -1: off */

void ai_set_fallback_image_budget(const json_t *v) {
    int b = 5;
    if (json_is_str(v) && str_eq(json_sv(v), "off")) b = -1;
    else if (json_is_num(v) && v->is_int && v->u.num.i >= 1 && v->u.num.i <= INT_MAX) b = (int)v->u.num.i;
    __atomic_store_n(&g_fallback_image_budget, b, __ATOMIC_RELAXED);
}

int ai_image_count_budget(const ai_model_t *m) {
    int fallback = __atomic_load_n(&g_fallback_image_budget, __ATOMIC_RELAXED);
    if (fallback < 0) fallback = INT_MAX;
    if (!m) return fallback;
    json_t *own = m->raw ? json_get(m->raw, "imageCountBudget") : NULL;
    if (json_is_num(own) && json_get_num(m->raw, "imageCountBudget", 0) >= 1) return (int)json_d2i(json_get_num(m->raw, "imageCountBudget", 0));
    const char *p = m->provider ? m->provider : "";
    bool official = ai_reaches_budgeted_host(m);
    bool claude = ai_is_claude_model(m->id);
    if (!strcmp(p, "anthropic")) {
        if (!official) return 90;
        double rev = ai_claude_revision(m->id);
        return (rev > 0 && rev < 4.6) || (rev >= 10 && rev < 46) ? 100 : 600;
    }
    if (!strcmp(p, "openai")) return 200;
    if (!strcmp(p, "openai-codex")) return official ? 2000 : 200;
    if (!strcmp(p, "google") || !strcmp(p, "google-vertex")) return 200;
    if (!strcmp(p, "amazon-bedrock")) return 90;
    if (!strcmp(p, "cursor")) return str_eq(m->id, "default") || claude ? 20 : 60;
    if (!strcmp(p, "openrouter")) return 90;
    if (!strcmp(p, "xai") || !strcmp(p, "xai-oauth")) return 60;
    if (!strcmp(p, "umans")) return 10;
    if (!strcmp(p, "deepseek") && official) return 600;
    return fallback;
}

int64_t ai_inline_image_byte_budget(const ai_model_t *m) {
    if (!m || !ai_reaches_budgeted_host(m)) return -1;
    if (str_eq(m->provider, "anthropic") && str_eq(m->api, "anthropic-messages")) return 120000000;
    if (str_eq(m->provider, "openai-codex")) return 24000000;
    if (str_eq(m->provider, "deepseek")) return 41943040;
    return policy_int(m, "inlineImageByteBudget");
}

int64_t ai_request_body_byte_limit(const ai_model_t *m) {
    if (!m || !ai_reaches_budgeted_host(m)) return -1;
    if (str_eq(m->provider, "anthropic") && str_eq(m->api, "anthropic-messages")) return 128000000;
    return policy_int(m, "requestBodyByteLimit");
}

/* ---------- helpers ---------- */

static bool is_image(const json_t *b) { return str_eq(json_get_str(b, "type"), "image"); }

/* content array of a user / developer / toolResult message (the roles whose images are inputs) */
static json_t *input_content(json_t *msg) {
    const char *role = json_get_str(msg, "role");
    if (!str_eq(role, "user") && !str_eq(role, "developer") && !str_eq(role, "toolResult")) return NULL;
    return json_get_arr(msg, "content");
}

static void replace_at(json_t *arr, size_t i, json_t *v) {
    json_free(arr->u.arr.items[i]);
    arr->u.arr.items[i] = v;
}

static json_t *text_block(const char *t) {
    json_t *b = json_obj();
    json_set_str(b, "type", "text");
    json_set_str(b, "text", t);
    return b;
}

/* inline base64 bytes this block puts on the wire (omc never sends image references) */
static size_t inline_bytes(const json_t *img) {
    const char *d = json_get_str(img, "data");
    return d ? strlen(d) : 0;
}

static bool is_webp_block(const json_t *img) {
    const char *mime = json_get_str(img, "mimeType"), *d = json_get_str(img, "data");
    if (mime && !strcasecmp(mime, "image/webp")) return true;
    if (!d) return false;
    size_t n = 0;
    size_t take = MIN(strlen(d), (size_t)16);
    unsigned char *h = base64_decode(d, take - take % 4, &n);
    bool w = h && n >= 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WEBP", 4);
    free(h);
    return w;
}

/* ---------- normalizeModelContextImages ---------- */

#define NORM_SLOTS 128
typedef struct {
    uint64_t hash;
    size_t len;
    int excl;
    bool used;
    char *data, *mime; /* data NULL = undecodable (STB WebP: drop) */
} norm_t;
static norm_t g_norm[NORM_SLOTS];
static pthread_mutex_t g_norm_mu = PTHREAD_MUTEX_INITIALIZER;

/* resizeImage on a base64 block; returns 0 with owned data and mime, -1 when it throws. `uncapped` is omp's
 * webpConversionResize with autoResize off: no size or byte caps and no lift floor, so the image keeps its size. */
static int resize_block(const char *b64, const char *mime, int exclude, bool uncapped, char **data, char **out_mime) {
    size_t n = 0;
    unsigned char *bytes = base64_decode(b64, strlen(b64), &n);
    if (!bytes) return -1;
    img_resize_opts_t o = {.exclude_webp = exclude};
    if (uncapped) o.max_w = o.max_h = INT_MAX, o.max_bytes = SIZE_MAX, o.min_dim = -1;
    img_resized_t r;
    char *err = NULL;
    int rc = img_resize_image(bytes, n, mime, &o, &r, &err);
    free(err);
    if (rc == 0) {
        *data = (r.len == n && !memcmp(r.buf, bytes, n)) ? xstrdup(b64) : base64_encode(r.buf, r.len);
        *out_mime = xstrdup(r.mime);
        img_resized_free(&r);
    }
    free(bytes);
    return rc;
}

/* memoized STB normalization (WebP -> PNG/JPEG), keyed by the caps too; -1 when undecodable or still WebP */
static int stb_normalize(const char *b64, const char *mime, bool uncapped, char **data, char **out_mime) {
    size_t len = strlen(b64);
    uint64_t h = img_hash(b64, len);
    int key = uncapped ? 2 : 1;
    norm_t *s = &g_norm[h % NORM_SLOTS];
    pthread_mutex_lock(&g_norm_mu);
    if (s->used && s->hash == h && s->len == len && s->excl == key) {
        int rc = s->data ? 0 : -1;
        if (s->data) *data = xstrdup(s->data), *out_mime = xstrdup(s->mime);
        pthread_mutex_unlock(&g_norm_mu);
        return rc;
    }
    pthread_mutex_unlock(&g_norm_mu);
    char *d = NULL, *mm = NULL;
    int rc = resize_block(b64, mime, 1, uncapped, &d, &mm);
    if (rc == 0 && str_ieq(mm, "image/webp")) rc = -1;
    if (rc != 0) {
        free(d), free(mm);
        d = mm = NULL;
    }
    pthread_mutex_lock(&g_norm_mu);
    free(s->data), free(s->mime);
    s->used = true, s->hash = h, s->len = len, s->excl = key;
    s->data = d ? xstrdup(d) : NULL;
    s->mime = mm ? xstrdup(mm) : NULL;
    pthread_mutex_unlock(&g_norm_mu);
    if (rc == 0) *data = d, *out_mime = mm;
    return rc;
}

/* auto_resize off (images.noAutoResize): images keep their size, except WebP a model cannot decode, which is
 * re-encoded uncapped */
static json_t *normalized_block(const json_t *img, const ai_model_t *m, bool auto_resize) {
    const char *b64 = json_get_str(img, "data"), *mime = json_get_str(img, "mimeType");
    if (!b64) return json_clone(img);
    bool stb = ai_model_lacks_webp(m);
    bool webp = stb && is_webp_block(img);
    if (!webp && !auto_resize) return json_clone(img);
    char *d = NULL, *mm = NULL;
    int rc = webp ? stb_normalize(b64, mime, !auto_resize, &d, &mm) : resize_block(b64, mime, stb ? 1 : 0, false, &d, &mm);
    json_t *o = json_clone(img);
    if (rc == 0) {
        json_set(o, "data", json_str_own(d));
        json_set(o, "mimeType", json_str_own(mm));
    }
    return o;
}

json_t *ai_normalize_images(const json_t *images, const ai_model_t *m, bool auto_resize) {
    if (!json_is_arr(images) || !json_len(images)) return NULL;
    json_t *out = json_arr();
    json_t *img;
    json_arr_foreach(images, i, img) json_push(out, is_image(img) ? normalized_block(img, m, auto_resize) : json_clone(img));
    return out;
}

/* ---------- provider-boundary chain ---------- */

typedef struct {
    int64_t drops;
    int64_t inline_bytes;
    int64_t budget;  /* INT64_MAX = no byte budget */
    json_t *evicted; /* ImageEvictionMemory set (object keyed by image key), or NULL */
} clamp_t;

static bool needs_drop(const clamp_t *s) { return s->drops > 0 || s->inline_bytes > s->budget; }

/* mayClamp: new drops are due, or remembered evictions may apply */
static bool may_clamp(const clamp_t *s) { return needs_drop(s) || json_len(s->evicted) > 0; }

/* evictionMessageKey: the message's identity across requests, NULL for a role the clamps never touch. Owned. */
static char *eviction_message_key(const json_t *msg) {
    const char *role = json_get_str(msg, "role");
    if (str_eq(role, "toolResult")) return xasprintf("toolResult:%s", json_get_str(msg, "toolCallId") ? json_get_str(msg, "toolCallId") : "");
    if (str_eq(role, "user") || str_eq(role, "developer")) return xasprintf("%s:%lld", role, (long long)json_get_int(msg, "timestamp", 0));
    return NULL;
}

/* `<message key>#<content digest>`: content, not position, since the transforms between the clamps move blocks and a
 * re-encoded image is a different image to the byte clamp. Owned. */
static char *image_key(const char *scope, const json_t *b) {
    const char *d = json_get_str(b, "data");
    if (!d || !*d) d = json_get_str(b, "url") ? json_get_str(b, "url") : "";
    uint64_t v = hash_wyhash(0, d, strlen(d));
    char buf[16];
    int i = (int)sizeof buf - 1;
    buf[i] = 0;
    do {
        buf[--i] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
        v /= 36;
    } while (v && i > 0);
    return xasprintf("%s#%s", scope, buf + i);
}

/* parseProviderImageOmission: the images an omission note of the clamps counts, 0 for any other text */
static int omission_count(const char *text) {
    int n = 0, end = 0;
    if (!text || (sscanf(text, "[%d image omitted: provider image limit]%n", &n, &end) != 1 || !end))
        if (!text || sscanf(text, "[%d images omitted: provider image limit]%n", &n, &end) != 1 || !end) return 0;
    return text[end] ? 0 : n;
}

/* clampContent for one message; returns true when changed. Images the eviction memory holds are always dropped, and
 * every image this clamp drops joins it. */
static bool clamp_message(json_t *msg, clamp_t *s) {
    json_t *c = input_content(msg);
    if (!c || !may_clamp(s)) return false;
    char *scope = s->evicted ? eviction_message_key(msg) : NULL;
    bool changed = false;
    int dropped = 0;
    for (size_t i = 0; i < json_len(c);) {
        json_t *b = json_at(c, i);
        if (is_image(b)) {
            char *key = scope ? image_key(scope, b) : NULL;
            bool remembered = key && json_get(s->evicted, key);
            int64_t bytes = remembered || s->budget == INT64_MAX ? 0 : (int64_t)inline_bytes(b);
            if (remembered || (needs_drop(s) && (s->drops > 0 || (s->inline_bytes > s->budget && bytes > 0)))) {
                if (!remembered) {
                    if (s->drops > 0) s->drops--;
                    s->inline_bytes -= bytes;
                    if (key) json_set_bool(s->evicted, key, true);
                }
                json_free(json_arr_remove(c, i));
                changed = true;
                dropped++;
                free(key);
                continue;
            }
            free(key);
        }
        i++;
    }
    free(scope);
    if (!changed) return false;
    /* one note per message, whichever pass dropped the images: the next request drops them all in one pass and must send the
     * same bytes (omp 245ba4cb4a) */
    size_t n = json_len(c);
    int noted = n && str_eq(json_get_str(json_at(c, n - 1), "type"), "text") ? omission_count(json_get_str(json_at(c, n - 1), "text")) : 0;
    if (noted) {
        json_free(json_arr_remove(c, n - 1));
        dropped += noted;
    }
    if (json_len(c) == 0) {
        json_push(c, text_block(AI_IMAGE_OMISSION_TEXT));
    } else { /* kept text must not read as the whole result: say images were there (omp 3967d6bcc6) */
        char *t = xasprintf("[%d image%s omitted: provider image limit]", dropped, dropped == 1 ? "" : "s");
        json_push(c, text_block(t));
        free(t);
    }
    return true;
}

static int count_images(const json_t *messages) {
    int n = 0;
    json_t *msg, *b;
    json_arr_foreach(messages, i, msg) {
        json_t *c = input_content(msg);
        json_arr_foreach(c, k, b) n += is_image(b);
    }
    return n;
}

/* steppedExcess: the excess over `budget` rounded up to steps of images.evictionStep percent of it (default 25). The
 * clamps drop the oldest images, so while new images add less than a step the same prefix stays dropped and every
 * request extends the previous one; 0 evicts exactly the excess */
static int64_t stepped_excess(int64_t excess, int64_t budget) {
    int64_t pct = settings_int ? settings_int("images.evictionStep", 25) : 25;
    int64_t step = MAX(1, budget / 100 * MAX(0, pct) + budget % 100 * MAX(0, pct) / 100);
    return (excess + step - 1) / step * step;
}

/* dropEvictedImages: forget keys whose message left the context, then drop the images the memory still holds (with
 * the usual omission notes), so the count steps over the rest */
static bool drop_evicted(json_t *messages, json_t *evicted) {
    if (!json_len(evicted)) return false;
    json_t *present = json_obj(), *msg;
    json_arr_foreach(messages, i, msg) {
        char *k = eviction_message_key(msg);
        if (k) json_set_bool(present, k, true);
        free(k);
    }
    strvec_t gone = {0};
    const char *k;
    json_t *v;
    json_obj_foreach(evicted, i, k, v) {
        const char *hash = strrchr(k, '#');
        char *scope = hash ? xstrndup(k, (size_t)(hash - k)) : xstrdup(k);
        if (!json_get(present, scope)) strvec_push(&gone, k);
        free(scope);
    }
    for (size_t i = 0; i < gone.n; i++) json_del(evicted, gone.v[i]);
    strvec_free(&gone);
    json_free(present);
    clamp_t s = {0, 0, INT64_MAX, evicted};
    bool changed = false;
    json_arr_foreach(messages, i, msg) changed |= clamp_message(msg, &s);
    return changed;
}

/* clampProviderContextImages; with `evicted` the images it holds are always dropped, the steps count the rest, and
 * every newly dropped image joins it: fewer images never bring an evicted one back */
static bool clamp_count(json_t *messages, const ai_model_t *m, json_t *evicted) {
    bool changed = evicted && drop_evicted(messages, evicted);
    int total = count_images(messages);
    int budget = ai_image_count_budget(m);
    if (total <= budget) return changed;
    clamp_t s = {MIN((int64_t)total, stepped_excess((int64_t)total - budget, budget)), 0, INT64_MAX, evicted};
    json_t *msg;
    json_arr_foreach(messages, i, msg) changed |= clamp_message(msg, &s);
    return changed;
}

/* normalizeModelContextMessages: STB-backed models never receive WebP; with images.noAutoResize on the
 * re-encoded WebP keeps its size, as admission does */
static bool stb_rewrite(json_t *messages, const ai_model_t *m) {
    if (!ai_model_lacks_webp(m)) return false;
    bool uncapped = settings_bool && settings_bool("images.noAutoResize", false);
    bool changed = false;
    json_t *msg, *b;
    json_arr_foreach(messages, i, msg) {
        json_t *c = json_get_arr(msg, "content");
        json_arr_foreach(c, k, b) {
            if (!is_image(b) || !is_webp_block(b) || !json_get_str(b, "data")) continue;
            char *d = NULL, *mm = NULL;
            if (stb_normalize(json_get_str(b, "data"), json_get_str(b, "mimeType"), uncapped, &d, &mm) == 0) {
                json_set(b, "data", json_str_own(d));
                json_set(b, "mimeType", json_str_own(mm));
            } else {
                replace_at(c, k, text_block(AI_WEBP_OMISSION_TEXT));
            }
            changed = true;
        }
    }
    return changed;
}

/* dropUnreadableContextImages */
static bool drop_unreadable(json_t *messages) {
    bool changed = false;
    json_t *msg, *b;
    json_arr_foreach(messages, i, msg) {
        json_t *c = input_content(msg);
        json_arr_foreach(c, k, b) {
            if (!is_image(b) || !inline_bytes(b)) continue;
            const char *mime = json_get_str(b, "mimeType");
            /* an unresolved blob reference: decoding its text payload is meaningless */
            char *why = ai_is_unresolved_blob_ref(json_get_str(b, "data")) ? xstrdup("unresolved blob reference")
                                                                          : img_decode_failure_reason(json_get_str(b, "data"), mime ? mime : "");
            if (!why) continue;
            char *t = xasprintf("[image omitted: undecodable %s data (%s)]", mime ? mime : "image", why);
            replace_at(c, k, text_block(t));
            free(t), free(why);
            changed = true;
        }
    }
    return changed;
}

static int64_t sent_image_bytes(const json_t *msg) {
    int64_t n = 0;
    json_t *b, *c = input_content((json_t *)msg);
    json_arr_foreach(c, k, b) if (is_image(b)) n += (int64_t)inline_bytes(b);
    return n;
}

/* request bytes around the images: every image's base64 emptied, tool-result details dropped */
static int64_t other_request_bytes(const json_t *messages, const json_t *system, const json_t *tools) {
    json_t *copy = json_clone(messages), *msg, *b;
    json_arr_foreach(copy, i, msg) {
        json_del(msg, "details");
        json_t *c = json_get_arr(msg, "content");
        json_arr_foreach(c, k, b) if (is_image(b)) json_set_str(b, "data", "");
    }
    char *s = json_dump(copy, 0);
    int64_t n = (int64_t)strlen(s);
    free(s);
    json_free(copy);
    if (system) {
        s = json_dump(system, 0);
        n += (int64_t)strlen(s);
        free(s);
    }
    if (tools) {
        s = json_dump(tools, 0);
        n += (int64_t)strlen(s);
        free(s);
    }
    return n;
}

#define REQUEST_ENVELOPE_BYTES 64000

/* clampProviderContextImageBytes */
static bool clamp_bytes(json_t *messages, const ai_model_t *m, const json_t *system, const json_t *tools, json_t *evicted) {
    int64_t budget = ai_inline_image_byte_budget(m);
    if (budget < 0) return false;
    int64_t inl = 0;
    json_t *msg;
    json_arr_foreach(messages, i, msg) inl += sent_image_bytes(msg);
    if (inl == 0) return false;
    int64_t body = ai_request_body_byte_limit(m);
    clamp_t s = {0, inl, budget, evicted};
    bool changed = false;
    if (body < 0) {
        if (inl <= budget) return false;
        s.budget = MAX(0, inl - stepped_excess(inl - budget, budget));
        json_arr_foreach(messages, i, msg) changed |= clamp_message(msg, &s);
        return changed;
    }
    int64_t room = body - REQUEST_ENVELOPE_BYTES - other_request_bytes(messages, system, tools);
    int64_t fit = MIN(budget, room);
    if (inl <= fit) return false;
    s.budget = fit > 0 ? MAX(0, inl - stepped_excess(inl - fit, fit)) : 0;
    /* keep the newest user message's and newest image-bearing tool result's images while they fit the room */
    ssize_t keep_user = -1, keep_tool = -1;
    int64_t kept = 0;
    bool have_user = false, have_tool = false;
    for (ssize_t i = (ssize_t)json_len(messages) - 1; i >= 0 && !(have_user && have_tool); i--) {
        json_t *mm = json_at(messages, (size_t)i);
        const char *role = json_get_str(mm, "role");
        if (!json_is_arr(json_get(mm, "content"))) continue;
        bool is_user = !have_user && str_eq(role, "user");
        if (!is_user && (have_tool || !str_eq(role, "toolResult"))) continue;
        int64_t bytes = sent_image_bytes(mm);
        if (is_user) have_user = true;
        else if (bytes > 0) have_tool = true;
        else continue;
        if (bytes == 0 || kept + bytes > room || room <= 0) continue;
        kept += bytes;
        if (is_user) keep_user = i;
        else keep_tool = i;
    }
    json_arr_foreach(messages, i, msg) {
        if ((ssize_t)i == keep_user || (ssize_t)i == keep_tool) continue;
        changed |= clamp_message(msg, &s);
    }
    return changed;
}

bool ai_prepare_context_images(json_t *messages, const ai_model_t *m, const json_t *system, const json_t *tools, json_t *evicted) {
    if (!json_is_arr(messages) || !m) return false;
    bool changed = false;
    if (m->input_image) changed |= clamp_count(messages, m, evicted);
    changed |= stb_rewrite(messages, m);
    changed |= drop_unreadable(messages);
    if (m->input_image) changed |= clamp_bytes(messages, m, system, tools, evicted);
    return changed;
}

/* ---------- prepareAnthropicImageContext ---------- */

#define ANTHROPIC_MANY_IMAGE_THRESHOLD 20
#define ANTHROPIC_MANY_IMAGE_MAX_DIMENSION 2000
#define ANTHROPIC_MAX_IMAGE_DIMENSION 8000
#define ANTHROPIC_MAX_IMAGE_PAYLOAD_BYTES (10 * 1024 * 1024)
#define ANTHROPIC_IMAGE_RESIZE_ATTEMPTS 4

#define ARES_SLOTS 64
typedef struct {
    uint64_t hash;
    size_t len;
    int maxdim;
    int64_t budget;
    bool used;
    char *data, *mime; /* NULL data = keep the block */
} ares_t;
static ares_t g_ares[ARES_SLOTS];
static pthread_mutex_t g_ares_mu = PTHREAD_MUTEX_INITIALIZER;

/* resizeAnthropicImageBlock; returns 0 with owned replacement, -1 to keep the block */
static int anthropic_resize(const char *b64, int maxdim, int64_t budget, char **data, char **mime) {
    size_t blen = strlen(b64), n = 0;
    unsigned char *bytes = base64_decode(b64, blen, &n);
    if (!bytes) return -1;
    img_meta_t meta;
    int rc = -1;
    img_t src = {0};
    if (!img_sniff(bytes, n, &meta) || meta.w <= 0 || meta.h <= 0) goto out;
    bool over_dim = meta.w > maxdim || meta.h > maxdim, over_budget = (int64_t)blen > budget;
    if (!over_dim && !over_budget) goto out;
    if (img_decode(bytes, n, &src, NULL, NULL) < 0) goto out;
    int w = src.w, h = src.h;
    double scale = MIN(1.0, MIN((double)maxdim / w, (double)maxdim / h));
    uint8_t *best = NULL;
    size_t best_len = 0;
    const char *best_mime = NULL;
    for (int attempt = 0; attempt < ANTHROPIC_IMAGE_RESIZE_ATTEMPTS; attempt++) {
        int tw = (int)MAX(1L, MIN((long)maxdim, (long)floor(w * scale + 0.5)));
        int th = (int)MAX(1L, MIN((long)maxdim, (long)floor(h * scale + 0.5)));
        img_t t = {0};
        if (img_resize(&src, tw, th, &t) < 0) break;
        size_t pl = 0, jl = 0;
        uint8_t *png = img_png_encode(&t, -1, &pl);
        uint8_t *jpg = img_jpeg_encode(&t, 85, &jl);
        img_free(&t);
        free(best);
        if (png && (!jpg || pl <= jl)) best = png, best_len = pl, best_mime = "image/png", free(jpg);
        else if (jpg) best = jpg, best_len = jl, best_mime = "image/jpeg", free(png);
        else best = NULL, best_len = 0;
        if (!best) break;
        int64_t encoded = (int64_t)((best_len + 2) / 3) * 4;
        if (encoded <= budget) break;
        if (tw == 1 && th == 1) break;
        scale *= MAX(0.25, sqrt((double)budget / (double)encoded) * 0.9);
    }
    if (best) {
        char *enc = base64_encode(best, best_len);
        free(best);
        if (!over_dim && strlen(enc) >= blen) {
            free(enc);
        } else {
            *data = enc;
            *mime = xstrdup(best_mime);
            rc = 0;
        }
    }
out:
    img_free(&src);
    free(bytes);
    return rc;
}

static int anthropic_resize_cached(const char *b64, int maxdim, int64_t budget, char **data, char **mime) {
    size_t len = strlen(b64);
    uint64_t h = img_hash(b64, len);
    ares_t *s = &g_ares[h % ARES_SLOTS];
    pthread_mutex_lock(&g_ares_mu);
    if (s->used && s->hash == h && s->len == len && s->maxdim == maxdim && s->budget == budget) {
        int rc = s->data ? 0 : -1;
        if (s->data) *data = xstrdup(s->data), *mime = xstrdup(s->mime);
        pthread_mutex_unlock(&g_ares_mu);
        return rc;
    }
    pthread_mutex_unlock(&g_ares_mu);
    char *d = NULL, *mm = NULL;
    int rc = anthropic_resize(b64, maxdim, budget, &d, &mm);
    pthread_mutex_lock(&g_ares_mu);
    free(s->data), free(s->mime);
    s->used = true, s->hash = h, s->len = len, s->maxdim = maxdim, s->budget = budget;
    s->data = rc == 0 ? xstrdup(d) : NULL;
    s->mime = rc == 0 ? xstrdup(mm) : NULL;
    pthread_mutex_unlock(&g_ares_mu);
    if (rc == 0) *data = d, *mime = mm;
    return rc;
}

bool ai_anthropic_prepare_images(json_t *messages, const ai_model_t *m) {
    if (!m || !m->input_image || !json_is_arr(messages)) return false;
    int count = count_images(messages);
    if (count == 0) return false;
    json_t *cd = model_compat_get(m, "maxImageDimension"), *cp = model_compat_get(m, "maxImagePayloadBytes");
    double cdv = json_is_num(cd) ? cd->u.num.d : 0, cpv = json_is_num(cp) ? cp->u.num.d : 0;
    int host_dim = cdv >= 1 ? (int)cdv : ANTHROPIC_MAX_IMAGE_DIMENSION;
    int64_t max_payload = cpv >= 1 ? (int64_t)cpv : ANTHROPIC_MAX_IMAGE_PAYLOAD_BYTES;
    /* a model whose edge for any count is known gets it at every count, so crossing the threshold changes no image already
     * sent (`many-image-max-edge`) */
    int64_t many_edge = policy_int(m, "manyImageMaxEdge");
    int maxdim = many_edge > 0                              ? (int)MIN(many_edge, (int64_t)host_dim)
                 : count > ANTHROPIC_MANY_IMAGE_THRESHOLD ? MIN(ANTHROPIC_MANY_IMAGE_MAX_DIMENSION, host_dim)
                                                          : host_dim;
    int64_t budget = (int64_t)floor((double)max_payload * 0.9);
    bool changed = false;
    json_t *msg, *b;
    json_arr_foreach(messages, i, msg) {
        json_t *c = input_content(msg);
        json_arr_foreach(c, k, b) {
            const char *d = is_image(b) ? json_get_str(b, "data") : NULL;
            if (!d || !*d) continue;
            char *nd = NULL, *nm = NULL;
            if (anthropic_resize_cached(d, maxdim, budget, &nd, &nm) != 0) continue;
            json_t *o = json_obj();
            json_set_str(o, "type", "image");
            json_set(o, "data", json_str_own(nd));
            json_set(o, "mimeType", json_str_own(nm));
            replace_at(c, k, o);
            changed = true;
        }
    }
    return changed;
}
