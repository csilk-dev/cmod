#ifndef CM_RESPONSE_INTERNAL_H
#define CM_RESPONSE_INTERNAL_H

#include "cm_response.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

cm_chat_response_t *cm_chat_response_create(const cm_allocator_t *allocator);

bool cm_chat_response_set_request_id(cm_chat_response_t *r,
                                     const char *s, size_t len);
bool cm_chat_response_set_provider_metadata(cm_chat_response_t *r,
                                            const char *s, size_t len);

/* 追加助手文本 / 推理内容块（均深拷贝到 response 自有存储） */
bool cm_chat_response_set_content(cm_chat_response_t *r,
                                  const char *text, size_t len);
bool cm_chat_response_add_thinking(cm_chat_response_t *r,
                                   const char *text, size_t len,
                                   const char *sig, size_t sig_len);
bool cm_chat_response_add_refusal(cm_chat_response_t *r,
                                  const char *text, size_t len);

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
