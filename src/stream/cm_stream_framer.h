/**
 * @file cm_stream_framer.h
 * @brief Unified SSE and NDJSON stream framing interface.
 */

#ifndef CM_STREAM_FRAMER_INTERNAL_H
#define CM_STREAM_FRAMER_INTERNAL_H

#include "cm_types.h"
#include "cm_adapter.h"
#include "cm_sse_parser.h"
#include "cm_allocator.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Configuration parameters for creating a cm_stream_framer_t instance. */
typedef struct {
    uint32_t struct_size;            /**< Size of this struct for ABI checks. */
    cm_stream_framing_t framing;     /**< Wire framing mode (SSE or NDJSON). */
    size_t max_event_bytes;          /**< Maximum single event/line payload bytes (0 = default). */
    size_t max_buffer_bytes;         /**< Maximum pending buffer bytes (0 = default). */
    const cm_allocator_t *allocator; /**< Optional custom allocator (NULL = default). */
} cm_stream_framer_config_t;

/**
 * @brief Initializes @p config with defaults (SSE framing, zeroed limits).
 *
 * @param config Configuration struct to initialize (no-op if NULL).
 */
void cm_stream_framer_config_init(cm_stream_framer_config_t *config);

/** @brief Opaque stream framer handle supporting SSE and NDJSON protocols. */
typedef struct cm_stream_framer cm_stream_framer_t;

/**
 * @brief Creates a stream framer configured for SSE or NDJSON framing.
 *
 * Propagates @p config->allocator and size limits to the underlying SSE parser
 * when configured for CM_STREAM_FRAMING_SSE.
 *
 * @param config Optional configuration (NULL selects SSE framing with defaults).
 * @param error Optional initialized error object populated on allocation failure.
 * @return Newly created framer owned by the caller, or NULL on failure.
 */
cm_stream_framer_t *cm_stream_framer_create(
    const cm_stream_framer_config_t *config,
    cm_error_t *error);

/**
 * @brief Destroys a stream framer and releases all internal resources.
 *
 * @param framer Framer instance to destroy (no-op if NULL).
 */
void cm_stream_framer_destroy(cm_stream_framer_t *framer);

/**
 * @brief Feeds incoming raw stream bytes into the framer.
 *
 * Emits complete frames via @p callback. In NDJSON mode, each non-empty line is
 * passed in @p event->data with @p event->event == NULL.
 *
 * @param framer Active stream framer instance.
 * @param data Incoming byte buffer (may be NULL only when @p len == 0).
 * @param len Byte length of @p data.
 * @param callback Frame callback invoked for each decoded event/line.
 * @param userdata Opaque context pointer forwarded to @p callback.
 * @return CM_OK on success, or an error/abort status code.
 */
cm_status_t cm_stream_framer_feed(
    cm_stream_framer_t *framer,
    const void *data,
    size_t len,
    cm_sse_callback_fn callback,
    void *userdata);

/**
 * @brief Flushes any remaining buffered bytes at end-of-stream.
 *
 * @param framer Active stream framer instance.
 * @param callback Frame callback invoked for any remaining frames.
 * @param userdata Opaque context pointer forwarded to @p callback.
 * @return CM_OK on success, or an error/abort status code.
 */
cm_status_t cm_stream_framer_flush(
    cm_stream_framer_t *framer,
    cm_sse_callback_fn callback,
    void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_STREAM_FRAMER_INTERNAL_H */
