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

/** HTTP client configuration (production hardening).
 * Zero-initialized via cm_http_client_config_init() gives secure defaults.  */
typedef struct {
    uint32_t struct_size;      /**< Must equal sizeof of this struct */
    bool verify_peer;          /**< TLS certificate verification (default true) */
    bool verify_host;          /**< TLS hostname verification (default true) */
    cm_str_view_t ca_path;     /**< Custom CA bundle path (empty = system default) */
    cm_str_view_t proxy;       /**< HTTP/SOCKS proxy URL (empty = none) */
    bool follow_location;      /**< Follow 3xx redirects (default false) */
    int max_redirects;         /**< Max redirects when following (default 5) */
    cm_str_view_t user_agent;  /**< User-Agent header (empty = libcurl default) */
    int connect_timeout_ms;    /**< Connect phase timeout (0 = libcurl default) */
    size_t max_response_bytes; /**< Response body cap; 0 = default 64 MB.
                                    Transfer aborts with CM_ERR_TOO_LARGE when exceeded. */
    size_t max_request_bytes;  /**< Request body cap; 0 = default 32 MB.
                                    cm_http_post*() refuses with CM_ERR_TOO_LARGE. */
    bool prefer_http2;         /**< Negotiate HTTP/2 via ALPN when the server supports it
                                    (default true; falls back to HTTP/1.1 automatically). */
} cm_http_client_config_t;

/**
 * @brief Initialize config with secure defaults (verify on, 64 MB cap).
 */
void cm_http_client_config_init(cm_http_client_config_t* cfg);

/** @brief Buffered HTTP response: status, headers blob, body.  */
typedef struct {
    int status_code;
    char* body;
    size_t body_len;
    char* headers; /* Raw header dump (all response headers, NUL-separated lines) */
} cm_http_response_t;

/**
 * @brief Create HTTP client with default (secure) configuration.
 * @return Client handle.
 */
cm_http_client_t* cm_http_client_create(void);

/**
 * @brief Create HTTP client with custom configuration (TLS/proxy/limits).
 * @param cfg Configuration (copied internally).
 * @return Client handle, or NULL on OOM.
 */
cm_http_client_t* cm_http_client_create_ex(const cm_http_client_config_t* cfg);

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
 * @brief Find a header value in a response (case-insensitive name match).
 * @param resp Response whose headers were captured.
 * @param name Header name, e.g. "Retry-After".
 * @return Pointer to the value inside resp->headers (not NUL-terminated;
 *         ends at the line terminator), or NULL if absent.
 */
const char* cm_http_response_header(const cm_http_response_t* resp, const char* name);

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