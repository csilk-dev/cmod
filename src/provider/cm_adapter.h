#ifndef CM_ADAPTER_INTERNAL_H
#define CM_ADAPTER_INTERNAL_H

#include "cm_client.h"
#include "cm_error.h"
#include "cm_cancel.h"
#include "cm_allocator.h"
#include "cm_stream.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 凭证传递结构（传输层不解析，仅转发给 Adapter 注入协议 Header）
 * ======================================================================== */

typedef struct {
    const char *raw_secret; /* 调用期间有效，Adapter 使用后由 Core 擦除 */
    size_t raw_secret_len;
} cm_credential_t;

/* ========================================================================
 * 内部 HTTP 抽象（Transport 层与 Adapter 之间的契约，不对外暴露）
 * ======================================================================== */

typedef struct {
    char *method;           /* "GET" / "POST" 等（Adapter 拥有） */
    char *url;              /* 完整 URL（Adapter 拥有） */
    char **headers;         /* key/value 交替数组，header_count 为条目数（Adapter 拥有） */
    size_t header_count;
    char *body;             /* 请求体（Adapter 拥有） */
    size_t body_len;
    /* 拥有上述堆内存的分配器（encode_request 设置，free 时回用，NULL = 默认分配器） */
    const cm_allocator_t *allocator;
} cm_http_request_t;

typedef struct {
    long http_status;
    char **headers;
    size_t header_count;
    const char *body;
    size_t body_len;
} cm_http_response_t;

/* ========================================================================
 * 内部操作表示（Adapter 接收的输入）
 * ======================================================================== */

typedef struct {
    const cm_chat_request_t *chat_request;
    cm_cancel_token_t *cancel_token;
    cm_str_view_t base_url;      /* Endpoint 的 base_url（Core 解析） */
    cm_str_view_t remote_model;  /* 服务端实际 model 字段（Core 解析） */
    bool stream;                 /* 是否请求流式响应 */
    const cm_allocator_t *allocator; /* 客户端分配器（Core 注入，NULL = 默认） */
} cm_operation_t;

/* ========================================================================
 * SSE 事件（Stream Engine 解析后，Adapter 解释）
 * ======================================================================== */

typedef struct {
    char *event;    /* 可选，event 字段 */
    char *data;     /* data 字段（多行已拼接） */
    char *id;       /* 可选 */
    int retry;      /* 可选，retry 字段（毫秒） */
    bool has_retry;
} cm_sse_event_t;

/* ========================================================================
 * 解码后的结果（普通响应）。字符串字段指向 result 内部堆缓冲，
 * 由 cm_result_free 释放。
 * ======================================================================== */

typedef struct {
    cm_str_view_t message_text;        /* 助手文本（指向 text_buf） */
    cm_str_view_t thinking_text;       /* 推理文本（可选） */
    cm_tool_call_t *tool_calls;        /* 工具调用数组（堆） */
    size_t tool_call_count;
    cm_finish_reason_t finish_reason;
    cm_usage_t usage;
    cm_str_view_t request_id;          /* 指向 request_id_buf */
    cm_str_view_t provider_metadata_json;
    /* 内部存储 */
    char *text_buf;
    char request_id_buf[256];
    char *str_pool;        /* 工具调用等字符串的追加池 */
    size_t str_pool_len;
    size_t str_pool_cap;
    const cm_allocator_t *allocator; /* 拥有上述堆缓冲的分配器（decode 时设置） */
} cm_result_t;

void cm_result_free(cm_result_t *r);

/* ========================================================================
 * 事件发射回调：Adapter 将 0..N 个 cm_event_t 派发给调用方
 * 复用公共 cm_stream_action_t / cm_event_t（来自 cm_stream.h）
 * ======================================================================== */

typedef cm_stream_action_t (*cm_event_emit_fn)(
    const cm_event_t *event,
    void *emit_ctx);

/* ========================================================================
 * Adapter Vtable（请求级流状态 + 1-to-N 事件）
 * ======================================================================== */

typedef struct cm_protocol_adapter_vtable {
    uint32_t abi_version;
    cm_str_view_t name;
    cm_protocol_t protocol;

    cm_status_t (*encode_request)(
        void *adapter_ctx,
        const cm_operation_t *operation,
        const cm_credential_t *credential,
        cm_http_request_t *out,
        cm_error_t *error);

    cm_status_t (*decode_response)(
        void *adapter_ctx,
        const cm_http_response_t *http,
        cm_result_t *out,
        const cm_allocator_t *allocator, /* 客户端分配器，NULL = 默认 */
        cm_error_t *error);

    /* 释放 encode_request 产出的堆内存（url/body/headers），
     * 使用 req->allocator（NULL 时回退默认分配器） */
    void (*free_http_request)(void *adapter_ctx, cm_http_request_t *req);

    cm_status_t (*stream_state_create)(
        void *adapter_ctx,
        const cm_allocator_t *allocator,
        void **out_stream_state,
        cm_error_t *error);

    cm_status_t (*decode_stream_event)(
        void *adapter_ctx,
        void *stream_state,
        const cm_sse_event_t *sse,
        cm_event_emit_fn emit,
        void *emit_ctx,
        cm_error_t *error);

    cm_status_t (*stream_state_finish)(
        void *adapter_ctx,
        void *stream_state,
        cm_event_emit_fn emit,
        void *emit_ctx,
        cm_error_t *error);

    void (*stream_state_destroy)(void *adapter_ctx, void *stream_state);
    void (*destroy)(void *adapter_ctx);
} cm_protocol_adapter_vtable_t;

/* ========================================================================
 * 静态注册表：编译期注册各协议适配器
 * ======================================================================== */

void cm_adapter_register(const cm_protocol_adapter_vtable_t *vtable);
const cm_protocol_adapter_vtable_t *cm_adapter_lookup(cm_protocol_t protocol);
void cm_adapter_init_builtin(void);

/* 释放 cm_result_t 内部堆缓冲 */
void cm_result_free(cm_result_t *r);

/* 向 result 的字符串池追加，返回指向池内的视图 */
cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CM_ADAPTER_INTERNAL_H */
