/* markup_defuse.h - keeps live markup out of the prompt of a model whose reply text is parsed (omp
 * packages/ai/src/utils/tool-markup-defuse.ts).
 *
 * A file, page or message holding markup the reply's scanners act on (a call grammar, an edit payload header, a
 * reasoning tag) would hand the model a call, or a way to hide its reply, that it only has to repeat. So on the wire
 * copy of a request each such opener gets a zero-width space, and one is taken back out of what the model copies into
 * call arguments and visible text. Stored history is never touched; tool definitions are never defused. omc has no
 * in-band tool dialect, so only the catalog's call grammar (`streamMarkupHealingPattern`), reasoning tags (off the
 * official endpoint), DeepSeek encoder tokens (`neutralizeDeepseekSpecialTokens`) and the sloppy edit headers (when the
 * request offers an edit payload tool) apply. */
#ifndef OMC_AI_MARKUP_DEFUSE_H
#define OMC_AI_MARKUP_DEFUSE_H

#include "ai/ai.h"

/* writesToolCallsAsText: text `m` writes may become a call (no tool calling at all, or a catalog call grammar) and
 * `text_tool_calls` (the tools.textToolCalls setting) allows it */
bool md_writes_tool_calls_as_text(const ai_model_t *m, bool text_tool_calls);

/* withDefusedToolMarkup's wire copy: when anything in `in` needs defusing, fills `out` with a defused view (system
 * prompt and messages; unchanged entries are borrowed from `in`) and returns a handle for md_wire_restore_call /
 * md_wire_free; NULL when the request dispatches as it is (`out` then copies `in`, marked defused when a layer applies
 * but nothing needed it). Never for cursor-agent. */
typedef struct md_wire md_wire_t;
md_wire_t *md_wire_defuse(const ai_model_t *m, const ai_context_t *in, ai_context_t *out);
/* the arguments of a call the reply made, restored once (a block is restored at its toolcall_end and seen again in
 * the final message) */
void md_wire_restore_call(md_wire_t *w, json_t *tool_call);
void md_wire_restore_message(md_wire_t *w, json_t *message);
void md_wire_free(md_wire_t *w);

/* restoreReplyText: `message`'s visible text restored, once every recovery that reads it has run. A signed Anthropic
 * Messages reply records what was restored (`restoredMarkup`), to be replayed as written. `edit_payload`: the
 * request offered an edit payload tool, so its edit headers were defused too. */
void md_restore_reply_text(json_t *message, const ai_model_t *m, bool edit_payload);
/* restoreToolMarkup(text, model, undefined, true): text that becomes an edit payload tool's argument (a recovered inline
 * edit); a copied edit header stays defused for the payload parser. Owned, or NULL when unchanged. */
char *md_restore_edit_payload(const char *text, const ai_model_t *m);

/* the raw defuse/restore passes for one opener set, for tests: "content" / "instructions" / "editResults" of the layer
 * for `m` and `edit_payload`. Owned, or NULL when unchanged (or no layer applies). */
char *md_defuse_text(const ai_model_t *m, bool edit_payload, const char *layer, const char *text);
char *md_restore_text(const ai_model_t *m, bool edit_payload, const char *layer, const char *text);

#endif
