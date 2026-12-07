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

#ifdef __cplusplus
}
#endif

#endif /* CM_RESPONSE_INTERNAL_H */
