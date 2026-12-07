#ifndef CM_TRANSPORT_INTERNAL_H
#define CM_TRANSPORT_INTERNAL_H

#include "cm_adapter.h"
#include "cm_cancel.h"
#include "cm_error.h"
#include "cm_sse_parser.h"
#include <stddef.h>
#include <stdbool.h>

/* ========================================================================
 * 普通（非流式）请求结果：body 指向内部缓冲，需 cm_transport_result_free
 * ======================================================================== */

typedef struct {
    cm_http_response_t resp;
    char *body_buf;             /* 堆缓冲，NUL 结尾 */
    size_t body_cap;
    struct curl_slist *header_list;
    long http_status;
    bool request_sent;          /* 请求是否已发出（用于重试判定） */
    int64_t retry_after_ms;     /* 服务端 Retry-After（ms，仅解析整数秒形式），0 = 未知 */
    const cm_allocator_t *allocator; /* 拥有 body_buf/resp.headers 的分配器，NULL = 默认 */
} cm_transport_result_t;

/* 同步执行一条内部 HTTP 请求（从池中借出 easy handle） */
cm_status_t cm_transport_perform(
    void *pool,                 /* cm_curl_pool_t* */
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_response_bytes,
    cm_transport_result_t *out,
    cm_error_t *error);

void cm_transport_result_free(cm_transport_result_t *r);

/* 流式执行：write callback 喂入 SSE parser，parser 回调驱动上层 */
cm_status_t cm_transport_perform_stream(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_total_bytes,
    cm_sse_parser_t *parser,
    cm_sse_callback_fn sse_cb,
    void *sse_userdata,
    long *out_http_status,
    bool *out_request_sent,
    cm_error_t *error);

/* HTTP 状态码 -> 统一状态码 */
cm_status_t cm_status_from_http(long http_status);

#endif
