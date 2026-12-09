/**
 * @file cm_sse_parser.c
 * @brief Incremental Server-Sent Events (SSE) parser implementation.
 */

#include "cm_sse_parser.h"
#include "cm_error.h"
#include <string.h>
#include <limits.h>
#include <stdlib.h>

/** @brief Default maximum accumulated bytes per event data field (64 KiB). */
#define CM_SSE_DEFAULT_EVENT_MAX  (64u * 1024u)
/** @brief Default maximum pending byte buffer capacity (4 MiB). */
#define CM_SSE_DEFAULT_BUFFER_MAX  (4u * 1024u * 1024u)

/**
 * @brief Internal state for incremental SSE line scanning and field assembly.
 */
struct cm_sse_parser {
    cm_sse_parser_config_t config; /**< Effective parser configuration and limits. */

    /* Pending raw byte buffer holding trailing partial lines across feed calls. */
    char *buf;       /**< Dynamically grown input buffer. */
    size_t buf_read; /**< Read cursor of unconsumed bytes in @ref buf. */
    size_t buf_len;  /**< Total valid bytes currently stored in @ref buf. */
    size_t buf_cap;  /**< Allocated capacity of @ref buf in bytes. */

    /* Accumulated fields for the event currently being assembled. */
    char *ev_field;   size_t ev_len;   /**< Current event type buffer and length. */
    char *data_field; size_t data_len; /**< Current event data buffer and length. */
    char *id_field;   size_t id_len;   /**< Persistent last-event-id buffer and length. */
    int   retry_val;  bool has_retry;  /**< Parsed retry delay (ms) and presence flag. */
    bool  checked_bom;                 /**< True once leading UTF-8 BOM check has completed. */

    const cm_allocator_t *allocator; /**< Resolved allocator for all internal buffers. */
};

/** @brief Initializes a cm_sse_parser_config_t with zeroed defaults. */
void cm_sse_parser_config_init(cm_sse_parser_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_sse_parser_config_t);
    config->max_event_bytes = 0;
    config->max_buffer_bytes = 0;
    config->allocator = NULL;
}

/**
 * @brief Compacts consumed bytes and ensures space for @p add_len more bytes.
 *
 * @param p Parser instance.
 * @param add_len Number of incoming bytes to accommodate.
 * @return true if @p p->buf has sufficient capacity, false on limit exceeded or OOM.
 */
static bool sse_grow_buf(cm_sse_parser_t *p, size_t add_len) {
    /* Shift unread tail to index 0 before checking whether reallocation is needed. */
    if (p->buf_read > 0) {
        size_t kept = p->buf_len - p->buf_read;
        if (kept > 0) memmove(p->buf, p->buf + p->buf_read, kept);
        p->buf_len = kept;
        p->buf_read = 0;
    }
    size_t needed = p->buf_len + add_len;
    if (needed <= p->buf_cap) return true;
    size_t cap = p->buf_cap ? p->buf_cap : 256;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) { cap = needed; break; }
        cap *= 2;
    }
    /* Clamp growth to max_buffer_bytes when a buffer limit is configured. */
    if (p->config.max_buffer_bytes > 0 && cap > p->config.max_buffer_bytes) {
        cap = p->config.max_buffer_bytes;
        if (cap < needed) return false;
    }
    char *nb = p->allocator->realloc_fn(p->allocator->ctx, p->buf, cap);
    if (nb == NULL) return false;
    p->buf = nb;
    p->buf_cap = cap;
    return true;
}

/**
 * @brief Allocates and initializes parser storage with resolved allocator and limits.
 *
 * @param config Optional caller configuration.
 * @param error Optional error object populated on allocation failure.
 * @return Initialized parser pointer, or NULL on OOM.
 */
static cm_sse_parser_t *sse_new_storage(const cm_sse_parser_config_t *config,
                                        cm_error_t *error) {
    const cm_allocator_t *alloc =
        (config && config->allocator != NULL &&
         config->allocator->malloc_fn != NULL &&
         config->allocator->realloc_fn != NULL &&
         config->allocator->free_fn != NULL)
            ? config->allocator : cm_default_allocator();

    cm_sse_parser_t *p = alloc->malloc_fn(alloc->ctx, sizeof(cm_sse_parser_t));
    if (p == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to allocate sse parser");
        }
        return NULL;
    }
    memset(p, 0, sizeof(*p));
    p->config = config ? *config : (cm_sse_parser_config_t){0};
    p->allocator = alloc;

    if (p->config.max_event_bytes == 0) p->config.max_event_bytes = CM_SSE_DEFAULT_EVENT_MAX;
    if (p->config.max_buffer_bytes == 0) p->config.max_buffer_bytes = CM_SSE_DEFAULT_BUFFER_MAX;
    return p;
}

/** @brief Creates a new incremental SSE parser instance. */
cm_sse_parser_t *cm_sse_parser_create(const cm_sse_parser_config_t *config,
                                      cm_error_t *error) {
    /* Caller owns error initialization via cm_error_init(); never re-init here. */
    cm_sse_parser_t *p = sse_new_storage(config, error);
    if (p == NULL) return NULL;
    if (error != NULL) error->code = CM_OK;
    return p;
}

/** @brief Destroys an SSE parser and frees its buffers using its bound allocator. */
void cm_sse_parser_destroy(cm_sse_parser_t *parser) {
    if (parser == NULL) return;
    const cm_allocator_t *a = parser->allocator;
    if (a && a->free_fn) {
        if (parser->buf) a->free_fn(a->ctx, parser->buf);
        if (parser->ev_field) a->free_fn(a->ctx, parser->ev_field);
        if (parser->data_field) a->free_fn(a->ctx, parser->data_field);
        if (parser->id_field) a->free_fn(a->ctx, parser->id_field);
        a->free_fn(a->ctx, parser);
    }
}

/**
 * @brief Grows an event field buffer to accommodate @p total bytes plus a NUL byte.
 *
 * @param p Parser instance owning the allocator.
 * @param field Address of the field pointer to reallocate.
 * @param total Required payload length excluding the trailing NUL terminator.
 * @return Pointer to resized buffer, or NULL on allocation failure.
 */
static char *sse_field_grow(cm_sse_parser_t *p, char **field, size_t total) {
    char *f = p->allocator->realloc_fn(p->allocator->ctx, *field, total + 1);
    if (f == NULL) return NULL;
    *field = f;
    return f;
}

/**
 * @brief Parses a single non-empty, non-comment SSE line ("field: value") into event state.
 *
 * @param p Parser instance.
 * @param line Line contents without trailing CR/LF.
 * @param len Byte length of @p line.
 * @return true on success, false if max_event_bytes is exceeded or allocation fails.
 */
static bool sse_process_field(cm_sse_parser_t *p, const char *line, size_t len) {
    const char *colon = memchr(line, ':', len);
    const char *value;
    size_t value_len;
    const char *field;
    size_t field_len;

    if (colon != NULL) {
        field = line;
        field_len = (size_t)(colon - line);
        value = colon + 1;
        value_len = len - field_len - 1;
        if (value_len > 0 && value[0] == ' ') { /* Strip at most one leading space per SSE spec. */
            value++;
            value_len--;
        }
    } else {
        field = line;
        field_len = len;
        value = "";
        value_len = 0;
    }

    if (field_len == 4 && memcmp(field, "data", 4) == 0) {
        size_t sep = (p->data_len > 0) ? 1 : 0; /* Join multi-line data fields with '\n'. */
        size_t total = p->data_len + sep + value_len;
        if (p->config.max_event_bytes > 0 && total > p->config.max_event_bytes) {
            return false; /* Event data exceeded configured limit. */
        }
        char *f = sse_field_grow(p, &p->data_field, total);
        if (f == NULL) return false;
        if (sep) f[p->data_len] = '\n';
        if (value_len > 0) memcpy(f + p->data_len + sep, value, value_len);
        f[total] = '\0';
        p->data_len = total;
    } else if (field_len == 5 && memcmp(field, "event", 5) == 0) {
        if (p->config.max_event_bytes > 0 && value_len > p->config.max_event_bytes) {
            return false;
        }
        char *f = sse_field_grow(p, &p->ev_field, value_len);
        if (f == NULL) return false;
        if (value_len > 0) memcpy(f, value, value_len);
        f[value_len] = '\0';
        p->ev_len = value_len;
    } else if (field_len == 2 && memcmp(field, "id", 2) == 0) {
        if (p->config.max_event_bytes > 0 && value_len > p->config.max_event_bytes) {
            return false;
        }
        if (memchr(value, '\0', value_len) != NULL) {
            return true; /* Per WHATWG SSE spec, ignore id fields containing NUL. */
        }
        char *f = sse_field_grow(p, &p->id_field, value_len);
        if (f == NULL) return false;
        if (value_len > 0) memcpy(f, value, value_len);
        f[value_len] = '\0';
        p->id_len = value_len;
    } else if (field_len == 5 && memcmp(field, "retry", 5) == 0) {
        if (value_len == 0) return true;
        int v = 0;
        bool valid = true;
        for (size_t i = 0; i < value_len; i++) {
            if (value[i] < '0' || value[i] > '9') { valid = false; break; }
            if (v > (INT_MAX - 9) / 10) { valid = false; break; }
            v = v * 10 + (value[i] - '0');
        }
        if (valid) {
            p->retry_val = v;
            p->has_retry = true;
        }
    }
    /* Ignore unknown SSE fields. */
    return true;
}

/**
 * @brief Dispatches the currently accumulated event and resets transient fields.
 *
 * Preserves @p p->id_field (Last-Event-ID) across events while freeing
 * data and event type buffers regardless of callback return status.
 *
 * @param p Parser instance.
 * @param callback Event callback to invoke (may be NULL).
 * @param userdata Opaque context passed to @p callback.
 * @return CM_OK if empty or callback succeeded, otherwise the callback's status.
 */
static cm_status_t sse_dispatch(cm_sse_parser_t *p,
                                cm_sse_callback_fn callback, void *userdata) {
    if (p->data_len == 0 && p->ev_len == 0) {
        return CM_OK; /* Nothing accumulated; do not dispatch an empty event. */
    }

    cm_sse_event_t evt = {0};
    evt.data  = (p->data_len > 0) ? p->data_field  : NULL;
    evt.event = (p->ev_len > 0)   ? p->ev_field    : NULL;
    evt.id    = (p->id_len > 0)   ? p->id_field    : NULL;
    evt.retry = p->retry_val;
    evt.has_retry = p->has_retry;

    cm_status_t rc = CM_OK;
    if (callback != NULL) {
        rc = callback(&evt, userdata);
    }

    /* Reset per-event fields unconditionally while retaining Last-Event-ID. */
    if (p->ev_field) p->allocator->free_fn(p->allocator->ctx, p->ev_field);
    p->ev_field = NULL; p->ev_len = 0;
    if (p->data_field) p->allocator->free_fn(p->allocator->ctx, p->data_field);
    p->data_field = NULL; p->data_len = 0;
    p->retry_val = 0; p->has_retry = false;
    return rc;
}

/**
 * @brief Scans @p buf for the next LF, CRLF, or CR line terminator.
 *
 * When @p at_eof is false and `\r` is the final byte in @p buf, waits for the
 * next byte so a split `\r\n` sequence is not misinterpreted as a line plus
 * a spurious blank line.
 *
 * @param buf Start of unconsumed byte slice.
 * @param buf_len Length of @p buf in bytes.
 * @param at_eof True during flush when no further bytes will arrive.
 * @param line_len Output length of the line excluding its terminator.
 * @param term_len Output length of the line terminator (1 or 2 bytes).
 * @return true if a complete line terminator was found, false otherwise.
 */
static bool sse_scan_line(const char *buf, size_t buf_len, bool at_eof,
                          size_t *line_len, size_t *term_len) {
    for (size_t i = 0; i < buf_len; i++) {
        if (buf[i] == '\n') {
            *line_len = i; *term_len = 1; return true;
        }
        if (buf[i] == '\r') {
            if (i + 1 < buf_len) {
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
 * @brief Copies a single non-empty line, skips comments, and parses its field.
 *
 * Uses a 512-byte stack buffer fast path and falls back to heap allocation for
 * longer lines. Returns false on event size limit exceeded or OOM, which
 * callers report as CM_ERR_PROTOCOL.
 *
 * @param p Parser instance.
 * @param line Line bytes without terminator.
 * @param line_len Length of @p line in bytes.
 * @return true if processed or ignored as a comment, false on limit/OOM error.
 */
static bool sse_consume_line(cm_sse_parser_t *p, const char *line, size_t line_len) {
    char line_storage[512];
    char *copy = line_storage;
    bool on_stack = true;
    if (line_len > sizeof(line_storage) - 1) {
        copy = p->allocator->malloc_fn(p->allocator->ctx, line_len + 1);
        if (copy == NULL) return false; /* OOM */
        on_stack = false;
    }
    memcpy(copy, line, line_len);
    copy[line_len] = '\0';

    bool ok = true;
    if (copy[0] == ':') {
        /* SSE comment / heartbeat line; ignore. */
    } else {
        ok = sse_process_field(p, copy, line_len);
    }
    if (!on_stack) {
        p->allocator->free_fn(p->allocator->ctx, copy);
    }
    return ok;
}

/** @brief Appends incoming bytes and dispatches complete SSE events. */
cm_status_t cm_sse_parser_feed(cm_sse_parser_t *parser,
                               const void *data, size_t len,
                               cm_sse_callback_fn callback, void *userdata) {
    if (parser == NULL) return CM_ERR_INVALID_ARGUMENT;
    if (data == NULL && len > 0) return CM_ERR_INVALID_ARGUMENT;

    if (len > 0) {
        if (!sse_grow_buf(parser, len)) {
            return CM_ERR_NO_MEMORY;
        }
        memcpy(parser->buf + parser->buf_len, data, len);
        parser->buf_len += len;
    }

    if (!parser->checked_bom && parser->buf_len > parser->buf_read) {
        size_t avail = parser->buf_len - parser->buf_read;
        const unsigned char *u = (const unsigned char *)(parser->buf + parser->buf_read);
        if (u[0] != 0xEF) {
            parser->checked_bom = true;
        } else if (avail >= 3) {
            if (u[1] == 0xBB && u[2] == 0xBF) {
                parser->buf_read += 3;
            }
            parser->checked_bom = true;
        } else {
            /* Wait for remaining BOM bytes if stream starts with 0xEF. */
            return CM_OK;
        }
    }

    /* Consume complete lines and dispatch on blank lines.
     * Maintain a persistent buf_read cursor and compact only at >=50% consumed
     * for amortized O(n) scanning across fragmented network chunks. */
    while (parser->buf_read < parser->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (!sse_scan_line(parser->buf + parser->buf_read,
                           parser->buf_len - parser->buf_read, false,
                           &line_len, &term_len)) {
            break; /* Incomplete trailing line; wait for more bytes. */
        }

        if (line_len == 0) {
            /* Blank line marks an SSE event boundary. */
            cm_status_t rc = sse_dispatch(parser, callback, userdata);
            parser->buf_read += line_len + term_len;
            if (rc != CM_OK) return rc;
        } else {
            bool ok = sse_consume_line(parser, parser->buf + parser->buf_read, line_len);
            parser->buf_read += line_len + term_len;
            if (!ok) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL; /* Event size limit exceeded or OOM. */
            }
        }

        if (parser->buf_read >= parser->buf_len / 2) {
            size_t kept = parser->buf_len - parser->buf_read;
            if (kept > 0) memmove(parser->buf, parser->buf + parser->buf_read, kept);
            parser->buf_len = kept;
            parser->buf_read = 0;
        }
    }

    return CM_OK;
}

/** @brief Flushes remaining buffered lines and dispatches any pending final event. */
cm_status_t cm_sse_parser_flush(cm_sse_parser_t *parser,
                                cm_sse_callback_fn callback, void *userdata) {
    if (parser == NULL) return CM_ERR_INVALID_ARGUMENT;
    if (!parser->checked_bom) {
        size_t avail = parser->buf_len - parser->buf_read;
        const unsigned char *u = (const unsigned char *)(parser->buf + parser->buf_read);
        if (avail >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) {
            parser->buf_read += 3;
        }
        parser->checked_bom = true;
    }
    /* Consume any remaining lines with at_eof = true (including a final line
     * lacking a trailing newline), then dispatch any accumulated event. */
    while (parser->buf_read < parser->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (sse_scan_line(parser->buf + parser->buf_read,
                          parser->buf_len - parser->buf_read, true,
                          &line_len, &term_len)) {
            if (line_len == 0) {
                cm_status_t drc = sse_dispatch(parser, callback, userdata);
                parser->buf_read += line_len + term_len;
                if (drc != CM_OK) return drc;
                continue;
            }
            bool ok = sse_consume_line(parser, parser->buf + parser->buf_read, line_len);
            parser->buf_read += line_len + term_len;
            if (!ok) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL;
            }
        } else {
            /* Final unterminated line at EOF is treated as a complete line. */
            line_len = parser->buf_len - parser->buf_read;
            if (line_len > 0 && !sse_consume_line(parser, parser->buf + parser->buf_read, line_len)) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL;
            }
            parser->buf_read = parser->buf_len;
            break;
        }
    }
    parser->buf_read = 0;
    parser->buf_len = 0;
    return sse_dispatch(parser, callback, userdata);
}
