/**
 * @file cm_response.h
 * @brief Opaque chat completion response handle and accessor functions.
 *
 * `cm_chat_response_t` is completely opaque to preserve ABI stability. Callers
 * inspect response messages, finish reasons, token usage, request IDs, and
 * provider metadata through accessors, then release the handle via
 * `cm_chat_response_destroy()`.
 *
 * @note All pointers and `cm_str_view_t` values returned by accessors borrow
 *       from the `cm_chat_response_t` instance and remain valid until
 *       `cm_chat_response_destroy()` (or, in async callbacks, only for the
 *       duration of the completion callback).
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_RESPONSE_H
#define CM_RESPONSE_H

#include "cm_types.h"
#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Opaque chat response handle (accessed exclusively via getters)
 * ======================================================================== */

/**
 * @brief Opaque handle representing a completed chat response.
 *
 * Returned by `cm_chat()` or borrowed into `cm_async_callback_fn`.
 * Callers owning a handle from `cm_chat()` must free it via
 * `cm_chat_response_destroy()`.
 */
typedef struct cm_chat_response cm_chat_response_t;

/**
 * @brief Returns the assistant message produced by the model.
 *
 * @param response Chat response handle, or `NULL`.
 * @return Borrowed pointer to the assistant `cm_message_t` (valid until
 *         @p response is destroyed), or `NULL` if @p response is `NULL`.
 */
CM_API const cm_message_t *cm_chat_response_get_message(const cm_chat_response_t *response);

/**
 * @brief Returns the normalized reason generation stopped.
 *
 * @param response Chat response handle, or `NULL`.
 * @return Normalized `cm_finish_reason_t`, or `CM_FINISH_UNKNOWN` if
 *         @p response is `NULL` or the provider did not supply one.
 */
CM_API cm_finish_reason_t cm_chat_response_get_finish_reason(const cm_chat_response_t *response);

/**
 * @brief Returns token usage statistics for the response.
 *
 * @param response Chat response handle, or `NULL`.
 * @return Borrowed pointer to `cm_usage_t` (valid until @p response is
 *         destroyed), or `NULL` if @p response is `NULL`. Inspect
 *         `usage->available` to check whether the provider reported usage.
 */
CM_API const cm_usage_t *cm_chat_response_get_usage(const cm_chat_response_t *response);

/**
 * @brief Returns the provider-assigned request identifier, if available.
 *
 * @param response Chat response handle, or `NULL`.
 * @return Non-owning `cm_str_view_t` backed by @p response (not guaranteed
 *         NUL-terminated; valid until `cm_chat_response_destroy()`), or
 *         `{NULL, 0}` if unavailable or @p response is `NULL`.
 */
CM_API cm_str_view_t cm_chat_response_get_request_id(const cm_chat_response_t *response);

/**
 * @brief Returns namespaced provider-specific response metadata JSON, if any.
 *
 * @param response Chat response handle, or `NULL`.
 * @return Non-owning `cm_str_view_t` backed by @p response (valid until
 *         `cm_chat_response_destroy()`), or `{NULL, 0}` if unavailable or
 *         @p response is `NULL`. Never contains credentials.
 */
CM_API cm_str_view_t cm_chat_response_get_provider_metadata(const cm_chat_response_t *response);

/**
 * @brief Destroys a chat response handle and frees all internal memory.
 *
 * Uses the allocator bound to the `cm_client_t` that produced the response.
 *
 * @param response Response handle to destroy, or `NULL` (safe no-op).
 * @warning Invalidates all `cm_message_t *`, `cm_usage_t *`, and
 *          `cm_str_view_t` views previously borrowed from @p response.
 */
CM_API void cm_chat_response_destroy(cm_chat_response_t *response);

#ifdef __cplusplus
}
#endif

#endif /* CM_RESPONSE_H */
