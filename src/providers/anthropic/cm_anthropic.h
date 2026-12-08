/**
 * @file cm_anthropic.h
 * @brief Internal registration interface for the Anthropic Messages protocol adapter.
 */

#ifndef CM_ANTHROPIC_INTERNAL_H
#define CM_ANTHROPIC_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Registers the Anthropic Messages protocol adapter in the global adapter registry.
 */
void cm_anthropic_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_ANTHROPIC_INTERNAL_H */
