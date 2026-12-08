/**
 * @file cm_response_internal.h
 * @brief Internal builder interface for constructing opaque @c cm_chat_response_t objects.
 */

#ifndef CM_RESPONSE_INTERNAL_H
#define CM_RESPONSE_INTERNAL_H

#include "cm_response.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Allocate and initialize an empty chat response object.
 *
 * @param allocator Custom allocator (falls back to @c cm_default_allocator() if NULL/incomplete).
 * @return Newly allocated response owned by the caller, or NULL on OOM.
 */
cm_chat_response_t *cm_chat_response_create(const cm_allocator_t *allocator);

/**
 * @brief Deep-copy the provider request ID into response-owned stable storage.
 *
 * @param r   Target chat response.
 * @param s   Request ID string bytes (may be NULL if @p len is 0).
 * @param len Length of @p s in bytes.
 * @return true on success (including empty input), or false on OOM or NULL @p r.
 */
bool cm_chat_response_set_request_id(cm_chat_response_t *r,
                                     const char *s, size_t len);

/**
 * @brief Deep-copy raw provider metadata JSON into response-owned stable storage.
 *
 * @param r   Target chat response.
 * @param s   Metadata JSON bytes (may be NULL if @p len is 0).
 * @param len Length of @p s in bytes.
 * @return true on success (including empty input), or false on OOM or NULL @p r.
 */
bool cm_chat_response_set_provider_metadata(cm_chat_response_t *r,
                                            const char *s, size_t len);

/* Append assistant text/reasoning/refusal content parts (deep-copied into response storage) */

/**
 * @brief Append an assistant text content part, deep-copied into response storage.
 *
 * @param r    Target chat response.
 * @param text Text bytes (no-op returning true if NULL or @p len is 0).
 * @param len  Length of @p text in bytes.
 * @return true on success, or false on OOM or NULL @p r.
 */
bool cm_chat_response_set_content(cm_chat_response_t *r,
                                  const char *text, size_t len);

/**
 * @brief Append a reasoning/thinking content part, deep-copied into response storage.
 *
 * @param r       Target chat response.
 * @param text    Thinking text bytes (may be NULL if @p len is 0).
 * @param len     Length of @p text in bytes.
 * @param sig     Optional opaque reasoning signature bytes.
 * @param sig_len Length of @p sig in bytes.
 * @return true on success, or false on OOM or NULL @p r.
 */
bool cm_chat_response_add_thinking(cm_chat_response_t *r,
                                   const char *text, size_t len,
                                   const char *sig, size_t sig_len);

/**
 * @brief Append a refusal content part, deep-copied into response storage.
 *
 * @param r    Target chat response.
 * @param text Refusal text bytes (no-op returning true if NULL or @p len is 0).
 * @param len  Length of @p text in bytes.
 * @return true on success, or false on OOM or NULL @p r.
 */
bool cm_chat_response_add_refusal(cm_chat_response_t *r,
                                  const char *text, size_t len);

/**
 * @brief Set the normalized finish reason on a chat response.
 *
 * @param r  Target chat response (no-op if NULL).
 * @param fr Normalized finish reason enum value.
 */
void cm_chat_response_set_finish_reason(cm_chat_response_t *r,
                                        cm_finish_reason_t fr);

/**
 * @brief Copy token usage statistics onto a chat response.
 *
 * @param r Target chat response (no-op if NULL).
 * @param u Usage structure to copy (no-op if NULL).
 */
void cm_chat_response_set_usage(cm_chat_response_t *r, const cm_usage_t *u);

/**
 * @brief Deep-copy an array of tool calls into response-owned storage.
 *
 * Replaces any previously set tool-call array only after all strings are copied.
 *
 * @param r     Target chat response.
 * @param calls Borrowed array of @p count tool-call descriptors.
 * @param count Number of entries in @p calls.
 * @return true on success, or false on OOM or NULL @p r.
 */
bool cm_chat_response_set_tool_calls(cm_chat_response_t *r,
                                     const cm_tool_call_t *calls,
                                     size_t count);

#ifdef __cplusplus
}
#endif

#endif /* CM_RESPONSE_INTERNAL_H */
