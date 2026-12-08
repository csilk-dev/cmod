/**
 * @file cm_request.c
 * @brief Initializers for chat request and generation-option structures.
 */

#include "cm_request.h"
#include <string.h>

/** @brief Zero-initialize a @c cm_generation_options_t with all optional @c has_* flags cleared. */
void cm_generation_options_init(cm_generation_options_t *opts) {
    if (opts == NULL) return;
    memset(opts, 0, sizeof(*opts));
    opts->struct_size = (uint32_t)sizeof(cm_generation_options_t);
    /* All has_* flags remain false to indicate unset options */
}

/** @brief Zero-initialize a @c cm_chat_request_t with ABI @c struct_size and default tool choice. */
void cm_chat_request_init(cm_chat_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_chat_request_t);
    /* tool_choice defaults to CM_TOOL_CHOICE_AUTO (0 from memset) */
}
