#ifndef CM_RESPONSE_INTERNAL_H
#define CM_RESPONSE_INTERNAL_H

#include "cm_response.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 内部构建器：创建空响应（供 Adapter decode_response 填充） */
cm_chat_response_t *cm_chat_response_create(const cm_allocator_t *allocator);

/* 内部填充：保存 request_id / provider_metadata 副本 */
bool cm_chat_response_set_request_id(cm_chat_response_t *r,
                                    const char *s, size_t len);
bool cm_chat_response_set_provider_metadata(cm_chat_response_t *r,
                                            const char *s, size_t len);

/* 内部填充：助手文本内容（拷贝为拥有一个 TEXT part 的 message） */
bool cm_chat_response_set_content(cm_chat_response_t *r,
                                  const char *text, size_t len);

/* 内部填充：finish reason / usage / tool_calls */
void cm_chat_response_set_finish_reason(cm_chat_response_t *r,
                                        cm_finish_reason_t fr);
void cm_chat_response_set_usage(cm_chat_response_t *r, const cm_usage_t *u);
bool cm_chat_response_set_tool_calls(cm_chat_response_t *r,
                                     const cm_tool_call_t *calls,
                                     size_t count);

#ifdef __cplusplus
}
#endif

#endif /* CM_RESPONSE_INTERNAL_H */
