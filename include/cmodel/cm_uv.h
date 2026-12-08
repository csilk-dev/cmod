/**
 * @file cm_uv.h
 * @brief Optional `libuv` event-loop integration bridge (`cmodel_uv`).
 *
 * Maps `curl_multi` socket, timer, and cross-thread wakeup events onto an
 * existing `uv_loop_t` via `uv_poll_t`, `uv_timer_t`, and `uv_async_t` handles.
 * The core `cmodel` library has zero dependency on `libuv`; link `cmodel_uv`
 * (built when `CMODEL_WITH_LIBUV=ON`) to use these functions.
 *
 * @note `cm_uv_attach()` is mutually exclusive with `cm_client_poll()`.
 * @note Submit async requests (`cm_*_async`) from the attached `uv_loop_t`
 *       thread; `cm_request_cancel()` and `cm_request_destroy()` remain safe
 *       to call from any thread.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_UV_H
#define CM_UV_H

#include "cm_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Optional libuv integration module (not required by the core library)
 * ======================================================================== */

#if !defined(UV_H)
/**
 * @brief Forward declaration of `uv_loop_t` when `<uv.h>` is not yet included.
 *
 * Allows callers to include `<cmodel/cmodel.h>` or `<cmodel/cm_uv.h>` either
 * before or after `<uv.h>` without forcing a transitive header dependency.
 */
struct uv_loop_s;
/** @brief Opaque `libuv` event loop handle forward-declared when `<uv.h>` is absent. */
typedef struct uv_loop_s uv_loop_t;
#endif

/**
 * @brief Attaches a started `cm_client_t` to a `libuv` event loop.
 *
 * Initializes the internal `curl_multi` engine bound to @p loop so async
 * requests (`cm_chat_async()`, `cm_chat_stream_async()`, `cm_embeddings_async()`,
 * `cm_rerank_async()`) are driven automatically by `uv_run()`.
 *
 * @param client Started client handle (must not already have an attached loop
 *               or active built-in poll engine).
 * @param loop   Initialized `libuv` loop to drive async I/O and timers.
 * @param error  Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on success, `CM_ERR_INVALID_ARGUMENT` if @p client is not
 *         started, @p loop is `NULL`, or a loop/engine is already attached,
 *         or `CM_ERR_NO_MEMORY` / `CM_ERR_INTERNAL` on handle setup failure.
 */
CM_API cm_status_t cm_uv_attach(
    cm_client_t *client,
    uv_loop_t *loop,
    cm_error_t *error);

/**
 * @brief Detaches a `cm_client_t` from its attached `libuv` event loop.
 *
 * Closes the internal `uv_timer_t` and `uv_async_t` handles asynchronously via
 * `uv_close()`. Keep running @p loop until close callbacks finish (or let
 * `uv_run()` drain) before destroying the `uv_loop_t`. Safe no-op (`CM_OK`)
 * if @p client is not currently attached.
 *
 * @param client Client handle to detach.
 * @param error  Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on success, or `CM_ERR_INVALID_ARGUMENT` if @p client is `NULL`
 *         or if any async requests are still active.
 * @warning All in-flight async requests must complete or be cancelled and
 *          drained before calling `cm_uv_detach()`.
 */
CM_API cm_status_t cm_uv_detach(
    cm_client_t *client,
    cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_UV_H */
