/**
 * @file cm_client.h
 * @brief Client lifecycle management for cmod SDK.
 *
 * Provides opaque cm_client_t type and functions to create,
 * configure, and destroy client instances.
 */

#ifndef CMOD_CM_CLIENT_H
#define CMOD_CM_CLIENT_H

#include "cm_error.h"
#include "cm_metrics.h"
#include "cm_request.h"
#include "cm_response.h"
#include "cm_stream.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Forward declaration of opaque client handle.
 */
typedef struct cm_client cm_client_t;

/**
 * @brief Client configuration.
 */
typedef struct {
    uint32_t struct_size;        /**< Must equal sizeof(cm_client_config_t) */
    void* allocator;             /**< Optional custom allocator (NULL = default) */
    size_t max_idle_connections; /**< Default 16 */
    int timeout_ms;              /**< Default 30000 */
    int max_retries;             /**< Default 3 */
    bool failover;               /**< Try other endpoints of the same protocol when
                                      the model's endpoint fails (default true) */
    cm_log_fn log_fn;            /**< Optional log callback (NULL = silent) */
    void* log_userdata;
    cm_metrics_fn metrics_fn; /**< Optional per-request metrics callback */
    void* metrics_userdata;
} cm_client_config_t;

/**
 * @brief Initialize client config with defaults.
 * @param cfg The config to initialize.
 */
void cm_client_config_init(cm_client_config_t* cfg);

/**
 * @brief Create a client instance.
 * @param cfg Configuration (must be initialized with cm_client_config_init).
 * @param error Receives error details on failure.
 * @return Client handle or NULL on error.
 */
cm_client_t* cm_client_create(const cm_client_config_t* cfg, cm_error_t* error);

/**
 * @brief Register an endpoint with the client (before cm_client_start).
 * @param client The client handle.
 * @param cfg The endpoint configuration (copied internally).
 * @param error Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
cm_status_t
cm_client_add_endpoint(cm_client_t* client, const cm_endpoint_config_t* cfg, cm_error_t* error);

/**
 * @brief Register a model with the client (before cm_client_start).
 * @param client The client handle.
 * @param cfg The model configuration (copied internally).
 * @param error Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
cm_status_t
cm_client_add_model(cm_client_t* client, const cm_model_config_t* cfg, cm_error_t* error);

/**
 * @brief Start the client (freeze endpoint/model registry).
 * @param client The client handle.
 * @param error Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
cm_status_t cm_client_start(cm_client_t* client, cm_error_t* error);

/**
 * @brief Destroy a client and all associated resources.
 * @param client The client handle (may be NULL).
 */
void cm_client_destroy(cm_client_t* client);

/**
 * @brief Send a chat completion request (sync).
 * @param client The client handle.
 * @param req The chat request.
 * @param cancel Optional cancel token (may be NULL).
 * @param response Receives the response (caller must destroy with cm_chat_response_destroy).
 * @param error Receives error details on failure.
 * @return CM_OK on success, CM_ERR_* on failure.
 */
cm_status_t cm_chat(cm_client_t* client,
                    const cm_chat_request_t* req,
                    cm_cancel_token_t* cancel,
                    cm_chat_response_t** response,
                    cm_error_t* error);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_CLIENT_H */