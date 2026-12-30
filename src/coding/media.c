/* media.c - eval's `media` namespace: `media.image.gen` and `media.image.edit` (port of tools/media/prelude-definition.ts
 * and the role-based half of tools/media/image.ts). omp's other actions (hosted fal models, speech, audio, video, meshes,
 * jobs) need its Stencil Cloud login or on-device models and are not in omc.
 * Only the host reads the arguments: the kernel sends them as the cell wrote them, positional and named. */
#include "coding/media.h"

#include "coding/imagegen.h"
#include "config/settings.h"
#include "core/fs.h"
#include "img/imgpipe.h"

#include <ctype.h>
#include <math.h>

const char *media_availability(app_t *a) {
    return settings_bool("media.enabled", true) ? imagegen_availability(a->model) : NULL;
}

/* ---------- arguments (bindArguments) ---------- */

static const json_t *first_defined(const json_t *p, const char *const *keys) {
    for (; *keys; keys++) {
        const json_t *v = json_get(p, *keys);
        if (v && !json_is_null(v)) return v;
    }
    return NULL;
}
#define PICK(p, ...) first_defined(p, (const char *const[]){__VA_ARGS__, NULL})

/* options under their camelCase names; false with *err when one is given twice */
static bool merge_options(json_t *params, const json_t *options, const char *op, char **err) {
    const char *k;
    json_t *v;
    json_obj_foreach(options, i, k, v) {
        sb_t b = SB_INIT;
        for (const char *p = k; *p; p++) {
            if (*p == '_' && p[1] >= 'a' && p[1] <= 'z') sb_putc(&b, (char)toupper((unsigned char)*++p));
            else sb_putc(&b, *p);
        }
        bool dup = json_get(params, sb_cstr(&b)) != NULL;
        if (dup) *err = xasprintf("media.%s: %s supplied twice.", op, sb_cstr(&b));
        else json_set(params, sb_cstr(&b), json_clone(v));
        sb_free(&b);
        if (dup) return false;
    }
    return true;
}

static json_t *bind_arguments(const char *op, bool edit, const json_t *args, const json_t *kwargs, char **err) {
    json_t *params = json_obj();
    const json_t *v;
    json_arr_foreach(args, i, v) {
        const char *key = edit ? (i == 0 ? "images" : i == 1 ? "prompt" : NULL) : i == 0 ? "prompt" : NULL;
        /* a file an earlier call returned is a value, any other dict is options */
        bool file = key && (json_get(v, "path") || json_get(v, "url") || json_get(v, "data"));
        if (json_is_obj(v) && !file) {
            if (!merge_options(params, v, op, err)) break;
            continue;
        }
        if (!key) {
            *err = xasprintf("media.%s takes %s and an optional options object.", op, edit ? "images, prompt" : "prompt");
            break;
        }
        if (!json_is_null(v)) json_set(params, key, json_clone(v));
    }
    if (!*err) merge_options(params, kwargs, op, err);
    if (!*err) return params;
    json_free(params);
    return NULL;
}

/* ---------- options (readRequest): what a value was changed to, or that it was dropped, goes to `notes` ---------- */

static void note(strvec_t *notes, char *owned) {
    if (strvec_contains(notes, owned)) free(owned);
    else strvec_push_own(notes, owned);
}

/* stringOption: owned text of a string, number or boolean; NULL when unset, or with *err for anything else */
static char *str_option(const json_t *v, const char *label, char **err) {
    if (!v) return NULL;
    if (json_is_str(v)) return xstrdup(json_sv(v));
    if (json_is_num(v) || json_is_bool(v)) return json_dump_js(v);
    if (!*err) *err = xasprintf("%s must be a string.", label);
    return NULL;
}

/* numberOption */
static bool num_option(const json_t *v, const char *label, bool scale_suffix, strvec_t *notes, double *out) {
    if (!v || json_is_null(v) || (json_is_str(v) && !*json_sv(v))) return false;
    if (json_is_num(v)) return *out = v->u.num.d, true;
    if (json_is_str(v)) {
        char *t = str_trim(json_sv(v)), *end;
        size_t n = strlen(t);
        if (scale_suffix && n && (t[n - 1] == 'x' || t[n - 1] == 'X')) t[n - 1] = 0;
        *out = strtod(t, &end);
        while (isspace((unsigned char)*end)) end++;
        bool ok = end != t && !*end && isfinite(*out);
        free(t);
        if (ok) return true;
    }
    char *s = json_dump_js(v);
    note(notes, xasprintf("ignored %s: invalid number %s", label, s));
    free(s);
    return false;
}

/* booleanOption: whether a boolean was given */
static bool bool_option(const json_t *v, const char *label, strvec_t *notes) {
    if (!v) return false;
    if (json_is_bool(v) || (json_is_num(v) && (v->u.num.d == 0 || v->u.num.d == 1))) return true;
    char *t = json_is_str(v) ? str_trim(json_sv(v)) : NULL;
    static const char *const words[] = {"true", "1", "yes", "on", "false", "0", "no", "off"};
    bool ok = false;
    for (size_t i = 0; t && i < ARRAY_LEN(words); i++) ok = ok || !strcasecmp(t, words[i]);
    free(t);
    if (ok) return true;
    char *s = json_dump_js(v);
    note(notes, xasprintf("ignored %s: invalid boolean %s", label, s));
    free(s);
    return false;
}

/* "<label>: normalized "<from>" -> "<to>"" when they differ */
static void note_normalized(strvec_t *notes, const char *label, const char *from, const char *to) {
    if (!strcmp(from, to)) return;
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s: normalized ", label);
    json_js_quote_sb(&b, from, strlen(from));
    sb_append(&b, " -> ");
    json_js_quote_sb(&b, to, strlen(to));
    note(notes, sb_detach(&b));
}

/* the trimmed text of a string option: owned, NULL when unset or blank */
static char *trimmed_option(const json_t *v, const char *label, char **err) {
    char *raw = str_option(v, label, err), *t = raw ? str_trim(raw) : NULL;
    free(raw);
    if (t && !*t) {
        free(t);
        t = NULL;
    }
    return t;
}

/* two numbers around one of `seps` (UTF-8 × allowed), blanks around it ignored; `whole` refuses fractions */
static bool two_numbers(const char *t, const char *seps, bool whole, double *a, double *b) {
    const char *p = t;
    for (int k = 0; k < 2; k++) {
        const char *s = p;
        while (isdigit((unsigned char)*p)) p++;
        if (p == s) return false;
        if (!whole && *p == '.' && isdigit((unsigned char)p[1]))
            for (p++; isdigit((unsigned char)*p); p++) {}
        *(k ? b : a) = strtod(s, NULL);
        if (k) break;
        while (isspace((unsigned char)*p)) p++;
        if (!strncmp(p, "\xc3\x97", 2)) p += 2;
        else if (*p && strchr(seps, *p)) p++;
        else return false;
        while (isspace((unsigned char)*p)) p++;
    }
    return !*p;
}

/* aspectRatioOption: `16 x 9` -> `16:9` */
static char *aspect_option(const json_t *v, strvec_t *notes, char **err) {
    char *t = trimmed_option(v, "aspectRatio", err);
    double w, h;
    if (!t) return NULL;
    if (!strcasecmp(t, "auto")) return strcpy(t, "auto");
    if (!two_numbers(t, ":xX/", false, &w, &h)) return t;
    sb_t b = SB_INIT;
    json_js_num_sb(&b, w);
    sb_putc(&b, ':');
    json_js_num_sb(&b, h);
    note_normalized(notes, "aspectRatio", t, sb_cstr(&b));
    free(t);
    return sb_detach(&b);
}

/* sizeOption: `1024 X 1024` -> `1024x1024` */
static char *size_option(const json_t *v, strvec_t *notes, char **err) {
    char *t = trimmed_option(v, "size", err);
    double w, h;
    if (!t || !two_numbers(t, "xX*", true, &w, &h)) return t;
    char *n = xasprintf("%.0fx%.0f", w, h);
    note_normalized(notes, "size", t, n);
    free(t);
    return n;
}

static void resolution_option(const json_t *v, strvec_t *notes, char **err) {
    char *raw = str_option(v, "resolution", err), *t = raw ? str_trim(raw) : NULL;
    if (t && *t) {
        static const struct {
            const char *from, *to;
        } names[] = {{"0.5k", "0.5K"}, {"512p", "0.5K"}, {"512", "0.5K"}, {"1k", "1K"},    {"720p", "1K"},  {"1080p", "1K"},
                     {"fhd", "1K"},    {"2k", "2K"},     {"1440p", "2K"}, {"qhd", "2K"},   {"4k", "4K"},    {"2160p", "4K"},
                     {"uhd", "4K"}};
        sb_t c = SB_INIT;
        for (const char *p = t; *p; p++)
            if (!isspace((unsigned char)*p)) sb_putc(&c, (char)tolower((unsigned char)*p));
        for (size_t i = 0; i < ARRAY_LEN(names); i++)
            if (!strcmp(sb_cstr(&c), names[i].from) && strcmp(t, names[i].to)) note_normalized(notes, "resolution", raw, names[i].to);
        sb_free(&c);
    }
    free(t);
    free(raw);
}

static char *format_option(const json_t *v, strvec_t *notes, char **err) {
    char *t = trimmed_option(v, "outputFormat", err);
    if (!t) return NULL;
    char *l = str_lower(t);
    const char *p = l;
    if (str_starts(p, "image/")) p += 6;
    if (*p == '.') p++;
    note_normalized(notes, "outputFormat", t, p);
    char *r = xstrdup(p);
    free(l);
    free(t);
    return r;
}

/* toImageRef -> the {path} | {url} | {data, mime_type} imagegen loads; pushed to `out`, false with *err */
static bool push_image_ref(json_t *out, const json_t *v, char **err) {
    if (json_is_arr(v)) {
        const json_t *x;
        json_arr_foreach(v, i, x) if (!json_is_null(x) && !push_image_ref(out, x, err)) return false;
        return true;
    }
    const char *s = json_sv(v), *key = "path", *mime = NULL;
    if (s) {
        if (str_starts(s, "data:")) key = "data";
    } else {
        static const char *const keys[] = {"path", "url", "data"};
        for (size_t i = 0; i < ARRAY_LEN(keys) && !s; i++) {
            const char *x = json_get_str(v, keys[i]);
            if (x && x[strspn(x, " \t\r\n")]) s = x, key = keys[i];
        }
        if (s && str_eq(key, "data")) {
            mime = json_get_str(v, "mimeType") ? json_get_str(v, "mimeType") : json_get_str(v, "mime_type");
            if (!mime && !str_starts(s + strspn(s, " \t\r\n"), "data:")) {
                *err = xstrdup("Base64 image input needs a mimeType.");
                return false;
            }
        }
    }
    if (!s || !s[strspn(s, " \t\r\n")]) {
        *err = xstrdup(json_is_str(v) ? "Image input must not be empty."
                                      : "Image input must be a path, URL, data URI, or { path } / { url } object.");
        return false;
    }
    json_t *r = json_obj();
    json_set_str(r, key, s);
    if (mime) json_set_str(r, "mime_type", mime);
    json_push(out, r);
    return true;
}

static const char *const KNOWN[] = {
    "action", "prompt", "subject", "instruction", "text", "object", "negativePrompt", "neg", "negative", "image", "images", "img",
    "imgs", "input", "inputImage", "inputImages", "references", "refs", "referenceImages", "mask", "maskImage", "boxes",
    "boxPrompts", "aspectRatio", "aspect", "ratio", "ar", "resolution", "res", "qualityTier", "size", "imageSize", "dimensions",
    "dims", "count", "n", "numImages", "samples", "outputFormat", "format", "mime", "seed", "guidanceScale", "cfg", "guidance",
    "steps", "numInferenceSteps", "inferenceSteps", "strength", "scale", "factor", "upscaleFactor", "targetResolution", "mode",
    "seamless", "creativity", "resemblance", "detail", "face", "outputMask", "refineForeground", "cropToBbox", "maskExpansion",
    "dilate", "dilatePixels", "preserveAlpha", "expand", "top", "right", "bottom", "left", "zoomOut", "zoomOutPercentage", "style",
    "scene", "composition", "lighting", "changes", "model", "outputPath", "out", "output", "saveTo", "path", "extra"};

/* a knob no role-based image model takes, checked like the ones that count and then reported dropped */
typedef struct {
    const char *label;
    enum { K_STR, K_NUM, K_SCALE, K_BOOL } kind;
    const char *keys[5];
} knob_t;

static void set_own(json_t *o, const char *key, char *owned) {
    if (owned) json_set(o, key, json_str_own(owned));
}

/* readRequest + runRoleBasedImage's request: the parameters imagegen_run takes, or NULL with *err */
static json_t *read_request(bool edit, const json_t *raw, strvec_t *notes, char **err) {
    static const knob_t before[] = {{"negativePrompt", K_STR, {"negativePrompt", "neg", "negative"}},
                                    {"targetResolution", K_STR, {"targetResolution"}}};
    static const knob_t after[] = {{"seed", K_NUM, {"seed"}},
                                   {"guidanceScale", K_NUM, {"guidanceScale", "cfg", "guidance"}},
                                   {"steps", K_NUM, {"steps", "numInferenceSteps", "inferenceSteps"}},
                                   {"strength", K_NUM, {"strength"}},
                                   {"scale", K_SCALE, {"scale", "factor", "upscaleFactor"}},
                                   {"seamless", K_BOOL, {"seamless"}},
                                   {"creativity", K_NUM, {"creativity"}},
                                   {"resemblance", K_NUM, {"resemblance"}},
                                   {"detail", K_NUM, {"detail"}},
                                   {"face", K_BOOL, {"face"}},
                                   {"outputMask", K_BOOL, {"outputMask"}},
                                   {"refineForeground", K_BOOL, {"refineForeground"}},
                                   {"cropToBbox", K_BOOL, {"cropToBbox"}},
                                   {"maskExpansion", K_NUM, {"maskExpansion", "dilate", "dilatePixels"}},
                                   {"preserveAlpha", K_BOOL, {"preserveAlpha"}},
                                   {"zoomOut", K_NUM, {"zoomOut", "zoomOutPercentage"}}};
    static const char *const dropped[] = {"negativePrompt", "seed", "guidanceScale", "steps", "strength", "resolution", "scale",
                                          "targetResolution", "mode", "seamless", "creativity", "resemblance", "detail", "face",
                                          "outputMask", "refineForeground", "cropToBbox", "maskExpansion", "preserveAlpha", "expand",
                                          "zoomOut"};
    json_t *p = json_obj(), *given = json_obj(); /* given: the labels of `dropped` the call set */
    const json_t *source = PICK(raw, "prompt", "subject", "instruction");
    char *prompt = str_option(source, "prompt", err);
    if (!prompt && !*err && json_get_str(raw, "text")) prompt = xstrdup(json_get_str(raw, "text"));
    bool blank = !prompt || !prompt[strspn(prompt, " \t\r\n")];
    json_set(p, "subject", json_str_own(prompt ? prompt : xstrdup("")));
    if (source && json_get_str(raw, "text")) json_set_str(p, "text", json_get_str(raw, "text"));
    const char *action = json_get_str(raw, "action");
    if (action && !str_eq(action, edit ? "edit" : "gen") && !str_eq(action, edit ? "image.edit" : "image.gen"))
        json_set_str(p, "action", action);
    for (size_t i = 0; i < ARRAY_LEN(before); i++) {
        char *s = str_option(first_defined(raw, before[i].keys), before[i].label, err);
        if (s) json_set_bool(given, before[i].label, true);
        free(s);
    }
    static const char *const words[] = {"style", "scene", "composition", "lighting"};
    for (size_t i = 0; i < ARRAY_LEN(words); i++) set_own(p, words[i], str_option(PICK(raw, words[i]), words[i], err));
    const json_t *ch = json_get(raw, "changes"), *x;
    json_t *changes = json_arr();
    if (json_is_str(ch)) json_push(changes, json_clone(ch));
    else json_arr_foreach(json_is_arr(ch) ? ch : NULL, i, x) {
        char *s = json_is_null(x) ? NULL : str_option(x, "changes", err);
        if (s) json_push(changes, json_str_own(s));
    }
    json_set(p, "changes", changes);

    const json_t *images = PICK(raw, "images", "imgs", "inputImages", "image", "img", "input", "inputImage");
    const json_t *refs = PICK(raw, "references", "refs", "referenceImages");
    json_t *inputs = json_arr();
    json_set(p, "images", inputs);
    if (edit) {
        size_t n = 0;
        if (!*err && images) push_image_ref(inputs, images, err), n = json_len(inputs);
        if (!*err && refs) push_image_ref(inputs, refs, err);
        if (!*err && PICK(raw, "mask", "maskImage"))
            *err = xstrdup("media.image.edit cannot take a mask: masked edits need omp's hosted image models, which omc does not "
                           "have. Describe the region in the prompt instead.");
        if (!*err && !n) *err = xstrdup("media.image.edit requires an input image.");
        if (!*err && blank) *err = xstrdup("media.image.edit requires a prompt when using a role-based image model.");
    } else {
        if (images) note(notes, xstrdup("ignored images: gen is text-to-image; use edit for image inputs"));
        if (refs) note(notes, xstrdup("ignored references: not supported by this action"));
        if (PICK(raw, "mask", "maskImage")) note(notes, xstrdup("ignored mask: not supported by gen"));
        if (!*err && blank) *err = xstrdup("media.image.gen requires a non-empty prompt.");
    }
    if (PICK(raw, "boxes", "boxPrompts")) note(notes, xasprintf("ignored boxes: not supported by %s", edit ? "edit" : "gen"));

    char *aspect = aspect_option(PICK(raw, "aspectRatio", "aspect", "ratio", "ar"), notes, err);
    char *size = size_option(PICK(raw, "size", "imageSize", "dimensions", "dims"), notes, err);
    const json_t *res = PICK(raw, "resolution", "res", "qualityTier");
    resolution_option(res, notes, err);
    if (res && !(json_is_str(res) && !json_sv(res)[strspn(json_sv(res), " \t\r\n")])) json_set_bool(given, "resolution", true);
    double num;
    const json_t *cv = PICK(raw, "count", "n", "numImages", "samples");
    if (num_option(cv, "count", false, notes, &num)) {
        double r = floor(num + 0.5);
        sb_t b = SB_INIT;
        if (r != num || r < 1) {
            sb_appendf(&b, "count: %s ", r < 1 ? "clamped" : "rounded");
            json_js_num_sb(&b, num);
            sb_append(&b, " -> ");
            json_js_num_sb(&b, r < 1 ? 1 : r);
            note(notes, xstrdup(sb_cstr(&b)));
        }
        sb_free(&b);
        json_set_int(p, "count", r < 1 ? 1 : (int64_t)MIN(r, 1e6));
    }
    set_own(p, "output_format", format_option(PICK(raw, "outputFormat", "format", "mime"), notes, err));
    for (size_t i = 0; i < ARRAY_LEN(after); i++) {
        const json_t *v = first_defined(raw, after[i].keys);
        if (after[i].kind == K_BOOL ? bool_option(v, after[i].label, notes)
                                    : num_option(v, after[i].label, after[i].kind == K_SCALE, notes, &num))
            json_set_bool(given, after[i].label, true);
    }
    char *mode = str_option(PICK(raw, "mode"), "mode", err);
    if (mode && (!strcasecmp(mode, "crisp") || !strcasecmp(mode, "creative"))) json_set_bool(given, "mode", true);
    free(mode);
    const json_t *expand = PICK(raw, "expand");
    if (expand && !json_is_obj(expand) && !*err) *err = xstrdup("expand must be an object with top, right, bottom, and left values.");
    static const char *const sides[] = {"top", "right", "bottom", "left"};
    for (size_t i = 0; i < ARRAY_LEN(sides); i++) {
        const json_t *v = json_get(expand, sides[i]);
        if (!v || json_is_null(v)) v = json_get(raw, sides[i]);
        char *label = xasprintf("expand.%s", sides[i]);
        if (num_option(v, label, false, notes, &num)) json_set_bool(given, "expand", true);
        free(label);
    }
    set_own(p, "model", trimmed_option(PICK(raw, "model"), "model", err));
    static const char *const outs[] = {"outputPath", "out", "output", "saveTo", "path"};
    for (size_t i = 0; i < ARRAY_LEN(outs) && !json_get(p, "output_path"); i++)
        if (json_get_str(raw, outs[i])) {
            char *t = str_trim(json_get_str(raw, outs[i]));
            if (*t) json_set_str(p, "output_path", t);
            free(t);
        }
    const json_t *extra = PICK(raw, "extra");
    if (extra && !json_is_obj(extra) && !*err) *err = xstrdup("extra must be an object of model-specific fields.");
    const char *k;
    json_t *v;
    json_obj_foreach(raw, i, k, v) {
        bool known = false;
        for (size_t j = 0; j < ARRAY_LEN(KNOWN) && !known; j++) known = !strcmp(k, KNOWN[j]);
        if (!known) note(notes, xasprintf("ignored %s: unknown option", k));
    }

    for (size_t i = 0; i < ARRAY_LEN(dropped); i++)
        if (json_get(given, dropped[i])) note(notes, xasprintf("ignored %s: not supported by role-based image models", dropped[i]));
    if (str_eq(aspect, "auto")) note(notes, xstrdup("ignored aspectRatio: auto is not supported by role-based image models"));
    else if (aspect) json_set_str(p, "aspect_ratio", aspect);
    double w, h;
    if (size && two_numbers(size, "x", true, &w, &h) && w > 0 && h > 0) json_set_str(p, "image_size", size);
    else if (size) note(notes, xasprintf("ignored size: %s is not supported by role-based image models", size));
    free(aspect);
    free(size);
    json_free(given);
    if (*err) {
        json_free(p);
        return NULL;
    }
    return p;
}

/* ---------- result ---------- */

#define MAX_INLINE_IMAGES 4
#define MAX_INLINE_IMAGE_BYTES (20u * 1024 * 1024)

/* runRoleBasedImage's outcome as the eval bridge returns it: {text?, details, images?} */
static json_t *outcome(const imagegen_out_t *g, const strvec_t *notes, bool silent) {
    json_t *files = json_arr(), *images = json_arr();
    for (size_t i = 0; i < g->paths.n; i++) {
        size_t n = 0;
        char *raw = fs_read(g->paths.v[i], &n);
        img_meta_t meta;
        bool known = raw && img_sniff((const uint8_t *)raw, n, &meta);
        json_t *f = json_obj();
        json_set_str(f, "path", g->paths.v[i]);
        json_set_int(f, "size", (int64_t)n);
        if (known) json_set_str(f, "contentType", img_fmt_mime(meta.fmt));
        json_set(f, "field", json_str_own(xasprintf("images[%zu]", i)));
        if (known) json_set_int(f, "width", meta.w), json_set_int(f, "height", meta.h);
        json_push(files, f);
        /* inlineImages: the first ones, sized for a model */
        img_resized_t rs;
        if (known && json_len(images) < MAX_INLINE_IMAGES && n <= MAX_INLINE_IMAGE_BYTES &&
            img_resize_image((const uint8_t *)raw, n, img_fmt_mime(meta.fmt), NULL, &rs, NULL) == 0) {
            if (!rs.decode_failed) {
                json_t *b = json_obj();
                json_set(b, "data", json_str_own(base64_encode(rs.buf, rs.len)));
                json_set_str(b, "mimeType", rs.mime);
                json_push(images, b);
            }
            img_resized_free(&rs);
        }
        free(raw);
    }
    json_t *d = json_obj(), *r = json_obj();
    json_set(d, "files", files);
    json_set_str(d, "model", g->model);
    json_set_str(d, "provider", g->provider);
    if (g->reply) json_set_str(d, "text", g->reply);
    if (notes->n) {
        json_t *adj = json_arr();
        for (size_t i = 0; i < notes->n; i++) json_push_str(adj, notes->v[i]);
        json_set(d, "adjustments", adj);
    }
    json_set(d, "usage", json_clone(g->usage));
    if (!silent) {
        char *all = strvec_join(notes, "; ");
        json_set(r, "text", notes->n && !strstr(g->text, "Adjusted:") ? json_str_own(xasprintf("%s\nAdjusted: %s", g->text, all))
                                                                     : json_str(g->text));
        free(all);
    }
    json_set(r, "details", d);
    if (json_len(images)) json_set(r, "images", images);
    else json_free(images);
    return r;
}

json_t *media_call(app_t *a, const json_t *parameters, const char *parent, volatile sig_atomic_t *cancel, char **err) {
    if (!media_availability(a)) {
        *err = xstrdup("Eval prelude \"media\" is not enabled in the current session.");
        return NULL;
    }
    char *uuid = uuid_v4(), *call = xasprintf("prelude-media-%s", uuid);
    free(uuid);
    json_t *out = NULL, *params = NULL, *req = NULL;
    strvec_t notes = {0};
    imagegen_out_t gen = {0};
    if (!app_approve_prelude(a, "media", parameters, call, parent, cancel, err)) goto done;
    const char *op = json_get_str(parameters, "op");
    const json_t *args = json_get(parameters, "args"), *kwargs = json_get(parameters, "kwargs");
    if (!op || !json_is_arr(args)) {
        *err = xstrdup("Expected a media method and arguments.");
        goto done;
    }
    bool edit = !strcmp(op, "image.edit");
    /* the approval may have outlasted a logout or a settings change */
    const char *available = edit || !strcmp(op, "image.gen") ? media_availability(a) : NULL;
    if (!available) {
        *err = xasprintf("media.%s is not available. Read help://eval/media for this session's actions.", op);
        goto done;
    }
    if (kwargs && !json_is_obj(kwargs)) {
        *err = xasprintf("media.%s expects named options.", op);
        goto done;
    }
    params = bind_arguments(op, edit, args, kwargs, err);
    if (!params) goto done;
    bool silent = json_get_bool(params, "silent", false);
    json_del(params, "silent");
    req = read_request(edit, params, &notes, err);
    if (!req) goto done;
    const char *model = json_get_str(req, "model");
    if (model && (str_starts(model, "fal/") || str_starts(model, "fal-ai/") || str_starts(model, "stencil/fal")))
        *err = xasprintf("Model %s runs on omp's hosted Stencil Cloud, which omc does not support.", model);
    else if (!model && str_eq(available, "explicit"))
        *err = xstrdup("No default image model is configured; pass `model` (a catalog selector).");
    else if (imagegen_run(a, req, call, cancel, &gen, err)) {
        for (size_t i = 0; i < gen.adjustments.n; i++) note(&notes, xstrdup(gen.adjustments.v[i]));
        out = outcome(&gen, &notes, silent);
    }
done:
    imagegen_out_free(&gen);
    strvec_free(&notes);
    json_free(params);
    json_free(req);
    free(call);
    return out;
}
