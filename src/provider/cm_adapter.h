#ifndef CM_ADAPTER_INTERNAL_H
#define CM_ADAPTER_INTERNAL_H

#include "cm_client.h"
#include "cm_embedding.h"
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
    char *method;           /* "GET" / "POST" 等（Adapter 拥有或静态字面量） */
    char *url;              /* 完整 URL（Adapter 拥有） */
    char **headers;         /* key/value 交替或 "K: V" 行数组，header_count 为条目数 */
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
 * 操作类型与流分帧策略
 * ======================================================================== */

typedef enum {
    CM_OP_CHAT = 0,
    CM_OP_EMBEDDING = 1,
    CM_OP_RERANK = 2
} cm_op_type_t;

typedef enum {
    CM_STREAM_FRAMING_SSE = 0,
    CM_STREAM_FRAMING_NDJSON = 1
} cm_stream_framing_t;

/* ========================================================================
 * 内部操作表示（Adapter 接收的输入）
 * ======================================================================== */

typedef struct {
    cm_op_type_t op_type;
    const cm_chat_request_t *chat_request;
    const cm_embedding_request_t *embedding_request;
    const cm_rerank_request_t *rerank_request;
    cm_cancel_token_t *cancel_token;
    cm_str_view_t base_url;      /* Endpoint 的 base_url（Core 解析） */
    cm_str_view_t remote_model;  /* 服务端实际 model 字段（Core 解析） */
    int64_t model_max_output_tokens; /* Model 配置兜底（0 表示未配置） */
    cm_str_view_t model_provider_options_json; /* Model 级厂商选项 */
    bool stream;                 /* 是否请求流式响应 */
    const cm_allocator_t *allocator; /* 客户端分配器（Core 注入，NULL = 默认） */
} cm_operation_t;

/* ========================================================================
 * SSE / NDJSON 帧事件（Stream Framer 解析后，Adapter 解释）
 * ======================================================================== */

typedef struct {
    char *event;    /* 可选，event 字段（NDJSON 下为 NULL） */
    char *data;     /* data 字段或 NDJSON 单行 JSON */
    char *id;       /* 可选 */
    int retry;      /* 可选，retry 字段（毫秒） */
    bool has_retry;
} cm_sse_event_t;

/* ========================================================================
 * 稳定字符串块链表节点（绝不 realloc 移动已存储视图）
 * ======================================================================== */

typedef struct cm_result_chunk {
    struct cm_result_chunk *next;
    size_t used;
    size_t cap;
    char data[];
} cm_result_chunk_t;

/* ========================================================================
 * 解码后的结果（普通响应）。字符串/数组指向 result 内部缓冲，
 * 由 cm_result_free 释放。
 * ======================================================================== */

typedef struct {
    cm_op_type_t op_type;
    /* Chat */
    cm_str_view_t message_text;        /* 助手文本（指向 text_buf 或 str_chunks） */
    cm_str_view_t thinking_text;       /* 推理文本（可选，指向 str_chunks） */
    cm_str_view_t thinking_signature;  /* 推理签名（可选，指向 str_chunks） */
    cm_str_view_t refusal_text;        /* 拒答文本（可选，指向 str_chunks） */
    cm_tool_call_t *tool_calls;        /* 工具调用数组（堆） */
    size_t tool_call_count;
    cm_finish_reason_t finish_reason;
    cm_usage_t usage;
    cm_str_view_t request_id;          /* 指向 request_id_buf */
    cm_str_view_t provider_metadata_json; /* 指向 str_chunks */
    /* Embedding（Phase 4） */
    double *embeddings;
    size_t embedding_count;
    size_t embedding_dimension;
    /* Rerank（Phase 4） */
    cm_rerank_result_t *rerank_results;
    size_t rerank_count;
    /* 内部存储 */
    char *text_buf;
    char request_id_buf[256];
    cm_result_chunk_t *str_chunks;
    const cm_allocator_t *allocator; /* 拥有上述堆缓冲的分配器（decode 时设置） */
} cm_result_t;

void cm_result_free(cm_result_t *r);

/* ========================================================================
 * 事件发射回调：Adapter 将 0..N 个 cm_event_t 派发给调用方
 * ======================================================================== */

typedef cm_stream_action_t (*cm_event_emit_fn)(
    const cm_event_t *event,
    void *emit_ctx);

/* ========================================================================
 * Adapter Vtable v3（支持 Chat / Embedding / Rerank / Error 解码 / 多分帧）
 * ======================================================================== */

typedef struct cm_protocol_adapter_vtable {
    uint32_t abi_version;
    cm_str_view_t name;
    cm_protocol_t protocol;
    cm_stream_framing_t stream_framing;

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
        const cm_allocator_t *allocator,
        cm_error_t *error);

    /* 可选：解析 HTTP 4xx/5xx 厂商错误体，写入 cm_error_t */
    cm_status_t (*decode_error)(
        void *adapter_ctx,
        const cm_http_response_t *http,
        cm_error_t *error);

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

/* 向 result 的稳定字符串块池追加，返回指向池内的 NUL 结尾视图 */
cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CM_ADAPTER_INTERNAL_H */
