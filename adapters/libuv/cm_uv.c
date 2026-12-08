#define _POSIX_C_SOURCE 200809L
/*
 * libuv 事件循环桥接模块（Phase 5）
 * 将 curl_multi 的 socket/timer/wakeup 事件映射到 uv_poll_t / uv_timer_t / uv_async_t。
 */
#include "cm_uv.h"
#include <uv.h>
#include "cm_client_internal.h"
#include "cm_multi_engine.h"
#include <string.h>
#include <stdlib.h>

typedef struct {
    uv_poll_t poll;
    curl_socket_t sockfd;
    struct cm_uv_ctx *ctx;
} cm_uv_poll_ctx_t;

typedef struct {
    uv_timer_t timer;
    void (*on_fire)(void *);
    void *arg;
    struct cm_uv_ctx *ctx;
    bool closed;
} cm_uv_retry_timer_t;

typedef struct cm_uv_ctx {
    const cm_allocator_t *allocator;
    uv_loop_t *loop;
    uv_timer_t multi_timer;
    uv_async_t wake_async;
    cm_multi_engine_t *engine;
    int open_handles;
    bool detaching;
} cm_uv_ctx_t;

static void maybe_free_uv_ctx(cm_uv_ctx_t *ctx) {
    if (ctx->detaching && ctx->open_handles == 0 && ctx->engine == NULL) {
        ctx->allocator->free_fn(ctx->allocator->ctx, ctx);
    }
}

static void on_core_handle_closed(uv_handle_t *h) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)h->data;
    if (!ctx) return;
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

static void on_poll_closed(uv_handle_t *h) {
    cm_uv_poll_ctx_t *p = (cm_uv_poll_ctx_t *)h->data;
    if (!p) return;
    cm_uv_ctx_t *ctx = p->ctx;
    ctx->allocator->free_fn(ctx->allocator->ctx, p);
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

static void on_uv_poll(uv_poll_t *handle, int status, int events) {
    cm_uv_poll_ctx_t *p = (cm_uv_poll_ctx_t *)handle->data;
    if (!p || !p->ctx || !p->ctx->engine) return;
    int flags = 0;
    if (status < 0) {
        flags = CURL_CSELECT_ERR;
    } else {
        if (events & UV_READABLE) flags |= CURL_CSELECT_IN;
        if (events & UV_WRITABLE) flags |= CURL_CSELECT_OUT;
    }
    cm_multi_engine_socket_action(p->ctx->engine, p->sockfd, flags);
}

static int uv_driver_watch_socket(void *driver_ctx, curl_socket_t s,
                                  int what, void **socket_ctx) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)driver_ctx;
    cm_uv_poll_ctx_t *p = (cm_uv_poll_ctx_t *)(*socket_ctx);

    if (what == CURL_POLL_REMOVE) {
        if (p != NULL) {
            uv_poll_stop(&p->poll);
            uv_close((uv_handle_t *)&p->poll, on_poll_closed);
            *socket_ctx = NULL;
        }
        return 0;
    }

    if (ctx->detaching) {
        return 0;
    }

    if (p == NULL) {
        p = ctx->allocator->malloc_fn(ctx->allocator->ctx, sizeof(*p));
        if (!p) return -1;
        memset(p, 0, sizeof(*p));
        p->sockfd = s;
        p->ctx = ctx;
        if (uv_poll_init_socket(ctx->loop, &p->poll, s) != 0) {
            ctx->allocator->free_fn(ctx->allocator->ctx, p);
            return -1;
        }
        p->poll.data = p;
        ctx->open_handles++;
        *socket_ctx = p;
    }

    int uv_events = 0;
    if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) uv_events |= UV_READABLE;
    if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) uv_events |= UV_WRITABLE;
    return uv_poll_start(&p->poll, uv_events, on_uv_poll);
}

static void on_multi_timer(uv_timer_t *timer) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)timer->data;
    if (ctx && ctx->engine) {
        cm_multi_engine_timeout(ctx->engine);
    }
}

static int uv_driver_set_timer(void *driver_ctx, long timeout_ms) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)driver_ctx;
    if (ctx->detaching) return 0;
    if (timeout_ms < 0) {
        uv_timer_stop(&ctx->multi_timer);
        return 0;
    }
    uint64_t ms = (timeout_ms == 0) ? 1 : (uint64_t)timeout_ms;
    return uv_timer_start(&ctx->multi_timer, on_multi_timer, ms, 0);
}

static void on_wake_async(uv_async_t *async) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)async->data;
    if (ctx && ctx->engine) {
        cm_multi_engine_process_wakeups(ctx->engine);
    }
}

static void uv_driver_wake_loop(void *driver_ctx) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)driver_ctx;
    if (ctx && !ctx->detaching) {
        uv_async_send(&ctx->wake_async);
    }
}

static void on_retry_timer_closed(uv_handle_t *h) {
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)h->data;
    if (!rt) return;
    cm_uv_ctx_t *ctx = rt->ctx;
    ctx->allocator->free_fn(ctx->allocator->ctx, rt);
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

static void on_retry_timer_cb(uv_timer_t *t) {
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)t->data;
    if (rt && rt->on_fire) {
        rt->on_fire(rt->arg);
    }
}

static int uv_driver_start_retry_timer(void *driver_ctx, int64_t delay_ms,
                                       void (*on_fire)(void *), void *arg,
                                       void **timer_handle) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)driver_ctx;
    cm_uv_retry_timer_t *rt = ctx->allocator->malloc_fn(ctx->allocator->ctx, sizeof(*rt));
    if (!rt) return -1;
    memset(rt, 0, sizeof(*rt));
    rt->on_fire = on_fire;
    rt->arg = arg;
    rt->ctx = ctx;
    if (uv_timer_init(ctx->loop, &rt->timer) != 0) {
        ctx->allocator->free_fn(ctx->allocator->ctx, rt);
        return -1;
    }
    rt->timer.data = rt;
    ctx->open_handles++;
    *timer_handle = rt;
    uint64_t ms = delay_ms > 0 ? (uint64_t)delay_ms : 1;
    if (uv_timer_start(&rt->timer, on_retry_timer_cb, ms, 0) != 0) {
        rt->closed = true;
        *timer_handle = NULL;
        uv_close((uv_handle_t *)&rt->timer, on_retry_timer_closed);
        return -1;
    }
    return 0;
}

static void uv_driver_stop_retry_timer(void *driver_ctx, void *timer_handle) {
    (void)driver_ctx;
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)timer_handle;
    if (!rt || rt->closed) return;
    rt->closed = true;
    uv_timer_stop(&rt->timer);
    uv_close((uv_handle_t *)&rt->timer, on_retry_timer_closed);
}

static void uv_client_cleanup_hook(cm_client_t *client) {
    cm_uv_detach(client, NULL);
}

cm_status_t cm_uv_attach(cm_client_t *client, uv_loop_t *loop, cm_error_t *error) {
    if (!cm_client_is_started(client) || loop == NULL) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client not started or loop is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (cm_client_get_multi_engine(client) != NULL) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client already attached to an event loop");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    const cm_allocator_t *a = cm_client_allocator(client);
    cm_uv_ctx_t *ctx = a->malloc_fn(a->ctx, sizeof(*ctx));
    if (!ctx) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->allocator = a;
    ctx->loop = loop;

    if (uv_timer_init(loop, &ctx->multi_timer) != 0) {
        a->free_fn(a->ctx, ctx);
        if (error) error->code = CM_ERR_INTERNAL;
        return CM_ERR_INTERNAL;
    }
    ctx->multi_timer.data = ctx;
    ctx->open_handles++;

    if (uv_async_init(loop, &ctx->wake_async, on_wake_async) != 0) {
        ctx->detaching = true;
        uv_close((uv_handle_t *)&ctx->multi_timer, on_core_handle_closed);
        if (error) error->code = CM_ERR_INTERNAL;
        return CM_ERR_INTERNAL;
    }
    ctx->wake_async.data = ctx;
    uv_unref((uv_handle_t *)&ctx->wake_async);
    ctx->open_handles++;

    cm_loop_driver_vtable_t driver = {
        .driver_ctx = ctx,
        .watch_socket = uv_driver_watch_socket,
        .set_timer = uv_driver_set_timer,
        .wake_loop = uv_driver_wake_loop,
        .start_retry_timer = uv_driver_start_retry_timer,
        .stop_retry_timer = uv_driver_stop_retry_timer,
    };
    ctx->engine = cm_multi_engine_create(cm_client_pool(client), a, &driver, error);
    if (!ctx->engine) {
        ctx->detaching = true;
        uv_close((uv_handle_t *)&ctx->multi_timer, on_core_handle_closed);
        uv_close((uv_handle_t *)&ctx->wake_async, on_core_handle_closed);
        return error && error->code != CM_OK ? error->code : CM_ERR_NO_MEMORY;
    }

    cm_client_set_loop_bridge(client, ctx->engine, ctx, uv_client_cleanup_hook);
    if (error) error->code = CM_OK;
    return CM_OK;
}

cm_status_t cm_uv_detach(cm_client_t *client, cm_error_t *error) {
    if (client == NULL) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)cm_client_get_loop_ctx(client);
    if (ctx == NULL) {
        if (error) error->code = CM_OK;
        return CM_OK;
    }
    if (ctx->engine && cm_multi_engine_active_count(ctx->engine) > 0) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "cannot detach while async requests are active");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_client_set_loop_bridge(client, NULL, NULL, NULL);
    ctx->detaching = true;
    /* 先销毁 CURLM 引擎，避免在 handle 归零后由 cleanup 回调触发新 poll 分配 */
    if (ctx->engine) {
        cm_multi_engine_t *eng = ctx->engine;
        ctx->engine = NULL;
        cm_multi_engine_destroy(eng);
    }
    uv_timer_stop(&ctx->multi_timer);
    uv_close((uv_handle_t *)&ctx->multi_timer, on_core_handle_closed);
    uv_close((uv_handle_t *)&ctx->wake_async, on_core_handle_closed);
    if (error) error->code = CM_OK;
    return CM_OK;
}
