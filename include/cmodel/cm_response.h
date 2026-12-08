#ifndef CM_RESPONSE_H
#define CM_RESPONSE_H

#include "cm_types.h"
#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 不透明聊天响应对象：完全 opaque，通过访问器读取
 * ======================================================================== */

typedef struct cm_chat_response cm_chat_response_t;

/* 获取助手消息（返回的 cm_message_t 借用自 response，生命周期与 response 绑定） */
CM_API const cm_message_t *cm_chat_response_get_message(const cm_chat_response_t *response);

/* 获取 finish reason */
CM_API cm_finish_reason_t cm_chat_response_get_finish_reason(const cm_chat_response_t *response);

/* 获取 Usage（available 为 false 时表示厂商未提供） */
CM_API const cm_usage_t *cm_chat_response_get_usage(const cm_chat_response_t *response);

/* 获取请求 ID（指向 response 内部存储，生命周期与 response 绑定） */
CM_API cm_str_view_t cm_chat_response_get_request_id(const cm_chat_response_t *response);

/* 获取原始厂商元数据 JSON（指向 response 内部存储） */
CM_API cm_str_view_t cm_chat_response_get_provider_metadata(const cm_chat_response_t *response);

/* 销毁响应，释放所有内部资源 */
CM_API void cm_chat_response_destroy(cm_chat_response_t *response);

#ifdef __cplusplus
}
#endif

#endif /* CM_RESPONSE_H */
