/* shakedelta.c - model-only shake edits (see shakedelta.h; omp session/shake-delta.ts, agent compaction/shake.ts
 * applyShakeRegions) */
#include "session/shakedelta.h"

#include <stdint.h>
#include <string.h>

#include "core/core.h"

#define COLLAPSED_CALL_STUB_TOKENS 12
#define TRUNCATION_NOTICE "\n\n[Session persistence truncated large content]"

static char *hex64(uint64_t v) { return xasprintf("%llx", (unsigned long long)v); }

char *shake_digest(const char *s, size_t n) { return hex64(hash_wyhash(0, s, n)); }

char *shake_result_digest(const json_t *content) {
    uint64_t h = 0;
    const json_t *b;
    json_arr_foreach((json_t *)content, i, b) {
        if (!str_eq(json_get_str(b, "type"), "text")) continue;
        const char *t = json_get_str(b, "text");
        h = hash_wyhash(h, t ? t : "", t ? strlen(t) : 0);
    }
    return hex64(h);
}

/* UTF-8 sequence length at p (1 for invalid bytes, which JS decoding turns into one U+FFFD) */
static size_t seq_len(const unsigned char *p, size_t left) {
    size_t n = *p < 0x80 ? 1 : (*p >> 5) == 6 ? 2 : (*p >> 4) == 14 ? 3 : (*p >> 3) == 30 ? 4 : 1;
    return n > left ? 1 : n;
}

size_t shake_utf16_len(const char *s, size_t bytes) {
    size_t units = 0;
    for (size_t i = 0; i < bytes;) {
        size_t n = seq_len((const unsigned char *)s + i, bytes - i);
        units += n == 4 ? 2 : 1;
        i += n;
    }
    return units;
}

/* the byte offset of UTF-16 offset `units` in `s`; false when it is past the end or splits a surrogate pair */
static bool byte_at(const char *s, size_t len, size_t units, size_t *out) {
    size_t u = 0, i = 0;
    while (u < units && i < len) {
        size_t n = seq_len((const unsigned char *)s + i, len - i);
        u += n == 4 ? 2 : 1;
        i += n;
    }
    if (u != units) return false;
    *out = i;
    return true;
}

bool shake_is_delta(const json_t *e) {
    const char *ct = json_get_str(e, "customType");
    return str_eq(json_get_str(e, "type"), "custom") && ct && str_starts(ct, SHAKE_DELTA_TYPE);
}

static bool nonneg(const json_t *v) { return json_is_num(v) && v->is_int && v->u.num.i >= 0; }

/* the edit is well-formed (isEdit) */
static bool valid_op(const json_t *op) {
    if (!json_is_obj(op) || !json_get_str(op, "entryId")) return false;
    const char *k = json_get_str(op, "kind");
    if (str_eq(k, "images") || str_eq(k, "thinking") || str_eq(k, "suppressNote")) return true;
    if (str_eq(k, "prune")) return json_get_str(op, "toolCallId") && json_get_str(op, "notice");
    const char *lv = json_get_str(op, "level");
    if (!json_get_str(op, "replacement") || !nonneg(json_get(op, "replacementTokens")) ||
        !(str_eq(lv, "compact") || str_eq(lv, "elide") || str_eq(lv, "collapse")))
        return false;
    if (str_eq(k, "toolResult")) return json_get_str(op, "toolCallId") && json_get_str(op, "digest");
    if (str_eq(k, "toolExchange"))
        return json_get_str(op, "assistantId") && json_get_str(op, "toolName") && json_get_str(op, "toolCallId") &&
               nonneg(json_get(op, "callTokens"));
    if (str_eq(k, "block") || str_eq(k, "prose")) {
        const json_t *bi = json_get(op, "blockIndex");
        return (nonneg(bi) || (json_is_num(bi) && bi->is_int && bi->u.num.i == -1)) && nonneg(json_get(op, "start")) &&
               nonneg(json_get(op, "end")) && json_get_int(op, "start", 0) < json_get_int(op, "end", 0) &&
               nonneg(json_get(op, "tokens")) && json_get_str(op, "digest");
    }
    return false;
}

/* stampShakeRewrite: a rewrite invalidates the signed thinking of every later turn, whose signature covers it (the replay reads
 * the stamp); never moved back in time */
static void stamp(json_t *owner, int64_t at) { json_set_int(owner, "shakeRewriteAt", MAX(json_get_int(owner, "shakeRewriteAt", at), at)); }

static json_t *message_of(json_t *e) { return str_eq(json_get_str(e, "type"), "message") ? json_get_obj(e, "message") : NULL; }

/* stripImagesFromArrayContent: never an empty content array */
static int strip_images(json_t *owner) {
    json_t *c = json_get_arr(owner, "content");
    if (!c) return 0;
    json_t *kept = json_arr(), *b;
    int removed = 0;
    json_arr_foreach(c, i, b) {
        if (str_eq(json_get_str(b, "type"), "image")) removed++;
        else json_push(kept, json_clone(b));
    }
    if (!removed) {
        json_free(kept);
        return 0;
    }
    if (!json_len(kept)) json_push(kept, json_parse_str("{\"type\":\"text\",\"text\":\"[image removed]\"}"));
    json_set(owner, "content", kept);
    return removed;
}

static int message_images(const json_t *m) {
    const json_t *b, *f;
    int n = 0;
    json_arr_foreach(json_get_arr(m, "content"), i, b) n += str_eq(json_get_str(b, "type"), "image");
    json_arr_foreach(json_get_arr(m, "images"), i, b) n++;
    json_arr_foreach(json_get_arr(json_get_obj(m, "details"), "images"), i, b) n += str_eq(json_get_str(b, "type"), "image");
    json_arr_foreach(json_get_arr(m, "files"), i, f) n += json_get(f, "image") != NULL;
    return n;
}

/* applyShakeImages: the images a message (or custom message) carries leave the model view */
static void apply_images(json_t *e, int64_t at) {
    json_t *m = message_of(e);
    if (!m) {
        if (str_eq(json_get_str(e, "type"), "custom_message") && strip_images(e)) stamp(e, at);
        return;
    }
    if (message_images(m)) stamp(m, at);
    const char *role = json_get_str(m, "role");
    if (str_eq(role, "bashExecution")) {
        json_del(m, "images");
    } else if (str_eq(role, "user") || str_eq(role, "developer") || str_eq(role, "custom") || str_eq(role, "hookMessage")) {
        strip_images(m);
    } else if (str_eq(role, "toolResult")) {
        strip_images(m);
        json_t *imgs = json_get_arr(json_get_obj(m, "details"), "images");
        for (size_t i = json_len(imgs); i-- > 0;)
            if (str_eq(json_get_str(json_at(imgs, i), "type"), "image")) json_free(json_arr_remove(imgs, i));
    } else if (str_eq(role, "fileMention")) {
        json_t *f;
        json_arr_foreach(json_get_arr(m, "files"), i, f) json_del(f, "image");
    }
}

static void suppress_note(json_t *e, int64_t at) {
    json_t *m = message_of(e);
    json_t *owner = m && str_eq(json_get_str(m, "role"), "custom") ? m : str_eq(json_get_str(e, "type"), "custom_message") ? e : NULL;
    if (!owner || !str_eq(json_get_str(owner, "customType"), "interrupted-thinking")) return;
    json_set_str(owner, "content", "");
    json_set_bool(owner, "excludeFromContext", true);
    stamp(owner, at);
}

/* a queued region edit (ShakeApplicationItem) */
typedef struct {
    const json_t *op;
    json_t *entry;
    json_t *assistant; /* toolExchange */
    int block;         /* block / prose: the matched slot (-1: string content) */
    size_t start, end; /* byte offsets */
} item_t;

typedef VEC(item_t) items_t;

/* the text a block/prose op addresses: content string (block -1) or content[block].text */
static const char *slot_text(json_t *owner, int block) {
    json_t *c = json_get(owner, "content");
    if (block < 0) return json_is_str(c) ? json_sv(c) : NULL;
    json_t *b = json_at(c, (size_t)block);
    return str_eq(json_get_str(b, "type"), "text") ? json_get_str(b, "text") : NULL;
}

/* spliceSlot's match: the digest of [start, end), or of the persisted prefix of a truncated text */
static bool match_span(const json_t *op, const char *text, size_t *bs, size_t *be) {
    size_t len = strlen(text);
    size_t start = (size_t)json_get_int(op, "start", 0), end = (size_t)json_get_int(op, "end", 0);
    if (!byte_at(text, len, start, bs)) return false;
    if (byte_at(text, len, end, be)) {
        char *d = shake_digest(text + *bs, *be - *bs);
        bool ok = str_eq(d, json_get_str(op, "digest"));
        free(d);
        if (ok) return true;
    }
    const json_t *disk = json_get_obj(op, "persisted");
    size_t nl = strlen(TRUNCATION_NOTICE);
    if (!disk || len < nl || strcmp(text + len - nl, TRUNCATION_NOTICE) || !nonneg(json_get(disk, "end"))) return false;
    size_t dend = (size_t)json_get_int(disk, "end", 0);
    if (dend <= start || !byte_at(text, len, dend, be)) return false;
    char *d = shake_digest(text + *bs, *be - *bs);
    bool ok = str_eq(d, json_get_str(disk, "digest"));
    free(d);
    return ok;
}

static void queue_splice(items_t *items, const json_t *op, json_t *e) {
    json_t *m = message_of(e);
    json_t *owner = m ? m : e;
    int bi = (int)json_get_int(op, "blockIndex", 0);
    item_t it = {.op = op, .entry = e, .block = bi};
    const char *text = slot_text(owner, bi);
    if (text && match_span(op, text, &it.start, &it.end)) {
        vec_push(items, it);
        return;
    }
    if (bi < 0) return;
    /* removing an earlier image may shift the slot: only rebind an unambiguous match */
    bool found = false;
    item_t hit = it;
    json_t *c = json_get_arr(owner, "content"), *b;
    json_arr_foreach(c, i, b) {
        const char *t = str_eq(json_get_str(b, "type"), "text") ? json_get_str(b, "text") : NULL;
        size_t s, en;
        if (!t || !match_span(op, t, &s, &en)) continue;
        if (found) return;
        found = true;
        hit.block = (int)i, hit.start = s, hit.end = en;
    }
    if (found) vec_push(items, hit);
}

static void queue(items_t *items, json_t *path, hmap_t *idx, const json_t *op, int64_t at) {
    void *pos = json_get_str(op, "entryId") ? hmap_get(idx, json_get_str(op, "entryId")) : NULL;
    if (!pos) return;
    json_t *e = json_at(path, (size_t)(uintptr_t)pos - 1);
    const char *t = json_get_str(e, "type");
    if (!str_eq(t, "message") && !str_eq(t, "custom_message")) return;
    const char *k = json_get_str(op, "kind");
    if (str_eq(k, "images")) {
        apply_images(e, at);
        return;
    }
    if (str_eq(k, "suppressNote")) {
        suppress_note(e, at);
        return;
    }
    if (str_eq(k, "block") || str_eq(k, "prose")) {
        queue_splice(items, op, e);
        return;
    }
    json_t *m = message_of(e);
    if (!m) return;
    const char *role = json_get_str(m, "role");
    if (str_eq(k, "thinking")) {
        if (str_eq(role, "assistant")) vec_push(items, ((item_t){.op = op, .entry = e}));
        return;
    }
    if (!str_eq(role, "toolResult") || !str_eq(json_get_str(m, "toolCallId"), json_get_str(op, "toolCallId"))) return;
    if (str_eq(k, "prune")) { /* a stale-result prune (omp 6de152e43b): the notice replaces the content */
        if (json_get(m, "collapsedAt") || json_get_bool(m, "collapsedStub", false)) return;
        json_t *c = json_arr(), *blk = json_obj();
        json_set_str(blk, "type", "text");
        json_set_str(blk, "text", json_get_str(op, "notice"));
        json_push(c, blk);
        json_set(m, "content", c);
        json_set_int(m, "prunedAt", at);
        return;
    }
    if (str_eq(k, "toolResult")) {
        char *d = shake_result_digest(json_get_arr(m, "content"));
        bool ok = str_eq(d, json_get_str(op, "digest")) || str_eq(d, json_get_str(op, "persistedDigest"));
        free(d);
        if (ok) vec_push(items, ((item_t){.op = op, .entry = e}));
        return;
    }
    if (!str_eq(k, "toolExchange") || json_get(m, "collapsedAt") || json_get_bool(m, "collapsedStub", false)) return;
    pos = json_get_str(op, "assistantId") ? hmap_get(idx, json_get_str(op, "assistantId")) : NULL;
    if (!pos) return;
    json_t *am = message_of(json_at(path, (size_t)(uintptr_t)pos - 1));
    if (!str_eq(json_get_str(am, "role"), "assistant")) return;
    bool has = false;
    json_t *b;
    json_arr_foreach(json_get_arr(am, "content"), i, b) has |= str_eq(json_get_str(b, "type"), "toolCall") &&
                                                              str_eq(json_get_str(b, "id"), json_get_str(op, "toolCallId")) &&
                                                              str_eq(json_get_str(b, "name"), json_get_str(op, "toolName"));
    if (has) vec_push(items, ((item_t){.op = op, .entry = e, .assistant = am}));
}

/* collapsedExchangeNote: the harness's note in the collapsed result (never assistant text, omp #22412) */
static char *collapsed_note(const char *tool, const char *replacement) {
    const char *r = strstr(replacement, "\xe2\x80\x94 recover: ");
    if (!r) return xasprintf("[collapsed 1 tool call (%s)]", tool);
    r += strlen("\xe2\x80\x94 recover: ");
    size_t n = strcspn(r, " \t\n\r\f\v");
    return n ? xasprintf("[collapsed 1 tool call (%s) \xe2\x80\x94 recover: %.*s]", tool, (int)n, r)
             : xasprintf("[collapsed 1 tool call (%s)]", tool);
}

static void add_elided(json_t *m, int64_t tokens) {
    json_set_int(m, "elidedOutputTokens", json_get_int(m, "elidedOutputTokens", 0) + MAX(0, tokens));
}

static void apply_item(const item_t *it, int64_t at) {
    const json_t *op = it->op;
    const char *k = json_get_str(op, "kind");
    const char *repl = json_get_str(op, "replacement");
    json_t *m = message_of(it->entry);
    if (str_eq(k, "toolResult")) {
        json_t *c = json_get_arr(m, "content"), *kept = json_arr(), *b;
        bool replaced = false, any = false;
        json_arr_foreach(c, i, b) any |= str_eq(json_get_str(b, "type"), "text") && json_get_str(b, "text") && *json_get_str(b, "text");
        if (!any) {
            json_free(kept);
            return;
        }
        json_arr_foreach(c, i, b) {
            if (!str_eq(json_get_str(b, "type"), "text")) json_push(kept, json_clone(b));
            else if (!replaced && json_get_str(b, "text") && *json_get_str(b, "text")) {
                json_t *tb = json_obj();
                json_set_str(tb, "type", "text");
                json_set_str(tb, "text", repl);
                json_push(kept, tb);
                replaced = true;
            }
        }
        json_set(m, "content", kept);
        if (str_eq(json_get_str(op, "level"), "elide")) json_set_int(m, "prunedAt", at);
        else if (str_eq(json_get_str(op, "level"), "compact")) json_set_int(m, "compactedAt", at);
        return;
    }
    if (str_eq(k, "block") || str_eq(k, "prose")) {
        json_t *owner = m ? m : it->entry;
        const char *text = slot_text(owner, it->block);
        if (!text || it->end > strlen(text) || it->start > it->end) return;
        if (it->end - it->start == strlen(repl) && !strncmp(text + it->start, repl, it->end - it->start)) return;
        char *nt = xasprintf("%.*s%s%s", (int)it->start, text, repl, text + it->end);
        if (it->block < 0) json_set(owner, "content", json_str_own(nt));
        else json_set(json_at(json_get_arr(owner, "content"), (size_t)it->block), "text", json_str_own(nt));
        stamp(owner, at);
        if (m && str_eq(json_get_str(m, "role"), "assistant"))
            add_elided(m, json_get_int(op, "tokens", 0) - json_get_int(op, "replacementTokens", 0));
    }
}

/* applyCollapsedExchanges: an emptied call plus a one-line note in its result */
static void apply_exchange(const item_t *it, int64_t at) {
    json_t *m = message_of(it->entry);
    json_t *c = json_arr(), *tb = json_obj();
    json_set_str(tb, "type", "text");
    json_set(tb, "text", json_str_own(collapsed_note(json_get_str(it->op, "toolName"), json_get_str(it->op, "replacement"))));
    json_push(c, tb);
    json_set(m, "content", c);
    json_del(m, "useless");
    json_set_bool(m, "collapsedStub", true);
    stamp(m, at);
    stamp(it->assistant, at);
    json_t *b;
    json_arr_foreach(json_get_arr(it->assistant, "content"), i, b) {
        if (!str_eq(json_get_str(b, "type"), "toolCall") || !str_eq(json_get_str(b, "id"), json_get_str(it->op, "toolCallId"))) continue;
        json_del(b, "rawBlock");
        json_del(b, "thoughtSignature");
        json_set(b, "arguments", json_obj());
        add_elided(it->assistant, json_get_int(it->op, "callTokens", 0) - COLLAPSED_CALL_STUB_TOKENS);
    }
}

static void strip_thinking(json_t *m, int64_t at) {
    json_t *c = json_get_arr(m, "content");
    size_t before = json_len(c);
    for (size_t i = json_len(c); i-- > 0;) {
        const char *t = json_get_str(json_at(c, i), "type");
        if (str_eq(t, "thinking") || str_eq(t, "redactedThinking")) json_free(json_arr_remove(c, i));
    }
    if (json_len(c) < before) stamp(m, at);
}

static int64_t item_start(const item_t *it) {
    const char *k = json_get_str(it->op, "kind");
    return str_eq(k, "block") || str_eq(k, "prose") ? (int64_t)json_get_int(it->op, "start", 0) : -1;
}

/* applyShakeRegions: splices highest start first, then collapsed exchanges, then thinking (it shifts indexes) */
static void apply_pass(items_t *items, int64_t at) {
    for (size_t i = 1; i < items->n; i++) { /* stable insertion sort by start, descending */
        item_t x = items->v[i];
        size_t j = i;
        while (j > 0 && item_start(&items->v[j - 1]) < item_start(&x)) {
            items->v[j] = items->v[j - 1];
            j--;
        }
        items->v[j] = x;
    }
    for (size_t i = 0; i < items->n; i++) {
        const char *k = json_get_str(items->v[i].op, "kind");
        if (!str_eq(k, "thinking") && !str_eq(k, "toolExchange")) apply_item(&items->v[i], at);
    }
    for (size_t i = 0; i < items->n; i++)
        if (str_eq(json_get_str(items->v[i].op, "kind"), "toolExchange")) apply_exchange(&items->v[i], at);
    for (size_t i = 0; i < items->n; i++)
        if (str_eq(json_get_str(items->v[i].op, "kind"), "thinking")) strip_thinking(message_of(items->v[i].entry), at);
}

bool shake_project_branch(json_t *path) {
    bool any = false;
    json_t *e;
    json_arr_foreach(path, i, e) any |= str_eq(json_get_str(e, "type"), "custom") && str_eq(json_get_str(e, "customType"), SHAKE_DELTA_TYPE);
    if (!any) return false;
    hmap_t idx;
    hmap_init(&idx);
    json_arr_foreach(path, i, e) {
        const char *id = json_get_str(e, "id");
        if (str_eq(json_get_str(e, "type"), "custom") && str_eq(json_get_str(e, "customType"), SHAKE_DELTA_TYPE)) {
            /* consumed, so projecting this view again is inert; the tree keeps its topology */
            json_t *d = json_take(e, "data");
            json_set_str(e, "customType", SHAKE_DELTA_TYPE ":applied");
            if (!(id && hmap_has(&idx, id)) && json_is_obj(d) && nonneg(json_get(d, "at")) && json_get_arr(d, "ops")) {
                items_t items = {0};
                const json_t *op;
                json_arr_foreach(json_get_arr(d, "ops"), k, op) if (valid_op(op)) queue(&items, path, &idx, op, json_get_int(d, "at", 0));
                apply_pass(&items, json_get_int(d, "at", 0));
                vec_free(&items);
            }
            json_free(d);
        }
        if (id) hmap_put(&idx, id, (void *)(uintptr_t)(i + 1));
    }
    hmap_free(&idx, NULL);
    return true;
}
