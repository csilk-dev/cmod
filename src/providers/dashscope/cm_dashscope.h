/**
 * @file cm_dashscope.h
 * @brief Internal registration interface for the Alibaba DashScope Native protocol adapter.
 */

#ifndef CM_DASHSCOPE_INTERNAL_H
#define CM_DASHSCOPE_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Registers the DashScope Native protocol adapter in the global adapter registry.
 */
void cm_dashscope_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_DASHSCOPE_INTERNAL_H */
