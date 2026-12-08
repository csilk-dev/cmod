/**
 * @file cm_orchestration_internal.h
 * @brief Internal retry policy, monotonic timing, and capability validation helpers.
 */

#ifndef CM_ORCHESTRATION_INTERNAL_H
#define CM_ORCHESTRATION_INTERNAL_H

#include "cm_types.h"
#include "cm_client.h"
#include "cm_error.h"

/**
 * @brief Effective retry policy parameters governing backoff and retry budgets.
 */
typedef struct {
    int64_t base_delay_ms;   /**< Base exponential backoff delay in milliseconds. */
    int64_t max_delay_ms;    /**< Upper cap on a single backoff interval in milliseconds. */
    int max_attempts;        /**< Maximum total attempts including the initial request. */
    int64_t total_budget_ms; /**< Total elapsed wall-clock budget allowed across retries. */
} cm_retry_policy_t;

/**
 * @brief Sample the monotonic clock in milliseconds.
 *
 * @return Current monotonic timestamp in milliseconds.
 */
int64_t cm_monotonic_ms(void);

/* Retry policy helpers: delay calculation, retry eligibility, and capability checking */

/**
 * @brief Compute the retry backoff delay in milliseconds for a given attempt.
 *
 * Uses @p retry_after_ms directly when provided (> 0); otherwise computes
 * exponential backoff with full jitter capped at @c max_delay_ms.
 *
 * @param attempt        Zero-based retry attempt index (0 before the first retry).
 * @param retry_after_ms Server-supplied Retry-After hint in milliseconds (<= 0 if absent).
 * @param policy         Effective retry policy (NULL falls back to built-in defaults).
 * @return Computed delay in milliseconds.
 */
int64_t cm_retry_compute_delay_ms(int attempt, int64_t retry_after_ms,
                                  const cm_retry_policy_t *policy);

/**
 * @brief Determine whether a failed attempt is eligible for automatic retry.
 *
 * Never retries once streaming payload events have been emitted to the user callback.
 *
 * @param code        Transport/protocol status code from the failed attempt.
 * @param http_status HTTP status code received (0 if no HTTP response was received).
 * @param sent        true if HTTP request bytes were transmitted on the wire.
 * @param streamed    true if any non-START stream event has already been emitted.
 * @return true if the operation may be safely retried; false otherwise.
 */
bool cm_should_retry(cm_status_t code, long http_status, bool sent, bool streamed);

/**
 * @brief Check whether all required capability bits are confirmed supported.
 *
 * Rejects inconsistent capability descriptors where @c supported is not a subset of @c known.
 *
 * @param caps     Model capability descriptor.
 * @param required Bitmask of required capabilities.
 * @return true if @p caps is valid and contains all bits in @p required.
 */
bool cm_capabilities_supported(const cm_capabilities_t *caps,
                               cm_capability_bits_t required);

#endif /* CM_ORCHESTRATION_INTERNAL_H */
