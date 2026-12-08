/**
 * @file cm_stream.h
 * @brief Normalized streaming event types and callback interface (SSE / NDJSON).
 *
 * Defines `cm_event_type_t`, `cm_stream_action_t`, `cm_event_t`, and
 * `cm_event_callback_fn` used by `cm_chat_stream()` and `cm_chat_stream_async()`.
 * Protocol adapters normalize provider SSE and NDJSON streams into this uniform
 * event sequence.
 *
 * @note All `cm_str_view_t` slices inside `cm_event_t` are ephemeral and valid
 *       ONLY for the duration of the `cm_event_callback_fn` invocation. Copy
 *       any data needed after the callback returns.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_STREAM_H
#define CM_STREAM_H

#include "cm_types.h"
#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Unified streaming event types
 * ======================================================================== */

/**
 * @brief Discriminator identifying the kind and payload of a `cm_event_t`.
 */
typedef enum {
    CM_EVENT_START,              /**< Emitted once before the first network attempt begins. */
    CM_EVENT_TEXT_DELTA,         /**< Incremental assistant text chunk (`as.text`). */
    CM_EVENT_THINKING_DELTA,     /**< Incremental reasoning/thinking text chunk (`as.text`). */
    CM_EVENT_CONTENT_START,      /**< Marks the start of a content block. */
    CM_EVENT_CONTENT_DELTA,      /**< Generic incremental content block delta (`as.text`). */
    CM_EVENT_CONTENT_END,        /**< Marks the end of a content block. */
    CM_EVENT_TOOL_CALL_START,    /**< Announces a new tool call (`as.tool_call`, typically `id` and `name`). */
    CM_EVENT_TOOL_CALL_DELTA,    /**< Incremental JSON argument fragment for a tool call (`as.tool_call`). */
    CM_EVENT_TOOL_CALL_READY,    /**< Indicates a tool call's arguments are complete (`as.tool_call`). */
    CM_EVENT_USAGE,              /**< Token usage statistics emitted by the provider (`as.usage`). */
    CM_EVENT_FINISH,             /**< Stream completion notice with normalized reason (`as.finish_reason`). */
    CM_EVENT_ERROR,              /**< In-band streaming error event reported in the stream payload. */
    CM_EVENT_THINKING_SIGNATURE  /**< Cryptographic thinking signature for multi-turn verification (`as.text`). */
} cm_event_type_t;

/* ========================================================================
 * Callback action: continue reading or abort stream immediately
 * ======================================================================== */

/**
 * @brief Control signal returned by `cm_event_callback_fn`.
 */
typedef enum {
    CM_STREAM_CONTINUE, /**< Continue receiving subsequent stream events. */
    CM_STREAM_STOP      /**< Abort the stream immediately and cancel transport (`CM_ERR_CANCELLED`). */
} cm_stream_action_t;

/* ========================================================================
 * Unified streaming event payload (inspect member matching event->type)
 * ======================================================================== */

/**
 * @brief Normalized streaming event delivered to `cm_event_callback_fn`.
 *
 * @warning All views inside `event` (`request_id`, `as.text`,
 *          `as.tool_call.*`) are ephemeral and not guaranteed NUL-terminated.
 *          They become invalid as soon as the callback returns.
 */
typedef struct {
    cm_event_type_t type;       /**< Event kind determining which `as` union member is active. */
    cm_str_view_t request_id;   /**< Optional provider request ID carried with the event, or `{NULL, 0}`. */
    union {
        cm_str_view_t text;             /**< Text slice for `CM_EVENT_TEXT_DELTA`, `CM_EVENT_THINKING_DELTA`, `CM_EVENT_THINKING_SIGNATURE`, and `CM_EVENT_CONTENT_DELTA`. */
        cm_tool_call_t tool_call;       /**< Tool call fields for `CM_EVENT_TOOL_CALL_START`, `CM_EVENT_TOOL_CALL_DELTA`, and `CM_EVENT_TOOL_CALL_READY`. */
        cm_usage_t usage;               /**< Token usage metrics for `CM_EVENT_USAGE`. */
        cm_finish_reason_t finish_reason; /**< Stop reason for `CM_EVENT_FINISH`. */
    } as; /**< Event-specific payload selected by `type`. */
} cm_event_t;

/* ========================================================================
 * Streaming event callback
 * ======================================================================== */

/**
 * @brief User callback invoked for each normalized event in a streaming chat.
 *
 * @param event    Borrowed pointer to the current event; valid only during
 *                 this callback invocation. Copy any strings you wish to retain.
 * @param userdata Opaque context pointer supplied to `cm_chat_stream()` or
 *                 `cm_chat_stream_async()`.
 * @return `CM_STREAM_CONTINUE` to keep streaming, or `CM_STREAM_STOP` to abort
 *         the stream and cancel the underlying HTTP transfer.
 * @note Returning `CM_STREAM_STOP` suppresses further callbacks and causes the
 *       operation to conclude with `CM_ERR_CANCELLED`.
 */
typedef cm_stream_action_t (*cm_event_callback_fn)(
    const cm_event_t *event,
    void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_STREAM_H */
