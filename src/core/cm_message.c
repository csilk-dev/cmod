/**
 * @file cm_message.c
 * @brief Initializers for chat messages and multimodal content parts.
 */

#include "cm_message.h"
#include <string.h>

/** @brief Zero-initialize a @c cm_content_part_t and stamp its @c struct_size and @p type. */
void cm_content_part_init(cm_content_part_t *part, cm_part_type_t type) {
    if (part == NULL) return;
    memset(part, 0, sizeof(*part));
    part->struct_size = (uint32_t)sizeof(cm_content_part_t);
    part->type = type;
}

/** @brief Zero-initialize a @c cm_message_t and stamp its @c struct_size and @p role. */
void cm_message_init(cm_message_t *msg, cm_role_t role) {
    if (msg == NULL) return;
    memset(msg, 0, sizeof(*msg));
    msg->struct_size = (uint32_t)sizeof(cm_message_t);
    msg->role = role;
}
