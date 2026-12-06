/**
 * @file json_writer.h
 * @brief JSON request-body writer for provider adapters, backed by yyjson.
 *
 * The jw_* API is a small streaming wrapper over yyjson's mutable document
 * API (yyjson_mut_doc / yyjson_mut_obj / yyjson_mut_arr), so all string
 * escaping, nesting, and raw-JSON insertion are handled by yyjson itself.
 *
 * Usage pattern: open obj/arr, write keys/values, close, detach.
 */

#ifndef CMOD_JSON_WRITER_H
#define CMOD_JSON_WRITER_H

#include <yyjson.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

typedef struct {
    yyjson_mut_doc* doc;
    yyjson_mut_val* stack[32]; /* container stack: [0]=root, ... */
    int depth;                 /* number of open containers */
    char pending_key[256];     /* key set by jw_key, consumed by next value */
    bool has_key;
} jw_t;

static inline int jw_init(jw_t* w)
{
    w->doc = yyjson_mut_doc_new(NULL);
    if (!w->doc)
        return -1;
    w->stack[0] = NULL;
    w->depth = 0;
    w->pending_key[0] = '\0';
    w->has_key = false;
    return 0;
}

/* Current open container (top of stack) */
static inline yyjson_mut_val* jw_cur(jw_t* w)
{
    if (w->depth == 0)
        return w->stack[0]; /* root (may be NULL before first open) */
    return w->stack[w->depth - 1];
}

/* Attach a value to the current container, honoring a pending key */
static inline bool jw_attach(jw_t* w, yyjson_mut_val* v)
{
    yyjson_mut_val* cur = jw_cur(w);
    if (!cur) {
        /* first value becomes the document root */
        yyjson_mut_doc_set_root(w->doc, v);
        return true;
    }
    if (yyjson_mut_is_obj(cur)) {
        if (!w->has_key)
            return false;
        yyjson_mut_val* key = yyjson_mut_strncpy(w->doc, w->pending_key, strlen(w->pending_key));
        w->has_key = false;
        if (!key)
            return false;
        return yyjson_mut_obj_add(cur, key, v);
    }
    if (yyjson_mut_is_arr(cur)) {
        return yyjson_mut_arr_append(cur, v);
    }
    return false;
}

static inline int jw_obj_open(jw_t* w)
{
    yyjson_mut_val* v = yyjson_mut_obj(w->doc);
    if (!v || !jw_attach(w, v))
        return -1;
    if (w->depth < 32)
        w->stack[w->depth] = v;
    w->depth++;
    return 0;
}

static inline int jw_obj_close(jw_t* w)
{
    if (w->depth > 0)
        w->depth--;
    w->has_key = false;
    return 0;
}

static inline int jw_arr_open(jw_t* w)
{
    yyjson_mut_val* v = yyjson_mut_arr(w->doc);
    if (!v || !jw_attach(w, v))
        return -1;
    if (w->depth < 32)
        w->stack[w->depth] = v;
    w->depth++;
    return 0;
}

static inline int jw_arr_close(jw_t* w)
{
    if (w->depth > 0)
        w->depth--;
    w->has_key = false;
    return 0;
}

/* Key in object context: stored until the next value writer consumes it. */
static inline int jw_key(jw_t* w, const char* key)
{
    size_t n = strlen(key);
    if (n >= sizeof(w->pending_key))
        n = sizeof(w->pending_key) - 1;
    memcpy(w->pending_key, key, n);
    w->pending_key[n] = '\0';
    w->has_key = true;
    return 0;
}

/* Value writers (call after jw_key in objects, or directly in arrays).
 * NOTE: yyjson_mut_strn does NOT copy — use the copying variant so callers
 * may pass temporary buffers. */
static inline int jw_val_str(jw_t* w, const char* s, size_t n)
{
    if (!s) {
        s = "";
        n = 0;
    }
    yyjson_mut_val* v = yyjson_mut_strncpy(w->doc, s, n);
    if (!v || !jw_attach(w, v))
        return -1;
    return 0;
}

static inline int jw_val_cstr(jw_t* w, const char* s)
{
    return jw_val_str(w, s, s ? strlen(s) : 0);
}

static inline int jw_val_int(jw_t* w, long long v)
{
    yyjson_mut_val* val = yyjson_mut_int(w->doc, (int64_t)v);
    if (!val || !jw_attach(w, val))
        return -1;
    return 0;
}

static inline int jw_val_uint(jw_t* w, unsigned long long v)
{
    yyjson_mut_val* val = yyjson_mut_uint(w->doc, (uint64_t)v);
    if (!val || !jw_attach(w, val))
        return -1;
    return 0;
}

static inline int jw_val_double(jw_t* w, double v)
{
    yyjson_mut_val* val = yyjson_mut_real(w->doc, v);
    if (!val || !jw_attach(w, val))
        return -1;
    return 0;
}

static inline int jw_val_bool(jw_t* w, bool v)
{
    yyjson_mut_val* val = yyjson_mut_bool(w->doc, v);
    if (!val || !jw_attach(w, val))
        return -1;
    return 0;
}

static inline int jw_val_null(jw_t* w)
{
    yyjson_mut_val* val = yyjson_mut_null(w->doc);
    if (!val || !jw_attach(w, val))
        return -1;
    return 0;
}

/* Raw JSON value (already-serialized JSON, inserted as-is via yyjson raw) */
static inline int jw_val_raw(jw_t* w, const char* json, size_t n)
{
    yyjson_mut_val* v = yyjson_mut_rawn(w->doc, json, n);
    if (!v || !jw_attach(w, v))
        return -1;
    return 0;
}

/* Serialize the document to a malloc'd NUL-terminated string.
 * Caller owns the returned string. */
static inline char* jw_detach(jw_t* w)
{
    size_t len = 0;
    char* out = yyjson_mut_write(w->doc, 0, &len);
    yyjson_mut_doc_free(w->doc);
    w->doc = NULL;
    w->depth = 0;
    if (out) {
        /* ensure NUL termination for snprintf-style consumers */
        char* out2 = (char*)realloc(out, len + 1);
        if (out2) {
            out = out2;
            out[len] = '\0';
        }
    }
    return out;
}

static inline void jw_free(jw_t* w)
{
    if (w->doc) {
        yyjson_mut_doc_free(w->doc);
        w->doc = NULL;
    }
    w->depth = 0;
    w->has_key = false;
}

/* ---- jw_sb: plain dynamic string builder (for concatenating text that
 *      is later written as one JSON string value) ---- */
typedef struct {
    char* buf;
    size_t len;
    size_t cap;
} jw_sb_t;

static inline int jw_sb_init(jw_sb_t* b)
{
    b->cap = 256;
    b->buf = (char*)malloc(b->cap);
    if (!b->buf)
        return -1;
    b->len = 0;
    b->buf[0] = '\0';
    return 0;
}

static inline int jw_sb_raw(jw_sb_t* b, const char* s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap * 2;
        while (nc < b->len + n + 1)
            nc *= 2;
        char* nb = (char*)realloc(b->buf, nc);
        if (!nb)
            return -1;
        b->buf = nb;
        b->cap = nc;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return 0;
}

static inline int jw_sb_str(jw_sb_t* b, const char* s)
{
    return jw_sb_raw(b, s, strlen(s));
}

static inline void jw_sb_free(jw_sb_t* b)
{
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

#endif /* CMOD_JSON_WRITER_H */
