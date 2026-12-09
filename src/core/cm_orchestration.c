/**
 * @file cm_orchestration.c
 * @brief Core retry orchestration, monotonic clock, jittered backoff, and capability checks.
 */

#define _POSIX_C_SOURCE 200809L
#include "cm_client.h"
#include "cm_orchestration_internal.h"
#include "cm_error.h"
#include "cm_allocator.h"
#include <math.h>
#include <stdlib.h>
#include <time.h>

/**
 * @brief Sample the system monotonic clock in milliseconds, falling back to @c TIME_UTC.
 *
 * @return Monotonic timestamp in milliseconds.
 */
int64_t cm_monotonic_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    timespec_get(&ts, TIME_UTC);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

/**
 * @brief Generate a pseudo-random 64-bit integer using a thread-local xorshift64* PRNG.
 *
 * Avoids global mutexes or shared PRNG state during concurrent retry jitter computation.
 *
 * @return Pseudo-random 64-bit unsigned value.
 */
static uint64_t cm_thread_rand_u64(void) {
    static thread_local uint64_t state = 0;
    if (state == 0) {
        struct timespec ts = {0};
        timespec_get(&ts, TIME_UTC);
        uintptr_t addr = (uintptr_t)&state;
        /* Seed with timestamp and thread-local address; OR with 1 so xorshift state is non-zero */
        state = ((uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)addr) | 1ULL;
    }
    uint64_t x = state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* ========================================================================
 * Retry Policy Orchestration (Unified Core Coordination)
 *
 * Rules:
 *   - Request not yet sent (DNS/TCP/TLS/connect failure): retryable within budget
 *   - Explicit HTTP 429 or transient 5xx/408: retry with Retry-After or backoff within budget
 *   - Request already sent with ambiguous outcome (read timeout, mid-stream drop): do not retry
 *   - Streaming request after payload events were emitted: never replay from the start
 *   - delay = min(base_delay * 2^attempt + jitter([0, exp]), max_delay)
 * ======================================================================== */

static const cm_retry_policy_t default_retry_policy = {
    .base_delay_ms = 500,
    .max_delay_ms = 30000,
    .max_attempts = 3,
    .total_budget_ms = 60000,
};

/**
 * @brief Check whether an HTTP status code represents a transient retryable error.
 *
 * @param http_status HTTP status code returned by the server.
 * @return true for 408, 429, 500, 502, 503, and 504; false otherwise.
 */
static bool cm_is_retryable_http(long http_status) {
    switch (http_status) {
        case 408: /* Request Timeout */
        case 429: /* Too Many Requests */
        case 500:
        case 502:
        case 503:
        case 504:
        case 529: /* Anthropic overloaded_error */
            return true;
        default:
            return false;
    }
}

/** @brief Compute the backoff delay in milliseconds for retry @p attempt. */
int64_t cm_retry_compute_delay_ms(int attempt, int64_t retry_after_ms,
                                  const cm_retry_policy_t *policy)
{
    cm_retry_policy_t eff = default_retry_policy;
    if (policy != NULL) {
        if (policy->base_delay_ms > 0) eff.base_delay_ms = policy->base_delay_ms;
        if (policy->max_delay_ms > 0) eff.max_delay_ms = policy->max_delay_ms;
        if (policy->max_attempts > 0) eff.max_attempts = policy->max_attempts;
        if (policy->total_budget_ms > 0) eff.total_budget_ms = policy->total_budget_ms;
    }

    int64_t exp = eff.base_delay_ms;
    for (int i = 0; i < attempt; i++) {
        /* Guard against signed 64-bit overflow before doubling */
        if (exp > eff.max_delay_ms / 2) {
            exp = eff.max_delay_ms;
            break;
        }
        exp *= 2;
        if (exp >= eff.max_delay_ms) {
            exp = eff.max_delay_ms;
            break;
        }
    }

    /* Prefer server-specified Retry-After delay when present */
    if (retry_after_ms > 0) {
        return retry_after_ms;
    }

    /* Add jitter in [0, exp] using thread-local PRNG without lock contention */
    int64_t jitter = (int64_t)(cm_thread_rand_u64() % (uint64_t)(exp + 1));
    int64_t delay = exp + jitter;
    if (delay > eff.max_delay_ms) {
        delay = eff.max_delay_ms;
    }
    return delay;
}

/** @brief Determine whether a failed operation should be retried automatically. */
bool cm_should_retry(cm_status_t code, long http_status, bool sent, bool streamed) {
    /* Once streaming payload tokens/events have been emitted, do not replay the request */
    if (streamed) return false;

    /* Account quota / billing exhaustion cannot recover via short-term retries */
    if (code == CM_ERR_QUOTA) return false;

    /* Request never left the client: network/TLS/connect failures are safe to retry */
    if (!sent) {
        switch (code) {
            case CM_ERR_NETWORK:
            case CM_ERR_TLS:
            case CM_ERR_TIMEOUT: /* Connect-phase timeout is treated as unsent */
                return true;
            default:
                return false;
        }
    }

    /* Request was sent: only explicit 408/429 or transient 5xx/529 responses are retryable */
    if (cm_is_retryable_http(http_status)) {
        return true;
    }

    switch (code) {
        case CM_ERR_RATE_LIMIT:
            return true;
        default:
            return false;
    }
}

/* ========================================================================
 * Capability Constraint Validation
 * ======================================================================== */

/** @brief Verify that all @p required capability bits are both known and supported. */
bool cm_capabilities_supported(const cm_capabilities_t *caps,
                               cm_capability_bits_t required)
{
    if (caps == NULL) return false;
    /* Invariant: supported must be a subset of known; reject inconsistent configs */
    if ((caps->supported & ~caps->known) != 0) {
        return false;
    }
    return (caps->supported & required) == required;
}
