#include "cm_tools.h"
#include <string.h>

void cm_tool_init(cm_tool_t *tool) {
    if (tool == NULL) return;
    memset(tool, 0, sizeof(*tool));
    tool->struct_size = (uint32_t)sizeof(cm_tool_t);
    tool->strict = false;
}
