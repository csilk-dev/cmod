/**
 * @file provider_util.h
 * @brief Shared helpers for provider adapters (JSON escape, extraction).
 */

#ifndef CMOD_PROVIDER_UTIL_H
#define CMOD_PROVIDER_UTIL_H

#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <yyjson.h>

/* ==================== yyjson-based parsing helpers ====================
 * Provider adapters parse responses with yyjson (robust, spec-compliant)
 * instead of hand-rolled string scanning. */

/* Parse a JSON document. Returns NULL on invalid JSON. Caller frees with
 * yyjson_doc_free. */
static inline yyjson_doc* cm_json_parse(const char* json, size_t len)
{
    if (!json || len == 0)
        return NULL;
    return yyjson_read_opts((char*)json, len, 0, NULL, NULL);
}

/* Object member lookup (NULL if not an object or key missing) */
static inline yyjson_val* cm_jget(yyjson_val* obj, const char* key)
{
    if (!obj || !yyjson_is_obj(obj))
        return NULL;
    return yyjson_obj_get(obj, key);
}

/* Array element by index (NULL if out of range) */
static inline yyjson_val* cm_jat(yyjson_val* arr, size_t i)
{
    if (!arr || !yyjson_is_arr(arr) || i >= yyjson_arr_size(arr))
        return NULL;
    return yyjson_arr_get(arr, i);
}

static inline const char* cm_jstr(yyjson_val* v)
{
    return (v && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

static inline size_t cm_jlen(yyjson_val* v)
{
    return (v && yyjson_is_str(v)) ? yyjson_get_len(v) : 0;
}

static inline long long cm_jint(yyjson_val* v)
{
    if (!v || !yyjson_is_num(v))
        return 0;
    return yyjson_get_sint(v);
}

static inline unsigned long long cm_juint(yyjson_val* v)
{
    if (!v || !yyjson_is_num(v))
        return 0;
    return yyjson_get_uint(v);
}

static inline double cm_jreal(yyjson_val* v)
{
    if (!v || !yyjson_is_num(v))
        return 0.0;
    if (yyjson_get_subtype(v) == YYJSON_SUBTYPE_REAL)
        return yyjson_get_real(v);
    return (double)yyjson_get_sint(v);
}

static inline bool cm_jbool(yyjson_val* v)
{
    return v && yyjson_is_bool(v) && yyjson_get_bool(v);
}

/* Is this val a non-null value of the given type? */
static inline bool cm_jis_str(yyjson_val* v)
{
    return v && yyjson_is_str(v);
}
static inline bool cm_jis_obj(yyjson_val* v)
{
    return v && yyjson_is_obj(v);
}
static inline bool cm_jis_arr(yyjson_val* v)
{
    return v && yyjson_is_arr(v);
}
static inline bool cm_jis_num(yyjson_val* v)
{
    return v && yyjson_is_num(v);
}
static inline bool cm_jis_null(yyjson_val* v)
{
    return v && yyjson_is_null(v);
}

/* Serialize a val subtree back to a malloc'd string (for raw JSON fields
 * like tool arguments). Caller frees. */
static inline char* cm_jwrite(yyjson_val* v)
{
    if (!v)
        return NULL;
    size_t len = 0;
    char* s = yyjson_val_write_opts(v, 0, NULL, &len, NULL);
    if (s && len > 0) {
        /* ensure NUL */
        char* s2 = (char*)realloc(s, len + 1);
        if (s2) {
            s = s2;
            s[len] = '\0';
        }
    }
    return s;
}

/* dup a json string val into a malloc'd NUL-terminated C string */
static inline char* cm_jdup_str(yyjson_val* v)
{
    if (!v || !yyjson_is_str(v))
        return NULL;
    const char* s = yyjson_get_str(v);
    size_t n = yyjson_get_len(v);
    char* out = (char*)malloc(n + 1);
    if (!out)
        return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

/* (Legacy hand-rolled string-scanning helpers removed: all parsing now
 * goes through the yyjson helpers above.) */

#endif /* CMOD_PROVIDER_UTIL_H */
