/**
 * @file provider_util.h
 * @brief Shared helpers for provider adapters (JSON escape, extraction).
 */

#ifndef CMOD_PROVIDER_UTIL_H
#define CMOD_PROVIDER_UTIL_H

#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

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
