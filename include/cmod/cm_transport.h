/**
 * @file cm_transport.h
 * @brief HTTP transport abstraction for cmod SDK.
 *
 * Provides opaque HTTP client for performing requests.
 */

#ifndef CMOD_CM_TRANSPORT_H
#define CMOD_CM_TRANSPORT_H

#include "cmod/cm_types.h"
#include "cmod/cm_error.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cm_http_client cm_http_client_t;

typedef struct {
    int status_code;
    char* body;
    size_t body_len;
    char* headers; /* Raw header dump */
} cm_http_response_t;

/**
 * @brief Create HTTP client.
 * @return Client handle.
 */
cm_http_client_t* cm_http_client_create(void);

/**
 * @brief Destroy HTTP client.
 */
void cm_http_client_destroy(cm_http_client_t* client);

/**
 * @brief Perform a POST request.
 */
int cm_http_post(cm_http_client_t* client,
                 cm_str_view_t url,
                 cm_str_view_t content_type,
                 cm_str_view_t body,
                 const char* const* headers,
                 size_t header_count,
                 cm_http_response_t* response,
                 int timeout_ms);

/**
 * @brief Free HTTP response resources.
 */
void cm_http_response_free(cm_http_response_t* resp);

/**
 * @brief Callback invoked for each chunk of a streaming response body.
 * @param data Pointer to chunk data (not NUL-terminated).
 * @param len Length of chunk in bytes.
 * @param userdata User-provided context.
 * @return 0 to continue, non-zero to abort the transfer.
 */
typedef int (*cm_http_chunk_callback_fn)(const char* data, size_t len, void* userdata);

/**
 * @brief Perform a streaming POST request.
 *
 * The response body is delivered chunk-by-chunk via the callback
 * instead of being accumulated in memory.
 *
 * @param client HTTP client handle.
 * @param url Request URL.
 * @param content_type Content-Type header value.
 * @param body Request body.
 * @param headers Additional headers (null-terminated array of "Key: Value").
 * @param header_count Number of additional headers.
 * @param chunk_cb Callback for each response body chunk.
 * @param chunk_userdata User data for chunk callback.
 * @param status_out Receives the HTTP status code.
 * @param timeout_ms Request timeout in milliseconds.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
int cm_http_post_stream(cm_http_client_t* client,
                        cm_str_view_t url,
                        cm_str_view_t content_type,
                        cm_str_view_t body,
                        const char* const* headers,
                        size_t header_count,
                        cm_http_chunk_callback_fn chunk_cb,
                        void* chunk_userdata,
                        int* status_out,
                        int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TRANSPORT_H */