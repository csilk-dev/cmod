/**
 * @file cm_sse_parser.h
 * @brief Incremental Server-Sent Events (SSE) parser interface.
 */

#ifndef CM_SSE_PARSER_INTERNAL_H
#define CM_SSE_PARSER_INTERNAL_H

#include "cm_types.h"
#include "cm_adapter.h"
#include "cm_allocator.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * SSE Parser Configuration
 * ======================================================================== */

/** @brief Configuration parameters for creating a cm_sse_parser_t instance. */
typedef struct {
    uint32_t struct_size;            /**< Size of this struct for ABI checks. */
    size_t max_event_bytes;          /**< Per-event data limit in bytes (0 = default 64KB). */
    size_t max_buffer_bytes;         /**< Pending input buffer limit in bytes (0 = default 4MB). */
    const cm_allocator_t *allocator; /**< Optional custom allocator (NULL = default). */
} cm_sse_parser_config_t;

/**
 * @brief Initializes @p config with default zeroed values and struct_size.
 *
 * @param config Configuration struct to initialize (no-op if NULL).
 */
void cm_sse_parser_config_init(cm_sse_parser_config_t *config);

/* ========================================================================
 * SSE Event Callback
 * ======================================================================== */

/**
 * @brief Callback invoked once for each complete SSE event (blank-line boundary).
 *
 * @invariant Pointers inside @p event reference internal parser buffers and
 *            are valid only for the duration of the callback invocation.
 *
 * @param event Parsed SSE event payload and metadata.
 * @param userdata Caller-supplied opaque context pointer.
 * @return CM_OK to continue parsing, or any non-CM_OK status to abort.
 */
typedef cm_status_t (*cm_sse_callback_fn)(
    const cm_sse_event_t *event,
    void *userdata);

/** @brief Opaque incremental SSE parser state handle. */
typedef struct cm_sse_parser cm_sse_parser_t;

/**
 * @brief Allocates and initializes an incremental SSE parser.
 *
 * @param config Optional parser configuration (NULL uses defaults).
 * @param error Optional initialized error object populated on failure.
 * @return Newly created parser owned by the caller, or NULL on allocation failure.
 */
cm_sse_parser_t *cm_sse_parser_create(const cm_sse_parser_config_t *config,
                                      cm_error_t *error);

/**
 * @brief Destroys an SSE parser and frees all internal buffers.
 *
 * @param parser Parser to destroy (no-op if NULL).
 */
void cm_sse_parser_destroy(cm_sse_parser_t *parser);

/**
 * @brief Feeds an arbitrary chunk of raw network bytes into the SSE parser.
 *
 * Buffers incomplete trailing lines across calls and invokes @p callback for
 * every complete event terminated by a blank line.
 *
 * @param parser Active SSE parser instance.
 * @param data Pointer to incoming byte chunk (may be NULL only when @p len == 0).
 * @param len Byte length of @p data.
 * @param callback Event callback invoked for each dispatched event (may be NULL).
 * @param userdata Opaque pointer forwarded to @p callback.
 * @return CM_OK on success, CM_ERR_INVALID_ARGUMENT on invalid inputs,
 *         CM_ERR_NO_MEMORY on buffer overflow/OOM, CM_ERR_PROTOCOL on event
 *         size limit violation, or the callback's abort status.
 */
cm_status_t cm_sse_parser_feed(cm_sse_parser_t *parser,
                               const void *data,
                               size_t len,
                               cm_sse_callback_fn callback,
                               void *userdata);

/**
 * @brief Flushes any remaining buffered bytes at end-of-stream.
 *
 * Treats a trailing unterminated line as complete and dispatches any pending
 * accumulated event.
 *
 * @param parser Active SSE parser instance.
 * @param callback Event callback invoked for any remaining events (may be NULL).
 * @param userdata Opaque pointer forwarded to @p callback.
 * @return CM_OK on success, CM_ERR_INVALID_ARGUMENT if @p parser is NULL,
 *         CM_ERR_PROTOCOL on event limit violation, or the callback's status.
 */
cm_status_t cm_sse_parser_flush(cm_sse_parser_t *parser,
                                cm_sse_callback_fn callback,
                                void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_SSE_PARSER_INTERNAL_H */
