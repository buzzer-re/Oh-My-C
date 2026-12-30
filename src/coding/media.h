/* media.h - eval's `media` namespace, cut down to images (see media.c) */
#ifndef OMC_MEDIA_H
#define OMC_MEDIA_H

#include "coding/app.h"

/* imageAvailability while media.enabled: "default", "explicit" or NULL (no `media` in eval) */
const char *media_availability(app_t *a);
/* one host call of the prelude, `{op: "image.gen"|"image.edit", args: [], kwargs: {}}`: asks for approval as `media`, runs it
 * and returns {text, details, images?} (owned), or NULL with *err (owned). `parent` is the eval call's id. */
json_t *media_call(app_t *a, const json_t *parameters, const char *parent, volatile sig_atomic_t *cancel, char **err);

#endif
