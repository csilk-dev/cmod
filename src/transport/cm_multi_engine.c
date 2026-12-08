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

struct cm_multi_xfer {
    cm_multi_engine_t *engine;
    CURL *easy;
    struct curl_slist *headers;
    char *post_body;
    char *ca_dup;
    char *proxy_dup;

    /* 响应体与头 */
    char *buf;
    size_t len;
    size_t cap;
    size_t max_bytes;
    bool aborted_by_size;

    char **resp_hdrs;
    size_t resp_hdr_count;
    size_t resp_hdr_cap;

    /* 流式 */
    bool stream;
    cm_stream_framer_t *framer;
    cm_sse_callback_fn sse_cb;
    void *sse_userdata;
    size_t total_fed;
    bool checked_http;
    bool is_error_body;
    cm_status_t stream_abort_status;

    /* 状态与取消 */
    _Atomic bool cancelled;
    bool in_multi;
    bool finished;
    void *retry_timer;

    cm_multi_done_fn on_done;
    cm_multi_retry_fn on_retry;
    void *userdata;

    struct cm_multi_xfer *next;
    struct cm_multi_xfer *cancel_next;
};

typedef struct cm_builtin_timer {
    int64_t fire_at_ms;
    void (*on_fire)(void *);
    void *arg;
    struct cm_builtin_timer *next;
} cm_builtin_timer_t;

struct cm_multi_engine {
    CURLM *multi;
    cm_curl_pool_t *pool;
    const cm_allocator_t *allocator;
    cm_loop_driver_vtable_t driver;
    bool builtin_poll;
    cm_builtin_timer_t *timers;

    cm_multi_xfer_t *xfers;
    size_t active_count;

    pthread_mutex_t cancel_lock;
    cm_multi_xfer_t *cancel_head;

    int in_dispatch;
    bool pending_destroy;
};

static int64_t me_monotonic_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    timespec_get(&ts, TIME_UTC);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void builtin_wake_loop(void *driver_ctx) {
    cm_multi_engine_t *e = (cm_multi_engine_t *)driver_ctx;
    if (e && e->multi) {
        curl_multi_wakeup(e->multi);
    }
}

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

static const cm_allocator_t *me_alloc(const cm_allocator_t *a) {
    return (a && a->malloc_fn && a->realloc_fn && a->free_fn)
        ? a : cm_default_allocator();
}

static void xfer_clear_hdrs(cm_multi_xfer_t *x) {
    const cm_allocator_t *a = x->engine->allocator;
    if (x->resp_hdrs) {
        for (size_t i = 0; i < x->resp_hdr_count; i++) {
            a->free_fn(a->ctx, x->resp_hdrs[i]);
        }
        x->resp_hdr_count = 0;
    }
}

static void xfer_reset_buffers(cm_multi_xfer_t *x) {
    const cm_allocator_t *a = x->engine->allocator;
    if (x->headers) { curl_slist_free_all(x->headers); x->headers = NULL; }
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

static size_t multi_header_cb(const char *buffer, size_t size, size_t nmemb, void *ud) {
    cm_multi_xfer_t *x = (cm_multi_xfer_t *)ud;
    size_t total = size * nmemb;
    size_t len = total;
    while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n')) len--;
    if (len >= 5 && memcmp(buffer, "HTTP/", 5) == 0) {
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

static size_t multi_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    cm_multi_xfer_t *x = (cm_multi_xfer_t *)ud;
    size_t total = size * nmemb;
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
        if (code >= 400) {
            x->is_error_body = true;
            x->max_bytes = CM_MULTI_STREAM_ERR_MAX;
        }
    }
    if (x->is_error_body) {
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
        } else if (http_status >= 400) {
            status = cm_status_from_http(http_status);
        } else {
            status = CM_OK;
            if (x->stream && x->framer) {
                cm_status_t frc = cm_stream_framer_flush(x->framer, x->sse_cb, x->sse_userdata);
                if (frc != CM_OK) status = frc;
            }
        }
        complete_xfer(e, x, status, http_status, retry_after_ms, sent, cerr);
    }
}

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
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)req->body_len);
    } else if (req->method) {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, req->method);
        if (x->post_body && req->body_len > 0) {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, x->post_body);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)req->body_len);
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
    /* 触发事件循环在下一 tick 执行 curl_multi_socket_action，避免 submit 内同步重入 */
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
        /* 注意：setup_easy_for_xfer 中若 curl_multi_socket_action 立即完成则会走 complete_xfer */
        if (!x->finished) {
            remove_xfer_from_list(engine, x);
            cm_multi_xfer_free(engine, x);
        }
        return NULL;
    }
    return x;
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
        complete_xfer(engine, xfer, CM_ERR_CANCELLED, 0, 0, false, NULL);
        return CM_ERR_CANCELLED;
    }
    xfer->next = engine->xfers;
    engine->xfers = xfer;
    engine->active_count++;
    return setup_easy_for_xfer(engine, xfer, http_req, endpoint, error);
}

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
        complete_xfer(engine, xfer, CM_ERR_CANCELLED, 0, 0, false, NULL);
        return CM_ERR_CANCELLED;
    }
    /* 保持在 active 链表中直至重试完成 */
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
    atomic_store(&xfer->cancelled, true);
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
    pthread_mutex_lock(&engine->cancel_lock);
    cm_multi_xfer_t *list = engine->cancel_head;
    engine->cancel_head = NULL;
    pthread_mutex_unlock(&engine->cancel_lock);

    while (list != NULL) {
        cm_multi_xfer_t *x = list;
        list = x->cancel_next;
        x->cancel_next = NULL;

        if (engine->pending_destroy) continue;

        /* 仅处理当前仍活跃的 xfer */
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
