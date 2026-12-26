/* modelrank.h - ranks models by a query: text relevance, then the user's own models and providers, then the display order (port
 * of ModelItemRanker, buildSearchAffinity and parseProviderScopedQuery in omp modes/view-model/overlays/model-browser.ts). */
#ifndef OMC_UI_MODELRANK_H
#define OMC_UI_MODELRANK_H

#include "ui/modelbrowser.h"

typedef struct ui_model_rank ui_model_rank_t;

/* `b`'s items with its roles and MRU order: what no query changes is computed once. `b` must keep them meanwhile. `names`: the
 * names of models and providers are searched too (modelSearchText), not only `provider/id`. */
ui_model_rank_t *ui_model_rank_new(const ui_model_browser_t *b, bool names);
void ui_model_rank_free(ui_model_rank_t *r);
/* the items `query` finds, best first (owned); a `provider/model` query lists the models of the providers it prefixes first. A
 * blank one: all, as they are */
size_t *ui_model_rank_query(const ui_model_rank_t *r, const char *query, size_t *n);
/* how many of `provider`'s items (NULL: of all) the whole of `query` matches */
bool ui_model_rank_matches(const ui_model_rank_t *r, size_t item, const tui_fuzzy_query_t *query);

char *ui_model_compact(const char *s); /* compactModelSearchText: lowercase, without punctuation (owned) */
/* The compact provider prefix of a `provider/model` query (owned) and its model part in `query`; NULL for any other query. */
char *ui_model_scoped_query(const char *query, const char **model);

#endif
