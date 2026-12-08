/**
 * @file cm_gemini.h
 * @brief Internal registration interface for the Google Gemini GenerateContent protocol adapter.
 */

#ifndef CM_GEMINI_INTERNAL_H
#define CM_GEMINI_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Registers the Google Gemini protocol adapter in the global adapter registry.
 */
void cm_gemini_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_GEMINI_INTERNAL_H */
