/**
 * @file cm_async.h
 * @brief Asynchronous API for cmod SDK (Phase 5).
 *
 * Non-blocking chat requests driven by cm_client_poll().
 * Uses curl-multi internally for concurrent transfers.
 */

#ifndef CMOD_CM_ASYNC_H
#define CMOD_CM_ASYNC_H

#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_embed.h"

#ifdef __cplusplus
extern "C" {
#endif

struct cm_client; /* forward */

/**
 * @brief Callback invoked when an async chat completes.
 * @param status  CM_OK or error code.
 * @param resp    Response (only valid when status == CM_OK; caller must
 *                destroy with cm_chat_response_destroy).
 * @param error   Error details (valid on failure).
 * @param userdata User-provided context.
 */
typedef void (*cm_async_chat_cb)(cm_status_t status,
                                 cm_chat_response_t* resp,
                                 cm_error_t* error,
                                 void* userdata);

/**
 * @brief Submit an async chat request (non-blocking).
 *
 * The request is queued on the client's curl-multi handle.
 * Drive completion with cm_client_poll().
 *
 * @param client   The client handle.
 * @param req      The chat request.
 * @param cb       Completion callback.
 * @param userdata User data passed to cb.
 * @param error    Receives error details on submission failure.
 * @return CM_OK if queued, CM_ERR_* on failure.
 */
cm_status_t cm_chat_async(struct cm_client* client,
                          const cm_chat_request_t* req,
                          cm_async_chat_cb cb,
                          void* userdata,
                          cm_error_t* error);

typedef void (*cm_async_embed_cb)(cm_status_t status,
                                  cm_embed_response_t* resp,
                                  cm_error_t* error,
                                  void* userdata);

typedef void (*cm_async_rerank_cb)(cm_status_t status,
                                   cm_rerank_response_t* resp,
                                   cm_error_t* error,
                                   void* userdata);

/**
 * @brief Submit an async embedding request (non-blocking, OpenAI-compatible
 *        endpoints only). Drive with cm_client_poll().
 */
cm_status_t cm_embed_async(struct cm_client* client,
                           const cm_embed_request_t* req,
                           cm_async_embed_cb cb,
                           void* userdata,
                           cm_error_t* error);

/**
 * @brief Submit an async rerank request (non-blocking, OpenAI-compatible
 *        endpoints only). Drive with cm_client_poll().
 */
cm_status_t cm_rerank_async(struct cm_client* client,
                            const cm_rerank_request_t* req,
                            cm_async_rerank_cb cb,
                            void* userdata,
                            cm_error_t* error);

/**
 * @brief Drive the event loop: process completed async transfers.
 *
 * Calls cm_chat_async callbacks for any finished requests.
 *
 * @param client     The client handle.
 * @param timeout_ms How long to wait for activity (0 = non-blocking).
 * @return Number of completed requests processed, or -1 on error.
 */
int cm_client_poll(struct cm_client* client, int timeout_ms);

/**
 * @brief Get the number of pending async requests.
 */
size_t cm_client_pending_count(struct cm_client* client);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_ASYNC_H */
