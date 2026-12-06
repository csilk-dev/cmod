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
static inline bool cm_jis_str(yyjson_val* v) { return v && yyjson_is_str(v); }
static inline bool cm_jis_obj(yyjson_val* v) { return v && yyjson_is_obj(v); }
static inline bool cm_jis_arr(yyjson_val* v) { return v && yyjson_is_arr(v); }
static inline bool cm_jis_num(yyjson_val* v) { return v && yyjson_is_num(v); }
static inline bool cm_jis_null(yyjson_val* v) { return v && yyjson_is_null(v); }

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

/* ==================== legacy string-scanning helpers ====================
 * Kept for incremental migration; new code should use the yyjson helpers
 * above. */

/* Escape a JSON string into dst. Returns bytes written (excluding NUL). */
static inline size_t cm_json_escape(const char* src, size_t len, char* dst, size_t dst_size)
{
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
        case '"':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = '"';
            }
            break;
        case '\\':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = '\\';
            }
            break;
        case '\n':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 'n';
            }
            break;
        case '\r':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 'r';
            }
            break;
        case '\t':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 't';
            }
            break;
        default:
            if (c < 0x20) {
                if (pos + 6 < dst_size)
                    pos += snprintf(dst + pos, dst_size - pos, "\\u%04x", c);
            } else {
                dst[pos++] = (char)c;
            }
            break;
        }
    }
    dst[pos] = '\0';
    return pos;
}

/* Find the start of a JSON string value after a key like "content":" */
static inline const char* cm_find_json_str(const char* json, const char* key)
{
    const char* p = strstr(json, key);
    if (!p)
        return NULL;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != ':')
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != '"')
        return NULL;
    return p + 1; /* skip opening quote */
}

/* Copy a JSON string value (until unescaped quote) into out.
   Returns length, or -1 if not terminated properly. */
static inline int cm_copy_json_str(const char* p, char* out, size_t out_size)
{
    size_t pos = 0;
    while (*p && *p != '"' && pos + 1 < out_size) {
        if (*p == '\\' && *(p + 1)) {
            p++;
            switch (*p) {
            case '"':
                out[pos++] = '"';
                break;
            case '\\':
                out[pos++] = '\\';
                break;
            case '/':
                out[pos++] = '/';
                break;
            case 'b':
                out[pos++] = '\b';
                break;
            case 'f':
                out[pos++] = '\f';
                break;
            case 'n':
                out[pos++] = '\n';
                break;
            case 'r':
                out[pos++] = '\r';
                break;
            case 't':
                out[pos++] = '\t';
                break;
            default:
                out[pos++] = *p;
                break;
            }
        } else {
            out[pos++] = *p;
        }
        p++;
    }
    out[pos] = '\0';
    return *p == '"' ? (int)pos : -1;
}

/* Extract a JSON string field into out. Returns length or -1. */
static inline int cm_extract_json_str(const char* json, const char* key, char* out, size_t out_size)
{
    const char* p = cm_find_json_str(json, key);
    if (!p)
        return -1;
    return cm_copy_json_str(p, out, out_size);
}

/* Extract a numeric field as long long. Returns 1 if found. */
static inline int cm_extract_json_num(const char* json, const char* key, long long* out)
{
    const char* p = strstr(json, key);
    if (!p)
        return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != ':')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    *out = strtoll(p, NULL, 10);
    return 1;
}

#endif /* CMOD_PROVIDER_UTIL_H */
