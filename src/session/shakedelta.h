/* shakedelta.h - model-only shake edits (omp session/shake-delta.ts, 7a1e40092d, efd53c27ef).
 *
 * A shake (or image / thinking drop) no longer rewrites history: it appends a `shake-delta-v1` custom entry whose ops
 * edit only the model's view of its ancestors, so the transcript keeps the original messages. Ops address entries by
 * id and check a digest of the text they replace (Bun.hash.wyhash, hex), so an op whose target changed is skipped:
 *   images | thinking | suppressNote                                   {kind, entryId}
 *   prune       {kind, entryId, toolCallId, notice}: a stale-result prune, the notice replaces the result's content
 *   toolResult  {entryId, toolCallId, digest, persistedDigest?, replacement, replacementTokens, level}
 *   block|prose {entryId, blockIndex (-1: string content), start, end (UTF-16 offsets), tokens, digest, persisted?, ...}
 *   toolExchange {entryId, assistantId, toolCallId, toolName, callTokens, ...}: emptied call + note in the result
 * The legacy `toolCallArg` op is never replayed (efd53c27ef: a call input is never rewritten in place). */
#ifndef OMC_SHAKEDELTA_H
#define OMC_SHAKEDELTA_H

#include <stdbool.h>
#include <stddef.h>

#include "core/json.h"

#define SHAKE_DELTA_TYPE "shake-delta-v1"

/* projectShakeBranch on a root-to-leaf path this caller owns: applies each delta to the entries before it, in order,
 * and consumes the delta entries (customType `shake-delta-v1:applied`, data dropped). Returns whether one was found. */
bool shake_project_branch(json_t *path);
/* the custom entry type is a shake delta (applied or not) */
bool shake_is_delta(const json_t *entry);

/* digest of text: Bun.hash.wyhash(text, 0n).toString(16) (owned) */
char *shake_digest(const char *s, size_t n);
/* resultDigest: the text blocks chained through wyhash (owned) */
char *shake_result_digest(const json_t *content);
/* UTF-16 code units of the first `bytes` bytes of UTF-8 `s` */
size_t shake_utf16_len(const char *s, size_t bytes);

#endif
