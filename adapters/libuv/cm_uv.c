/**
 * @file cm_uv.c
 * @brief libuv event-loop adapter bridging cm_multi_engine to uv_loop_t handles.
 */

#define _POSIX_C_SOURCE 200809L
/*
 * libuv event-loop bridge module (Phase 5):
 * Maps curl_multi socket, timer, and cross-thread wakeup events onto
 * uv_poll_t, uv_timer_t, and uv_async_t handles.
 */
#include "cm_uv.h"
#include <uv.h>
#include "cm_client_internal.h"
#include "cm_multi_engine.h"
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

/**
 * @brief Per-socket libuv poll wrapper stored as libcurl's socket_ctx.
 */
typedef struct {
    uv_poll_t poll;       /**< libuv poll handle watching sockfd. */
    curl_socket_t sockfd; /**< Underlying socket descriptor registered by libcurl. */
    struct cm_uv_ctx *ctx; /**< Back-pointer to owning adapter context. */
} cm_uv_poll_ctx_t;

/**
 * @brief Per-retry libuv timer wrapper returned to cm_multi_engine as timer_handle.
 */
typedef struct {
    uv_timer_t timer;       /**< One-shot libuv timer handle. */
    void (*on_fire)(void *); /**< Engine callback invoked when timer expires. */
    void *arg;              /**< Opaque argument forwarded to on_fire. */
    struct cm_uv_ctx *ctx;  /**< Back-pointer to owning adapter context. */
    bool closed;            /**< Guard preventing double uv_close() on the timer. */
} cm_uv_retry_timer_t;

/**
 * @brief Adapter context binding one cm_client_t / cm_multi_engine_t to a uv_loop_t.
 *
 * Context memory is freed only once @c detaching is true, @c engine is NULL,
 * and @c open_handles reaches 0 after all asynchronous uv_close() callbacks finish.
 */
typedef struct cm_uv_ctx {
    const cm_allocator_t *allocator; /**< Allocator owning ctx and child handle structs. */
    uv_loop_t *loop;                 /**< Attached libuv event loop (not owned). */
    uv_timer_t multi_timer;          /**< Shared timer driving libcurl's multi timeout. */
    uv_async_t wake_async;           /**< Unref'd async handle for cross-thread cancel wakeups. */
    cm_multi_engine_t *engine;       /**< Multi engine driven by this adapter (NULL once detached). */
    int open_handles;                /**< Reference count of active/closing libuv handles on ctx. */
    bool detaching;                  /**< True once teardown has begun; blocks new handle creation. */
    pthread_mutex_t wake_lock;       /**< Synchronizes cross-thread wake_loop with wake_async close. */
} cm_uv_ctx_t;

/**
 * @brief Free @p ctx once detaching is in progress, engine is destroyed, and all handles closed.
 *
 * @param ctx Adapter context.
 */
static void maybe_free_uv_ctx(cm_uv_ctx_t *ctx) {
    if (ctx->detaching && ctx->open_handles == 0 && ctx->engine == NULL) {
        pthread_mutex_destroy(&ctx->wake_lock);
        ctx->allocator->free_fn(ctx->allocator->ctx, ctx);
    }
}

/**
 * @brief uv_close callback for multi_timer and wake_async core handles.
 *
 * @param h Closed libuv handle whose data points to cm_uv_ctx_t.
 */
static void on_core_handle_closed(uv_handle_t *h) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)h->data;
    if (!ctx) return;
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

/**
 * @brief uv_close callback freeing a per-socket cm_uv_poll_ctx_t and releasing its handle ref.
 *
 * @param h Closed uv_poll_t handle whose data points to cm_uv_poll_ctx_t.
 */
static void on_poll_closed(uv_handle_t *h) {
    cm_uv_poll_ctx_t *p = (cm_uv_poll_ctx_t *)h->data;
    if (!p) return;
    cm_uv_ctx_t *ctx = p->ctx;
    ctx->allocator->free_fn(ctx->allocator->ctx, p);
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

/**
 * @brief libuv poll readiness callback translating UV_* events into curl_multi_socket_action.
 *
 * @param handle Poll handle that fired.
 * @param status libuv status (< 0 indicates socket error).
 * @param events Bitmask of UV_READABLE / UV_WRITABLE.
 */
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

/**
 * @brief Loop driver watch_socket implementation managing uv_poll_t handles for libcurl.
 *
 * Allocates and initializes a uv_poll_t on first interest, updates readiness
 * masks on changes, and stops + asynchronously closes it on CURL_POLL_REMOVE.
 *
 * @param driver_ctx Pointer to cm_uv_ctx_t.
 * @param s          Socket file descriptor.
 * @param what       CURL_POLL_* action bitmask.
 * @param socket_ctx In/out pointer holding cm_uv_poll_ctx_t*.
 * @return 0 on success, non-zero on initialization or uv_poll_start error.
 */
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
        /* Reject new poll allocations once detach teardown has started. */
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

/**
 * @brief libuv timer callback invoked when multi_timer expires.
 *
 * @param timer Multi timer handle whose data points to cm_uv_ctx_t.
 */
static void on_multi_timer(uv_timer_t *timer) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)timer->data;
    if (ctx && ctx->engine) {
        cm_multi_engine_timeout(ctx->engine);
    }
}

/**
 * @brief Loop driver set_timer implementation driving ctx->multi_timer.
 *
 * Clamps 0-ms requests to 1 ms to ensure asynchronous next-tick execution
 * rather than synchronous spin inside libuv timer scheduling.
 *
 * @param driver_ctx Pointer to cm_uv_ctx_t.
 * @param timeout_ms Delay in ms (< 0 stops the timer).
 * @return 0 on success, non-zero on libuv error.
 */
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

/**
 * @brief libuv async callback processing cross-thread cancellations on the loop thread.
 *
 * @param async Async handle whose data points to cm_uv_ctx_t.
 */
static void on_wake_async(uv_async_t *async) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)async->data;
    if (ctx && ctx->engine) {
        cm_multi_engine_process_wakeups(ctx->engine);
    }
}

/**
 * @brief Loop driver wake_loop implementation signaling ctx->wake_async from any thread.
 *
 * @param driver_ctx Pointer to cm_uv_ctx_t.
 */
static void uv_driver_wake_loop(void *driver_ctx) {
    cm_uv_ctx_t *ctx = (cm_uv_ctx_t *)driver_ctx;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->wake_lock);
    if (!ctx->detaching) {
        uv_async_send(&ctx->wake_async);
    }
    pthread_mutex_unlock(&ctx->wake_lock);
}

/**
 * @brief uv_close callback freeing a retry timer wrapper and releasing its handle ref.
 *
 * @param h Closed uv_timer_t handle whose data points to cm_uv_retry_timer_t.
 */
static void on_retry_timer_closed(uv_handle_t *h) {
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)h->data;
    if (!rt) return;
    cm_uv_ctx_t *ctx = rt->ctx;
    ctx->allocator->free_fn(ctx->allocator->ctx, rt);
    ctx->open_handles--;
    maybe_free_uv_ctx(ctx);
}

/**
 * @brief libuv timer callback forwarding retry timer expiration to the engine.
 *
 * @param t Retry timer handle whose data points to cm_uv_retry_timer_t.
 */
static void on_retry_timer_cb(uv_timer_t *t) {
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)t->data;
    if (rt && rt->on_fire) {
        rt->on_fire(rt->arg);
    }
}

/**
 * @brief Loop driver start_retry_timer implementation allocating a one-shot uv_timer_t.
 *
 * @param driver_ctx   Pointer to cm_uv_ctx_t.
 * @param delay_ms     Backoff delay in milliseconds (clamped to >= 1 ms).
 * @param on_fire      Callback invoked on expiration.
 * @param arg          Opaque argument passed to @p on_fire.
 * @param timer_handle Output receiving the allocated cm_uv_retry_timer_t*.
 * @return 0 on success, -1 on failure (closing any initialized handle asynchronously).
 */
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

/**
 * @brief Loop driver stop_retry_timer implementation stopping and closing a retry timer.
 *
 * Guarded by rt->closed to prevent double uv_close().
 *
 * @param driver_ctx   Pointer to cm_uv_ctx_t (unused).
 * @param timer_handle Pointer to cm_uv_retry_timer_t returned by start_retry_timer().
 */
static void uv_driver_stop_retry_timer(void *driver_ctx, void *timer_handle) {
    (void)driver_ctx;
    cm_uv_retry_timer_t *rt = (cm_uv_retry_timer_t *)timer_handle;
    if (!rt || rt->closed) return;
    rt->closed = true;
    uv_timer_stop(&rt->timer);
    uv_close((uv_handle_t *)&rt->timer, on_retry_timer_closed);
}

/**
 * @brief Client destruction hook automatically detaching the libuv bridge.
 *
 * @param client Client being destroyed.
 */
static void uv_client_cleanup_hook(cm_client_t *client) {
    cm_uv_detach(client, NULL);
}

/** @brief Attach a started client to a libuv event loop and wire the multi-engine bridge. */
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
    pthread_mutex_init(&ctx->wake_lock, NULL);

    if (uv_timer_init(loop, &ctx->multi_timer) != 0) {
        pthread_mutex_destroy(&ctx->wake_lock);
        a->free_fn(a->ctx, ctx);
        if (error) error->code = CM_ERR_INTERNAL;
        return CM_ERR_INTERNAL;
    }
    ctx->multi_timer.data = ctx;
    ctx->open_handles++;

    if (uv_async_init(loop, &ctx->wake_async, on_wake_async) != 0) {
        pthread_mutex_lock(&ctx->wake_lock);
        ctx->detaching = true;
        pthread_mutex_unlock(&ctx->wake_lock);
        uv_close((uv_handle_t *)&ctx->multi_timer, on_core_handle_closed);
        if (error) error->code = CM_ERR_INTERNAL;
        return CM_ERR_INTERNAL;
    }
    ctx->wake_async.data = ctx;
    /* Unref wake_async so an idle client does not keep uv_run() alive indefinitely. */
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
        pthread_mutex_lock(&ctx->wake_lock);
        ctx->detaching = true;
        pthread_mutex_unlock(&ctx->wake_lock);
        uv_close((uv_handle_t *)&ctx->multi_timer, on_core_handle_closed);
        uv_close((uv_handle_t *)&ctx->wake_async, on_core_handle_closed);
        return error && error->code != CM_OK ? error->code : CM_ERR_NO_MEMORY;
    }

    cm_client_set_loop_bridge(client, ctx->engine, ctx, uv_client_cleanup_hook);
    if (error) error->code = CM_OK;
    return CM_OK;
}

/**
 * @brief Detach a client from its libuv event loop and begin asynchronous handle teardown.
 *
 * Fails with CM_ERR_INVALID_ARGUMENT if any asynchronous requests are still active.
 * Destroys the multi engine before closing multi_timer and wake_async so libcurl's
 * cleanup callbacks cannot trigger after handle count drops to zero; ctx itself is
 * freed lazily in maybe_free_uv_ctx() once all uv_close() callbacks complete.
 */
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
    pthread_mutex_lock(&ctx->wake_lock);
    ctx->detaching = true;
    pthread_mutex_unlock(&ctx->wake_lock);
    /* Destroy the CURLM engine first so cleanup callbacks cannot fire after handles reach zero or allocate new polls. */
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
