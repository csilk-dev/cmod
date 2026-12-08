/**
 * @file cm_tools.c
 * @brief Initializer for tool-definition structures.
 */

#include "cm_tools.h"
#include <string.h>

/** @brief Zero-initialize a @c cm_tool_t with its ABI @c struct_size and @c strict=false. */
void cm_tool_init(cm_tool_t *tool) {
    if (tool == NULL) return;
    memset(tool, 0, sizeof(*tool));
    tool->struct_size = (uint32_t)sizeof(cm_tool_t);
    tool->strict = false;
}
