/**
 * @file cm_tools.h
 * @brief Tool declaration and tool-choice policy types for chat requests.
 *
 * Defines `cm_tool_t` (using JSON Schema for parameter definitions) and
 * `cm_tool_choice_t` to express function-calling declarations in a
 * provider-independent manner. The SDK models tool declarations and parses
 * model tool calls, without executing tools itself.
 *
 * @note All string view fields are non-owning and not guaranteed NUL-terminated.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_TOOLS_H
#define CM_TOOLS_H

#include "cm_types.h"
#include "cm_message.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Tool definition (parameters expressed as JSON Schema)
 * ======================================================================== */

/**
 * @brief Function/tool declaration attached to a `cm_chat_request_t`.
 *
 * @note Initialize with `cm_tool_init()` to populate `struct_size` for ABI
 *       versioning and zero-initialize all fields.
 * @note All `cm_str_view_t` fields are borrowed from the caller; keep them
 *       valid until synchronous calls return (async calls deep-copy them).
 */
typedef struct {
    uint32_t struct_size;                 /**< ABI size guard; set to `sizeof(cm_tool_t)` by `cm_tool_init()`. */
    cm_str_view_t name;                   /**< Tool/function name exposed to the model. */
    cm_str_view_t description;            /**< Optional natural-language description of what the tool does. */
    cm_str_view_t parameters_json_schema; /**< JSON Schema string describing the tool's input parameters object. */
    bool strict;                          /**< Request strict schema adherence; mapped only when the target protocol genuinely supports strict mode. */
} cm_tool_t;

/**
 * @brief Initializes a `cm_tool_t` structure with safe defaults.
 *
 * Zeroes all fields, sets `struct_size` to `sizeof(cm_tool_t)`, and sets
 * `strict` to `false`.
 *
 * @param tool Tool structure to initialize; safe no-op if `NULL`.
 */
CM_API void cm_tool_init(cm_tool_t *tool);

/* ========================================================================
 * Tool Choice
 * ======================================================================== */

/**
 * @brief Policy controlling whether and how the model invokes declared tools.
 */
typedef enum {
    CM_TOOL_CHOICE_AUTO,     /**< Model decides whether to reply with text or call tool(s). */
    CM_TOOL_CHOICE_NONE,     /**< Prohibit the model from calling any tools. */
    CM_TOOL_CHOICE_REQUIRED, /**< Require the model to invoke at least one declared tool. */
    CM_TOOL_CHOICE_NAMED     /**< Force invocation of the specific tool named in `cm_tool_choice_t.function_name`. */
} cm_tool_choice_type_t;

/**
 * @brief Tool-selection directive paired with `cm_chat_request_t.tool_choice`.
 */
typedef struct {
    cm_tool_choice_type_t type;  /**< Tool-choice mode. */
    cm_str_view_t function_name; /**< Target tool name; used only when `type == CM_TOOL_CHOICE_NAMED`. */
} cm_tool_choice_t;

#ifdef __cplusplus
}
#endif

#endif /* CM_TOOLS_H */
