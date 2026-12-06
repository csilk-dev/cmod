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
 * @brief OpenAI Chat Completions adapter (sync).
 *
 * Performs an HTTP POST to the OpenAI chat/completions endpoint,
 * encodes the unified request as OpenAI JSON, and decodes the
 * response into a cm_chat_response_t.
 *
 * @param http      HTTP client handle.
 * @param base_url  Provider base URL (e.g. "https://api.openai.com/v1").
 * @param api_key   API key for Bearer authentication.
 * @param req       Full chat request (messages, tools, options).
 * @param remote_model  Actual model name at provider.
 * @param resp      Receives the decoded response (caller owns it).
 * @param error     Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int openai_http_chat(cm_http_client_t* http,
                     const char* base_url,
                     const char* api_key,
                     const cm_chat_request_t* req,
                     const char* remote_model,
                     cm_chat_response_t** resp,
                     cm_error_t* error);

/**
 * @brief OpenAI Chat Completions streaming adapter.
 *
 * Performs an HTTP POST with stream=true to the OpenAI chat/completions
 * endpoint and delivers SSE events via the callback.
 *
 * @param http      HTTP client handle.
 * @param base_url  Provider base URL.
 * @param api_key   API key for Bearer authentication.
 * @param req       Full chat request (stream must be 1).
 * @param remote_model  Actual model name at provider.
 * @param cb        Event callback (receives CM_EVENT_* events).
 * @param userdata  User data for callback.
 * @param error     Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int openai_http_chat_stream(cm_http_client_t* http,
                            const char* base_url,
                            const char* api_key,
                            const cm_chat_request_t* req,
                            const char* remote_model,
                            cm_event_callback_fn cb,
                            void* userdata,
                            cm_error_t* error);

/**
 * @brief Anthropic Messages API adapter (sync).
 *
 * @param http         HTTP client handle.
 * @param base_url     e.g. "https://api.anthropic.com"
 * @param api_key      API key (sent as x-api-key header).
 * @param api_version  Anthropic-Version header value (e.g. "2023-06-01").
 * @param req          Full chat request.
 * @param remote_model Actual model name at provider (e.g. "claude-3-5-sonnet-latest").
 * @param resp         Receives the decoded response.
 * @param error        Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int anthropic_http_chat(cm_http_client_t* http,
                        const char* base_url,
                        const char* api_key,
                        const char* api_version,
                        const cm_chat_request_t* req,
                        const char* remote_model,
                        cm_chat_response_t** resp,
                        cm_error_t* error);

/**
 * @brief Anthropic Messages API streaming adapter.
 *
 * SSE with named events (message_start, content_block_start/delta/stop,
 * message_delta, message_stop, error) per docs.anthropic.com/en/api/messages-streaming.
 */
int anthropic_http_chat_stream(cm_http_client_t* http,
                               const char* base_url,
                               const char* api_key,
                               const char* api_version,
                               const cm_chat_request_t* req,
                               const char* remote_model,
                               cm_event_callback_fn cb,
                               void* userdata,
                               cm_error_t* error);

/**
 * @brief Google Gemini generateContent API adapter (sync).
 *
 * @param http         HTTP client handle.
 * @param base_url     e.g. "https://generativelanguage.googleapis.com"
 * @param api_key      API key (sent as ?key= query param).
 * @param req          Full chat request.
 * @param remote_model Actual model name (e.g. "gemini-1.5-flash").
 * @param resp         Receives the decoded response.
 * @param error        Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int gemini_http_chat(cm_http_client_t* http,
                     const char* base_url,
                     const char* api_key,
                     const cm_chat_request_t* req,
                     const char* remote_model,
                     cm_chat_response_t** resp,
                     cm_error_t* error);

/**
 * @brief Gemini streamGenerateContent adapter.
 *
 * POST .../models/{model}:streamGenerateContent — returns a chunked
 * JSON array (NOT SSE); each chunk is one GenerateContentResponse.
 */
int gemini_http_chat_stream(cm_http_client_t* http,
                            const char* base_url,
                            const char* api_key,
                            const cm_chat_request_t* req,
                            const char* remote_model,
                            cm_event_callback_fn cb,
                            void* userdata,
                            cm_error_t* error);

#include "cmod/cm_embed.h"

/* ---- Test-only: body builders (exposed for unit testing) ---- */
char* cm_test_build_openai_body(const cm_chat_request_t* req);
char* cm_test_build_anthropic_body(const cm_chat_request_t* req, const char* remote_model);
char* cm_test_build_gemini_body(const cm_chat_request_t* req);
char* cm_test_build_embed_body(const cm_embed_request_t* req, const char* remote_model);
char* cm_test_build_rerank_body(const cm_rerank_request_t* req, const char* remote_model);
int cm_test_openai_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata);
/* Response-body decoders (yyjson); also used by the async path. */
cm_chat_response_t* cm_openai_decode_chat_body(const char* body, size_t len);
cm_embed_response_t* cm_openai_decode_embed_body(const char* body, size_t len);
cm_rerank_response_t* cm_openai_decode_rerank_body(const char* body, size_t len);
int cm_test_anthropic_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata);
int cm_test_gemini_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata);

/**
 * @brief OpenAI Embeddings adapter.
 * POST {base_url}/embeddings
 */
int openai_http_embed(cm_http_client_t* http,
                      const char* base_url,
                      const char* api_key,
                      const cm_embed_request_t* req,
                      const char* remote_model,
                      cm_embed_response_t** resp,
                      cm_error_t* error);

/**
 * @brief OpenAI-compatible Rerank adapter (Cohere-style).
 * POST {base_url}/rerank
 */
int openai_http_rerank(cm_http_client_t* http,
                       const char* base_url,
                       const char* api_key,
                       const cm_rerank_request_t* req,
                       const char* remote_model,
                       cm_rerank_response_t** resp,
                       cm_error_t* error);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_PROVIDER_H */
