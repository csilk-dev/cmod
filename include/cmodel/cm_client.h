#ifndef CM_CLIENT_H
#define CM_CLIENT_H

#include "cm_types.h"
#include "cm_allocator.h"
#include "cm_cancel.h"
#include "cm_error.h"
#include "cm_message.h"
#include "cm_request.h"
#include "cm_response.h"
#include "cm_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 不透明类型
 * ======================================================================== */

typedef struct cm_client cm_client_t;
typedef struct cm_request cm_request_t; /* 异步请求句柄（Phase 5） */

/* ========================================================================
 * 协议类型
 * ======================================================================== */

typedef enum {
    CM_PROTOCOL_OPENAI_CHAT,        /* OpenAI Chat Completions 兼容 */
    CM_PROTOCOL_OPENAI_RESPONSES,   /* OpenAI Responses */
    CM_PROTOCOL_ANTHROPIC,          /* Anthropic Messages */
    CM_PROTOCOL_GEMINI,             /* Gemini GenerateContent */
    CM_PROTOCOL_DASHSCOPE,          /* DashScope Native */
    CM_PROTOCOL_OLLAMA,             /* Ollama Native */
    CM_PROTOCOL_UNKNOWN
} cm_protocol_t;

/* ========================================================================
 * 能力位图
 * ======================================================================== */

typedef uint64_t cm_capability_bits_t;

enum {
    CM_CAP_CHAT          = 1ULL << 0,
    CM_CAP_STREAM        = 1ULL << 1,
    CM_CAP_TOOL_CALL     = 1ULL << 2,
    CM_CAP_PARALLEL_TOOL = 1ULL << 3,
    CM_CAP_JSON_MODE     = 1ULL << 4,
    CM_CAP_JSON_SCHEMA   = 1ULL << 5,
    CM_CAP_VISION        = 1ULL << 6,
    CM_CAP_AUDIO_INPUT   = 1ULL << 7,
    CM_CAP_AUDIO_OUTPUT  = 1ULL << 8,
    CM_CAP_VIDEO_INPUT   = 1ULL << 9,
    CM_CAP_FILE_INPUT    = 1ULL << 10,
    CM_CAP_REASONING     = 1ULL << 11,
    CM_CAP_EMBEDDING     = 1ULL << 12,
    CM_CAP_RERANK        = 1ULL << 13,
    CM_CAP_IMAGE_GEN     = 1ULL << 14
};

typedef struct {
    cm_capability_bits_t known;    /* 已确认是否具备该能力 */
    cm_capability_bits_t supported; /* 已确认支持，且必须是 known 的子集 */
} cm_capabilities_t;

/* ========================================================================
 * 客户端配置
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_allocator_t allocator;       /* 可为零结构体，表示默认 */
    size_t max_response_bytes;      /* 普通响应体上限，0 表示默认 */
    size_t max_idle_connections;    /* 同步 easy handle 池上限，默认 16 */
    int retry_max_attempts;         /* 总尝试次数上限（含首次），0 表示默认 3 */
    int64_t retry_base_delay_ms;    /* 退避基准延迟（毫秒），0 表示默认 500 */
    int64_t retry_max_delay_ms;     /* 退避最大延迟（毫秒），0 表示默认 30000 */
    int64_t retry_total_budget_ms;  /* 重试总时间预算（毫秒），0 表示默认 60000 */
} cm_client_config_t;

CM_API void cm_client_config_init(cm_client_config_t *config);

/* ========================================================================
 * Endpoint 配置：凭证由回调提供，Adapter 决定注入位置
 * ======================================================================== */

typedef cm_status_t (*cm_credential_provider_fn)(
    void *userdata,
    cm_str_view_t endpoint_id,
    char *out_buf,
    size_t buf_cap,
    size_t *out_len);

typedef struct {
    uint32_t struct_size;
    cm_str_view_t id;
    cm_protocol_t protocol;
    cm_str_view_t base_url;
    cm_credential_provider_fn credential_provider;
    void *credential_userdata;
    int64_t connect_timeout_ms;
    int64_t request_timeout_ms;
    int64_t stream_idle_timeout_ms;
    bool verify_tls;
    cm_str_view_t ca_bundle_path;
    cm_str_view_t proxy_url;
    cm_str_view_t extra_headers_json;
} cm_endpoint_config_t;

CM_API void cm_endpoint_config_init(cm_endpoint_config_t *config);

/* ========================================================================
 * Model 配置
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t id;              /* SDK 内部模型 ID */
    cm_str_view_t endpoint_id;     /* 绑定的 Endpoint ID */
    cm_str_view_t remote_model;    /* 服务端实际 model 字段 */
    cm_capabilities_t capabilities;
    int64_t context_window;        /* 0 表示未配置/未知 */
    int64_t max_output_tokens;     /* 0 表示未配置/未知 */
    cm_str_view_t provider_options_json;
} cm_model_config_t;

CM_API void cm_model_config_init(cm_model_config_t *config);

/* ========================================================================
 * Client 生命周期
 * ======================================================================== */

CM_API cm_client_t *cm_client_create(
    const cm_client_config_t *config,
    cm_error_t *error);

CM_API cm_status_t cm_client_add_endpoint(
    cm_client_t *client,
    const cm_endpoint_config_t *config,
    cm_error_t *error);

CM_API cm_status_t cm_client_add_model(
    cm_client_t *client,
    const cm_model_config_t *config,
    cm_error_t *error);

/* 注册表冻结：调用后 Endpoint/Model 只读，运行期间无锁读取 */
CM_API cm_status_t cm_client_start(cm_client_t *client, cm_error_t *error);

CM_API void cm_client_destroy(cm_client_t *client);

/* ========================================================================
 * 核心调用：同步 Chat
 * ======================================================================== */

CM_API cm_status_t cm_chat(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token, /* 可为 NULL */
    cm_chat_response_t **response,
    cm_error_t *error);

/* ========================================================================
 * 核心调用：流式 Chat（SSE）
 * ======================================================================== */

CM_API cm_status_t cm_chat_stream(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token, /* 可为 NULL */
    cm_event_callback_fn callback,
    void *userdata,
    cm_error_t *error);

/* ========================================================================
 * 异步 API（Phase 5）
 * ======================================================================== */

typedef void (*cm_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_chat_response_t *response,
    const cm_error_t *error,
    void *userdata);

CM_API cm_status_t cm_chat_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

CM_API cm_status_t cm_chat_stream_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_event_callback_fn stream_callback,
    cm_async_callback_fn done_callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

CM_API cm_status_t cm_request_cancel(cm_request_t *request);

CM_API void cm_request_destroy(cm_request_t *request);

/* 轮询内建非 libuv 异步引擎：推进网络传输、重试定时器与跨线程取消。
 * timeout_ms: 0 立即返回；< 0 等待至下一个事件或唤醒；> 0 最多等待 timeout_ms 毫秒。
 * 与 cm_uv_attach 互斥（若已绑定 libuv 将返回 CM_ERR_INVALID_ARGUMENT）。 */
CM_API cm_status_t cm_client_poll(
    cm_client_t *client,
    int timeout_ms,
    int *out_active,
    cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_CLIENT_H */
