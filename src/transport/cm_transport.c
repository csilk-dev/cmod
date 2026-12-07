/*
 * Transport 层：仅负责 HTTP/TLS/连接池/超时/取消，不理解模型语义。
 * 认证 Header 已由 Adapter 注入 cm_http_request_t，Transport 不解析密钥。
 */
#include "cm_transport.h"
#include "cm_curl_pool.h"
#include <curl/curl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define CM_DEFAULT_MAX_RESPONSE (16u * 1024u * 1024u)
#define CM_DEFAULT_MAX_STREAM   (256u * 1024u * 1024u)

/* ========================================================================
 * 每请求上下文
 * ======================================================================== */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    size_t max_bytes;
    cm_cancel_token_t *cancel;
    bool aborted;
    /* 流式 */
    cm_sse_parser_t *parser;
    cm_sse_callback_fn sse_cb;
    void *sse_userdata;
    size_t total_fed;
    char *ca_path_dup;   /* 复制的字符串，perform 期间有效，结束后释放 */
    char *proxy_dup;
} xfer_ctx_t;

static bool xfer_grow(xfer_ctx_t *c, size_t need) {
    if (need <= c->cap) return true;
    if (need > c->max_bytes) return false;
    size_t cap = c->cap ? c->cap : 4096;
    while (cap < need) {
        cap *= 2;
        if (cap > c->max_bytes) { cap = c->max_bytes; break; }
    }
    if (cap < need) return false;
    char *nb = realloc(c->buf, cap);
    if (nb == NULL) return false;
    c->buf = nb;
    c->cap = cap;
    return true;
}

/* 普通响应 write callback：追加到缓冲，超限则中止 */
static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    size_t total = size * nmemb;
    if (c->cancel && cm_cancel_token_is_cancelled(c->cancel)) {
        c->aborted = true;
        return 0; /* 中止传输 */
    }
    if (!xfer_grow(c, c->len + total + 1)) {
        c->aborted = true;
        return 0;
    }
    memcpy(c->buf + c->len, ptr, total);
    c->len += total;
    c->buf[c->len] = '\0';
    return total;
}

/* 流式 write callback：喂入 SSE parser */
static size_t write_stream_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    size_t total = size * nmemb;
    if (c->cancel && cm_cancel_token_is_cancelled(c->cancel)) {
        c->aborted = true;
        return 0;
    }
    if (c->total_fed + total > c->max_bytes) {
        c->aborted = true;
        return 0;
    }
    c->total_fed += total;
    cm_status_t rc = cm_sse_parser_feed(c->parser, ptr, total, c->sse_cb, c->sse_userdata);
    if (rc != CM_OK) {
        c->aborted = true;
        return 0;
    }
    return total;
}

/* 取消/进度钩子：取消令牌触发时返回非零中止传输 */
static int xferinfo_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    if (c->cancel && cm_cancel_token_is_cancelled(c->cancel)) {
        c->aborted = true;
        return 1;
    }
    return 0;
}

/* ========================================================================
 * 公共 option 设置
 * ======================================================================== */

static void apply_common_opts(CURL *h, const cm_endpoint_config_t *ep,
                              xfer_ctx_t *c, bool stream) {
    if (ep->connect_timeout_ms > 0)
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, (long)ep->connect_timeout_ms);
    if (!stream && ep->request_timeout_ms > 0)
        curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, (long)ep->request_timeout_ms);
    if (stream && ep->stream_idle_timeout_ms > 0) {
        /* 流空闲超时：低速检测（1 字节/秒以下持续 N 秒则超时） */
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, (long)(ep->stream_idle_timeout_ms / 1000));
    }
    if (!ep->verify_tls) {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (ep->ca_bundle_path.data != NULL && ep->ca_bundle_path.len > 0) {
        c->ca_path_dup = strndup(ep->ca_bundle_path.data, ep->ca_bundle_path.len);
        if (c->ca_path_dup) curl_easy_setopt(h, CURLOPT_CAINFO, c->ca_path_dup);
    }
    if (ep->proxy_url.data != NULL && ep->proxy_url.len > 0) {
        c->proxy_dup = strndup(ep->proxy_url.data, ep->proxy_url.len);
        if (c->proxy_dup) curl_easy_setopt(h, CURLOPT_PROXY, c->proxy_dup);
    }
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, c);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    /* 跟随重定向，限制次数 */
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
}

static struct curl_slist *build_headers(const cm_http_request_t *req,
                                        const cm_endpoint_config_t *ep) {
    struct curl_slist *list = NULL;
    for (size_t i = 0; i < req->header_count; i++) {
        list = curl_slist_append(list, req->headers[i]);
    }
    /* endpoint 级附加 Header（JSON 形式 {"k":"v",...} 由上层保证安全，不含凭证） */
    (void)ep;
    return list;
}

/* 把 CURLcode 映射为统一状态码；request_sent 用于区分发送前/发送后失败 */
static cm_status_t map_curl_error(CURLcode rc, bool *sent) {
    switch (rc) {
        case CURLE_OK: return CM_OK;
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_COULDNT_RESOLVE_PROXY:
            if (sent) *sent = false;
            return CM_ERR_NETWORK;
        case CURLE_OPERATION_TIMEDOUT:
            return CM_ERR_TIMEOUT;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
            if (sent) *sent = false;
            return CM_ERR_TLS;
        case CURLE_ABORTED_BY_CALLBACK:
            return CM_ERR_CANCELLED;
        case CURLE_RECV_ERROR:
        case CURLE_SEND_ERROR:
            return CM_ERR_NETWORK; /* 已发送但结果未知 */
        default:
            return CM_ERR_NETWORK;
    }
}

cm_status_t cm_status_from_http(long http_status) {
    switch (http_status) {
        case 401: case 403: return CM_ERR_AUTH;
        case 404: return CM_ERR_HTTP;
        case 408: return CM_ERR_TIMEOUT;
        case 429: return CM_ERR_RATE_LIMIT;
        case 400: case 422: return CM_ERR_PROTOCOL;
        default:
            if (http_status >= 500) return CM_ERR_PROVIDER;
            if (http_status >= 400) return CM_ERR_HTTP;
            return CM_OK;
    }
}

/* ========================================================================
 * 普通请求
 * ======================================================================== */

cm_status_t cm_transport_perform(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_response_bytes,
    cm_transport_result_t *out,
    cm_error_t *error)
{
    memset(out, 0, sizeof(*out));
    out->http_status = 0;

    cm_curl_pool_t *p = (cm_curl_pool_t *)pool;
    CURL *h = cm_curl_pool_borrow(p, error);
    if (h == NULL) return error ? error->code : CM_ERR_NO_MEMORY;

    xfer_ctx_t ctx = {0};
    ctx.max_bytes = max_response_bytes ? max_response_bytes : CM_DEFAULT_MAX_RESPONSE;
    ctx.cancel = cancel_token;

    struct curl_slist *headers = build_headers(req, endpoint);

    curl_easy_setopt(h, CURLOPT_URL, req->url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    if (strcmp(req->method, "POST") == 0) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, req->body);
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)req->body_len);
    } else {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, req->method);
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    apply_common_opts(h, endpoint, &ctx, false);

    CURLcode rc = curl_easy_perform(h);
    out->request_sent = (rc != CURLE_COULDNT_RESOLVE_HOST &&
                         rc != CURLE_COULDNT_CONNECT &&
                         rc != CURLE_SSL_CONNECT_ERROR &&
                         rc != CURLE_COULDNT_RESOLVE_PROXY);
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &out->http_status);

    cm_status_t status;
    if (ctx.aborted && cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        status = CM_ERR_CANCELLED;
    } else if (rc != CURLE_OK) {
        status = map_curl_error(rc, &out->request_sent);
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, curl_easy_strerror(rc));
        }
    } else if (out->http_status >= 400) {
        status = cm_status_from_http(out->http_status);
        if (error != NULL) {
            error->code = status;
            error->http_status = out->http_status;
            char msg[128];
            snprintf(msg, sizeof(msg), "HTTP %ld", out->http_status);
            cm_error_set_message(error, msg);
        }
    } else {
        status = CM_OK;
    }

    if (status == CM_OK || out->http_status >= 400) {
        out->body_buf = ctx.buf;
        out->body_cap = ctx.cap;
        out->resp.body = ctx.buf;
        out->resp.body_len = ctx.len;
        out->resp.http_status = out->http_status;
    } else {
        free(ctx.buf);
    }
    out->header_list = headers;

    free(ctx.ca_path_dup);
    free(ctx.proxy_dup);
    cm_curl_pool_return(p, h);
    return status;
}

void cm_transport_result_free(cm_transport_result_t *r) {
    if (r == NULL) return;
    if (r->header_list) curl_slist_free_all(r->header_list);
    if (r->body_buf) free(r->body_buf);
    memset(r, 0, sizeof(*r));
}

/* ========================================================================
 * 流式请求
 * ======================================================================== */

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
    cm_error_t *error)
{
    cm_curl_pool_t *p = (cm_curl_pool_t *)pool;
    CURL *h = cm_curl_pool_borrow(p, error);
    if (h == NULL) return error ? error->code : CM_ERR_NO_MEMORY;

    xfer_ctx_t ctx = {0};
    ctx.max_bytes = max_total_bytes ? max_total_bytes : CM_DEFAULT_MAX_STREAM;
    ctx.cancel = cancel_token;
    ctx.parser = parser;
    ctx.sse_cb = sse_cb;
    ctx.sse_userdata = sse_userdata;

    struct curl_slist *headers = build_headers(req, endpoint);

    curl_easy_setopt(h, CURLOPT_URL, req->url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, req->body);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)req->body_len);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_stream_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    /* 流式不设总超时，使用空闲超时 */
    apply_common_opts(h, endpoint, &ctx, true);

    CURLcode rc = curl_easy_perform(h);
    bool sent = (rc != CURLE_COULDNT_RESOLVE_HOST && rc != CURLE_COULDNT_CONNECT &&
                 rc != CURLE_SSL_CONNECT_ERROR && rc != CURLE_COULDNT_RESOLVE_PROXY);
    long http_status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http_status);
    if (out_http_status) *out_http_status = http_status;
    if (out_request_sent) *out_request_sent = sent;

    cm_status_t status;
    if (ctx.aborted && cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        status = CM_ERR_CANCELLED;
    } else if (rc != CURLE_OK) {
        status = map_curl_error(rc, &sent);
        if (out_request_sent) *out_request_sent = sent;
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, curl_easy_strerror(rc));
        }
    } else if (http_status >= 400) {
        status = cm_status_from_http(http_status);
        if (error != NULL) {
            error->code = status;
            error->http_status = http_status;
            char msg[128];
            snprintf(msg, sizeof(msg), "HTTP %ld", http_status);
            cm_error_set_message(error, msg);
        }
    } else {
        status = CM_OK;
        /* 流 EOF：冲刷 parser 中未闭合事件 */
        cm_sse_parser_flush(parser, sse_cb, sse_userdata);
    }

    curl_slist_free_all(headers);
    free(ctx.buf);
    free(ctx.ca_path_dup);
    free(ctx.proxy_dup);
    cm_curl_pool_return(p, h);
    return status;
}
