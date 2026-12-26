/* media.h - a form's pictures for a Tern terminal (port of omp coding-agent/src/ui/forms/html-form/media.ts and the palette of
 * ui/transcript/figures/svg.ts) */
#ifndef OMC_UI_FORMS_MEDIA_H
#define OMC_UI_FORMS_MEDIA_H

#include "ui/forms/html_form.h"

/* Registers a loaded picture's bytes: `m->blob`, and `m->w` and `m->h` when its header says. False when it has none. */
bool form_media_blob(media_t *m);
/* An inline svg as a document of its own in the theme's colors, its `var(--fg)` tokens resolved, with a size from its viewBox
 * when it has none; owned */
char *form_standalone_svg(const char *markup);

#endif
