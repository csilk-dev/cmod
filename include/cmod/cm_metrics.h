/**
 * @file cm_metrics.h
 * @brief Observability hooks: logging callback and per-request metrics.
 *
 * Set them on cm_client_config_t (cm_client_config_init() zeroes them):
 *
 *   cm_client_config_t cfg;
 *   cm_client_config_init(&cfg);
 *   cfg.log_fn = my_log;            cfg.log_userdata = NULL;
 *   cfg.metrics_fn = my_metrics;    cfg.metrics_userdata = &my_stats;
 *
 * The log callback receives human-readable messages (retries, failures).
 * The metrics callback fires exactly once per public API call with the
 * final status, attempt count and wall-clock duration — enough to build
 * latency histograms, error rates and retry counters.
 */

#ifndef CMOD_CM_METRICS_H
#define CMOD_CM_METRICS_H

#include "cm_config.h"
#include "cm_error.h"
#include "cm_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Log severity levels. */
typedef enum {
    CM_LOG_DEBUG = 0,
    CM_LOG_INFO = 1,
    CM_LOG_WARN = 2,
    CM_LOG_ERROR = 3
} cm_log_level_t;

/**
 * @brief Logging callback. @p message is NOT NUL-terminated; use
 *        cm_str_view APIs or "%.*s" with (int)message.len.
 *        Called from the calling thread; must be fast and thread-safe.
 */
typedef void (*cm_log_fn)(cm_log_level_t level, cm_str_view_t message, void* userdata);

/** Operation kinds reported in cm_request_metrics_t. */
typedef enum { CM_OP_CHAT = 0, CM_OP_CHAT_STREAM = 1, CM_OP_EMBED = 2, CM_OP_RERANK = 3 } cm_op_t;

/**
 * @brief Per-request metrics, delivered once per API call (success or failure).
 */
typedef struct {
    uint32_t struct_size;      /**< Must equal sizeof(cm_request_metrics_t) */
    cm_op_t op;                /**< Which API was called */
    cm_str_view_t model_id;    /**< Model that was looked up */
    cm_str_view_t endpoint_id; /**< Endpoint that served it */
    cm_protocol_t protocol;    /**< Provider protocol used */
    int attempts;              /**< Total attempts (1 + retries) */
    int64_t duration_ms;       /**< Wall-clock duration of the whole call */
    int http_status;           /**< Final HTTP status (0 if none) */
    cm_status_t status;        /**< Final status code (CM_OK on success) */
} cm_request_metrics_t;

/**
 * @brief Metrics callback, invoked exactly once per public API call.
 *        All string views point into the client's registry — valid for the
 *        duration of the callback only. Must be fast and thread-safe.
 */
typedef void (*cm_metrics_fn)(const cm_request_metrics_t* metrics, void* userdata);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_METRICS_H */
