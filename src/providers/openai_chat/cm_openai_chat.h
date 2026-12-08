/**
 * @file cm_openai_chat.h
 * @brief Internal registration entry point for the OpenAI Chat Completions protocol adapter.
 */

#ifndef CM_OPENAI_CHAT_INTERNAL_H
#define CM_OPENAI_CHAT_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register the OpenAI Chat Completions adapter in the global registry.
 *
 * Registers the @c CM_PROTOCOL_OPENAI_CHAT vtable supporting chat completions
 * and embeddings over SSE framing.
 */
void cm_openai_chat_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_OPENAI_CHAT_INTERNAL_H */
