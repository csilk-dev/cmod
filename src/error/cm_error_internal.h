/**
 * @file cm_error_internal.h
 * @brief Internal error-object mutation and allocator accessors.
 */

#ifndef CM_ERROR_INTERNAL_H
#define CM_ERROR_INTERNAL_H

#include "cm_error.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Copies a length-delimited message string into @p error storage.
 *
 * The stored view remains valid until cm_error_reset() or cm_error_cleanup().
 * Safely no-ops if @p error or its internal storage is NULL.
 *
 * @param error Initialized error object to update.
 * @param msg Source string bytes (need not be NUL-terminated).
 * @param len Byte length of @p msg.
 */
void cm_error_set_message_n(cm_error_t *error, const char *msg, size_t len);

/**
 * @brief Copies a length-delimited provider error code into @p error storage.
 *
 * @param error Initialized error object to update.
 * @param code Provider-specific error code bytes.
 * @param len Byte length of @p code.
 */
void cm_error_set_provider_code_n(cm_error_t *error, const char *code, size_t len);

/**
 * @brief Copies a length-delimited request identifier into @p error storage.
 *
 * @param error Initialized error object to update.
 * @param req_id Request ID bytes from response headers or payload.
 * @param len Byte length of @p req_id.
 */
void cm_error_set_request_id_n(cm_error_t *error, const char *req_id, size_t len);

/**
 * @brief Copies a length-delimited raw error JSON payload into @p error storage.
 *
 * @param error Initialized error object to update.
 * @param json Raw JSON error payload bytes.
 * @param len Byte length of @p json.
 */
void cm_error_set_raw_json_n(cm_error_t *error, const char *json, size_t len);

/**
 * @brief Returns the allocator associated with @p error, or the default allocator.
 *
 * @param error Error object to inspect (may be NULL or uninitialized).
 * @return Non-NULL pointer to a valid cm_allocator_t.
 */
const cm_allocator_t *cm_error_allocator(const cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_ERROR_INTERNAL_H */
