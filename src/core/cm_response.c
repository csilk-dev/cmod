#include "cm_response_internal.h"
#include "cm_allocator.h"
#include "cm_error.h"
#include <string.h>
#include <stdlib.h>

typedef struct cm_resp_buf {
    struct cm_resp_buf *next;
    char data[];
} cm_resp_buf_t;

/* 不透明响应对象内部结构 */
struct cm_chat_response {
    cm_message_t message;
    cm_content_part_t *parts_owned;
    size_t parts_cap;
    cm_tool_call_t *tool_calls_owned;

    cm_finish_reason_t finish_reason;
    cm_usage_t usage;

    cm_str_view_t request_id;
    cm_str_view_t provider_metadata_json;

    cm_resp_buf_t *owned_bufs; /* 稳定字符串堆块链表，不移动 */
    const cm_allocator_t *allocator;
};

static const cm_allocator_t *resp_alloc(const cm_allocator_t *a) {
    return (a != NULL && a->malloc_fn != NULL &&
            a->realloc_fn != NULL && a->free_fn != NULL)
        ? a : cm_default_allocator();
}

cm_chat_response_t *cm_chat_response_create(const cm_allocator_t *allocator) {
    const cm_allocator_t *a = resp_alloc(allocator);
    struct cm_chat_response *r = a->malloc_fn(a->ctx, sizeof(*r));
    if (r == NULL) return NULL;
    memset(r, 0, sizeof(*r));
    r->allocator = a;
    cm_message_init(&r->message, CM_ROLE_ASSISTANT);
    r->finish_reason = CM_FINISH_UNKNOWN;
    r->usage.available = false;
    return r;
}

/* 在响应稳定块链表中分配并深拷贝字符串 */
static bool response_dup_str(struct cm_chat_response *r, cm_str_view_t *view,
                             const char *s, size_t len) {
    if (s == NULL || len == 0) {
        *view = (cm_str_view_t){ .data = NULL, .len = 0 };
        return true;
    }
    cm_resp_buf_t *node = r->allocator->malloc_fn(
        r->allocator->ctx, sizeof(cm_resp_buf_t) + len + 1);
    if (node == NULL) return false;
    memcpy(node->data, s, len);
    node->data[len] = '\0';
    node->next = r->owned_bufs;
    r->owned_bufs = node;
    *view = (cm_str_view_t){ .data = node->data, .len = len };
    return true;
}

static bool response_push_part(struct cm_chat_response *r,
                               const cm_content_part_t *part) {
    if (r->message.part_count == r->parts_cap) {
        size_t cap = r->parts_cap ? r->parts_cap * 2 : 4;
        cm_content_part_t *np = r->allocator->realloc_fn(
            r->allocator->ctx, r->parts_owned, sizeof(cm_content_part_t) * cap);
        if (np == NULL) return false;
        r->parts_owned = np;
        r->parts_cap = cap;
        r->message.parts = np;
    }
    r->parts_owned[r->message.part_count++] = *part;
    r->message.parts = r->parts_owned;
    return true;
}

bool cm_chat_response_set_request_id(cm_chat_response_t *r,
                                     const char *s, size_t len) {
    if (r == NULL) return false;
    return response_dup_str(r, &r->request_id, s, len);
}

bool cm_chat_response_set_provider_metadata(cm_chat_response_t *r,
                                            const char *s, size_t len) {
    if (r == NULL) return false;
    return response_dup_str(r, &r->provider_metadata_json, s, len);
}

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
    cm_resp_buf_t *b = response->owned_bufs;
    while (b != NULL) {
        cm_resp_buf_t *next = b->next;
        a->free_fn(a->ctx, b);
        b = next;
    }
    a->free_fn(a->ctx, response);
}

bool cm_chat_response_set_content(cm_chat_response_t *r,
                                  const char *text, size_t len) {
    if (r == NULL) return false;
    if (text == NULL || len == 0) return true;
    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    if (!response_dup_str(r, &part.as.text, text, len)) return false;
    return response_push_part(r, &part);
}

bool cm_chat_response_add_thinking(cm_chat_response_t *r,
                                   const char *text, size_t len,
                                   const char *sig, size_t sig_len) {
    if (r == NULL) return false;
    if ((text == NULL || len == 0) && (sig == NULL || sig_len == 0)) return true;
    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_THINKING);
    if (!response_dup_str(r, &part.as.thinking.text, text, len)) return false;
    if (!response_dup_str(r, &part.as.thinking.signature, sig, sig_len)) return false;
    return response_push_part(r, &part);
}

bool cm_chat_response_add_refusal(cm_chat_response_t *r,
                                  const char *text, size_t len) {
    if (r == NULL) return false;
    if (text == NULL || len == 0) return true;
    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_REFUSAL);
    if (!response_dup_str(r, &part.as.text, text, len)) return false;
    return response_push_part(r, &part);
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
    memset(arr, 0, sizeof(cm_tool_call_t) * count);

    for (size_t i = 0; i < count; i++) {
        if (!response_dup_str(r, &arr[i].id, calls[i].id.data, calls[i].id.len) ||
            !response_dup_str(r, &arr[i].name, calls[i].name.data, calls[i].name.len) ||
            !response_dup_str(r, &arr[i].arguments_json,
                              calls[i].arguments_json.data, calls[i].arguments_json.len)) {
            r->allocator->free_fn(r->allocator->ctx, arr);
            return false;
        }
    }
    if (r->tool_calls_owned) r->allocator->free_fn(r->allocator->ctx, r->tool_calls_owned);
    r->tool_calls_owned = arr;
    r->message.tool_calls = arr;
    r->message.tool_call_count = count;
    return true;
}
