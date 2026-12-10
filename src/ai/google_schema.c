/*
 * google_schema.c - JSON Schema normalization for the Google wires (and the walk's other dialects).
 *   google_normalize_schema      normalizeSchemaForGoogle (Gemini `parametersJsonSchema`)
 *   moonshot_normalize_schema    normalizeSchemaForMoonshot (MFJS, toolSchemaFlavor "moonshot-mfjs")
 * Port of packages/ai/src/utils/schema/{normalize,fields,equality}.ts.
 */
#include "ai/provider_google.h"
#include "ai/toolschema.h"

#define SCHEMA_MAX_DEPTH 64
/* ======================================================================
 * schema normalization (normalizeSchemaForGoogle)
 * ====================================================================== */

static const char *const UNSUPPORTED[] = {
    "$schema", "$id", "$anchor", "$ref", "$defs", "$dynamicRef", "$dynamicAnchor", "examples", "prefixItems",
    "unevaluatedProperties", "unevaluatedItems", "patternProperties", "additionalProperties", "propertyNames",
    "minItems", "maxItems", "uniqueItems", "contains", "minContains", "maxContains", "additionalItems", "minLength",
    "maxLength", "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf", "pattern", "format",
    "contentEncoding", "contentMediaType", "contentSchema", "dependencies", "dependentSchemas", "dependentRequired",
    "x-mcp-header", "x-omp-path", "deprecated", "readOnly", "writeOnly", "$comment", "definitions"};
static const char *const LIFTABLE[] = {"pattern", "format", "minLength", "maxLength", "minimum", "maximum",
                                       "exclusiveMinimum", "exclusiveMaximum", "multipleOf", "minItems", "maxItems",
                                       "uniqueItems", "minProperties", "maxProperties", "default", "examples"};
/* NON_STRUCTURAL_SCHEMA_KEYS + prefixItems, minus `default` (an MFJS Meta Data field): isMoonshotUnsupportedSchemaField */
static const char *const MOONSHOT_UNSUPPORTED[] = {
    "format", "pattern", "minLength", "maxLength", "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum",
    "minItems", "maxItems", "uniqueItems", "multipleOf", "$schema", "examples", "title", "$comment", "if", "then",
    "else", "not", "unevaluatedProperties", "unevaluatedItems", "patternProperties", "propertyNames", "contains",
    "minContains", "maxContains", "dependentRequired", "dependentSchemas", "contentEncoding", "contentMediaType",
    "contentSchema", "deprecated", "readOnly", "writeOnly", "minProperties", "maxProperties", "$dynamicRef",
    "$dynamicAnchor", "prefixItems"};
static const char *const MAP_KEYS[] = {"properties", "patternProperties", "dependencies", "dependentSchemas", "$defs",
                                       "definitions"};
static const char *const VALUE_KEYS[] = {"items", "additionalItems", "unevaluatedItems", "not", "if", "then", "else",
                                         "contains", "propertyNames", "contentSchema"};
static const char *const ARRAY_KEYS[] = {"anyOf", "oneOf", "allOf", "prefixItems"};
static const char *const TS_ARRAY[] = {"items", "prefixItems", "contains", "minContains", "maxContains", "minItems",
                                       "maxItems", "uniqueItems", "unevaluatedItems"};
static const char *const TS_OBJECT[] = {"properties", "required", "additionalProperties", "patternProperties",
                                        "propertyNames", "minProperties", "maxProperties", "dependentRequired",
                                        "dependentSchemas", "unevaluatedProperties"};
static const char *const TS_STRING[] = {"minLength", "maxLength", "pattern", "format", "contentEncoding", "contentMediaType"};
static const char *const TS_NUMBER[] = {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"};

static bool in_list(const char *k, const char *const *l, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!strcmp(k, l[i])) return true;
    return false;
}
#define IN(k, L) in_list((k), (L), ARRAY_LEN(L))

/* the NormalizeSchemaOptions the Google and Moonshot walks differ in */
typedef struct {
    bool moonshot; /* unsupportedFields = isMoonshotUnsupportedSchemaField (else the Google set) */
    bool permissive_false; /* coerceBooleanSubschemas "permissive": `false` becomes `{}` (else `{not: {}}`) */
    bool rename_fields; /* normalizeFieldNames */
    bool collapse_null; /* collapseNullFields */
    bool strip_nullable; /* stripNullableKeyword */
    bool google_extras; /* autoPropertyOrdering + ensureObjectProperties */
    bool string_enums_only; /* stringEnumsOnly */
    bool drop_nonscalar_enum; /* dropNonScalarEnum */
    bool fold_oneof; /* foldOneOfIntoAnyOf */
} gopts_t;

static const gopts_t GOOGLE_OPTS = {.rename_fields = true, .collapse_null = true, .google_extras = true,
                                    .string_enums_only = true};
static const gopts_t MOONSHOT_OPTS = {.moonshot = true, .permissive_false = true, .strip_nullable = true,
                                      .drop_nonscalar_enum = true, .fold_oneof = true};

static bool unsupported_field(const gopts_t *o, const char *k) {
    return o->moonshot ? IN(k, MOONSHOT_UNSUPPORTED) : IN(k, UNSUPPORTED);
}

static bool type_specific_for(const char *type, const char *k) {
    if (!type) return false;
    if (!strcmp(type, "array")) return IN(k, TS_ARRAY);
    if (!strcmp(type, "object")) return IN(k, TS_OBJECT);
    if (!strcmp(type, "string")) return IN(k, TS_STRING);
    if (!strcmp(type, "number") || !strcmp(type, "integer")) return IN(k, TS_NUMBER);
    return false;
}

static bool any_type_specific(const char *k) { return IN(k, TS_ARRAY) || IN(k, TS_OBJECT) || IN(k, TS_STRING) || IN(k, TS_NUMBER); }

static const char *snake_rename(const char *k) {
    if (!strcmp(k, "additional_properties")) return "additionalProperties";
    if (!strcmp(k, "any_of")) return "anyOf";
    if (!strcmp(k, "prefix_items")) return "prefixItems";
    if (!strcmp(k, "property_ordering")) return "propertyOrdering";
    return k;
}

/* 0 none, 1 schema, 2 map */
static int child_kind(const char *k, const json_t *v, bool in_map) {
    if (in_map) return 1;
    if (IN(k, MAP_KEYS)) return 2;
    if (IN(k, VALUE_KEYS) || IN(k, ARRAY_KEYS)) return 1;
    if ((!strcmp(k, "additionalProperties") || !strcmp(k, "unevaluatedProperties")) && json_is_obj(v)) return 1;
    return 0;
}

static const char *infer_type(const json_t *v) {
    if (!v) return NULL;
    switch (v->type) {
    case JSON_NULL: return "null";
    case JSON_ARRAY: return "array";
    case JSON_STRING: return "string";
    case JSON_NUMBER: return "number";
    case JSON_BOOL: return "boolean";
    case JSON_OBJECT: return "object";
    }
    return NULL;
}

static void push_enum(json_t *arr, const json_t *v) {
    json_t *it;
    json_arr_foreach(arr, i, it) {
        if (json_equal(it, v)) return;
    }
    json_push(arr, json_clone(v));
}

/* $ref "#/$defs/X" | "#/definitions/X" inlining with a depth cap */
static json_t *deref(const json_t *node, const json_t *root, int depth) {
    if (depth > SCHEMA_MAX_DEPTH) return json_obj();
    if (json_is_arr(node)) {
        json_t *o = json_arr(), *it;
        json_arr_foreach(node, i, it) { json_push(o, deref(it, root, depth + 1)); }
        return o;
    }
    if (!json_is_obj(node)) return json_clone(node);
    const char *ref = json_get_str(node, "$ref");
    if (ref) {
        const char *name = NULL;
        json_t *defs = NULL;
        if (str_starts(ref, "#/$defs/")) {
            defs = json_get_obj(root, "$defs");
            name = ref + 8;
        } else if (str_starts(ref, "#/definitions/")) {
            defs = json_get_obj(root, "definitions");
            name = ref + 14;
        }
        json_t *target = defs && name ? json_get(defs, name) : NULL;
        if (target) {
            json_t *res = deref(target, root, depth + 1);
            if (json_is_obj(res)) {
                const char *k;
                json_t *v;
                json_obj_foreach(node, i, k, v) {
                    if (strcmp(k, "$ref") != 0 && !json_get(res, k)) json_set(res, k, deref(v, root, depth + 1));
                }
            }
            return res;
        }
    }
    json_t *o = json_obj();
    const char *k;
    json_t *v;
    json_obj_foreach(node, i, k, v) { json_set(o, k, deref(v, root, depth + 1)); }
    return o;
}

static json_t *gnorm(const gopts_t *o, const json_t *v, bool in_map, bool bool_is_schema, int depth);

static void spill_to_description(json_t *node, json_t *spill) {
    if (json_len(spill) == 0) return;
    sb_t b = SB_INIT;
    const char *existing = json_get_str(node, "description");
    if (existing && *existing) {
        sb_append(&b, existing);
        sb_append(&b, "\n\n");
    }
    sb_putc(&b, '{');
    const char *k;
    json_t *v;
    json_obj_foreach(spill, i, k, v) {
        if (i) sb_append(&b, ", ");
        sb_append(&b, k);
        sb_append(&b, ": ");
        json_dump_sb(&b, v, 0);
    }
    sb_putc(&b, '}');
    json_set(node, "description", json_str_own(sb_detach(&b)));
}

static json_t *norm_child(const gopts_t *o, const char *k, const json_t *v, bool in_map, int depth) {
    int kind = child_kind(k, v, in_map);
    if (!kind) return json_clone(v);
    return gnorm(o, v, kind == 2, kind == 1, depth + 1);
}

/* hasUnrepresentableGoogleEnumConstraint: an empty or non-string enum, or a non-string const, anywhere below */
static bool google_bad_enum(const json_t *v, bool in_map, int depth) {
    if (depth > SCHEMA_MAX_DEPTH) return false;
    json_t *it;
    if (json_is_arr(v)) {
        json_arr_foreach(v, i, it) {
            if (google_bad_enum(it, false, depth + 1)) return true;
        }
        return false;
    }
    if (!json_is_obj(v)) return false;
    const char *k;
    json_t *x;
    if (in_map) {
        json_obj_foreach(v, i, k, x) {
            if (google_bad_enum(x, false, depth + 1)) return true;
        }
        return false;
    }
    json_t *en = json_get(v, "enum");
    if (json_is_arr(en)) {
        if (json_len(en) == 0) return true;
        json_arr_foreach(en, i, it) {
            if (!json_is_str(it)) return true;
        }
    }
    json_t *c = json_get(v, "const");
    if (c && !json_is_str(c)) return true;
    json_obj_foreach(v, i, k, x) {
        int kind = child_kind(snake_rename(k), x, false);
        if (kind && google_bad_enum(x, kind == 2, depth + 1)) return true;
    }
    return false;
}

/* applyNodePostProcessing for the options these walks set */
static json_t *post_process(const gopts_t *o, json_t *res, bool bool_is_schema) {
    if (o->fold_oneof && json_is_arr(json_get(res, "oneOf"))) {
        /* MFJS recognizes only anyOf: residual oneOf folds into it (after the existing branches) */
        json_t *any = json_is_arr(json_get(res, "anyOf")) ? json_clone(json_get(res, "anyOf")) : json_arr(), *it;
        json_arr_foreach(json_get(res, "oneOf"), i, it) { json_push(any, json_clone(it)); }
        json_del(res, "oneOf");
        json_set(res, "anyOf", any);
    }
    json_t *en = json_get(res, "enum");
    if (o->drop_nonscalar_enum && json_is_arr(en)) {
        bool scalar = true;
        json_t *it;
        json_arr_foreach(en, i, it) {
            if (!json_is_str(it) && !json_is_num(it)) scalar = false;
        }
        if (!scalar) json_del(res, "enum");
    }
    en = json_get(res, "enum");
    if (o->string_enums_only && bool_is_schema && json_is_arr(en)) {
        bool all_str = json_len(en) > 0;
        json_t *it;
        json_arr_foreach(en, i, it) {
            if (!json_is_str(it)) all_str = false;
        }
        if (!all_str) json_del(res, "enum");
    }
    return res;
}

static json_t *gnorm(const gopts_t *o, const json_t *v, bool in_map, bool bool_is_schema, int depth) {
    if (depth > SCHEMA_MAX_DEPTH) return json_obj();
    if (json_is_arr(v)) {
        json_t *a = json_arr(), *it;
        json_arr_foreach(v, i, it) { json_push(a, gnorm(o, it, false, bool_is_schema, depth + 1)); }
        return a;
    }
    if (json_is_bool(v)) {
        if (!bool_is_schema) return json_clone(v);
        if (v->u.b || o->permissive_false) return json_obj();
        json_t *n = json_obj();
        json_set(n, "not", json_obj());
        return n;
    }
    if (!json_is_obj(v)) return json_clone(v);
    if (in_map) {
        json_t *m = json_obj();
        const char *k;
        json_t *x;
        json_obj_foreach(v, i, k, x) { json_set(m, k, gnorm(o, x, false, true, depth + 1)); }
        return m;
    }
    /* snake_case renames */
    json_t *obj = json_obj();
    {
        const char *k;
        json_t *x;
        json_obj_foreach(v, i, k, x) {
            const char *rk = o->rename_fields ? snake_rename(k) : k;
            if (!json_get(obj, rk) || rk != k) json_set(obj, rk, json_clone(x));
        }
    }
    /* multi-type array -> anyOf branches */
    json_t *ta = json_get(obj, "type");
    if (json_is_arr(ta) && !json_is_arr(json_get(obj, "anyOf"))) {
        strvec_t types = {0};
        bool has_null = false;
        json_t *it;
        json_arr_foreach(ta, i, it) {
            if (!json_is_str(it)) continue;
            if (!strcmp(json_sv(it), "null")) has_null = true;
            else if (!strvec_contains(&types, json_sv(it))) strvec_push(&types, json_sv(it));
        }
        if (types.n >= 2) {
            json_t *out = json_obj(), *branches = json_arr();
            for (size_t t = 0; t < types.n; t++) {
                json_t *br = json_obj();
                json_set_str(br, "type", types.v[t]);
                json_push(branches, br);
            }
            const char *k;
            json_t *x;
            json_obj_foreach(obj, i, k, x) {
                if (!strcmp(k, "type")) continue;
                if (!any_type_specific(k)) {
                    json_set(out, k, json_clone(x));
                    continue;
                }
                for (size_t t = 0; t < types.n; t++)
                    if (type_specific_for(types.v[t], k)) json_set(json_at(branches, t), k, json_clone(x));
            }
            if (has_null) json_set_bool(out, "nullable", true);
            json_set(out, "anyOf", branches);
            json_free(obj);
            obj = out;
        }
        strvec_free(&types);
    }
    /* collapse null fields */
    if (!o->collapse_null) {
    } else if (str_eq(json_get_str(obj, "type"), "null")) {
        json_del(obj, "type");
        json_set_bool(obj, "nullable", true);
    } else if (json_is_arr(json_get(obj, "anyOf"))) {
        json_t *kept = json_arr(), *it;
        bool saw_null = false;
        json_arr_foreach(json_get(obj, "anyOf"), i, it) {
            if (json_is_obj(it) && str_eq(json_get_str(it, "type"), "null")) saw_null = true;
            else json_push(kept, json_clone(it));
        }
        if (saw_null) {
            json_set_bool(obj, "nullable", true);
            if (json_len(kept) == 0) {
                json_del(obj, "anyOf");
                json_free(kept);
            } else if (json_len(kept) == 1 && json_is_obj(json_at(kept, 0))) {
                json_del(obj, "anyOf");
                const char *k;
                json_t *x;
                json_obj_foreach(json_at(kept, 0), i, k, x) {
                    if (!json_get(obj, k)) json_set(obj, k, json_clone(x));
                }
                json_free(kept);
            } else {
                json_set(obj, "anyOf", kept);
            }
        } else {
            json_free(kept);
        }
    }
    json_t *res = json_obj(), *spill = json_obj();
    /* all-const anyOf/oneOf -> enum */
    static const char *const combs[] = {"anyOf", "oneOf"};
    const char *const_comb = NULL;
    for (int c = 0; c < 2 && !const_comb; c++) {
        json_t *vars = json_get(obj, combs[c]);
        if (!json_is_arr(vars) || json_len(vars) == 0) continue;
        bool all = true;
        json_t *it;
        json_arr_foreach(vars, i, it) {
            if (!json_is_obj(it) || !json_get(it, "const")) all = false;
        }
        if (!all) continue;
        const_comb = combs[c];
        json_t *en = json_arr();
        json_arr_foreach(vars, i, it) { push_enum(en, json_get(it, "const")); }
        json_set(res, "enum", en);
        const char *t0 = json_get_str(json_at(vars, 0), "type");
        bool same = t0 != NULL;
        json_arr_foreach(vars, i, it) {
            if (!str_eq(json_get_str(it, "type"), t0)) same = false;
        }
        if (same) {
            json_set_str(res, "type", t0);
        } else {
            strvec_t inferred = {0};
            bool has_null = false;
            json_arr_foreach(en, i, it) {
                const char *t = infer_type(it);
                if (!strcmp(t, "null")) has_null = true;
                else if (!strvec_contains(&inferred, t)) strvec_push(&inferred, t);
            }
            if (inferred.n == 1 && !has_null) json_set_str(res, "type", inferred.v[0]);
            else if (inferred.n == 0 && has_null) json_set_str(res, "type", "null");
            else if (inferred.n == 1 && has_null) {
                json_set_str(res, "type", inferred.v[0]);
                if (!o->strip_nullable) json_set_bool(res, "nullable", true);
            }
            strvec_free(&inferred);
        }
    }
    json_t *const_val = NULL;
    const char *k;
    json_t *x;
    json_obj_foreach(obj, i, k, x) {
        if (const_comb && (!strcmp(k, const_comb) || json_get(res, k))) continue;
        if (unsupported_field(o, k)) {
            if (IN(k, LIFTABLE)) json_set(spill, k, json_clone(x));
            continue;
        }
        if (o->strip_nullable && !strcmp(k, "nullable")) continue;
        if (!const_comb && !strcmp(k, "const")) {
            const_val = x;
            continue;
        }
        if (o->string_enums_only && !strcmp(k, "not") && google_bad_enum(x, false, 0)) continue;
        json_set(res, k, norm_child(o, k, x, false, depth));
    }
    if (!const_comb) {
        json_t *tt = json_get(res, "type");
        if (json_is_arr(tt)) {
            const char *first = NULL, *nonnull = NULL;
            bool has_null = false;
            json_t *it;
            json_arr_foreach(tt, i, it) {
                if (!json_is_str(it)) continue;
                if (!first) first = json_sv(it);
                if (!strcmp(json_sv(it), "null")) has_null = true;
                else if (!nonnull) nonnull = json_sv(it);
            }
            char *pick = xstrdup(nonnull ? nonnull : first ? first : "string");
            if (has_null && !o->strip_nullable) json_set_bool(res, "nullable", true);
            json_set_str(res, "type", pick);
            /* drop keywords constraining other types */
            for (size_t q = json_len(res); q > 0; q--) {
                const char *rk = res->u.obj.keys[q - 1];
                if (any_type_specific(rk) && !type_specific_for(pick, rk)) json_del(res, rk);
            }
            free(pick);
        }
        if (const_val) {
            json_t *en = json_is_arr(json_get(res, "enum")) ? json_clone(json_get(res, "enum")) : json_arr();
            push_enum(en, const_val);
            json_set(res, "enum", en);
            if (!json_get(res, "type")) json_set_str(res, "type", infer_type(const_val));
        }
        json_t *en = json_get(res, "enum");
        if (!json_get(res, "type") && !json_is_arr(json_get(res, "anyOf")) && !json_is_arr(json_get(res, "oneOf")) &&
            json_is_arr(en) && json_len(en) > 0) {
            const char *t0 = infer_type(json_at(en, 0));
            bool same = true;
            json_t *it;
            json_arr_foreach(en, i, it) {
                if (!str_eq(infer_type(it), t0)) same = false;
            }
            if (same) json_set_str(res, "type", t0);
        }
        if (o->collapse_null && str_eq(json_get_str(res, "type"), "null")) {
            json_del(res, "type");
            if (!o->strip_nullable) json_set_bool(res, "nullable", true);
        }
        json_t *props = json_get(res, "properties");
        if (o->google_extras && str_eq(json_get_str(res, "type"), "object") && !json_get(res, "propertyOrdering") &&
            json_is_obj(props) &&
            json_len(props) > 1) {
            json_t *ord = json_arr();
            for (size_t q = 0; q < props->u.obj.n; q++) json_push_str(ord, props->u.obj.keys[q]);
            json_set(res, "propertyOrdering", ord);
        }
        if (o->google_extras && str_eq(json_get_str(res, "type"), "object") && !json_get(res, "properties"))
            json_set(res, "properties", json_obj());
    }
    spill_to_description(res, spill);
    json_free(spill);
    json_free(obj);
    return post_process(o, res, bool_is_schema);
}

json_t *google_normalize_schema(const json_t *schema) {
    json_t *d = deref(schema, schema, 0);
    json_t *out = gnorm(&GOOGLE_OPTS, d, false, true, 0);
    json_free(d);
    return out;
}

json_t *moonshot_normalize_schema(const json_t *schema) {
    /* normalizeSchema: upgradeJsonSchemaTo202012, dereferenceJsonSchema (inlines refs, drops $defs), then the walk */
    json_t *u = ts_upgrade_2020_12(schema);
    json_t *d = ts_dereference(u);
    json_t *out = gnorm(&MOONSHOT_OPTS, d, false, true, 0);
    json_free(u);
    json_free(d);
    return out;
}
