/* texttools.h - consent for running tool calls a model writes as text (omp session/text-tool-call-consent.ts,
 * tools.textToolCalls / tools.textToolCallModels).
 *
 * Such a call cannot be told from one that a file, page or image got the model to write out, so none runs until the user
 * allows it, and never on a host known to support native tool calls. What is learned first about a model elsewhere is kept
 * across sessions: allowed (tools.textToolCallModels), or it made a native call and has no need of text ones. Until either is
 * known the first attempt asks, at most once per process and model; later attempts, and those with no one to ask, show a
 * notice. omc's only text calls are edit payloads written in a reply (inline edit recovery). */
#ifndef OMC_TEXTTOOLS_H
#define OMC_TEXTTOOLS_H

#include "coding/app.h"

/* textToolCallsAllowed: whether calls `m` writes as text run. A project's settings have no say. */
bool text_tools_allowed(const ai_model_t *m);
/* noteNativeCall: remembers that `m` made a native tool call */
void text_tools_note_native(const ai_model_t *m);
/* ask({kind: "edit"}): whether the payload `written` of `m` may run, telling or asking the user when that is still open */
bool text_tools_ask_edit(app_t *a, const ai_model_t *m, const char *written);
/* /text-tools [on|off|reset|status]: the reply (owned), *failed when it is an error; NULL for a usage error */
#define TEXT_TOOLS_USAGE "Usage: /text-tools [on|off|reset|status]"
char *text_tools_command(const ai_model_t *m, const char *arg, bool *failed);

#endif
