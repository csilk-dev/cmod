/**
 * @file tool_assembly.h
 * @brief Streaming tool-call assembly state machine.
 *
 * Accumulates partial tool_call deltas (by index) across SSE chunks
 * and emits complete tool calls when the stream finishes.
 */

#ifndef CMOD_TOOL_ASSEMBLY_H
#define CMOD_TOOL_ASSEMBLY_H

#include "cmod/cm_stream.h"
#include <stddef.h>

typedef struct cm_tool_assembler cm_tool_assembler_t;

cm_tool_assembler_t* cm_tool_assembler_create(void);
void cm_tool_assembler_destroy(cm_tool_assembler_t* asm);

/**
 * @brief Feed a tool_call delta chunk. May emit events via cb.
 * @return 0 on success, -1 on error.
 */
int cm_tool_assembler_feed(cm_tool_assembler_t* asm,
                           int index,
                           cm_str_view_t id,            /* may be empty */
                           cm_str_view_t name,          /* may be empty */
                           cm_str_view_t args_fragment, /* may be empty */
                           cm_event_callback_fn cb,
                           void* userdata);

/**
 * @brief Flush all accumulated tool calls as TOOL_CALL_READY events.
 * Call when the stream finishes (finish_reason=tool_calls).
 */
int cm_tool_assembler_flush(cm_tool_assembler_t* asm, cm_event_callback_fn cb, void* userdata);

#endif /* CMOD_TOOL_ASSEMBLY_H */
