/* endpoint_type.h - endpoint types: the serving engine or gateway behind a custom provider (omp
 * coding-agent config/provider-endpoint-type.ts, config/closest-value.ts, config/endpoint-type-probe.ts and catalog
 * compat/endpoint-detection.ts). models.yml names one with provider-level `type`; otherwise `discovery.type` or the
 * provider's own name implies it, else a cached GET-only fingerprint of the endpoint. Models of the provider carry it as
 * `providerType`, so that engine's catalog rules apply under any provider name.
 *
 * omp caches detections in models.db; omc keeps the same rows in <agent dir>/endpoint-types.json
 * ({"rows":[{provider, base_url, detection}]}, detection the JSON text omp stores), written atomically under a flock. */
#ifndef OMC_AI_ENDPOINT_TYPE_H
#define OMC_AI_ENDPOINT_TYPE_H

#include "core/json.h"

/* closestValue: the vocabulary value `value` stands for (an alias, the same spelling up to case and punctuation, the
 * only value it abbreviates, else the only value within two edits), or NULL. Borrowed from vocab/aliases. */
const char *et_closest_value(const char *value, const char *const *vocab, size_t n, const json_t *aliases);
/* endpointTypeOfName: the one type or alias a name is, starts with (`X-...`) or ends with (`...-X`); NULL when none or
 * two different types. Borrowed. */
const char *et_type_of_name(const char *name);
/* closestEndpointType: a name carrying a type, else the closest spelling of a type or alias. Borrowed or NULL. */
const char *et_closest_type(const char *value);
/* reasoningDisableModes(): the models.yml `reasoningDisableMode` vocabulary */
extern const char *const ET_DISABLE_MODES[];
extern const size_t ET_DISABLE_MODES_N;

/* resolveProviderEndpointType: explicit `type`, else what `discovery.type` implies, else (non-catalog provider) the
 * type its name carries, else `detected`. Borrowed from pv/detected or the rules. */
const char *et_resolve(const char *provider, const json_t *pv, const char *detected);
/* endpointTypeProbeBaseUrl: the base URL to fingerprint (owned), or NULL when the provider may not be detected (a
 * catalog provider, not OpenAI chat completions over http(s), or a type already implied) */
char *et_probe_base_url(const char *provider, const json_t *pv);

/* detectEndpointType over observations {models?: {status, headers, body}, root: {path: observation}} (header names
 * lowercased): {type, evidence} owned, or NULL when nothing or two types match at the strongest level */
json_t *et_detect(const json_t *observations);
/* concludeEndpointProbe: a detection to cache ({checkedAt, type?, evidence?}, owned), NULL when a planned GET got no
 * HTTP response and nothing matched */
json_t *et_conclude(const char *base_url, const json_t *observations, int64_t checked_at);
/* the root-relative probe paths (sorted) and the listing URL (owned, NULL for an unparsable base) */
char *et_models_url(const char *base_url);
char *et_root_url(const char *base_url);

/* readEndpointTypeDetection: the fresh cached detection (7 days with a type, 1 day without), owned or NULL */
json_t *et_read_detection(const char *provider, const char *base_url);
void et_write_detection(const char *provider, const char *base_url, const json_t *detection);

/* probeEndpointType: GET {base}/models, then every root route a rule reads when the listing is not decisive (3 s each).
 * The detection to cache (owned), or NULL when a transport failure left the round inconclusive. */
json_t *et_probe(const char *base_url, const json_t *headers, const char *api_key);

#endif
