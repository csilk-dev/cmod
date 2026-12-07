#ifndef CM_OPENAI_CHAT_INTERNAL_H
#define CM_OPENAI_CHAT_INTERNAL_H

#include "cm_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 OpenAI Chat 协议适配器到全局静态注册表 */
void cm_openai_chat_adapter_register(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_OPENAI_CHAT_INTERNAL_H */
