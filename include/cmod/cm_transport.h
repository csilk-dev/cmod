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
    char* headers;  /* Raw header dump */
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
int cm_http_post(
    cm_http_client_t* client,
    cm_str_view_t url,
    cm_str_view_t content_type,
    cm_str_view_t body,
    const char* const* headers,
    size_t header_count,
    cm_http_response_t* response,
    int timeout_ms
);

/**
 * @brief Free HTTP response resources.
 */
void cm_http_response_free(cm_http_response_t* resp);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TRANSPORT_H */