/* blobs.h - content-addressed image bytes shared by both backends (port of omp packages/tui/src/native/blobs.ts).
 * tsp_blob_register() is in native/connection.h. UI thread only. */
#ifndef OMC_TUI_NATIVE_BLOBS_H
#define OMC_TUI_NATIVE_BLOBS_H

#include "core/core.h"

typedef struct {
    void *data;
    size_t n;
    char *mime;
} tsp_blob_t;

/* the bytes registered under `id` (borrowed), NULL when none */
const tsp_blob_t *tsp_blob_get(const char *id);
/* forget the bytes of `id`: a terminal that loses the blob can no longer get it back */
void tsp_blob_release(const char *id);

#endif
