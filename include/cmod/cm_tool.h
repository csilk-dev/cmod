/**
 * @file cm_tool.h
 * @brief Tool calling utilities for cmod SDK.
 *
 * Provides tool definition helpers and JSON schema utilities.
 */

#ifndef CMOD_CM_TOOL_H
#define CMOD_CM_TOOL_H

#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize a tool with defaults.
 * @param tool The tool to initialize.
 */
void cm_tool_init(cm_tool_t* tool);

/**
 * @brief Set a tool's name.
 * @param tool The tool.
 * @param name Name string (copied internally).
 */
void cm_tool_set_name(cm_tool_t* tool, const char* name);

/**
 * @brief Set a tool's description.
 * @param tool The tool.
 * @param desc Description string (copied internally).
 */
void cm_tool_set_description(cm_tool_t* tool, const char* desc);

/**
 * @brief Set a tool's JSON schema.
 * @param tool The tool.
 * @param schema JSON schema string (must be valid JSON).
 */
void cm_tool_set_schema(cm_tool_t* tool, const char* schema);

/**
 * @brief Enable strict mode for a tool.
 * @param tool The tool.
 * @param strict Whether to use strict mode.
 */
void cm_tool_set_strict(cm_tool_t* tool, bool strict);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TOOL_H */