/**
 * @file cm_sse_parser.h
 * @brief Server-Sent Events (SSE) parser for streaming responses.
 *
 * Parses raw SSE byte streams into structured cm_event_t instances.
 */

#ifndef CMOD_CM_SSE_PARSER_H
#define CMOD_CM_SSE_PARSER_H

#include "cmod/cm_stream.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cm_sse_parser cm_sse_parser_t;

/**
 * @brief Create an SSE parser.
 */
cm_sse_parser_t* cm_sse_parser_create(void);

/**
 * @brief Feed bytes into the parser.
 * @param parser The parser.
 * @param data Input bytes.
 * @param len Length of input.
 * @param callback Callback invoked for each parsed event.
 * @param userdata User data for callback.
 * @return Number of bytes consumed, or -1 on error.
 */
int cm_sse_parser_feed(cm_sse_parser_t* parser,
                       const char* data,
                       size_t len,
                       cm_event_callback_fn callback,
                       void* userdata);

/**
 * @brief Destroy the parser.
 */
void cm_sse_parser_destroy(cm_sse_parser_t* parser);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_SSE_PARSER_H */