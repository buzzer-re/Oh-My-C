/* imagegen.h - image generation for eval's `media.image` (see imagegen.c; the arguments are media.c's) */
#ifndef OMC_IMAGEGEN_H
#define OMC_IMAGEGEN_H

#include "coding/app.h"

typedef struct {
    char *text;     /* the summary the cell prints */
    char *reply;    /* the provider's own words, NULL when none */
    char *provider, *model;
    strvec_t paths, adjustments;
    json_t *usage;
} imagegen_out_t;

void imagegen_out_free(imagegen_out_t *o);

/* imageAvailability: "default" when a request without a model finds one, "explicit" when only naming one does, NULL when
 * no image model is usable; contacts no provider */
const char *imagegen_availability(const ai_model_t *session);

/* generateImageMedia: runs {subject, action?, scene?, composition?, lighting?, style?, text?, changes?, aspect_ratio?,
 * image_size?, images?: [{path}|{url}|{data, mime_type}], model?, output_path?, count?, output_format?} and saves the
 * images; false with *err (owned) */
bool imagegen_run(app_t *a, const json_t *params, const char *call, volatile sig_atomic_t *cancel, imagegen_out_t *out, char **err);

#endif
