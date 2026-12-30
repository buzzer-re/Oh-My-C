/* omfgrule.h - the rule `/omfg` asks the model for, headless (port of omp coding-agent/src/modes/controllers/omfg-rule.ts): the reply's
 * JSON as a rule file, one repair of regexes escaped twice, and the check against what the assistant said and did before, whose
 * feedback goes back to the model. The controller is ui/omfg.c. */
#ifndef OMC_OMFGRULE_H
#define OMC_OMFGRULE_H

#include "coding/ttsr.h"

typedef struct {
    rule_t rule;
    char *file; /* the rule file's text */
} omfg_rule_t;
void omfg_rule_free(omfg_rule_t *r);

char *omfg_rule_json(const char *reply); /* extractGeneratedRuleJson: the reply's first balanced object (owned), NULL: none */
char *omfg_rule_name(const char *raw);   /* sanitizeRuleName: a file name of [a-z0-9_-] (owned), may be empty */
/* parseGeneratedRule: false with *err (owned) */
bool omfg_rule_parse(const char *reply, omfg_rule_t *out, char **err);

/* ttsr_ask() for the rule's question: 1 yes, 0 no, -1 with *err (owned) when the judge failed, without one when there is none. Several
 * threads call it at once. */
typedef int (*omfg_ask_t)(void *ud, const char *question, const ttsr_output_t *output, char **err);
typedef struct {
    bool matched;
    bool unjudged;  /* no judge could answer the rule's `question`; another rule does not fix that */
    char *feedback; /* why it did not match (owned) */
} omfg_check_t;
/* validateParsedRuleAgainstAssistantHistory: a rule that misses is tried once more with its conditions unescaped and stays that way when
 * it then matches (true) */
bool omfg_rule_check(omfg_rule_t *r, const ttsr_outputs_t *outputs, omfg_ask_t ask, void *ud, omfg_check_t *out);

#endif
