/**
 * @file cm_error.h
 * @brief Unified error handling for cmod SDK.
 *
 * Provides status codes, thread-local error context, and proper
 * cleanup semantics for all error-related memory.
 */

#ifndef CMOD_CM_ERROR_H
#define CMOD_CM_ERROR_H

#include "cm_types.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Unified status codes returned by all SDK functions.
 */
typedef enum {
    CM_OK = 0,              /**< No error */
    CM_ERR_NOMEM = 1,       /**< Out of memory */
    CM_ERR_INVALID_ARG = 2, /**< Invalid argument provided */
    CM_ERR_HTTP = 3,        /**< HTTP transport error */
    CM_ERR_NETWORK = 4,     /**< Network connectivity error */
    CM_ERR_TIMEOUT = 5,     /**< Operation timed out */
    CM_ERR_TLS = 6,         /**< TLS/SSL verification failed */
    CM_ERR_AUTH = 7,        /**< Authentication failed */
    CM_ERR_RATE_LIMIT = 8,  /**< Rate limit exceeded */
    CM_ERR_QUOTA = 9,       /**< Quota exceeded */
    CM_ERR_CANCELLED = 10,  /**< Operation cancelled */
    CM_ERR_PROVIDER = 11,   /**< Provider-specific error */
    CM_ERR_TOO_LARGE = 12,  /**< Response exceeds configured size limit */
    CM_ERR_UNKNOWN = 100    /**< Unknown/unclassified error */
} cm_status_t;

/**
 * @brief Thread-local error context with clear ownership.
 *
 * Use cm_error_init() / cm_error_cleanup() for manual stacks.
 * All string fields point to internal storage; valid until cleanup.
 */
typedef struct {
    uint32_t struct_size;        /**< Must equal sizeof(cm_error_t) */
    cm_status_t code;            /**< Error code */
    long http_status;            /**< HTTP status or -1 */
    cm_str_view_t message;       /**< Human-readable message */
    cm_str_view_t provider_code; /**< Provider-specific code */
    cm_str_view_t request_id;    /**< Optional request ID */
    int64_t retry_after_ms;      /**< 0 if no retry delay */
    bool retryable;              /**< Whether retry may succeed */
    void* _storage;              /**< Opaque internal storage */
} cm_error_t;

/**
 * @brief Initialize an error object with custom allocator.
 * @param err The error object to initialize.
 * @param allocator Unused in Phase 1 (uses malloc/free internally).
 */
void cm_error_init(cm_error_t* err, const void* allocator);

/**
 * @brief Reset error to OK state, freeing internal storage.
 * @param err The error object to reset.
 */
void cm_error_reset(cm_error_t* err);

/**
 * @brief Cleanup all internal allocations.
 * @param err The error object to cleanup.
 */
void cm_error_cleanup(cm_error_t* err);

/**
 * @brief Convert an error code to a human-readable string.
 * @param code The status code.
 * @return Static string describing the error.
 */
const char* cm_strerror(cm_status_t code);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_ERROR_H */