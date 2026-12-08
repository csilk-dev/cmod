#ifndef CM_TOOLS_H
#define CM_TOOLS_H

#include "cm_types.h"
#include "cm_message.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 工具定义（JSON Schema 表达参数）
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t name;
    cm_str_view_t description;
    cm_str_view_t parameters_json_schema;
    bool strict; /* 仅在目标协议确实支持严格约束时映射，不静默承诺 */
} cm_tool_t;

CM_API void cm_tool_init(cm_tool_t *tool);

/* ========================================================================
 * Tool Choice
 * ======================================================================== */

typedef enum {
    CM_TOOL_CHOICE_AUTO,
    CM_TOOL_CHOICE_NONE,
    CM_TOOL_CHOICE_REQUIRED,
    CM_TOOL_CHOICE_NAMED
} cm_tool_choice_type_t;

typedef struct {
    cm_tool_choice_type_t type;
    cm_str_view_t function_name; /* 仅在 NAMED 时有效 */
} cm_tool_choice_t;

#ifdef __cplusplus
}
#endif

#endif /* CM_TOOLS_H */
