#include "cm_stream_framer.h"
#include "cm_error.h"
#include <string.h>

#define CM_NDJSON_DEFAULT_EVENT_MAX  (256u * 1024u)
#define CM_NDJSON_DEFAULT_BUFFER_MAX (4u * 1024u * 1024u)

struct cm_stream_framer {
    cm_stream_framing_t framing;
    const cm_allocator_t *allocator;

    /* SSE 模式 */
    cm_sse_parser_t *sse;

    /* NDJSON 模式 */
    char *buf;
    size_t buf_read;
    size_t buf_len;
    size_t buf_cap;
    size_t max_event_bytes;
    size_t max_buffer_bytes;
};

static const cm_allocator_t *resolve_alloc(const cm_allocator_t *a) {
    return (a != NULL && a->malloc_fn != NULL &&
            a->realloc_fn != NULL && a->free_fn != NULL)
        ? a : cm_default_allocator();
}

void cm_stream_framer_config_init(cm_stream_framer_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(*config);
    config->framing = CM_STREAM_FRAMING_SSE;
}

cm_stream_framer_t *cm_stream_framer_create(
    const cm_stream_framer_config_t *config,
    cm_error_t *error)
{
    const cm_allocator_t *a = resolve_alloc(config ? config->allocator : NULL);
    cm_stream_framer_t *f = a->malloc_fn(a->ctx, sizeof(*f));
    if (f == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to allocate stream framer");
        }
        return NULL;
    }
    memset(f, 0, sizeof(*f));
    f->allocator = a;
    f->framing = config ? config->framing : CM_STREAM_FRAMING_SSE;

    if (f->framing == CM_STREAM_FRAMING_SSE) {
        cm_sse_parser_config_t sc;
        cm_sse_parser_config_init(&sc);
        sc.allocator = a;
        if (config != NULL) {
            sc.max_event_bytes = config->max_event_bytes;
            sc.max_buffer_bytes = config->max_buffer_bytes;
        }
        f->sse = cm_sse_parser_create(&sc, error);
        if (f->sse == NULL) {
            a->free_fn(a->ctx, f);
            return NULL;
        }
    } else {
        f->max_event_bytes = (config && config->max_event_bytes > 0)
            ? config->max_event_bytes : CM_NDJSON_DEFAULT_EVENT_MAX;
        f->max_buffer_bytes = (config && config->max_buffer_bytes > 0)
            ? config->max_buffer_bytes : CM_NDJSON_DEFAULT_BUFFER_MAX;
    }

    if (error != NULL) error->code = CM_OK;
    return f;
}

void cm_stream_framer_destroy(cm_stream_framer_t *framer) {
    if (framer == NULL) return;
    const cm_allocator_t *a = framer->allocator;
    if (framer->sse != NULL) cm_sse_parser_destroy(framer->sse);
    if (framer->buf != NULL) a->free_fn(a->ctx, framer->buf);
    a->free_fn(a->ctx, framer);
}

static bool ndjson_compact_and_grow(cm_stream_framer_t *f, size_t add_len) {
    if (f->buf_read > 0) {
        size_t kept = f->buf_len - f->buf_read;
        if (kept > 0) memmove(f->buf, f->buf + f->buf_read, kept);
        f->buf_len = kept;
        f->buf_read = 0;
    }
    size_t needed = f->buf_len + add_len;
    if (needed <= f->buf_cap) return true;
    if (f->max_buffer_bytes > 0 && needed > f->max_buffer_bytes) return false;
    size_t cap = f->buf_cap ? f->buf_cap : 512;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) { cap = needed; break; }
        cap *= 2;
    }
    if (f->max_buffer_bytes > 0 && cap > f->max_buffer_bytes) {
        cap = f->max_buffer_bytes;
    }
    if (cap < needed) return false;
    char *nb = f->allocator->realloc_fn(f->allocator->ctx, f->buf, cap);
    if (nb == NULL) return false;
    f->buf = nb;
    f->buf_cap = cap;
    return true;
}

static bool ndjson_scan_line(const char *buf, size_t len, bool at_eof,
                             size_t *line_len, size_t *term_len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') {
            *line_len = i; *term_len = 1; return true;
        }
        if (buf[i] == '\r') {
            if (i + 1 < len) {
                *line_len = i;
                *term_len = (buf[i + 1] == '\n') ? 2 : 1;
                return true;
            }
            if (!at_eof) return false;
            *line_len = i; *term_len = 1; return true;
        }
    }
    return false;
}

static cm_status_t ndjson_emit_line(cm_stream_framer_t *f,
                                    const char *line, size_t len,
                                    cm_sse_callback_fn cb, void *ud) {
    if (len == 0) return CM_OK;
    if (f->max_event_bytes > 0 && len > f->max_event_bytes) {
        return CM_ERR_PROTOCOL;
    }
    char stack_buf[512];
    char *copy = stack_buf;
    bool on_stack = true;
    if (len + 1 > sizeof(stack_buf)) {
        copy = f->allocator->malloc_fn(f->allocator->ctx, len + 1);
        if (copy == NULL) return CM_ERR_NO_MEMORY;
        on_stack = false;
    }
    memcpy(copy, line, len);
    copy[len] = '\0';

    cm_sse_event_t ev = {0};
    ev.data = copy;
    cm_status_t rc = cb ? cb(&ev, ud) : CM_OK;

    if (!on_stack) f->allocator->free_fn(f->allocator->ctx, copy);
    return rc;
}

cm_status_t cm_stream_framer_feed(
    cm_stream_framer_t *framer,
    const void *data,
    size_t len,
    cm_sse_callback_fn callback,
    void *userdata)
{
    if (framer == NULL) return CM_ERR_INVALID_ARGUMENT;
    if (framer->framing == CM_STREAM_FRAMING_SSE) {
        return cm_sse_parser_feed(framer->sse, data, len, callback, userdata);
    }
    if (data == NULL && len > 0) return CM_ERR_INVALID_ARGUMENT;

    if (len > 0) {
        if (!ndjson_compact_and_grow(framer, len)) {
            return CM_ERR_NO_MEMORY;
        }
        memcpy(framer->buf + framer->buf_len, data, len);
        framer->buf_len += len;
    }

    while (framer->buf_read < framer->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (!ndjson_scan_line(framer->buf + framer->buf_read,
                              framer->buf_len - framer->buf_read, false,
                              &line_len, &term_len)) {
            break;
        }
        cm_status_t rc = ndjson_emit_line(framer,
                                          framer->buf + framer->buf_read,
                                          line_len, callback, userdata);
        framer->buf_read += line_len + term_len;
        if (rc != CM_OK) return rc;

        if (framer->buf_read >= framer->buf_len / 2) {
            size_t kept = framer->buf_len - framer->buf_read;
            if (kept > 0) memmove(framer->buf, framer->buf + framer->buf_read, kept);
            framer->buf_len = kept;
            framer->buf_read = 0;
        }
    }
    return CM_OK;
}

cm_status_t cm_stream_framer_flush(
    cm_stream_framer_t *framer,
    cm_sse_callback_fn callback,
    void *userdata)
{
    if (framer == NULL) return CM_ERR_INVALID_ARGUMENT;
    if (framer->framing == CM_STREAM_FRAMING_SSE) {
        return cm_sse_parser_flush(framer->sse, callback, userdata);
    }
    while (framer->buf_read < framer->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (ndjson_scan_line(framer->buf + framer->buf_read,
                             framer->buf_len - framer->buf_read, true,
                             &line_len, &term_len)) {
            cm_status_t rc = ndjson_emit_line(framer,
                                              framer->buf + framer->buf_read,
                                              line_len, callback, userdata);
            framer->buf_read += line_len + term_len;
            if (rc != CM_OK) return rc;
        } else {
            size_t rem = framer->buf_len - framer->buf_read;
            cm_status_t rc = ndjson_emit_line(framer,
                                              framer->buf + framer->buf_read,
                                              rem, callback, userdata);
            framer->buf_read = framer->buf_len;
            if (rc != CM_OK) return rc;
        }
    }
    framer->buf_read = 0;
    framer->buf_len = 0;
    return CM_OK;
}
