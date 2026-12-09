/**
 * @file cm_multi_engine.c
 * @brief Asynchronous HTTP transfer engine backed by libcurl multi and loop drivers.
 */

#define _POSIX_C_SOURCE 200809L
#include "cm_multi_engine.h"
#include "cm_error.h"
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <time.h>

#define CM_MULTI_DEFAULT_MAX_RESP   (16u * 1024u * 1024u)
#define CM_MULTI_DEFAULT_MAX_STREAM (256u * 1024u * 1024u)
#define CM_MULTI_STREAM_ERR_MAX     (64u * 1024u)

/**
 * @brief State for a single asynchronous HTTP request and its retry lifecycle.
 */
struct cm_multi_xfer {
    cm_multi_engine_t *engine;    /**< Owning multi engine instance. */
    CURL *easy;                   /**< Borrowed libcurl easy handle (NULL when detached). */
    struct curl_slist *headers;   /**< Request headers passed to CURLOPT_HTTPHEADER. */
    char *post_body;              /**< Owned copy of request body kept alive during transfer. */
    char *ca_dup;                 /**< Owned CA bundle path kept alive during transfer. */
    char *proxy_dup;              /**< Owned proxy URL kept alive during transfer. */

    /* Response body and header capture */
    char *buf;                    /**< Dynamically grown response or error body buffer. */
    size_t len;                   /**< Current buffered body length in bytes (excluding NUL). */
    size_t cap;                   /**< Allocated capacity of buf in bytes. */
    size_t max_bytes;             /**< Max response size (or error body size when stream fails). */
    bool aborted_by_size;         /**< True if body/stream exceeded max_bytes or OOM occurred. */

    char **resp_hdrs;             /**< Array of NUL-terminated captured response header lines. */
    size_t resp_hdr_count;        /**< Number of captured header lines. */
    size_t resp_hdr_cap;          /**< Allocated slot capacity of resp_hdrs. */

    /* Streaming state */
    bool stream;                  /**< True for SSE streaming mode, false for buffered mode. */
    cm_stream_framer_t *framer;   /**< Stream framer fed on HTTP < 400 stream chunks. */
    cm_sse_callback_fn sse_cb;    /**< SSE event callback invoked by framer. */
    void *sse_userdata;           /**< Opaque userdata passed to sse_cb. */
    size_t total_fed;             /**< Cumulative payload bytes fed into framer. */
    bool checked_http;            /**< True after checking HTTP status on first stream chunk. */
    bool is_error_body;           /**< True if stream got HTTP >= 400 and switched to 64 KiB error capture. */
    cm_status_t stream_abort_status; /**< Non-CM_OK status returned by framer/callback. */

    /* Transfer lifecycle and cross-thread cancellation */
    _Atomic bool cancelled;       /**< Set atomically from any thread; polled in write/retry paths. */
    bool in_multi;                /**< True while easy handle is registered in engine->multi. */
    bool finished;                /**< Guard preventing duplicate on_done() completion calls. */
    void *retry_timer;            /**< Opaque driver timer handle when awaiting retry backoff. */

    cm_multi_done_fn on_done;     /**< Completion callback invoked on loop thread. */
    cm_multi_retry_fn on_retry;   /**< Retry callback invoked when retry_timer fires. */
    void *userdata;               /**< Opaque caller userdata for on_done and on_retry. */

    struct cm_multi_xfer *next;        /**< Intrusive link in engine->xfers active list. */
    struct cm_multi_xfer *cancel_next; /**< Intrusive link in engine->cancel_head wakeup queue. */
};

/**
 * @brief Software timer node used when the engine runs in standalone builtin_poll mode.
 */
typedef struct cm_builtin_timer {
    int64_t fire_at_ms;           /**< Monotonic deadline in milliseconds. */
    void (*on_fire)(void *);      /**< Timer expiration callback. */
    void *arg;                    /**< Argument passed to on_fire. */
    struct cm_builtin_timer *next; /**< Next timer in engine->timers list. */
} cm_builtin_timer_t;

/**
 * @brief Internal state for the asynchronous libcurl multi engine.
 */
struct cm_multi_engine {
    CURLM *multi;                      /**< Underlying libcurl multi handle. */
    cm_curl_pool_t *pool;              /**< Shared easy handle pool. */
    const cm_allocator_t *allocator;   /**< Allocator used for engine, xfers, and timers. */
    cm_loop_driver_vtable_t driver;    /**< Loop driver callbacks (external or builtin). */
    bool builtin_poll;                 /**< True when using curl_multi_poll/wakeup instead of libuv. */
    cm_builtin_timer_t *timers;        /**< Active retry timers for builtin_poll mode. */

    cm_multi_xfer_t *xfers;            /**< Singly-linked list of active/retry-pending xfers. */
    size_t active_count;               /**< Number of entries currently in xfers. */

    pthread_mutex_t cancel_lock;       /**< Protects cancel_head across caller and loop threads. */
    cm_multi_xfer_t *cancel_head;      /**< Intrusive MPSC queue of xfers awaiting cancellation on loop. */

    int in_dispatch;                   /**< Reentrancy depth counter for loop dispatch functions. */
    bool pending_destroy;              /**< Set if destroy() is called while in_dispatch > 0. */
};

/**
 * @brief Return current monotonic clock timestamp in milliseconds.
 *
 * @return Monotonic milliseconds (falls back to TIME_UTC if CLOCK_MONOTONIC fails).
 */
static int64_t me_monotonic_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    timespec_get(&ts, TIME_UTC);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

/**
 * @brief Builtin driver wake_loop callback interrupting curl_multi_poll() from any thread.
 *
 * @param driver_ctx Pointer to cm_multi_engine_t.
 */
static void builtin_wake_loop(void *driver_ctx) {
    cm_multi_engine_t *e = (cm_multi_engine_t *)driver_ctx;
    if (e && e->multi) {
        /* curl_multi_wakeup is thread-safe and unblocks curl_multi_poll. */
        curl_multi_wakeup(e->multi);
    }
}

/**
 * @brief Builtin driver start_retry_timer callback creating a monotonic timer node.
 *
 * @param driver_ctx   Pointer to cm_multi_engine_t.
 * @param delay_ms     Delay in milliseconds (clamped to >= 0).
 * @param on_fire      Callback invoked when timer expires.
 * @param arg          Argument passed to @p on_fire.
 * @param timer_handle Output receiving the allocated cm_builtin_timer_t*.
 * @return 0 on success, -1 on invalid arguments or OOM.
 */
static int builtin_start_retry_timer(void *driver_ctx, int64_t delay_ms,
                                     void (*on_fire)(void *), void *arg,
                                     void **timer_handle) {
    cm_multi_engine_t *e = (cm_multi_engine_t *)driver_ctx;
    if (!e || !on_fire || !timer_handle) return -1;
    const cm_allocator_t *a = e->allocator;
    cm_builtin_timer_t *t = a->malloc_fn(a->ctx, sizeof(*t));
    if (!t) return -1;
    t->fire_at_ms = me_monotonic_ms() + (delay_ms > 0 ? delay_ms : 0);
    t->on_fire = on_fire;
    t->arg = arg;
    t->next = e->timers;
    e->timers = t;
    *timer_handle = t;
    return 0;
}

/**
 * @brief Builtin driver stop_retry_timer callback unlinking and freeing a timer node.
 *
 * @param driver_ctx   Pointer to cm_multi_engine_t.
 * @param timer_handle Pointer to cm_builtin_timer_t to cancel and free.
 */
static void builtin_stop_retry_timer(void *driver_ctx, void *timer_handle) {
    cm_multi_engine_t *e = (cm_multi_engine_t *)driver_ctx;
    cm_builtin_timer_t *target = (cm_builtin_timer_t *)timer_handle;
    if (!e || !target) return;
    cm_builtin_timer_t **pp = &e->timers;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            break;
        }
        pp = &(*pp)->next;
    }
    e->allocator->free_fn(e->allocator->ctx, target);
}

/**
 * @brief Validate allocator table and fall back to cm_default_allocator() if incomplete.
 *
 * @param a Candidate allocator pointer (may be NULL).
 * @return Valid non-NULL allocator pointer.
 */
static const cm_allocator_t *me_alloc(const cm_allocator_t *a) {
    return (a && a->malloc_fn && a->realloc_fn && a->free_fn)
        ? a : cm_default_allocator();
}

/**
 * @brief Free all captured response header strings on @p x, keeping slot array for reuse.
 *
 * @param x Transfer handle.
 */
static void xfer_clear_hdrs(cm_multi_xfer_t *x) {
    const cm_allocator_t *a = x->engine->allocator;
    if (x->resp_hdrs) {
        for (size_t i = 0; i < x->resp_hdr_count; i++) {
            a->free_fn(a->ctx, x->resp_hdrs[i]);
        }
        x->resp_hdr_count = 0;
    }
}

/**
 * @brief Release per-attempt request/response buffers so @p x can be freed or resubmitted.
 *
 * @param x Transfer handle.
 */
static void xfer_reset_buffers(cm_multi_xfer_t *x) {
    const cm_allocator_t *a = x->engine->allocator;
    if (x->headers) { cm_transport_free_headers(x->headers); x->headers = NULL; }
    if (x->post_body) { a->free_fn(a->ctx, x->post_body); x->post_body = NULL; }
    if (x->ca_dup) { a->free_fn(a->ctx, x->ca_dup); x->ca_dup = NULL; }
    if (x->proxy_dup) { a->free_fn(a->ctx, x->proxy_dup); x->proxy_dup = NULL; }
    if (x->buf) { a->free_fn(a->ctx, x->buf); x->buf = NULL; }
    x->len = 0; x->cap = 0;
    x->aborted_by_size = false;
    x->total_fed = 0;
    x->checked_http = false;
    x->is_error_body = false;
    x->stream_abort_status = CM_OK;
    xfer_clear_hdrs(x);
}

/**
 * @brief Grow x->buf exponentially up to x->max_bytes to fit at least @p need bytes.
 *
 * @param x    Transfer handle.
 * @param need Minimum required buffer size in bytes.
 * @return true on success, false (setting x->aborted_by_size) on size limit or OOM.
 */
static bool xfer_grow(cm_multi_xfer_t *x, size_t need) {
    if (need <= x->cap) return true;
    if (need > x->max_bytes) { x->aborted_by_size = true; return false; }
    size_t cap = x->cap ? x->cap : 4096;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    if (cap > x->max_bytes) cap = x->max_bytes;
    if (cap < need) { x->aborted_by_size = true; return false; }
    const cm_allocator_t *a = x->engine->allocator;
    char *nb = a->realloc_fn(a->ctx, x->buf, cap);
    if (!nb) { x->aborted_by_size = true; return false; }
    x->buf = nb;
    x->cap = cap;
    return true;
}

/**
 * @brief libcurl CURLOPT_HEADERFUNCTION callback capturing final response headers.
 *
 * Resets previously stored headers whenever a new "HTTP/" status line appears
 * (e.g. across redirects) and appends non-empty header lines best-effort.
 *
 * @param buffer Header line bytes.
 * @param size   Element size (always 1).
 * @param nmemb  Byte count of the header line.
 * @param ud     Pointer to cm_multi_xfer_t.
 * @return Total bytes consumed (@p size * @p nmemb).
 */
static size_t multi_header_cb(const char *buffer, size_t size, size_t nmemb, void *ud) {
    cm_multi_xfer_t *x = (cm_multi_xfer_t *)ud;
    size_t total = size * nmemb;
    size_t len = total;
    while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n')) len--;
    if (len >= 5 && memcmp(buffer, "HTTP/", 5) == 0) {
        /* New HTTP response hop (redirect): discard prior hop headers. */
        xfer_clear_hdrs(x);
        return total;
    }
    if (len > 0) {
        const cm_allocator_t *a = x->engine->allocator;
        if (x->resp_hdr_count == x->resp_hdr_cap) {
            size_t cap = x->resp_hdr_cap ? x->resp_hdr_cap * 2 : 8;
            char **nb = a->realloc_fn(a->ctx, x->resp_hdrs, sizeof(char *) * cap);
            if (!nb) return total;
            x->resp_hdrs = nb;
            x->resp_hdr_cap = cap;
        }
        char *dup = a->malloc_fn(a->ctx, len + 1);
        if (dup) {
            memcpy(dup, buffer, len);
            dup[len] = '\0';
            x->resp_hdrs[x->resp_hdr_count++] = dup;
        }
    }
    return total;
}

/**
 * @brief libcurl CURLOPT_WRITEFUNCTION callback for buffered and streaming multi transfers.
 *
 * Checks atomic cancellation first. In streaming mode, inspects HTTP status on
 * the first chunk and switches HTTP >= 400 responses into a 64 KiB bounded error
 * body buffer instead of feeding the SSE stream framer.
 *
 * @param ptr   Incoming response payload chunk.
 * @param size  Element size.
 * @param nmemb Number of elements.
 * @param ud    Pointer to cm_multi_xfer_t.
 * @return Bytes consumed, or 0 to abort the easy transfer.
 */
static size_t multi_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    cm_multi_xfer_t *x = (cm_multi_xfer_t *)ud;
    size_t total = size * nmemb;
    /* Fast atomic check so cross-thread cancellation aborts I/O immediately. */
    if (atomic_load(&x->cancelled)) return 0;

    if (!x->stream) {
        if (!xfer_grow(x, x->len + total + 1)) return 0;
        memcpy(x->buf + x->len, ptr, total);
        x->len += total;
        x->buf[x->len] = '\0';
        return total;
    }

    if (!x->checked_http) {
        x->checked_http = true;
        long code = 0;
        curl_easy_getinfo(x->easy, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 300) {
            /* Non-2xx streaming response: switch to bounded error body capture. */
            x->is_error_body = true;
            x->max_bytes = CM_MULTI_STREAM_ERR_MAX;
        }
    }
    if (x->is_error_body) {
        /* Cap error body at 64 KiB while still returning total to drain socket cleanly. */
        if (x->len + total + 1 <= x->max_bytes && xfer_grow(x, x->len + total + 1)) {
            memcpy(x->buf + x->len, ptr, total);
            x->len += total;
            x->buf[x->len] = '\0';
        }
        return total;
    }
    if (x->total_fed + total > x->max_bytes) {
        x->aborted_by_size = true;
        return 0;
    }
    x->total_fed += total;
    cm_status_t frc = cm_stream_framer_feed(x->framer, ptr, total, x->sse_cb, x->sse_userdata);
    if (frc != CM_OK) {
        x->stream_abort_status = frc;
        return 0;
    }
    return total;
}

/**
 * @brief libcurl CURLMOPT_SOCKETFUNCTION callback forwarding socket watch updates to driver.
 *
 * @param easy    Easy handle associated with @p s (unused).
 * @param s       Socket file descriptor.
 * @param what    CURL_POLL_* action bitmask.
 * @param userp   Pointer to cm_multi_engine_t.
 * @param socketp Existing per-socket context stored via curl_multi_assign().
 * @return Always 0.
 */
static int multi_socket_cb(CURL *easy, curl_socket_t s, int what, void *userp, void *socketp) {
    (void)easy;
    cm_multi_engine_t *e = (cm_multi_engine_t *)userp;
    if (what == CURL_POLL_REMOVE) {
        if (socketp != NULL && e->driver.watch_socket) {
            void *ctx = socketp;
            e->driver.watch_socket(e->driver.driver_ctx, s, what, &ctx);
        }
        curl_multi_assign(e->multi, s, NULL);
        return 0;
    }
    void *ctx = socketp;
    if (e->driver.watch_socket) {
        e->driver.watch_socket(e->driver.driver_ctx, s, what, &ctx);
        if (ctx != socketp) {
            curl_multi_assign(e->multi, s, ctx);
        }
    }
    return 0;
}

/**
 * @brief libcurl CURLMOPT_TIMERFUNCTION callback forwarding timeout updates to driver.
 *
 * @param multi      CURLM handle (unused).
 * @param timeout_ms Requested delay in ms (-1 cancels timer).
 * @param userp      Pointer to cm_multi_engine_t.
 * @return Driver set_timer return code, or 0 if unset.
 */
static int multi_timer_cb(CURLM *multi, long timeout_ms, void *userp) {
    (void)multi;
    cm_multi_engine_t *e = (cm_multi_engine_t *)userp;
    if (e->driver.set_timer) {
        return e->driver.set_timer(e->driver.driver_ctx, timeout_ms);
    }
    return 0;
}

cm_multi_engine_t *cm_multi_engine_create(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    const cm_loop_driver_vtable_t *driver,
    cm_error_t *error)
{
    const cm_allocator_t *a = me_alloc(allocator);
    if (!pool || !driver || !driver->watch_socket || !driver->set_timer) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "invalid multi engine arguments");
        }
        return NULL;
    }

    cm_multi_engine_t *e = a->malloc_fn(a->ctx, sizeof(*e));
    if (!e) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(e, 0, sizeof(*e));
    e->pool = pool;
    e->allocator = a;
    e->driver = *driver;
    pthread_mutex_init(&e->cancel_lock, NULL);

    e->multi = curl_multi_init();
    if (!e->multi) {
        pthread_mutex_destroy(&e->cancel_lock);
        a->free_fn(a->ctx, e);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }

    curl_multi_setopt(e->multi, CURLMOPT_SOCKETFUNCTION, multi_socket_cb);
    curl_multi_setopt(e->multi, CURLMOPT_SOCKETDATA, e);
    curl_multi_setopt(e->multi, CURLMOPT_TIMERFUNCTION, multi_timer_cb);
    curl_multi_setopt(e->multi, CURLMOPT_TIMERDATA, e);

    return e;
}

cm_multi_engine_t *cm_multi_engine_create_builtin(
    cm_curl_pool_t *pool,
    const cm_allocator_t *allocator,
    cm_error_t *error)
{
    const cm_allocator_t *a = me_alloc(allocator);
    if (!pool) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "pool is NULL");
        }
        return NULL;
    }
    cm_multi_engine_t *e = a->malloc_fn(a->ctx, sizeof(*e));
    if (!e) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(e, 0, sizeof(*e));
    e->pool = pool;
    e->allocator = a;
    e->builtin_poll = true;
    e->driver.driver_ctx = e;
    e->driver.wake_loop = builtin_wake_loop;
    e->driver.start_retry_timer = builtin_start_retry_timer;
    e->driver.stop_retry_timer = builtin_stop_retry_timer;
    pthread_mutex_init(&e->cancel_lock, NULL);

    e->multi = curl_multi_init();
    if (!e->multi) {
        pthread_mutex_destroy(&e->cancel_lock);
        a->free_fn(a->ctx, e);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    return e;
}

bool cm_multi_engine_is_builtin(const cm_multi_engine_t *engine) {
    return engine != NULL && engine->builtin_poll;
}

void cm_multi_engine_destroy(cm_multi_engine_t *engine) {
    if (!engine) return;
    if (engine->in_dispatch > 0) {
        /* Defer cleanup until the active dispatch frame finishes unwinding. */
        engine->pending_destroy = true;
        return;
    }
    while (engine->timers) {
        cm_builtin_timer_t *t = engine->timers;
        engine->timers = t->next;
        engine->allocator->free_fn(engine->allocator->ctx, t);
    }
    if (engine->multi) curl_multi_cleanup(engine->multi);
    pthread_mutex_destroy(&engine->cancel_lock);
    engine->allocator->free_fn(engine->allocator->ctx, engine);
}

size_t cm_multi_engine_active_count(const cm_multi_engine_t *engine) {
    return engine ? engine->active_count : 0;
}

/**
 * @brief Remove @p x's easy handle from engine->multi (if attached) and return it to the pool.
 *
 * @param e Multi engine.
 * @param x Transfer handle.
 */
static void detach_and_return_easy(cm_multi_engine_t *e, cm_multi_xfer_t *x) {
    if (x->in_multi && x->easy) {
        curl_multi_remove_handle(e->multi, x->easy);
        x->in_multi = false;
    }
    if (x->easy) {
        cm_curl_pool_return(e->pool, x->easy);
        x->easy = NULL;
    }
}

/**
 * @brief Unlink @p x from engine->xfers and decrement active_count.
 *
 * @param e Multi engine.
 * @param x Transfer handle to remove.
 */
static void remove_xfer_from_list(cm_multi_engine_t *e, cm_multi_xfer_t *x) {
    cm_multi_xfer_t **pp = &e->xfers;
    while (*pp) {
        if (*pp == x) {
            *pp = x->next;
            if (e->active_count > 0) e->active_count--;
            return;
        }
        pp = &(*pp)->next;
    }
}

/**
 * @brief Finalize a transfer once, unlink it from active tracking, and invoke on_done.
 *
 * @param e              Multi engine.
 * @param x              Transfer handle.
 * @param status         Unified completion status.
 * @param http_status    HTTP response code (0 if none).
 * @param retry_after_ms Parsed Retry-After delay in ms.
 * @param sent           True if request reached/connected to peer.
 * @param curl_err       Optional libcurl error message string.
 */
static void complete_xfer(cm_multi_engine_t *e, cm_multi_xfer_t *x,
                          cm_status_t status, long http_status,
                          int64_t retry_after_ms, bool sent,
                          const char *curl_err) {
    if (x->finished) return;
    x->finished = true;
    remove_xfer_from_list(e, x);

    cm_http_response_t resp = {
        .http_status = http_status,
        .headers = x->resp_hdrs,
        .header_count = x->resp_hdr_count,
        .body = x->buf,
        .body_len = x->len,
    };
    if (x->on_done) {
        x->on_done(x, status, &resp, retry_after_ms, sent, curl_err, x->userdata);
    }
}

/**
 * @brief Drain completed CURLMSG_DONE messages from engine->multi and dispatch completions.
 *
 * Stops early if a callback triggers deferred engine destruction (pending_destroy).
 *
 * @param e Multi engine.
 */
static void drain_multi_messages(cm_multi_engine_t *e) {
    int msgs_left = 0;
    CURLMsg *msg;
    while (!e->pending_destroy &&
           (msg = curl_multi_info_read(e->multi, &msgs_left)) != NULL) {
        if (msg->msg != CURLMSG_DONE) continue;
        CURL *easy = msg->easy_handle;
        CURLcode rc = msg->data.result;
        cm_multi_xfer_t *x = NULL;
        curl_easy_getinfo(easy, CURLINFO_PRIVATE, &x);
        if (!x) continue;

        double conn_t = -1;
        curl_easy_getinfo(easy, CURLINFO_CONNECT_TIME, &conn_t);
        bool sent = conn_t > 0;
        long http_status = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_status);

        detach_and_return_easy(e, x);

        cm_http_response_t tmp_resp = {
            .http_status = http_status,
            .headers = x->resp_hdrs,
            .header_count = x->resp_hdr_count,
            .body = x->buf,
            .body_len = x->len,
        };
        int64_t retry_after_ms = cm_transport_parse_retry_after_ms(&tmp_resp);

        cm_status_t status;
        const char *cerr = NULL;
        if (atomic_load(&x->cancelled)) {
            status = CM_ERR_CANCELLED;
        } else if (x->aborted_by_size) {
            status = CM_ERR_INTERNAL;
        } else if (x->stream_abort_status != CM_OK) {
            status = x->stream_abort_status;
        } else if (rc != CURLE_OK) {
            status = cm_transport_map_curl_error(rc, &sent);
            cerr = curl_easy_strerror(rc);
        } else if (http_status >= 300) {
            status = cm_status_from_http(http_status);
        } else {
            status = CM_OK;
            if (x->stream && x->framer) {
                /* Flush any trailing SSE event buffered without a final blank line. */
                cm_status_t frc = cm_stream_framer_flush(x->framer, x->sse_cb, x->sse_userdata);
                if (frc != CM_OK) status = frc;
            }
        }
        complete_xfer(e, x, status, http_status, retry_after_ms, sent, cerr);
    }
}

/**
 * @brief Borrow an easy handle, configure options from @p req / @p ep, and add it to multi.
 *
 * Schedules a 0-ms driver timer so curl_multi_socket_action runs on the next
 * event-loop tick, avoiding synchronous reentrancy inside submit/resubmit.
 *
 * @param e     Multi engine.
 * @param x     Transfer slot to configure.
 * @param req   HTTP request descriptor.
 * @param ep    Endpoint transport configuration.
 * @param error Optional error output on pool, allocation, or curl_multi failure.
 * @return CM_OK on success, or CM_ERR_* on failure.
 */
static cm_status_t setup_easy_for_xfer(cm_multi_engine_t *e, cm_multi_xfer_t *x,
                                       const cm_http_request_t *req,
                                       const cm_endpoint_config_t *ep,
                                       cm_error_t *error) {
    CURL *h = cm_curl_pool_borrow(e->pool, error);
    if (!h) return error ? error->code : CM_ERR_NO_MEMORY;

    xfer_reset_buffers(x);
    x->easy = h;
    x->headers = cm_transport_build_headers(req, ep);
    x->finished = false;

    if (req->body && req->body_len > 0) {
        const cm_allocator_t *a = e->allocator;
        x->post_body = a->malloc_fn(a->ctx, req->body_len + 1);
        if (!x->post_body) {
            cm_curl_pool_return(e->pool, h);
            x->easy = NULL;
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
        memcpy(x->post_body, req->body, req->body_len);
        x->post_body[req->body_len] = '\0';
    }

    curl_easy_setopt(h, CURLOPT_PRIVATE, x);
    curl_easy_setopt(h, CURLOPT_URL, req->url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, x->headers);
    if (req->method && strcmp(req->method, "POST") == 0) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, x->post_body ? x->post_body : "");
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_len);
    } else if (req->method) {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, req->method);
        if (x->post_body && req->body_len > 0) {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, x->post_body);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_len);
        }
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, multi_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, x);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, multi_header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, x);
    cm_transport_apply_endpoint_opts(h, ep, x->stream, e->allocator,
                                     &x->ca_dup, &x->proxy_dup);

    CURLMcode mc = curl_multi_add_handle(e->multi, h);
    if (mc != CURLM_OK) {
        cm_curl_pool_return(e->pool, h);
        x->easy = NULL;
        if (error) {
            error->code = CM_ERR_INTERNAL;
            cm_error_set_message(error, curl_multi_strerror(mc));
        }
        return CM_ERR_INTERNAL;
    }
    x->in_multi = true;
    /* Trigger the loop to run curl_multi_socket_action on next tick, avoiding synchronous reentrancy in submit. */
    if (e->driver.set_timer) {
        e->driver.set_timer(e->driver.driver_ctx, 0);
    }
    return CM_OK;
}

cm_multi_xfer_t *cm_multi_engine_submit(
    cm_multi_engine_t *engine,
    const cm_multi_submit_t *submit,
    cm_error_t *error)
{
    if (!engine || !submit || !submit->http_req || !submit->endpoint) {
        if (error) error->code = CM_ERR_INVALID_ARGUMENT;
        return NULL;
    }
    const cm_allocator_t *a = engine->allocator;
    cm_multi_xfer_t *x = a->malloc_fn(a->ctx, sizeof(*x));
    if (!x) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(x, 0, sizeof(*x));
    x->engine = engine;
    x->stream = submit->stream;
    x->max_bytes = submit->max_bytes
        ? submit->max_bytes
        : (submit->stream ? CM_MULTI_DEFAULT_MAX_STREAM : CM_MULTI_DEFAULT_MAX_RESP);
    x->framer = submit->framer;
    x->sse_cb = submit->sse_cb;
    x->sse_userdata = submit->sse_userdata;
    x->on_done = submit->on_done;
    x->on_retry = submit->on_retry;
    x->userdata = submit->userdata;
    atomic_init(&x->cancelled, false);

    x->next = engine->xfers;
    engine->xfers = x;
    engine->active_count++;

    if (setup_easy_for_xfer(engine, x, submit->http_req, submit->endpoint, error) != CM_OK) {
        /* Guard against immediate completion if a driver synchronously ran curl_multi_socket_action. */
        if (!x->finished) {
            remove_xfer_from_list(engine, x);
            cm_multi_xfer_free(engine, x);
        }
        return NULL;
    }
    return x;
}

void cm_multi_xfer_set_framer(cm_multi_xfer_t *xfer, cm_stream_framer_t *framer) {
    if (xfer != NULL) {
        xfer->framer = framer;
    }
}

cm_status_t cm_multi_xfer_resubmit(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    const cm_http_request_t *http_req,
    const cm_endpoint_config_t *endpoint,
    cm_error_t *error)
{
    if (!engine || !xfer || !http_req || !endpoint) return CM_ERR_INVALID_ARGUMENT;
    if (atomic_load(&xfer->cancelled)) {
        if (error) {
            error->code = CM_ERR_CANCELLED;
            cm_error_set_message(error, "cancelled");
        }
        return CM_ERR_CANCELLED;
    }
    xfer->next = engine->xfers;
    engine->xfers = xfer;
    engine->active_count++;
    cm_status_t rc = setup_easy_for_xfer(engine, xfer, http_req, endpoint, error);
    if (rc != CM_OK && !xfer->finished) {
        remove_xfer_from_list(engine, xfer);
    }
    return rc;
}

/**
 * @brief Loop-thread callback invoked when a transfer's retry backoff timer fires.
 *
 * @param arg Pointer to cm_multi_xfer_t.
 */
static void on_retry_timer_fire(void *arg) {
    cm_multi_xfer_t *x = (cm_multi_xfer_t *)arg;
    cm_multi_engine_t *e = x->engine;
    if (x->retry_timer && e->driver.stop_retry_timer) {
        e->driver.stop_retry_timer(e->driver.driver_ctx, x->retry_timer);
        x->retry_timer = NULL;
    }
    if (atomic_load(&x->cancelled)) {
        complete_xfer(e, x, CM_ERR_CANCELLED, 0, 0, false, NULL);
        return;
    }
    remove_xfer_from_list(e, x);
    if (x->on_retry) {
        x->on_retry(x, x->userdata);
    }
}

cm_status_t cm_multi_xfer_schedule_retry(
    cm_multi_engine_t *engine,
    cm_multi_xfer_t *xfer,
    int64_t delay_ms)
{
    if (!engine || !xfer || !engine->driver.start_retry_timer) return CM_ERR_UNSUPPORTED;
    if (atomic_load(&xfer->cancelled)) {
        return CM_ERR_CANCELLED;
    }
    /* Keep xfer in the active list until the retry timer fires or is cancelled. */
    xfer->finished = false;
    xfer->next = engine->xfers;
    engine->xfers = xfer;
    engine->active_count++;

    if (engine->driver.start_retry_timer(engine->driver.driver_ctx, delay_ms,
                                         on_retry_timer_fire, xfer,
                                         &xfer->retry_timer) != 0) {
        remove_xfer_from_list(engine, xfer);
        return CM_ERR_INTERNAL;
    }
    return CM_OK;
}

void cm_multi_xfer_cancel(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer) {
    if (!engine || !xfer) return;
    /* Set atomic flag first so concurrent callbacks observe cancellation immediately. */
    atomic_store(&xfer->cancelled, true);
    /* Enqueue onto the loop wakeup list (deduplicated) under cancel_lock. */
    pthread_mutex_lock(&engine->cancel_lock);
    bool queued = false;
    for (cm_multi_xfer_t *p = engine->cancel_head; p != NULL; p = p->cancel_next) {
        if (p == xfer) { queued = true; break; }
    }
    if (!queued) {
        xfer->cancel_next = engine->cancel_head;
        engine->cancel_head = xfer;
    }
    pthread_mutex_unlock(&engine->cancel_lock);
    if (engine->driver.wake_loop) {
        engine->driver.wake_loop(engine->driver.driver_ctx);
    }
}

void cm_multi_xfer_free(cm_multi_engine_t *engine, cm_multi_xfer_t *xfer) {
    if (!engine || !xfer) return;
    /* Ensure xfer is unlinked from cancel_head before freeing to avoid dangling pointers. */
    pthread_mutex_lock(&engine->cancel_lock);
    cm_multi_xfer_t **cp = &engine->cancel_head;
    while (*cp != NULL) {
        if (*cp == xfer) {
            *cp = xfer->cancel_next;
            xfer->cancel_next = NULL;
            break;
        }
        cp = &(*cp)->cancel_next;
    }
    pthread_mutex_unlock(&engine->cancel_lock);

    if (xfer->retry_timer && engine->driver.stop_retry_timer) {
        engine->driver.stop_retry_timer(engine->driver.driver_ctx, xfer->retry_timer);
        xfer->retry_timer = NULL;
    }
    detach_and_return_easy(engine, xfer);
    xfer_reset_buffers(xfer);
    if (xfer->resp_hdrs) {
        engine->allocator->free_fn(engine->allocator->ctx, xfer->resp_hdrs);
    }
    engine->allocator->free_fn(engine->allocator->ctx, xfer);
}

void cm_multi_engine_socket_action(cm_multi_engine_t *engine,
                                   curl_socket_t s, int ev_bitmask) {
    if (!engine || !engine->multi || engine->pending_destroy) return;
    engine->in_dispatch++;
    int running = 0;
    curl_multi_socket_action(engine->multi, s, ev_bitmask, &running);
    drain_multi_messages(engine);
    engine->in_dispatch--;
    if (engine->in_dispatch == 0 && engine->pending_destroy) {
        cm_multi_engine_destroy(engine);
    }
}

void cm_multi_engine_timeout(cm_multi_engine_t *engine) {
    if (!engine || !engine->multi || engine->pending_destroy) return;
    engine->in_dispatch++;
    int running = 0;
    curl_multi_socket_action(engine->multi, CURL_SOCKET_TIMEOUT, 0, &running);
    drain_multi_messages(engine);
    engine->in_dispatch--;
    if (engine->in_dispatch == 0 && engine->pending_destroy) {
        cm_multi_engine_destroy(engine);
    }
}

void cm_multi_engine_process_wakeups(cm_multi_engine_t *engine) {
    if (!engine || engine->pending_destroy) return;
    engine->in_dispatch++;
    /* Steal the pending cancel list atomically under lock so loop callbacks don't hold cancel_lock. */
    pthread_mutex_lock(&engine->cancel_lock);
    cm_multi_xfer_t *list = engine->cancel_head;
    engine->cancel_head = NULL;
    pthread_mutex_unlock(&engine->cancel_lock);

    while (list != NULL) {
        cm_multi_xfer_t *x = list;
        list = x->cancel_next;
        x->cancel_next = NULL;

        if (engine->pending_destroy) continue;

        /* Only cancel transfers that are still present and unfinished in engine->xfers. */
        bool active = false;
        for (cm_multi_xfer_t *p = engine->xfers; p != NULL; p = p->next) {
            if (p == x) { active = true; break; }
        }
        if (!active || x->finished) continue;

        if (x->retry_timer && engine->driver.stop_retry_timer) {
            engine->driver.stop_retry_timer(engine->driver.driver_ctx, x->retry_timer);
            x->retry_timer = NULL;
        }
        detach_and_return_easy(engine, x);
        complete_xfer(engine, x, CM_ERR_CANCELLED, 0, 0, false, NULL);
    }
    engine->in_dispatch--;
    if (engine->in_dispatch == 0 && engine->pending_destroy) {
        cm_multi_engine_destroy(engine);
    }
}

/**
 * @brief Fire all expired builtin retry timers up to the current monotonic time.
 *
 * Re-scans from the head on each iteration because a timer callback may mutate
 * engine->timers (e.g. cancelling or scheduling timers) or trigger pending_destroy.
 *
 * @param e Multi engine running in builtin_poll mode.
 */
static void builtin_fire_due_timers(cm_multi_engine_t *e) {
    while (!e->pending_destroy) {
        int64_t now = me_monotonic_ms();
        cm_builtin_timer_t **pp = &e->timers;
        cm_builtin_timer_t *due = NULL;
        while (*pp) {
            if ((*pp)->fire_at_ms <= now) {
                due = *pp;
                *pp = due->next;
                due->next = NULL;
                break;
            }
            pp = &(*pp)->next;
        }
        if (!due) break;
        void (*fn)(void *) = due->on_fire;
        void *arg = due->arg;
        fn(arg);
    }
}

/**
 * @brief Compute the effective poll timeout clamped by the earliest pending retry timer.
 *
 * @param e          Multi engine running in builtin_poll mode.
 * @param timeout_ms Caller-requested timeout in ms (< 0 defaults to 1000 ms).
 * @return Effective non-negative wait duration in milliseconds for curl_multi_poll().
 */
static int builtin_compute_wait_ms(cm_multi_engine_t *e, int timeout_ms) {
    int wait_ms = (timeout_ms < 0) ? 1000 : timeout_ms;
    int64_t now = me_monotonic_ms();
    for (cm_builtin_timer_t *t = e->timers; t != NULL; t = t->next) {
        int64_t rem = t->fire_at_ms - now;
        if (rem <= 0) return 0;
        if (rem < (int64_t)wait_ms) {
            wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
        }
    }
    return wait_ms;
}

cm_status_t cm_multi_engine_poll(
    cm_multi_engine_t *engine,
    int timeout_ms,
    int *out_active,
    cm_error_t *error)
{
    if (!engine || !engine->builtin_poll || !engine->multi || engine->pending_destroy) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is not configured for builtin polling");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    engine->in_dispatch++;
    cm_multi_engine_process_wakeups(engine);
    builtin_fire_due_timers(engine);

    int running = 0;
    CURLMcode mc = curl_multi_perform(engine->multi, &running);
    drain_multi_messages(engine);

    if (mc == CURLM_OK && !engine->pending_destroy &&
        engine->active_count > 0 && timeout_ms != 0) {
        int wait_ms = builtin_compute_wait_ms(engine, timeout_ms);
        if (wait_ms > 0) {
            mc = curl_multi_poll(engine->multi, NULL, 0, wait_ms, NULL);
        }
        if (mc == CURLM_OK && !engine->pending_destroy) {
            cm_multi_engine_process_wakeups(engine);
            builtin_fire_due_timers(engine);
            mc = curl_multi_perform(engine->multi, &running);
            drain_multi_messages(engine);
        }
    }

    if (out_active != NULL) {
        *out_active = (int)engine->active_count;
    }
    cm_status_t rc = (mc == CURLM_OK) ? CM_OK : CM_ERR_INTERNAL;
    if (rc != CM_OK && error) {
        error->code = rc;
        cm_error_set_message(error, curl_multi_strerror(mc));
    } else if (error) {
        error->code = CM_OK;
    }

    engine->in_dispatch--;
    if (engine->in_dispatch == 0 && engine->pending_destroy) {
        cm_multi_engine_destroy(engine);
    }
    return rc;
}
