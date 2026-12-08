/**
 * @file cm_openai_responses.h
 * @brief Internal registration entry point for the OpenAI Responses API protocol adapter.
 */

#ifndef CM_OPENAI_RESPONSES_INTERNAL_H
#define CM_OPENAI_RESPONSES_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register the OpenAI Responses API adapter in the global registry.
 *
 * Registers the @c CM_PROTOCOL_OPENAI_RESPONSES vtable targeting @c /responses.
 */
void cm_openai_responses_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_OPENAI_RESPONSES_INTERNAL_H */
