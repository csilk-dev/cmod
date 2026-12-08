/**
 * @file cm_stream_framer.c
 * @brief Unified SSE and NDJSON stream framing implementation.
 */

#include "cm_stream_framer.h"
#include "cm_error.h"
#include <string.h>

/** @brief Default maximum bytes per NDJSON line frame (256 KiB). */
#define CM_NDJSON_DEFAULT_EVENT_MAX  (256u * 1024u)
/** @brief Default maximum pending buffer capacity in NDJSON mode (4 MiB). */
#define CM_NDJSON_DEFAULT_BUFFER_MAX (4u * 1024u * 1024u)

/**
 * @brief Internal stream framer state dispatching to either SSE or NDJSON framing.
 */
struct cm_stream_framer {
    cm_stream_framing_t framing;     /**< Active framing mode (SSE or NDJSON). */
    const cm_allocator_t *allocator; /**< Resolved allocator for internal allocations. */

    /* SSE mode delegate */
    cm_sse_parser_t *sse;            /**< Underlying SSE parser when framing is SSE. */

    /* NDJSON mode line buffer and limits */
    char *buf;                       /**< Pending raw byte buffer. */
    size_t buf_read;                 /**< Read cursor of unconsumed bytes in @ref buf. */
    size_t buf_len;                  /**< Total valid bytes in @ref buf. */
    size_t buf_cap;                  /**< Allocated capacity of @ref buf in bytes. */
    size_t max_event_bytes;          /**< Maximum allowed NDJSON line length in bytes. */
    size_t max_buffer_bytes;         /**< Maximum allowed pending buffer size in bytes. */
};

/**
 * @brief Validates a custom allocator or falls back to the default allocator.
 *
 * @param a Candidate allocator pointer (may be NULL or partially populated).
 * @return Non-NULL pointer to a complete cm_allocator_t.
 */
static const cm_allocator_t *resolve_alloc(const cm_allocator_t *a) {
    return (a != NULL && a->malloc_fn != NULL &&
            a->realloc_fn != NULL && a->free_fn != NULL)
        ? a : cm_default_allocator();
}

/** @brief Initializes a cm_stream_framer_config_t with default SSE framing. */
void cm_stream_framer_config_init(cm_stream_framer_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(*config);
    config->framing = CM_STREAM_FRAMING_SSE;
}

/** @brief Creates a stream framer for SSE or NDJSON framing. */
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
        /* Propagate resolved allocator and configured limits to the SSE parser. */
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

/** @brief Destroys a stream framer and frees all owned buffers. */
void cm_stream_framer_destroy(cm_stream_framer_t *framer) {
    if (framer == NULL) return;
    const cm_allocator_t *a = framer->allocator;
    if (framer->sse != NULL) cm_sse_parser_destroy(framer->sse);
    if (framer->buf != NULL) a->free_fn(a->ctx, framer->buf);
    a->free_fn(a->ctx, framer);
}

/**
 * @brief Compacts consumed bytes and grows the NDJSON buffer for @p add_len bytes.
 *
 * @param f Framer instance.
 * @param add_len Incoming byte count to append.
 * @return true if capacity is available, false on limit exceeded or OOM.
 */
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
        /* Guard against size_t overflow during geometric doubling. */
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

/**
 * @brief Scans @p buf for the next LF, CRLF, or CR line terminator in NDJSON mode.
 *
 * Defers trailing `\r` when @p at_eof is false so split `\r\n` pairs across
 * chunks do not emit an extra empty line.
 *
 * @param buf Start of unconsumed byte slice.
 * @param len Byte length of @p buf.
 * @param at_eof True during flush at end-of-stream.
 * @param line_len Output line length excluding terminator.
 * @param term_len Output terminator length (1 or 2 bytes).
 * @return true if a line terminator was found, false otherwise.
 */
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

/**
 * @brief Emits one non-empty NDJSON line as a NUL-terminated cm_sse_event_t.
 *
 * Uses a 512-byte stack buffer fast path before falling back to heap
 * allocation via @p f->allocator.
 *
 * @param f Framer instance.
 * @param line Line bytes without terminator.
 * @param len Byte length of @p line.
 * @param cb Callback to invoke (may be NULL).
 * @param ud Opaque userdata forwarded to @p cb.
 * @return CM_OK, CM_ERR_PROTOCOL if @p len exceeds max_event_bytes,
 *         CM_ERR_NO_MEMORY on OOM, or the callback's status.
 */
static cm_status_t ndjson_emit_line(cm_stream_framer_t *f,
                                    const char *line, size_t len,
                                    cm_sse_callback_fn cb, void *ud) {
    if (len == 0) return CM_OK; /* Skip blank separator lines in NDJSON streams. */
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

/** @brief Feeds incoming stream bytes and dispatches complete frames. */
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

        /* Compact consumed prefix once at least half of the buffer is read. */
        if (framer->buf_read >= framer->buf_len / 2) {
            size_t kept = framer->buf_len - framer->buf_read;
            if (kept > 0) memmove(framer->buf, framer->buf + framer->buf_read, kept);
            framer->buf_len = kept;
            framer->buf_read = 0;
        }
    }
    return CM_OK;
}

/** @brief Flushes remaining buffered frames at end-of-stream. */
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
            /* Emit trailing unterminated NDJSON line at EOF. */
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
