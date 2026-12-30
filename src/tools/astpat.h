/* astpat.h - the structural patterns of `astCondition` rules (omp matches these with ast-grep, Smart strictness).
 *
 * omc has no parsers: a pattern and the source are token trees (tokens nested by brackets), and `$X` / `$$$X` match runs
 * of tokens. For rules the matcher is strict: `$X` takes only what reads as one expression or type, and a match must
 * stand where the pattern's node could stand (not a member of a longer path, a declaration's name, or part of an
 * operator expression that binds tighter). When in doubt it does not match. docs/agent.md lists what patterns can't say. */
#ifndef OMC_ASTPAT_H
#define OMC_ASTPAT_H

#include "core/core.h"

typedef struct astpat astpat_t;

/* NULL with *err (owned) for a pattern the token tree cannot express */
astpat_t *astpat_compile(const char *pattern, char **err);
void astpat_free(astpat_t *p);
/* `ext`: the source file's extension without the dot, which names its language; an unknown one never matches */
bool astpat_matches(const astpat_t *p, const char *src, size_t len, const char *ext);

#endif
