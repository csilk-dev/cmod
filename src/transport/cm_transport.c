/*
 * Transport 层：仅负责 HTTP/TLS/连接池/超时/取消，不理解模型语义。
 * 认证 Header 已由 Adapter 注入 cm_http_request_t，Transport 不解析密钥。
 */
#include "cm_transport.h"
#include "cm_curl_pool.h"
#include <curl/curl.h>
#include <yyjson.h>
#include <string.h>
#include <ctype.h>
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
    bool aborted_by_size; /* 超限/OOM 中止（区别于取消） */
    /* 流式 */
    cm_sse_parser_t *parser;
    cm_sse_callback_fn sse_cb;
    void *sse_userdata;
    size_t total_fed;
    /* 响应 header 捕获（HEADERFUNCTION 回调追加） */
    char **resp_hdrs;
    size_t resp_hdr_count;
    size_t resp_hdr_cap;
    char *ca_path_dup;   /* 复制的字符串，perform 期间有效，结束后释放 */
    char *proxy_dup;
    const cm_allocator_t *allocator;
} xfer_ctx_t;

/* 追加一条响应 header 行到 ctx->resp_hdrs（OOM 时静默放弃，header 为 best-effort） */
static bool xfer_append_header(xfer_ctx_t *c, const char *line, size_t len) {
    if (c->resp_hdr_count == c->resp_hdr_cap) {
        size_t cap = c->resp_hdr_cap ? c->resp_hdr_cap * 2 : 8;
        char **nb = c->allocator->realloc_fn(c->allocator->ctx, c->resp_hdrs,
                                             sizeof(char *) * cap);
        if (nb == NULL) return false;
        c->resp_hdrs = nb;
        c->resp_hdr_cap = cap;
    }
    char *dup = c->allocator->malloc_fn(c->allocator->ctx, len + 1);
    if (dup == NULL) return false;
    memcpy(dup, line, len);
    dup[len] = '\0';
    c->resp_hdrs[c->resp_hdr_count++] = dup;
    return true;
}

/* 响应 header 捕获回调：逐行存入 ctx（跳过空行与 "HTTP/..." 状态行，
 * 含重定向链每一跳的状态行）。用 HEADERFUNCTION 而非
 * CURLINFO_RESPONSE_HEADERS（后两者在旧 curl 上不可用）。 */
static size_t header_cb(const char *buffer, size_t size, size_t n_lines, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    if (n_lines == 0) {
        /* 尾块（无换行）：整体作为最后一行 */
        size_t len = strlen(buffer);
        while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n')) len--;
        if (len > 0 && strncmp(buffer, "HTTP/", 5) != 0) {
            xfer_append_header(c, buffer, len);
        }
        return size;
    }
    const char *p = buffer;
    for (size_t i = 0; i < n_lines; i++) {
        size_t len = strlen(p);
        /* 去掉行尾 \r\n */
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n')) len--;
        if (len > 0 && strncmp(p, "HTTP/", 5) != 0) {
            xfer_append_header(c, p, len);
        }
        p += len + 1; /* 跳过换行 */
    }
    return size * n_lines;
}

static bool xfer_grow(xfer_ctx_t *c, size_t need) {
    if (need <= c->cap) return true;
    if (need > c->max_bytes) { c->aborted_by_size = true; return false; }
    size_t cap = c->cap ? c->cap : 4096;
    while (cap < need) {
        cap *= 2;
        if (cap > c->max_bytes) { cap = c->max_bytes; break; }
    }
    if (cap < need) { c->aborted_by_size = true; return false; }
    const cm_allocator_t *a = c->allocator;
    char *nb = a->realloc_fn(a->ctx, c->buf, cap);
    if (nb == NULL) { c->aborted_by_size = true; return false; }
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
        c->aborted_by_size = true;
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
        /* 流空闲超时：低速检测（1 字节/秒阈值）。
         * 注意 curl LOW_SPEED_TIME 为秒粒度，不足 1 秒时向上取整 */
        int64_t secs = ep->stream_idle_timeout_ms / 1000;
        if (secs < 1) secs = 1;
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, (long)secs);
    }
    if (!ep->verify_tls) {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (ep->ca_bundle_path.data != NULL && ep->ca_bundle_path.len > 0) {
        const cm_allocator_t *a = c->allocator;
        size_t n = ep->ca_bundle_path.len;
        char *dup = a->malloc_fn(a->ctx, n + 1);
        if (dup != NULL) {
            memcpy(dup, ep->ca_bundle_path.data, n);
            dup[n] = '\0';
            c->ca_path_dup = dup;
            curl_easy_setopt(h, CURLOPT_CAINFO, c->ca_path_dup);
        }
    }
    if (ep->proxy_url.data != NULL && ep->proxy_url.len > 0) {
        const cm_allocator_t *a = c->allocator;
        size_t n = ep->proxy_url.len;
        char *dup = a->malloc_fn(a->ctx, n + 1);
        if (dup != NULL) {
            memcpy(dup, ep->proxy_url.data, n);
            dup[n] = '\0';
            c->proxy_dup = dup;
            curl_easy_setopt(h, CURLOPT_PROXY, c->proxy_dup);
        }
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
    /* endpoint 级附加 Header：{"key":"value",...} JSON（不含凭证，上层保证安全）。
     * 注：追加串最终由 curl_slist_free_all 统一释放，故此处必须用原生 malloc，
     * 不得混用用户自定义分配器 */
    if (ep != NULL && ep->extra_headers_json.data != NULL &&
        ep->extra_headers_json.len > 0) {
        yyjson_doc *doc = yyjson_read(ep->extra_headers_json.data,
                                       ep->extra_headers_json.len, 0);
        if (doc != NULL && yyjson_is_obj(yyjson_doc_get_root(doc))) {
            yyjson_obj_iter iter;
            yyjson_val *key;
            bool iter_ok = yyjson_obj_iter_init(yyjson_doc_get_root(doc), &iter);
            (void)iter_ok;
            while ((key = yyjson_obj_iter_next(&iter)) != NULL) {
                yyjson_val *item = yyjson_obj_iter_get_val(key);
                const char *kstr = yyjson_get_str(key);
                if (kstr == NULL || kstr[0] == '\0') continue;
                char *printed = NULL;
                const char *vstr;
                if (yyjson_is_str(item)) {
                    vstr = yyjson_get_str(item);
                } else {
                    printed = yyjson_val_write(item, 0, NULL);
                    vstr = printed;
                }
                if (vstr != NULL) {
                    size_t klen = strlen(kstr);
                    char *line2 = malloc(klen + 2 + strlen(vstr) + 1);
                    if (line2 != NULL) {
                        memcpy(line2, kstr, klen);
                        line2[klen] = ':';
                        line2[klen + 1] = ' ';
                        memcpy(line2 + klen + 2, vstr, strlen(vstr));
                        line2[klen + 2 + strlen(vstr)] = '\0';
                        list = curl_slist_append(list, line2);
                    }
                }
                free(printed);
            }
        }
        yyjson_doc_free(doc);
    }
    return list;
}

/* 从已捕获的响应 header 解析 Retry-After（ms）；仅支持整数秒形式，
 * HTTP-date 形式不支持（返回 0） */
static int64_t parse_retry_after_ms(const cm_http_response_t *resp) {
    const char *name = "retry-after";
    size_t name_len = strlen(name);
    for (size_t i = 0; i < resp->header_count; i++) {
        const char *line = resp->headers[i];
        const char *colon = strchr(line, ':');
        if (colon == NULL || (size_t)(colon - line) != name_len) continue;
        bool match = true;
        for (size_t j = 0; j < name_len; j++) {
            if (tolower((unsigned char)line[j]) != name[j]) { match = false; break; }
        }
        if (!match) continue;
        const char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!isdigit((unsigned char)*v)) continue; /* HTTP-date 形式：忽略 */
        int64_t secs = 0;
        while (isdigit((unsigned char)*v)) {
            secs = secs * 10 + (int64_t)(*v - '0');
            v++;
            if (secs > 864000) { secs = 864000; break; } /* 上限 10 天，防溢出 */
        }
        return secs * 1000;
    }
    return 0;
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

    /* 响应缓冲归到池所用分配器，保证 result_free 能正确回收 */
    out->allocator = cm_curl_pool_allocator(p);
    const cm_allocator_t *a = out->allocator ? out->allocator : cm_default_allocator();

    xfer_ctx_t ctx = {0};
    ctx.max_bytes = max_response_bytes ? max_response_bytes : CM_DEFAULT_MAX_RESPONSE;
    ctx.cancel = cancel_token;
    ctx.allocator = a;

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
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &ctx);
    apply_common_opts(h, endpoint, &ctx, false);

    CURLcode rc = curl_easy_perform(h);
    /* 请求是否已发出：TCP 已建立（CONNECT_TIME > 0）即视为可能已发出；
     * 连接/解析/TLS 阶段失败统一视为未发出（map_curl_error 可按 code 再修正） */
    double connect_time = -1;
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME, &connect_time);
    out->request_sent = connect_time > 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &out->http_status);

    /* 回调捕获的响应 header 移交 result（result 拥有） */
    out->resp.headers = ctx.resp_hdrs;
    out->resp.header_count = ctx.resp_hdr_count;
    ctx.resp_hdrs = NULL;
    out->retry_after_ms = parse_retry_after_ms(&out->resp);

    cm_status_t status;
    if (ctx.aborted && cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        status = CM_ERR_CANCELLED;
    } else if (ctx.aborted_by_size) {
        /* 超限/OOM 中止传输（非取消）：响应体超过 max_response_bytes */
        status = CM_ERR_INTERNAL;
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, "response body exceeded max_response_bytes");
        }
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
        a->free_fn(a->ctx, ctx.buf);
    }
    out->header_list = headers;

    a->free_fn(a->ctx, ctx.ca_path_dup);
    a->free_fn(a->ctx, ctx.proxy_dup);
    cm_curl_pool_return(p, h);
    return status;
}

void cm_transport_result_free(cm_transport_result_t *r) {
    if (r == NULL) return;
    if (r->header_list) curl_slist_free_all(r->header_list);
    const cm_allocator_t *a = (r->allocator != NULL)
        ? r->allocator : cm_default_allocator();
    if (r->body_buf) a->free_fn(a->ctx, r->body_buf);
    if (r->resp.headers) {
        for (size_t i = 0; i < r->resp.header_count; i++) {
            a->free_fn(a->ctx, r->resp.headers[i]);
        }
        a->free_fn(a->ctx, r->resp.headers);
    }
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

    const cm_allocator_t *a = cm_curl_pool_allocator(p);

    xfer_ctx_t ctx = {0};
    ctx.max_bytes = max_total_bytes ? max_total_bytes : CM_DEFAULT_MAX_STREAM;
    ctx.cancel = cancel_token;
    ctx.parser = parser;
    ctx.sse_cb = sse_cb;
    ctx.sse_userdata = sse_userdata;
    ctx.allocator = a ? a : cm_default_allocator();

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
    /* 请求是否已发出：TCP 已建立即视为可能已发出 */
    double connect_time = -1;
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME, &connect_time);
    bool sent = connect_time > 0;
    long http_status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http_status);
    if (out_http_status) *out_http_status = http_status;
    if (out_request_sent) *out_request_sent = sent;

    cm_status_t status;
    if (ctx.aborted && cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        status = CM_ERR_CANCELLED;
    } else if (ctx.aborted_by_size) {
        status = CM_ERR_INTERNAL;
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, "stream exceeded max total bytes");
        }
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
    const cm_allocator_t *fa = ctx.allocator;
    fa->free_fn(fa->ctx, ctx.buf);
    fa->free_fn(fa->ctx, ctx.ca_path_dup);
    fa->free_fn(fa->ctx, ctx.proxy_dup);
    cm_curl_pool_return(p, h);
    return status;
}
