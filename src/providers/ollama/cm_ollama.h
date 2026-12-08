/**
 * @file cm_ollama.h
 * @brief Internal registration interface for the Ollama Native protocol adapter.
 */

#ifndef CM_OLLAMA_INTERNAL_H
#define CM_OLLAMA_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Registers the Ollama Native protocol adapter in the global adapter registry.
 */
void cm_ollama_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_OLLAMA_INTERNAL_H */
