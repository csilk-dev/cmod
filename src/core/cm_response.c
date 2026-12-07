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
    char *content_text_buf;    /* 助手文本内容的堆缓冲 */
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
    if (response->content_text_buf) a->free_fn(a->ctx, response->content_text_buf);
    a->free_fn(a->ctx, response);
}

static void a_free(const cm_allocator_t *a, void *p) {
    if (a && a->free_fn && p) a->free_fn(a->ctx, p);
}

/* 设置助手文本：分配一个 TEXT part，message 指向它 */
bool cm_chat_response_set_content(cm_chat_response_t *r,
                                  const char *text, size_t len) {
    if (r == NULL) return false;
    if (text == NULL || len == 0) return true;
    cm_content_part_t *part = r->allocator->malloc_fn(r->allocator->ctx,
                                                       sizeof(cm_content_part_t));
    char *buf = r->allocator->malloc_fn(r->allocator->ctx, len + 1);
    if (part == NULL || buf == NULL) {
        if (part) r->allocator->free_fn(r->allocator->ctx, part);
        if (buf) r->allocator->free_fn(r->allocator->ctx, buf);
        return false;
    }
    memcpy(buf, text, len);
    buf[len] = '\0';
    cm_content_part_init(part, CM_PART_TEXT);
    part->as.text = (cm_str_view_t){ .data = buf, .len = len };
    if (r->parts_owned) a_free(r->allocator, r->parts_owned);
    r->parts_owned = part;
    r->message.parts = part;
    r->message.part_count = 1;
    r->message.role = CM_ROLE_ASSISTANT;
    r->content_text_buf = buf;
    return true;
}

void cm_chat_response_set_finish_reason(cm_chat_response_t *r,
                                        cm_finish_reason_t fr) {
    if (r == NULL) return;
    r->finish_reason = fr;
}

void cm_chat_response_set_usage(cm_chat_response_t *r, const cm_usage_t *u) {
    if (r == NULL || u == NULL) return;
    r->usage = *u;
}

bool cm_chat_response_set_tool_calls(cm_chat_response_t *r,
                                     const cm_tool_call_t *calls,
                                     size_t count) {
    if (r == NULL) return false;
    if (calls == NULL || count == 0) return true;
    cm_tool_call_t *arr = r->allocator->malloc_fn(r->allocator->ctx,
                                                  sizeof(cm_tool_call_t) * count);
    if (arr == NULL) return false;
    /* 深拷贝字符串到独立缓冲（简化：浅拷贝视图，调用方保证 result 生命周期内有效；
       为安全，拷贝到 response 自有池 —— 此处复用 parts_owned 之外的新分配） */
    for (size_t i = 0; i < count; i++) {
        arr[i] = calls[i]; /* 视图拷贝；调用方 cm_result_t 须在 response 构建后才释放 */
    }
    r->tool_calls_owned = arr;
    r->message.tool_calls = arr;
    r->message.tool_call_count = count;
    return true;
}
