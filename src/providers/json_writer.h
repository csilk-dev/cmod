/**
 * @file json_writer.h
 * @brief Minimal dynamic JSON writer for provider adapters.
 *
 * Grows a heap buffer as needed; all writes are bounds-checked.
 * Usage pattern: open obj/arr, write keys/values, close.
 */

#ifndef CMOD_JSON_WRITER_H
#define CMOD_JSON_WRITER_H

#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    char* buf;
    size_t len;
    size_t cap;
    int depth;
    bool need_comma[32]; /* per-depth comma tracking */
} jw_t;

static inline int jw_init(jw_t* w)
{
    w->cap = 4096;
    w->buf = (char*)malloc(w->cap);
    if (!w->buf)
        return -1;
    w->len = 0;
    w->depth = 0;
    memset(w->need_comma, 0, sizeof(w->need_comma));
    w->buf[0] = '\0';
    return 0;
}

static inline int jw_reserve(jw_t* w, size_t extra)
{
    if (w->len + extra + 1 > w->cap) {
        size_t nc = w->cap * 2;
        while (nc < w->len + extra + 1)
            nc *= 2;
        char* nb = (char*)realloc(w->buf, nc);
        if (!nb)
            return -1;
        w->buf = nb;
        w->cap = nc;
    }
    return 0;
}

/* Write raw bytes */
static inline int jw_raw(jw_t* w, const char* s, size_t n)
{
    if (jw_reserve(w, n) < 0)
        return -1;
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
    return 0;
}

static inline int jw_str(jw_t* w, const char* s)
{
    return jw_raw(w, s, strlen(s));
}

/* Write a JSON-escaped string (with quotes) */
static inline int jw_str_esc(jw_t* w, const char* s, size_t n)
{
    if (jw_raw(w, "\"", 1) < 0)
        return -1;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        char esc[8];
        const char* rep = NULL;
        size_t rl = 0;
        switch (c) {
        case '"':
            rep = "\\\"", rl = 2;
            break;
        case '\\':
            rep = "\\\\", rl = 2;
            break;
        case '\n':
            rep = "\\n", rl = 2;
            break;
        case '\r':
            rep = "\\r", rl = 2;
            break;
        case '\t':
            rep = "\\t", rl = 2;
            break;
        case '\b':
            rep = "\\b", rl = 2;
            break;
        case '\f':
            rep = "\\f", rl = 2;
            break;
        default:
            if (c < 0x20) {
                snprintf(esc, sizeof(esc), "\\u%04x", c);
                rep = esc;
                rl = 6;
            }
            break;
        }
        if (rep) {
            if (jw_raw(w, rep, rl) < 0)
                return -1;
        } else {
            if (jw_raw(w, (const char*)&s[i], 1) < 0)
                return -1;
        }
    }
    return jw_raw(w, "\"", 1);
}

/* Comma separator if needed at current depth */
static inline int jw_comma(jw_t* w)
{
    if (w->depth > 0 && w->need_comma[w->depth - 1]) {
        if (jw_raw(w, ",", 1) < 0)
            return -1;
    }
    if (w->depth > 0)
        w->need_comma[w->depth - 1] = true;
    return 0;
}

static inline int jw_obj_open(jw_t* w)
{
    if (jw_comma(w) < 0)
        return -1;
    if (jw_raw(w, "{", 1) < 0)
        return -1;
    if (w->depth < 32)
        w->need_comma[w->depth] = false;
    w->depth++;
    return 0;
}

static inline int jw_obj_close(jw_t* w)
{
    if (w->depth > 0)
        w->depth--;
    return jw_raw(w, "}", 1);
}

static inline int jw_arr_open(jw_t* w)
{
    if (jw_comma(w) < 0)
        return -1;
    if (jw_raw(w, "[", 1) < 0)
        return -1;
    if (w->depth < 32)
        w->need_comma[w->depth] = false;
    w->depth++;
    return 0;
}

static inline int jw_arr_close(jw_t* w)
{
    if (w->depth > 0)
        w->depth--;
    return jw_raw(w, "]", 1);
}

/* Key in object context: "key": — consumes the pending comma so the
 * following value writer does not insert another one. */
static inline int jw_key(jw_t* w, const char* key)
{
    if (jw_comma(w) < 0)
        return -1;
    if (w->depth > 0)
        w->need_comma[w->depth - 1] = false;
    if (jw_str_esc(w, key, strlen(key)) < 0)
        return -1;
    return jw_raw(w, ":", 1);
}

/* Value writers (call after jw_key or in array) */
static inline int jw_val_str(jw_t* w, const char* s, size_t n)
{
    if (jw_comma(w) < 0)
        return -1;
    return jw_str_esc(w, s, n);
}

static inline int jw_val_cstr(jw_t* w, const char* s)
{
    return jw_val_str(w, s, s ? strlen(s) : 0);
}

static inline int jw_val_int(jw_t* w, long long v)
{
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", v);
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, tmp, (size_t)n);
}

static inline int jw_val_uint(jw_t* w, unsigned long long v)
{
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%llu", v);
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, tmp, (size_t)n);
}

static inline int jw_val_double(jw_t* w, double v)
{
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%g", v);
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, tmp, (size_t)n);
}

static inline int jw_val_bool(jw_t* w, bool v)
{
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, v ? "true" : "false", v ? 4 : 5);
}

static inline int jw_val_null(jw_t* w)
{
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, "null", 4);
}

/* Raw JSON value (already-serialized JSON, inserted as-is) */
static inline int jw_val_raw(jw_t* w, const char* json, size_t n)
{
    if (jw_comma(w) < 0)
        return -1;
    return jw_raw(w, json, n);
}

static inline char* jw_detach(jw_t* w)
{
    char* r = w->buf;
    w->buf = NULL;
    w->len = 0;
    w->cap = 0;
    return r;
}

static inline void jw_free(jw_t* w)
{
    free(w->buf);
    w->buf = NULL;
    w->len = 0;
    w->cap = 0;
}

#endif /* CMOD_JSON_WRITER_H */
