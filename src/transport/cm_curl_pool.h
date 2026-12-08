/**
 * @file cm_curl_pool.h
 * @brief Internal thread-safe pool of libcurl easy handles and shared state.
 */

#ifndef CM_CURL_POOL_INTERNAL_H
#define CM_CURL_POOL_INTERNAL_H

#include "cm_allocator.h"
#include "cm_error.h"
#include <stddef.h>
#include <curl/curl.h>

/** @brief Opaque pool managing reusable libcurl easy handles and a shared CURLSH context. */
typedef struct cm_curl_pool cm_curl_pool_t;

/**
 * @brief Create a thread-safe curl handle pool with a mutex-protected CURLSH.
 *
 * The internal CURLSH shares DNS cache entries and SSL/TLS session IDs across
 * handles borrowed from this pool, avoiding repeated TLS handshakes.
 *
 * @param allocator Optional allocator; falls back to cm_default_allocator() if NULL or incomplete.
 * @param max_idle  Maximum number of idle easy handles kept in the pool (0 uses default 16).
 * @param error     Optional error output populated on allocation failure.
 * @return Newly created pool instance, or NULL on failure.
 */
cm_curl_pool_t *cm_curl_pool_create(const cm_allocator_t *allocator,
                                    size_t max_idle,
                                    cm_error_t *error);

/**
 * @brief Borrow an easy handle from the pool for exclusive request execution.
 *
 * Re-attaches the pool's CURLSH handle before returning. Callers must never
 * access a borrowed CURL handle concurrently from multiple threads and must
 * return it via cm_curl_pool_return() when finished.
 *
 * @param pool  Pool instance to borrow from.
 * @param error Optional error output populated if pool is NULL or initialization fails.
 * @return Initialized CURL easy handle owned by the caller until returned, or NULL on error.
 */
CURL *cm_curl_pool_borrow(cm_curl_pool_t *pool, cm_error_t *error);

/**
 * @brief Reset and return a borrowed easy handle to the pool.
 *
 * Invokes curl_easy_reset() to clear per-request options while retaining
 * underlying keep-alive connections. If the idle array is at capacity, the
 * handle is immediately cleaned up instead of being cached.
 *
 * @param pool   Target pool instance (no-op if NULL).
 * @param handle Easy handle previously borrowed from the pool (no-op if NULL).
 */
void cm_curl_pool_return(cm_curl_pool_t *pool, CURL *handle);

/**
 * @brief Destroy the handle pool and release its global curl reference.
 *
 * Cleans up all cached idle easy handles, the CURLSH share handle, and
 * internal mutexes. All borrowed handles must be returned prior to calling this.
 *
 * @param pool Pool instance to destroy (no-op if NULL).
 */
void cm_curl_pool_destroy(cm_curl_pool_t *pool);

/**
 * @brief Retrieve the allocator associated with the pool.
 *
 * @param pool Pool instance.
 * @return Pointer to the pool's allocator, or NULL if pool is NULL.
 */
const cm_allocator_t *cm_curl_pool_allocator(cm_curl_pool_t *pool);

/**
 * @brief Retrieve the internal CURLSH share handle for DNS and TLS session sharing.
 *
 * @param pool Pool instance.
 * @return Underlying CURLSH handle, or NULL if pool is NULL or share init failed.
 */
CURLSH *cm_curl_pool_share(cm_curl_pool_t *pool);

#endif
