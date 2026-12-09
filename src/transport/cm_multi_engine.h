/**
 * @file cm_multi_engine.h
 * @brief Internal asynchronous HTTP engine wrapping libcurl multi and event-loop drivers.
 */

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

/** @brief Opaque asynchronous transfer engine managing a CURLM handle and active transfers. */
typedef struct cm_multi_engine cm_multi_engine_t;

/** @brief Opaque handle representing a single asynchronous HTTP request/retry slot. */
typedef struct cm_multi_xfer cm_multi_xfer_t;

/**
 * @brief Abstract event-loop driver vtable decoupling cm_multi_engine from libuv or custom loops.
 *
 * All callbacks except @c wake_loop are invoked strictly on the event-loop thread.
 * @c wake_loop may be invoked from any thread and must safely marshal a wakeup to
 * the loop thread so it calls cm_multi_engine_process_wakeups().
 */
typedef struct {
    void *driver_ctx; /**< Opaque driver context passed as the first argument to every callback. */

    /**
     * @brief Register, modify, or remove socket readiness interest for libcurl.
     *
     * @param driver_ctx Driver context pointer.
     * @param s          Socket file descriptor.
     * @param what       Bitmask of CURL_POLL_IN, CURL_POLL_OUT, CURL_POLL_INOUT, or CURL_POLL_REMOVE.
     * @param socket_ctx In/out per-socket driver state pointer; engine stores it via curl_multi_assign().
     * @return 0 on success, non-zero on failure.
     */
    int (*watch_socket)(void *driver_ctx, curl_socket_t s, int what, void **socket_ctx);

    /**
     * @brief Schedule or cancel libcurl's multi timeout timer.
     *
     * @param driver_ctx Driver context pointer.
     * @param timeout_ms Delay in milliseconds; < 0 cancels any pending timer, 0 fires on next tick.
     * @return 0 on success, non-zero on failure.
     */
    int (*set_timer)(void *driver_ctx, long timeout_ms);

    /**
     * @brief Wake the event loop from any thread to process pending cancellations.
     *
     * @param driver_ctx Driver context pointer.
     */
    void (*wake_loop)(void *driver_ctx);

    /**
     * @brief Start a one-shot retry backoff timer on the loop thread.
     *
     * @param driver_ctx   Driver context pointer.
     * @param delay_ms     Delay in milliseconds before invoking @p on_fire.
     * @param on_fire      Callback invoked on the loop thread when the timer expires.
     * @param arg          Opaque argument forwarded to @p on_fire.
     * @param timer_handle Output receiving an opaque timer handle for stop_retry_timer().
     * @return 0 on success, non-zero on failure.
     */
    int (*start_retry_timer)(void *driver_ctx, int64_t delay_ms,
                             void (*on_fire)(void *), void *arg, void **timer_handle);

    /**
     * @brief Stop and release a retry timer previously started via start_retry_timer().
     *
     * @param driver_ctx   Driver context pointer.
     * @param timer_handle Timer handle returned by start_retry_timer().
     */
    void (*stop_retry_timer)(void *driver_ctx, void *timer_handle);
} cm_loop_driver_vtable_t;

/**
 * @brief Completion callback invoked when an async transfer finishes, fails, or is cancelled.
 *
 * @param xfer           Completed transfer handle (caller may free it via cm_multi_xfer_free()
 *                       or schedule a retry via cm_multi_xfer_schedule_retry()).
 * @param status         Unified completion status (CM_OK on 2xx/3xx).
 * @param http_resp      Response status, headers, and buffered body (or error body for streams).
 * @param retry_after_ms Parsed Retry-After delay in ms, or 0 if not present.
 * @param request_sent   True if connection was established and not cleared by a pre-send error.
 * @param curl_err_msg   Optional libcurl error string when status came from a CURLcode failure.
 * @param userdata       User pointer supplied in cm_multi_submit_t.
 */
typedef void (*cm_multi_done_fn)(
    cm_multi_xfer_t *xfer,
    cm_status_t status,
    const cm_http_response_t *http_resp,
    int64_t retry_after_ms,
    bool request_sent,
    const char *curl_err_msg,
    void *userdata);

/**
 * @brief Callback invoked on the loop thread when a scheduled retry timer expires.
 *
 * @param xfer     Transfer slot ready to be resubmitted via cm_multi_xfer_resubmit().
 * @param userdata User pointer supplied in cm_multi_submit_t.
 */
typedef void (*cm_multi_retry_fn)(cm_multi_xfer_t *xfer, void *userdata);

/**
 * @brief Submission descriptor for starting a new asynchronous HTTP transfer.
 */
typedef struct {
    const cm_http_request_t *http_req;     /**< HTTP request (copied into xfer before return). */
    const cm_endpoint_config_t *endpoint;  /**< Endpoint transport configuration. */
    size_t max_bytes;                      /**< Body or cumulative stream limit (0 uses defaults). */
    bool stream;                           /**< True for SSE streaming mode, false for buffered. */
    cm_stream_framer_t *framer;            /**< Stream framer used when stream is true. */
    cm_sse_callback_fn sse_cb;             /**< SSE event callback invoked while streaming. */
    void *sse_userdata;                    /**< Opaque userdata passed to sse_cb. */
    cm_multi_done_fn on_done;              /**< Completion callback (invoked on loop thread). */
    cm_multi_retry_fn on_retry;            /**< Retry timer firing callback (invoked on loop thread). */
    void *userdata;                        /**< Opaque userdata forwarded to on_done and on_retry. */
} cm_multi_submit_t;

/**
 * @brief Create an asynchronous multi engine bound to an external event-loop driver.
 *
 * @param pool      Easy handle pool shared with synchronous transport (must outlive engine).
 * @param allocator Optional allocator (falls back to cm_default_allocator() if NULL).
 * @param driver    Event-loop driver vtable; must provide watch_socket and set_timer.
 * @param error     Optional error output populated on invalid arguments or allocation failure.
 * @return Newly created engine instance, or NULL on failure.
 */
CM_API cm_multi_engine_t *cm_multi_engine_create(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    const cm_loop_driver_vtable_t *driver,
    cm_error_t *error);

/**
 * @brief Create a standalone async engine driven by curl_multi_poll and curl_multi_wakeup.
 *
 * Does not require libuv or an external event loop; callers drive progress via
 * cm_multi_engine_poll().
 *
 * @param pool      Easy handle pool (must outlive engine).
 * @param allocator Optional allocator (falls back to cm_default_allocator() if NULL).
 * @param error     Optional error output populated on invalid arguments or allocation failure.
 * @return Newly created builtin-poll engine instance, or NULL on failure.
 */
cm_multi_engine_t *cm_multi_engine_create_builtin(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    cm_error_t *error);

/**
 * @brief Check whether @p engine was created for standalone builtin polling.
 *
 * @param engine Engine instance (may be NULL).
 * @return true if builtin poll mode is enabled, false otherwise.
 */
bool cm_multi_engine_is_builtin(const cm_multi_engine_t *engine);

/**
 * @brief Drive one iteration of a builtin-poll engine (timers, wakeups, I/O, callbacks).
 *
 * Reentrancy-safe: increments in_dispatch while running and defers destruction
 * if cm_multi_engine_destroy() is called from inside a callback.
 *
 * @param engine     Engine created via cm_multi_engine_create_builtin().
 * @param timeout_ms Maximum wait time in ms (-1 defaults to 1000 ms, 0 is non-blocking).
 * @param out_active Optional output receiving remaining active transfer count after polling.
 * @param error      Optional error output populated on invalid engine or curl_multi error.
 * @return CM_OK on success, CM_ERR_INVALID_ARGUMENT if not builtin, or CM_ERR_INTERNAL.
 */
cm_status_t cm_multi_engine_poll(
    cm_multi_engine_t *engine,
    int timeout_ms,
    int *out_active,
    cm_error_t *error);

/**
 * @brief Destroy an asynchronous multi engine.
 *
 * Reentrancy-safe: if invoked while inside an active dispatch call
 * (socket_action, timeout, process_wakeups, or poll), sets pending_destroy
 * and defers actual teardown until the outermost dispatch frame unwinds.
 *
 * @param engine Engine instance to destroy (no-op if NULL).
 */
CM_API void cm_multi_engine_destroy(cm_multi_engine_t *engine);

/**
 * @brief Return the number of currently active or retry-pending transfers.
 *
 * @param engine Engine instance (may be NULL).
 * @return Active transfer count (0 if engine is NULL).
 */
CM_API size_t cm_multi_engine_active_count(const cm_multi_engine_t *engine);

/**
 * @brief Submit a new asynchronous HTTP request to the engine.
 *
 * Must be called on the event-loop thread. Schedules a 0-delay timer rather
 * than pumping curl_multi synchronously so callers avoid reentrant callbacks
 * inside submit().
 *
 * @param engine Target multi engine.
 * @param submit Submission parameters and callbacks.
 * @param error  Optional error output populated on failure.
 * @return Newly allocated transfer handle owned by caller until cm_multi_xfer_free(), or NULL.
 */
cm_multi_xfer_t *cm_multi_engine_submit(
    cm_multi_engine_t *engine,
    const cm_multi_submit_t *submit,
    cm_error_t *error);

/**
 * @brief Reuse an existing transfer slot to issue a retry HTTP request.
 *
 * Must be called on the loop thread, typically from within cm_multi_retry_fn.
 * Checks atomic cancellation first and immediately invokes on_done(CM_ERR_CANCELLED)
 * if cancelled.
 *
 * @param engine   Target multi engine.
 * @param xfer     Existing transfer handle being retried.
 * @param http_req New HTTP request descriptor for the retry attempt.
 * @param endpoint Endpoint configuration.
 * @param error    Optional error output populated on failure.
 * @return CM_OK if re-armed in CURLM, CM_ERR_CANCELLED if cancelled, or CM_ERR_* on error.
 */
cm_status_t cm_multi_xfer_resubmit(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    const cm_http_request_t *http_req,
    const cm_endpoint_config_t *endpoint,
    cm_error_t *error);

/**
 * @brief Schedule a retry backoff timer for a transfer on the event-loop thread.
 *
 * Keeps @p xfer counted in active_count until the retry timer fires or is cancelled.
 *
 * @param engine   Target multi engine.
 * @param xfer     Transfer slot awaiting retry.
 * @param delay_ms Delay before invoking on_retry, in milliseconds.
 * @return CM_OK if timer started, CM_ERR_CANCELLED if already cancelled, or CM_ERR_* on error.
 */
cm_status_t cm_multi_xfer_schedule_retry(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    int64_t delay_ms);

/**
 * @brief Update the stream framer pointer associated with @p xfer.
 *
 * Used by async retry logic when recreating a fresh stream framer prior to resubmit.
 *
 * @param xfer   Transfer handle (no-op if NULL).
 * @param framer New stream framer pointer (or NULL).
 */
void cm_multi_xfer_set_framer(cm_multi_xfer_t *xfer, cm_stream_framer_t *framer);

/**
 * @brief Cancel an asynchronous transfer from any thread.
 *
 * Thread-safe: sets the atomic cancelled flag, pushes @p xfer onto the
 * mutex-protected wakeup queue, and invokes driver.wake_loop() to notify the
 * event-loop thread.
 *
 * @param engine Owning multi engine (no-op if NULL).
 * @param xfer   Transfer handle to cancel (no-op if NULL).
 */
void cm_multi_xfer_cancel(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer);

/**
 * @brief Free a completed or cancelled transfer handle and all its buffers.
 *
 * Unlinks @p xfer from any pending cancel queue (under cancel_lock), stops any
 * active retry timer, detaches and returns the easy handle to the pool, and
 * frees the transfer struct. Must be called on the loop thread after on_done
 * or when cleaning up.
 *
 * @param engine Owning multi engine (no-op if NULL).
 * @param xfer   Transfer handle to free (no-op if NULL).
 */
void cm_multi_xfer_free(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer);

/**
 * @brief Notify the engine of socket readiness events from the loop driver.
 *
 * Must be called on the loop thread. Handles deferred destruction if callbacks
 * trigger cm_multi_engine_destroy().
 *
 * @param engine     Target multi engine.
 * @param s          Ready socket descriptor.
 * @param ev_bitmask Bitmask of CURL_CSELECT_IN, CURL_CSELECT_OUT, CURL_CSELECT_ERR.
 */
CM_API void cm_multi_engine_socket_action(cm_multi_engine_t *engine,
                                          curl_socket_t s, int ev_bitmask);

/**
 * @brief Notify the engine that libcurl's multi timeout has expired.
 *
 * Must be called on the loop thread. Handles deferred destruction if callbacks
 * trigger cm_multi_engine_destroy().
 *
 * @param engine Target multi engine.
 */
CM_API void cm_multi_engine_timeout(cm_multi_engine_t *engine);

/**
 * @brief Drain cross-thread cancellation requests on the loop thread.
 *
 * Must be called on the loop thread when the driver wakeup handle fires.
 * Handles deferred destruction if callbacks trigger cm_multi_engine_destroy().
 *
 * @param engine Target multi engine.
 */
CM_API void cm_multi_engine_process_wakeups(cm_multi_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* CM_MULTI_ENGINE_INTERNAL_H */
