/**
 * @file cm_cancel.h
 * @brief Thread-safe cancellation token for synchronous and streaming calls.
 *
 * Provides a lightweight atomic cancellation flag (`cm_cancel_token_t`) that
 * can be shared with synchronous operations (`cm_chat`, `cm_chat_stream`,
 * `cm_embeddings`, `cm_rerank`) and triggered safely from any thread.
 *
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 * @note For asynchronous requests (`cm_*_async`), use `cm_request_cancel()`
 *       on the returned `cm_request_t *` handle.
 */

#ifndef CM_CANCEL_H
#define CM_CANCEL_H

#include "cm_types.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Thread-safe lightweight cancellation token (sync and streaming requests)
 * ======================================================================== */

/**
 * @brief Opaque thread-safe cancellation token handle.
 *
 * Created with `cm_cancel_token_create()` and freed with
 * `cm_cancel_token_destroy()`. Safe to signal and query concurrently from
 * multiple threads via atomic load/store operations.
 */
typedef struct cm_cancel_token cm_cancel_token_t;

/**
 * @brief Allocates and initializes a new cancellation token.
 *
 * @param allocator Optional custom allocator; pass `NULL` (or an incomplete
 *                  allocator struct) to use `cm_default_allocator()`.
 * @return Newly allocated token in the non-cancelled state, or `NULL` on
 *         allocation failure. Must be destroyed with `cm_cancel_token_destroy()`
 *         after all operations referencing it have returned.
 */
CM_API cm_cancel_token_t *cm_cancel_token_create(const cm_allocator_t *allocator);

/**
 * @brief Requests cancellation on the token from any thread.
 *
 * Sets the token's atomic cancellation flag to `true`. Safe to call multiple
 * times or with `NULL` (no-op).
 *
 * @param token Cancellation token to trigger, or `NULL`.
 */
CM_API void cm_cancel_token_cancel(cm_cancel_token_t *token);

/**
 * @brief Queries whether cancellation has been requested on the token.
 *
 * @param token Cancellation token to query, or `NULL`.
 * @return `true` if `cm_cancel_token_cancel()` has been called on @p token,
 *         `false` otherwise (including when @p token is `NULL`).
 */
CM_API bool cm_cancel_token_is_cancelled(const cm_cancel_token_t *token);

/**
 * @brief Destroys a cancellation token and releases its memory.
 *
 * @param token Token to destroy, or `NULL` (safe no-op).
 * @warning Caller must ensure no in-flight SDK call is still referencing
 *          @p token before destroying it.
 */
CM_API void cm_cancel_token_destroy(cm_cancel_token_t *token);

#ifdef __cplusplus
}
#endif

#endif /* CM_CANCEL_H */
