/* blobs.c - the process's blob registry (omp packages/tui/src/native/blobs.ts) */
#include "tui/native/blobs.h"
#include "tui/native/connection.h"

#include <openssl/evp.h>

static hmap_t g_blobs; /* id -> tsp_blob_t* */

void tsp_blob_register(const void *data, size_t n, const char *mime, char id[65]) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned mdn = 0;
    if (!EVP_Digest(data, n, md, &mdn, EVP_sha256(), NULL) || mdn != 32) die("sha256 failed");
    for (unsigned i = 0; i < 32; i++) snprintf(id + 2 * i, 3, "%02x", md[i]);
    if (hmap_has(&g_blobs, id)) return;
    tsp_blob_t *b = xmalloc(sizeof *b);
    b->data = xmalloc(n ? n : 1);
    if (n) memcpy(b->data, data, n);
    b->n = n;
    b->mime = xstrdup(mime ? mime : "");
    hmap_put(&g_blobs, id, b);
}

const tsp_blob_t *tsp_blob_get(const char *id) { return hmap_get(&g_blobs, id); }

void tsp_blob_release(const char *id) {
    tsp_blob_t *b = hmap_del(&g_blobs, id);
    if (!b) return;
    free(b->data);
    free(b->mime);
    free(b);
}
