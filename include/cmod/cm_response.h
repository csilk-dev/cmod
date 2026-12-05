/**
 * @file cm_response.h
 * @brief Chat response structures for cmod SDK.
 *
 * Defines finish reason, usage metrics, and opaque response type.
 */

#ifndef CMOD_CM_RESPONSE_H
#define CMOD_CM_RESPONSE_H

#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Finish reason */
typedef enum {
    CM_FINISH_STOP,
    CM_FINISH_LENGTH,
    CM_FINISH_TOOL_CALL,
    CM_FINISH_CONTENT_FILTER,
    CM_FINISH_ERROR,
    CM_FINISH_UNKNOWN
} cm_finish_reason_t;

/* Token usage */
typedef struct {
    uint64_t prompt_tokens;
    uint64_t completion_tokens;
    uint64_t total_tokens;
    uint64_t reasoning_tokens;
    bool available;
} cm_usage_t;

/* Opaque response type */
typedef struct cm_chat_response cm_chat_response_t;

/**
 * @brief Accessor for response ID.
 */
cm_str_view_t cm_response_id(const cm_chat_response_t* resp);

/**
 * @brief Accessor for finish reason.
 */
cm_finish_reason_t cm_response_finish_reason(const cm_chat_response_t* resp);

/**
 * @brief Accessor for usage.
 */
cm_usage_t cm_response_usage(const cm_chat_response_t* resp);

/**
 * @brief Get number of choices in response.
 */
size_t cm_response_choices_count(const cm_chat_response_t* resp);

/**
 * @brief Destroy a response object.
 * @param resp Response to destroy.
 */
void cm_chat_response_destroy(cm_chat_response_t* resp);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_RESPONSE_H */