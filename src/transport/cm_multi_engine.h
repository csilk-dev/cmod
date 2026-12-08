#ifndef CM_MULTI_ENGINE_INTERNAL_H
#define CM_MULTI_ENGINE_INTERNAL_H

#include "cm_adapter.h"
#include "cm_curl_pool.h"
#include "cm_stream_framer.h"
#include "cm_transport.h"
#include <curl/curl.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cm_multi_engine cm_multi_engine_t;
typedef struct cm_multi_xfer cm_multi_xfer_t;

/* 抽象事件循环驱动接口（隔离 libuv 依赖，由 adapters/libuv 实现） */
typedef struct {
    void *driver_ctx;
    int (*watch_socket)(void *driver_ctx, curl_socket_t s, int what, void **socket_ctx);
    int (*set_timer)(void *driver_ctx, long timeout_ms);
    void (*wake_loop)(void *driver_ctx);
    int (*start_retry_timer)(void *driver_ctx, int64_t delay_ms,
                             void (*on_fire)(void *), void *arg, void **timer_handle);
    void (*stop_retry_timer)(void *driver_ctx, void *timer_handle);
} cm_loop_driver_vtable_t;

/* 单次传输完成或需要重试时的回调 */
typedef void (*cm_multi_done_fn)(
    cm_multi_xfer_t *xfer,
    cm_status_t status,
    const cm_http_response_t *http_resp,
    int64_t retry_after_ms,
    bool request_sent,
    const char *curl_err_msg,
    void *userdata);

typedef void (*cm_multi_retry_fn)(cm_multi_xfer_t *xfer, void *userdata);

typedef struct {
    const cm_http_request_t *http_req;
    const cm_endpoint_config_t *endpoint;
    size_t max_bytes;
    bool stream;
    cm_stream_framer_t *framer;
    cm_sse_callback_fn sse_cb;
    void *sse_userdata;
    cm_multi_done_fn on_done;
    cm_multi_retry_fn on_retry;
    void *userdata;
} cm_multi_submit_t;

CM_API cm_multi_engine_t *cm_multi_engine_create(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    const cm_loop_driver_vtable_t *driver,
    cm_error_t *error);

/* 创建内建 curl_multi_poll + curl_multi_wakeup 异步引擎（无需 libuv） */
cm_multi_engine_t *cm_multi_engine_create_builtin(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    cm_error_t *error);

bool cm_multi_engine_is_builtin(const cm_multi_engine_t *engine);

cm_status_t cm_multi_engine_poll(
    cm_multi_engine_t *engine,
    int timeout_ms,
    int *out_active,
    cm_error_t *error);

CM_API void cm_multi_engine_destroy(cm_multi_engine_t *engine);

CM_API size_t cm_multi_engine_active_count(const cm_multi_engine_t *engine);

cm_multi_xfer_t *cm_multi_engine_submit(
    cm_multi_engine_t *engine,
    const cm_multi_submit_t *submit,
    cm_error_t *error);

/* 仅当提交或重试重新发起 HTTP 请求时复用已有 xfer 槽位 */
cm_status_t cm_multi_xfer_resubmit(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    const cm_http_request_t *http_req,
    const cm_endpoint_config_t *endpoint,
    cm_error_t *error);

/* 调度重试定时器（在 loop 线程调用） */
cm_status_t cm_multi_xfer_schedule_retry(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    int64_t delay_ms);

/* 任意线程可安全调用：标记取消并唤醒事件循环 */
void cm_multi_xfer_cancel(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer);

/* 释放已完成/已取消的 xfer */
void cm_multi_xfer_free(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer);

/* 由事件循环驱动回调调用 */
CM_API void cm_multi_engine_socket_action(cm_multi_engine_t *engine,
                                          curl_socket_t s, int ev_bitmask);
CM_API void cm_multi_engine_timeout(cm_multi_engine_t *engine);
CM_API void cm_multi_engine_process_wakeups(cm_multi_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* CM_MULTI_ENGINE_INTERNAL_H */
