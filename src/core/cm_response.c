#include "cm_response.h"
#include "cm_allocator.h"
#include "cm_error.h"
#include <string.h>
#include <stdlib.h>

/* 不透明响应对象内部结构 */
struct cm_chat_response {
    /* 助手消息（拥有 parts / tool_calls 的副本） */
    cm_message_t message;
    cm_content_part_t *parts_owned;      /* 分配的消息内容块 */
    cm_tool_call_t *tool_calls_owned;    /* 分配的工具调用 */

    cm_finish_reason_t finish_reason;
    cm_usage_t usage;

    /* 拥有的字符串 */
    char *request_id_buf;      /* NULL 表示无 */
    char *provider_metadata_buf; /* NULL 表示无 */
    cm_str_view_t request_id;
    cm_str_view_t provider_metadata_json;

    const cm_allocator_t *allocator;
};

/* 内部构建器：供 Adapter 的 decode_response 使用 */
cm_chat_response_t *cm_chat_response_create(const cm_allocator_t *allocator) {
    const cm_allocator_t *a =
        (allocator != NULL && allocator->malloc_fn != NULL)
            ? allocator : cm_default_allocator();
    struct cm_chat_response *r = a->malloc_fn(a->ctx, sizeof(*r));
    if (r == NULL) return NULL;
    memset(r, 0, sizeof(*r));
    r->allocator = a;
    r->finish_reason = CM_FINISH_UNKNOWN;
    r->usage.available = false;
    return r;
}

/* 在响应中保存字符串副本，设置对应视图 */
static bool response_store(struct cm_chat_response *r,
                           char **owner, cm_str_view_t *view,
                           const char *s, size_t len) {
    if (s == NULL && len == 0) {
        *owner = NULL;
        *view = (cm_str_view_t){ .data = NULL, .len = 0 };
        return true;
    }
    char *buf = r->allocator->malloc_fn(r->allocator->ctx, len + 1);
    if (buf == NULL) return false;
    memcpy(buf, s, len);
    buf[len] = '\0';
    *owner = buf;
    *view = (cm_str_view_t){ .data = buf, .len = len };
    return true;
}

/* 供 Adapter 设置 request_id / metadata 的内部入口 */
bool cm_chat_response_set_request_id(cm_chat_response_t *r,
                                     const char *s, size_t len) {
    if (r == NULL) return false;
    return response_store(r, &r->request_id_buf, &r->request_id, s, len);
}

bool cm_chat_response_set_provider_metadata(cm_chat_response_t *r,
                                            const char *s, size_t len) {
    if (r == NULL) return false;
    return response_store(r, &r->provider_metadata_buf,
                          &r->provider_metadata_json, s, len);
}

/* 访问器 */
const cm_message_t *cm_chat_response_get_message(const cm_chat_response_t *response) {
    if (response == NULL) return NULL;
    return &response->message;
}

cm_finish_reason_t cm_chat_response_get_finish_reason(const cm_chat_response_t *response) {
    if (response == NULL) return CM_FINISH_UNKNOWN;
    return response->finish_reason;
}

const cm_usage_t *cm_chat_response_get_usage(const cm_chat_response_t *response) {
    if (response == NULL) return NULL;
    return &response->usage;
}

cm_str_view_t cm_chat_response_get_request_id(const cm_chat_response_t *response) {
    if (response == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    return response->request_id;
}

cm_str_view_t cm_chat_response_get_provider_metadata(const cm_chat_response_t *response) {
    if (response == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    return response->provider_metadata_json;
}

void cm_chat_response_destroy(cm_chat_response_t *response) {
    if (response == NULL) return;
    const cm_allocator_t *a = response->allocator;
    if (response->parts_owned) a->free_fn(a->ctx, response->parts_owned);
    if (response->tool_calls_owned) a->free_fn(a->ctx, response->tool_calls_owned);
    if (response->request_id_buf) a->free_fn(a->ctx, response->request_id_buf);
    if (response->provider_metadata_buf) a->free_fn(a->ctx, response->provider_metadata_buf);
    a->free_fn(a->ctx, response);
}
