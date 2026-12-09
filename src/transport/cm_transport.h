/**
 * @file cm_transport.h
 * @brief Internal HTTP/TLS transport layer built on libcurl easy handles.
 */

#ifndef CM_TRANSPORT_INTERNAL_H
#define CM_TRANSPORT_INTERNAL_H

#include "cm_adapter.h"
#include "cm_cancel.h"
#include "cm_error.h"
#include "cm_stream_framer.h"
#include <curl/curl.h>
#include <stddef.h>
#include <stdbool.h>

/* ========================================================================
 * Synchronous (non-streaming) request result
 * ======================================================================== */

/**
 * @brief Result container for a synchronous HTTP request or captured stream error body.
 *
 * Owns heap-allocated body and header buffers; callers must release resources
 * by calling cm_transport_result_free().
 */
typedef struct {
    cm_http_response_t resp;         /**< Public response view; body and headers alias internal storage. */
    char *body_buf;                  /**< Heap-allocated, NUL-terminated response body buffer. */
    size_t body_cap;                 /**< Allocated capacity of body_buf in bytes. */
    struct curl_slist *header_list;  /**< Request header list owned until cm_transport_result_free(). */
    long http_status;                /**< HTTP status code from libcurl (0 if no HTTP response). */
    bool request_sent;               /**< True if a connection was established (used for retry safety). */
    int64_t retry_after_ms;          /**< Parsed Retry-After delay in ms (integer or HTTP-date); 0 if absent. */
    const cm_allocator_t *allocator; /**< Allocator owning body_buf and resp.headers; NULL means default. */
} cm_transport_result_t;

/**
 * @brief Execute a synchronous non-streaming HTTP request using a pooled easy handle.
 *
 * Borrows a handle from @p pool, applies endpoint timeouts/TLS/proxy settings,
 * buffers the response up to @p max_response_bytes, and populates @p out.
 * On return, caller owns @p out and must free it with cm_transport_result_free().
 *
 * @param pool               Pointer to cm_curl_pool_t providing easy handles.
 * @param req                HTTP request descriptor (URL, method, headers, body).
 * @param endpoint           Endpoint transport configuration (timeouts, TLS, proxy, extra headers).
 * @param cancel_token       Optional cancellation token polled during progress and write callbacks.
 * @param max_response_bytes Maximum body buffer size in bytes (0 uses 16 MiB default).
 * @param out                Output result populated on both success and HTTP >= 400 errors.
 * @param error              Optional error detail populated on failure.
 * @return CM_OK on 2xx/3xx completion, or an appropriate CM_ERR_* status code.
 */
cm_status_t cm_transport_perform(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_response_bytes,
    cm_transport_result_t *out,
    cm_error_t *error);

/**
 * @brief Release all buffers and header lists owned by a cm_transport_result_t.
 *
 * Zero-initializes @p r after freeing. Safe to call on a zeroed struct or NULL.
 *
 * @param r Result structure to free (no-op if NULL).
 */
void cm_transport_result_free(cm_transport_result_t *r);

/**
 * @brief Execute a synchronous streaming HTTP request, feeding SSE data to a framer.
 *
 * Uses idle timeout rather than total request timeout. If the server responds
 * with HTTP status >= 400, switches to buffering up to 64 KiB of the error
 * body into @p out_err_resp (if provided) instead of feeding @p framer.
 *
 * @param pool             Pointer to cm_curl_pool_t providing easy handles.
 * @param req              HTTP request descriptor.
 * @param endpoint         Endpoint transport configuration.
 * @param cancel_token     Optional cancellation token.
 * @param max_total_bytes  Maximum cumulative streamed payload bytes (0 uses 256 MiB default).
 * @param framer           Stream framer receiving chunks on HTTP < 400 responses.
 * @param sse_cb           Callback invoked by @p framer for each parsed SSE event.
 * @param sse_userdata     Opaque userdata forwarded to @p sse_cb.
 * @param out_http_status  Optional output receiving the HTTP status code.
 * @param out_request_sent Optional output receiving whether the request was sent.
 * @param out_err_resp     Optional output capturing error response headers/body on HTTP >= 400;
 *                         caller must free via cm_transport_result_free().
 * @param error            Optional error detail populated on failure.
 * @return CM_OK on clean stream EOF and flush, or an appropriate CM_ERR_* code.
 */
cm_status_t cm_transport_perform_stream(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_total_bytes,
    cm_stream_framer_t *framer,
    cm_sse_callback_fn sse_cb,
    void *sse_userdata,
    long *out_http_status,
    bool *out_request_sent,
    cm_transport_result_t *out_err_resp,
    cm_error_t *error);

/**
 * @brief Map an HTTP status code to a unified cm_status_t error code.
 *
 * @param http_status HTTP response status code.
 * @return CM_OK for < 300, or mapped CM_ERR_* status for 3xx/4xx/5xx responses.
 */
cm_status_t cm_status_from_http(long http_status);

/* ========================================================================
 * Internal shared helpers (reused by the asynchronous multi engine)
 * ======================================================================== */

/**
 * @brief Build a libcurl header slist combining request headers and endpoint extra_headers_json.
 *
 * @param req Optional HTTP request containing adapter-injected headers.
 * @param ep  Optional endpoint config whose extra_headers_json object entries are appended.
 * @return Newly allocated curl_slist owned by the caller (free with cm_transport_free_headers), or NULL.
 */
struct curl_slist *cm_transport_build_headers(const cm_http_request_t *req,
                                              const cm_endpoint_config_t *ep);

/**
 * @brief Scrub and free a libcurl header slist created by cm_transport_build_headers().
 *
 * Securely zeroes each header string via cm_secure_zero() before calling
 * curl_slist_free_all() so ephemeral API keys do not linger in freed heap memory.
 *
 * @param list Header list to scrub and release (safe no-op if NULL).
 */
void cm_transport_free_headers(struct curl_slist *list);

/**
 * @brief Parse the Retry-After response header into milliseconds.
 *
 * Supports both non-negative integer second values and IMF-fixdate HTTP timestamps.
 * Values are clamped to a maximum of 10 days (864,000 seconds).
 *
 * @param resp HTTP response containing captured header lines.
 * @return Delay in milliseconds, or 0 if Retry-After is absent or invalid.
 */
int64_t cm_transport_parse_retry_after_ms(const cm_http_response_t *resp);

/**
 * @brief Map a libcurl CURLcode to cm_status_t and refine request_sent tracking.
 *
 * Connection/DNS/TLS handshake failures clear *sent to false so callers know
 * the request is safe to retry.
 *
 * @param rc   CURLcode returned by libcurl.
 * @param sent Optional pointer updated to false for pre-send network/TLS failures.
 * @return Mapped cm_status_t value.
 */
cm_status_t cm_transport_map_curl_error(CURLcode rc, bool *sent);

/**
 * @brief Apply endpoint timeouts, TLS verification, CA bundle, proxy, and redirect options.
 *
 * When CA bundle or proxy strings are configured, NUL-terminated duplicates are
 * allocated via @p a and returned in @p out_ca_dup / @p out_proxy_dup; the caller
 * must keep those strings alive until the easy handle finishes performing.
 *
 * @param h             Target CURL easy handle.
 * @param ep            Endpoint configuration (no-op if NULL).
 * @param stream        If true, configures idle low-speed timeout instead of total timeout.
 * @param a             Allocator used to duplicate CA path and proxy URL strings.
 * @param out_ca_dup    Optional output receiving the allocated CA path string (caller frees).
 * @param out_proxy_dup Optional output receiving the allocated proxy URL string (caller frees).
 */
void cm_transport_apply_endpoint_opts(CURL *h, const cm_endpoint_config_t *ep,
                                      bool stream, const cm_allocator_t *a,
                                      char **out_ca_dup, char **out_proxy_dup);

#endif
