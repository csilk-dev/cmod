/**
 * @file cm_stream.h
 * @brief Streaming event types and callbacks for cmod SDK.
 *
 * Defines event types emitted during streaming responses.
 */

#ifndef CMOD_CM_STREAM_H
#define CMOD_CM_STREAM_H

#include "cmod/cm_types.h"
#include "cmod/cm_response.h"
#include "cmod/cm_error.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declare for client handle */
struct cm_client;

/* Event type */
typedef enum {
    CM_EVENT_START,
    CM_EVENT_TEXT_DELTA,
    CM_EVENT_THINKING_DELTA,
    CM_EVENT_TOOL_CALL_START,
    CM_EVENT_TOOL_CALL_DELTA,
    CM_EVENT_TOOL_CALL_READY,
    CM_EVENT_USAGE,
    CM_EVENT_FINISH,
    CM_EVENT_ERROR
} cm_event_type_t;

/* Forward declare for tool call */
typedef struct {
    uint32_t struct_size;
    cm_str_view_t id;
    cm_str_view_t function_name;
    cm_str_view_t arguments_json;
} cm_tool_call_delta_t;

/* Event union */
typedef struct {
    cm_event_type_t type;
    union {
        cm_str_view_t text;              /* CM_EVENT_TEXT_DELTA */
        struct { cm_str_view_t text; cm_str_view_t signature; } thinking_delta;  /* CM_EVENT_THINKING_DELTA */
        cm_tool_call_delta_t tool_call_delta;  /* CM_EVENT_TOOL_CALL_* */
        cm_usage_t usage;                /* CM_EVENT_USAGE */
        struct { cm_finish_reason_t reason; } finish;  /* CM_EVENT_FINISH */
        cm_error_t error;                /* CM_EVENT_ERROR */
    } as;
} cm_event_t;

/* Stream action returned by callback */
typedef enum {
    CM_STREAM_CONTINUE,
    CM_STREAM_STOP
} cm_stream_action_t;

/* Callback type */
typedef cm_stream_action_t (*cm_event_callback_fn)(const cm_event_t* event, void* userdata);

/**
 * @brief Create a cancel token for streaming operations.
 */
typedef struct cm_cancel_token cm_cancel_token_t;

cm_cancel_token_t* cm_cancel_token_create(void);
void cm_cancel_token_cancel(cm_cancel_token_t* token);
bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token);
void cm_cancel_token_destroy(cm_cancel_token_t* token);

/**
 * @brief Stream a chat request.
 * @param client The client handle.
 * @param req The chat request (stream must be 1).
 * @param cancel Optional cancel token (may be NULL).
 * @param cb Callback invoked for each event.
 * @param userdata User data passed to callback.
 * @param error Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
cm_status_t cm_chat_stream(
    struct cm_client* client,
    const cm_chat_request_t* req,
    cm_cancel_token_t* cancel,
    cm_event_callback_fn cb,
    void* userdata,
    cm_error_t* error
);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_STREAM_H */