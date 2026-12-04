/* imgquestion.h - `read <image>?q=<question>`: a vision model answers a question about an image (port of omp
 * utils/image-question.ts; the read tool wires it in tools/read.c). */
#ifndef OMC_IMGQUESTION_H
#define OMC_IMGQUESTION_H

#include "ai/ai.h"
#include "core/core.h"

/* images.questionRouting: "active" keeps image questions on the active model */
bool imgq_active_only(void);

/* resolveImageQuestionModel: the vision-capable model that answers, and the pattern that selected it (owned, may be
 * NULL); NULL with *err (owned) when none can. `active` is the session's active model (may be NULL). */
const ai_model_t *imgq_resolve(const ai_model_t *active, char **selected_pattern, char **err);

/* askImageQuestion: `question` about the image (base64 `data` of `mime`) to `model`; the answer text (owned), else NULL
 * with *err (owned). `app` (an app_t, may be NULL) journals the request; `cancel` is the caller's abort flag. */
char *imgq_ask(void *app, const ai_model_t *model, const char *selected_pattern, const char *data, const char *mime,
               const char *question, volatile sig_atomic_t *cancel, char **err);

#endif
