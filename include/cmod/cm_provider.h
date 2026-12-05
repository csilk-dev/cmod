/**
 * @file cm_provider.h
 * @brief Provider adapter interface for cmod SDK.
 *
 * Declares provider-specific adapter functions used by the core
 * client to route requests to the appropriate backend.
 */

#ifndef CMOD_CM_PROVIDER_H
#define CMOD_CM_PROVIDER_H

#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief OpenAI Chat Completions adapter.
 *
 * Performs an HTTP POST to the OpenAI chat/completions endpoint,
 * encodes the unified request as OpenAI JSON, and decodes the
 * response into a cm_chat_response_t.
 *
 * @param http      HTTP client handle.
 * @param base_url  Provider base URL (e.g. "https://api.openai.com/v1").
 * @param api_key   API key for Bearer authentication.
 * @param model     Model name.
 * @param messages  Array of messages.
 * @param msg_count Number of messages.
 * @param resp      Receives the decoded response (caller owns it).
 * @param error     Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int openai_http_chat(
    cm_http_client_t* http,
    const char* base_url,
    const char* api_key,
    const char* model,
    const cm_message_t* messages,
    size_t msg_count,
    cm_chat_response_t** resp,
    cm_error_t* error
);

/**
 * @brief OpenAI Chat Completions streaming adapter.
 *
 * Performs an HTTP POST with stream=true to the OpenAI chat/completions
 * endpoint and delivers SSE events via the callback.
 *
 * @param http      HTTP client handle.
 * @param base_url  Provider base URL.
 * @param api_key   API key for Bearer authentication.
 * @param model     Model name.
 * @param messages  Array of messages.
 * @param msg_count Number of messages.
 * @param cb        Event callback (receives CM_EVENT_* events).
 * @param userdata  User data for callback.
 * @param error     Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int openai_http_chat_stream(
    cm_http_client_t* http,
    const char* base_url,
    const char* api_key,
    const char* model,
    const cm_message_t* messages,
    size_t msg_count,
    cm_event_callback_fn cb,
    void* userdata,
    cm_error_t* error
);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_PROVIDER_H */
