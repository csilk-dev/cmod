/**
 * @file cm_transport.c
 * @brief Synchronous HTTP/TLS transport implementation over pooled libcurl handles.
 */

/*
 * Transport layer: handles only HTTP, TLS, connection pooling, timeouts, and
 * cancellation without interpreting model semantics. Authentication headers are
 * already injected into cm_http_request_t by the adapter; transport never
 * parses API keys.
 */
#include "cm_transport.h"
#include "cm_curl_pool.h"
#include "cm_credential.h"
#include <curl/curl.h>
#include <yyjson.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#define CM_DEFAULT_MAX_RESPONSE (16u * 1024u * 1024u)
#define CM_DEFAULT_MAX_STREAM   (256u * 1024u * 1024u)
#define CM_STREAM_ERR_BODY_MAX  (64u * 1024u)

/* ========================================================================
 * Per-request transfer context
 * ======================================================================== */

/**
 * @brief Mutable per-transfer state passed as userdata to libcurl callbacks.
 */
typedef struct {
    CURL *handle;                   /**< Borrowed libcurl easy handle for status inspection. */
    char *buf;                      /**< Dynamically grown response/error body buffer. */
    size_t len;                     /**< Current byte length stored in buf (excluding NUL). */
    size_t cap;                     /**< Current allocated capacity of buf. */
    size_t max_bytes;               /**< Maximum permitted buffer size (or total stream bytes). */
    cm_cancel_token_t *cancel;      /**< Optional cancellation token polled during callbacks. */
    bool aborted;                   /**< True if a callback intentionally aborted the transfer. */
    bool aborted_by_size;           /**< True if aborted due to size cap or OOM (vs cancellation). */
    cm_status_t stream_err_status;  /**< Non-CM_OK status returned by stream framer/SSE callback. */
    /* Streaming state */
    cm_stream_framer_t *framer;     /**< Stream framer receiving SSE payload chunks. */
    cm_sse_callback_fn sse_cb;      /**< User/adapter SSE event callback. */
    void *sse_userdata;             /**< Opaque userdata passed through to sse_cb. */
    size_t total_fed;               /**< Cumulative bytes fed into the stream framer. */
    bool stream_checked_http;       /**< True after inspecting HTTP status on the first body chunk. */
    bool stream_is_error_body;      /**< True when HTTP >= 400 switches stream to error-body mode. */
    /* Response header capture (populated by CURLOPT_HEADERFUNCTION) */
    char **resp_hdrs;               /**< Array of NUL-terminated response header lines. */
    size_t resp_hdr_count;          /**< Number of captured header lines. */
    size_t resp_hdr_cap;            /**< Allocated slot capacity of resp_hdrs. */
    char *ca_path_dup;              /**< NUL-terminated CA bundle path kept alive during perform. */
    char *proxy_dup;                /**< NUL-terminated proxy URL kept alive during perform. */
    const cm_allocator_t *allocator; /**< Allocator used for all context-owned buffers. */
} xfer_ctx_t;

/**
 * @brief Free all captured response header strings and reset header count to zero.
 *
 * Keeps the resp_hdrs pointer array allocated for reuse across HTTP redirects.
 *
 * @param c Transfer context.
 */
static void xfer_clear_headers(xfer_ctx_t *c) {
    if (c->resp_hdrs == NULL) return;
    for (size_t i = 0; i < c->resp_hdr_count; i++) {
        c->allocator->free_fn(c->allocator->ctx, c->resp_hdrs[i]);
    }
    c->resp_hdr_count = 0;
}

/**
 * @brief Append a single response header line to c->resp_hdrs.
 *
 * Response header capture is best-effort: on OOM this returns false silently
 * without aborting the HTTP transfer.
 *
 * @param c    Transfer context.
 * @param line Header line bytes (not required to be NUL-terminated).
 * @param len  Byte length of @p line (excluding trailing CR/LF).
 * @return true if appended successfully, false on allocation failure.
 */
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

/**
 * @brief libcurl CURLOPT_HEADERFUNCTION callback capturing final response headers.
 *
 * libcurl delivers exactly one header line per invocation (not NUL-terminated).
 * Seeing a new "HTTP/" status line indicates a fresh response after a redirect,
 * so previously accumulated headers are discarded.
 *
 * @param buffer Header line bytes.
 * @param size   Element size (always 1).
 * @param nmemb  Number of bytes in @p buffer.
 * @param ud     Pointer to xfer_ctx_t.
 * @return Total bytes consumed (@p size * @p nmemb) to continue the transfer.
 */
static size_t header_cb(const char *buffer, size_t size, size_t nmemb, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    size_t total = size * nmemb;
    size_t len = total;
    while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n')) {
        len--;
    }
    if (len >= 5 && memcmp(buffer, "HTTP/", 5) == 0) {
        /* Redirect or interim response: clear prior headers so only final hop remains. */
        xfer_clear_headers(c);
        return total;
    }
    if (len > 0) {
        xfer_append_header(c, buffer, len);
    }
    return total;
}

/**
 * @brief Grow c->buf exponentially to hold at least @p need bytes, within c->max_bytes.
 *
 * @param c    Transfer context.
 * @param need Minimum required buffer capacity in bytes.
 * @return true if capacity is sufficient, false (setting aborted_by_size) on cap/OOM.
 */
static bool xfer_grow(xfer_ctx_t *c, size_t need) {
    if (need <= c->cap) return true;
    if (need > c->max_bytes) { c->aborted_by_size = true; return false; }
    size_t cap = c->cap ? c->cap : 4096;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    if (cap > c->max_bytes) cap = c->max_bytes;
    if (cap < need) { c->aborted_by_size = true; return false; }
    const cm_allocator_t *a = c->allocator;
    char *nb = a->realloc_fn(a->ctx, c->buf, cap);
    if (nb == NULL) { c->aborted_by_size = true; return false; }
    c->buf = nb;
    c->cap = cap;
    return true;
}

/**
 * @brief libcurl CURLOPT_WRITEFUNCTION callback for non-streaming responses.
 *
 * Appends received bytes into c->buf, aborting if cancelled or if the body
 * would exceed max_bytes.
 *
 * @param ptr   Incoming response data chunk.
 * @param size  Element size.
 * @param nmemb Number of elements.
 * @param ud    Pointer to xfer_ctx_t.
 * @return Bytes processed, or 0 to abort the transfer.
 */
static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    size_t total = size * nmemb;
    if (c->cancel && cm_cancel_token_is_cancelled(c->cancel)) {
        c->aborted = true;
        return 0; /* Abort transfer */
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

/**
 * @brief libcurl CURLOPT_WRITEFUNCTION callback for streaming SSE responses.
 *
 * On the first body chunk, inspects CURLINFO_RESPONSE_CODE:
 * - HTTP >= 400: switches to error-body mode (capped at 64 KiB) so callers can
 *   inspect provider error JSON rather than feeding it into the SSE framer.
 * - HTTP < 400: enforces max_total_bytes and feeds chunks into cm_stream_framer_feed().
 *
 * @param ptr   Incoming response data chunk.
 * @param size  Element size.
 * @param nmemb Number of elements.
 * @param ud    Pointer to xfer_ctx_t.
 * @return Bytes processed, or 0 to abort on cancellation, size cap, or framer error.
 */
static size_t write_stream_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    xfer_ctx_t *c = (xfer_ctx_t *)ud;
    size_t total = size * nmemb;
    if (c->cancel && cm_cancel_token_is_cancelled(c->cancel)) {
        c->aborted = true;
        return 0;
    }

    if (!c->stream_checked_http) {
        c->stream_checked_http = true;
        long code = 0;
        if (c->handle != NULL) {
            curl_easy_getinfo(c->handle, CURLINFO_RESPONSE_CODE, &code);
        }
        if (code >= 300) {
            /* Switch from SSE streaming to bounded error-body capture. */
            c->stream_is_error_body = true;
            c->max_bytes = CM_STREAM_ERR_BODY_MAX;
        }
    }

    if (c->stream_is_error_body) {
        if (c->len + total + 1 > c->max_bytes) {
            /* Truncate error body at 64 KiB, but keep returning total to drain the socket cleanly. */
            size_t avail = (c->len < c->max_bytes - 1) ? (c->max_bytes - 1 - c->len) : 0;
            if (avail > 0 && xfer_grow(c, c->len + avail + 1)) {
                memcpy(c->buf + c->len, ptr, avail);
                c->len += avail;
                c->buf[c->len] = '\0';
            }
            return total;
        }
        if (!xfer_grow(c, c->len + total + 1)) {
            return total;
        }
        memcpy(c->buf + c->len, ptr, total);
        c->len += total;
        c->buf[c->len] = '\0';
        return total;
    }

    if (c->total_fed + total > c->max_bytes) {
        c->aborted = true;
        c->aborted_by_size = true;
        return 0;
    }
    c->total_fed += total;
    cm_status_t rc = cm_stream_framer_feed(c->framer, ptr, total,
                                           c->sse_cb, c->sse_userdata);
    if (rc != CM_OK) {
        c->aborted = true;
        c->stream_err_status = rc;
        return 0;
    }
    return total;
}

/**
 * @brief libcurl CURLOPT_XFERINFOFUNCTION callback for cancellation polling.
 *
 * @param ud      Pointer to xfer_ctx_t.
 * @param dltotal Total bytes expected to download (unused).
 * @param dlnow   Bytes downloaded so far (unused).
 * @param ultotal Total bytes expected to upload (unused).
 * @param ulnow   Bytes uploaded so far (unused).
 * @return Non-zero (1) to abort transfer when cancelled, 0 otherwise.
 */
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
 * Common option setup and shared helpers
 * ======================================================================== */

void cm_transport_apply_endpoint_opts(CURL *h, const cm_endpoint_config_t *ep,
                                      bool stream, const cm_allocator_t *a,
                                      char **out_ca_dup, char **out_proxy_dup) {
    if (h == NULL) return;
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(h, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    if (!stream) {
        /* Request automatic gzip/deflate/br/zstd decompression for buffered payloads only. */
        curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    }
    if (ep != NULL && ep->follow_redirects) {
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
    } else {
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    }
    if (ep == NULL) return;
    if (ep->connect_timeout_ms > 0)
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, (long)ep->connect_timeout_ms);
    if (!stream && ep->request_timeout_ms > 0)
        curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, (long)ep->request_timeout_ms);
    if (stream && ep->stream_idle_timeout_ms > 0) {
        int64_t secs = ep->stream_idle_timeout_ms / 1000;
        if (secs < 1) secs = 1;
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, (long)secs);
    }
    if (!ep->verify_tls) {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (ep->ca_bundle_path.data != NULL && ep->ca_bundle_path.len > 0 && a != NULL) {
        size_t n = ep->ca_bundle_path.len;
        char *dup = a->malloc_fn(a->ctx, n + 1);
        if (dup != NULL) {
            memcpy(dup, ep->ca_bundle_path.data, n);
            dup[n] = '\0';
            if (out_ca_dup) *out_ca_dup = dup;
            curl_easy_setopt(h, CURLOPT_CAINFO, dup);
        }
    }
    if (ep->proxy_url.data != NULL && ep->proxy_url.len > 0 && a != NULL) {
        size_t n = ep->proxy_url.len;
        char *dup = a->malloc_fn(a->ctx, n + 1);
        if (dup != NULL) {
            memcpy(dup, ep->proxy_url.data, n);
            dup[n] = '\0';
            if (out_proxy_dup) *out_proxy_dup = dup;
            curl_easy_setopt(h, CURLOPT_PROXY, dup);
        }
    }
}

/**
 * @brief Apply endpoint timeouts, TLS/CA, proxy, and progress callback options.
 *
 * @param h      Target easy handle.
 * @param ep     Endpoint configuration.
 * @param c      Transfer context receiving duplicated CA/proxy strings and progress userdata.
 * @param stream If true, uses idle timeout instead of total request timeout.
 */
static void apply_common_opts(CURL *h, const cm_endpoint_config_t *ep,
                              xfer_ctx_t *c, bool stream) {
    cm_transport_apply_endpoint_opts(h, ep, stream, c->allocator,
                                     &c->ca_path_dup, &c->proxy_dup);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, c);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
}

/**
 * @brief Configure URL, HTTP headers, HTTP method, and request payload on an easy handle.
 *
 * @param h       Target easy handle.
 * @param req     HTTP request descriptor (URL, method, optional body).
 * @param headers Prebuilt header slist to attach via CURLOPT_HTTPHEADER.
 */
static void setup_request_method_and_url(CURL *h, const cm_http_request_t *req,
                                         struct curl_slist *headers) {
    curl_easy_setopt(h, CURLOPT_URL, req->url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    if (req->method != NULL && strcmp(req->method, "POST") == 0) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, req->body ? req->body : "");
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_len);
    } else if (req->method != NULL) {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, req->method);
        if (req->body != NULL && req->body_len > 0) {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, req->body);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_len);
        }
    }
}

/** @brief yyjson malloc adapter delegating to cm_allocator_t. */
static void *tr_yy_malloc(void *ctx, size_t size) {
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    return a->malloc_fn(a->ctx, size ? size : 1);
}

/** @brief yyjson realloc adapter delegating to cm_allocator_t. */
static void *tr_yy_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)old_size;
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    return a->realloc_fn(a->ctx, ptr, size ? size : 1);
}

/** @brief yyjson free adapter delegating to cm_allocator_t. */
static void tr_yy_free(void *ctx, void *ptr) {
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    if (ptr != NULL) a->free_fn(a->ctx, ptr);
}

struct curl_slist *cm_transport_build_headers(const cm_http_request_t *req,
                                              const cm_endpoint_config_t *ep) {
    struct curl_slist *list = NULL;
    if (req != NULL) {
        for (size_t i = 0; i < req->header_count; i++) {
            if (req->headers[i] != NULL) {
                list = curl_slist_append(list, req->headers[i]);
            }
        }
    }
    /* Append endpoint-level extra headers parsed from JSON object {"key":"value",...}. */
    if (ep != NULL && ep->extra_headers_json.data != NULL &&
        ep->extra_headers_json.len > 0) {
        const cm_allocator_t *a = (req != NULL && req->allocator != NULL &&
                                   req->allocator->malloc_fn != NULL &&
                                   req->allocator->realloc_fn != NULL &&
                                   req->allocator->free_fn != NULL)
                                      ? req->allocator
                                      : cm_default_allocator();
        yyjson_alc alc = {
            .malloc = tr_yy_malloc,
            .realloc = tr_yy_realloc,
            .free = tr_yy_free,
            .ctx = (void *)a,
        };
        yyjson_doc *doc = yyjson_read_opts(
            (char *)(uintptr_t)ep->extra_headers_json.data,
            ep->extra_headers_json.len, 0, &alc, NULL);
        if (doc != NULL && yyjson_is_obj(yyjson_doc_get_root(doc))) {
            yyjson_obj_iter iter;
            yyjson_val *key;
            if (yyjson_obj_iter_init(yyjson_doc_get_root(doc), &iter)) {
                while ((key = yyjson_obj_iter_next(&iter)) != NULL) {
                    yyjson_val *item = yyjson_obj_iter_get_val(key);
                    const char *kstr = yyjson_get_str(key);
                    if (kstr == NULL || kstr[0] == '\0') continue;
                    char *printed = NULL;
                    const char *vstr;
                    if (yyjson_is_str(item)) {
                        vstr = yyjson_get_str(item);
                    } else {
                        printed = yyjson_val_write_opts(item, 0, &alc, NULL, NULL);
                        vstr = printed;
                    }
                    if (vstr != NULL) {
                        size_t klen = strlen(kstr);
                        size_t vlen = strlen(vstr);
                        char *line2 = a->malloc_fn(a->ctx, klen + 2 + vlen + 1);
                        if (line2 != NULL) {
                            memcpy(line2, kstr, klen);
                            line2[klen] = ':';
                            line2[klen + 1] = ' ';
                            memcpy(line2 + klen + 2, vstr, vlen);
                            line2[klen + 2 + vlen] = '\0';
                            list = curl_slist_append(list, line2);
                            a->free_fn(a->ctx, line2);
                        }
                    }
                    if (printed != NULL) a->free_fn(a->ctx, printed);
                }
            }
        }
        yyjson_doc_free(doc);
    }
    return list;
}

void cm_transport_free_headers(struct curl_slist *list) {
    for (struct curl_slist *node = list; node != NULL; node = node->next) {
        if (node->data != NULL) {
            cm_secure_zero(node->data, strlen(node->data));
        }
    }
    curl_slist_free_all(list);
}

/**
 * @brief Parse two ASCII digits from @p p into an integer [0..99], or -1 if non-digit.
 */
static int parse_2digits(const char *p) {
    if (!isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1])) return -1;
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/**
 * @brief Parse four ASCII digits from @p p into an integer [0..9999], or -1 if non-digit.
 */
static int parse_4digits(const char *p) {
    int a = parse_2digits(p);
    int b = parse_2digits(p + 2);
    return (a >= 0 && b >= 0) ? (a * 100 + b) : -1;
}

/**
 * @brief Parse a 3-letter case-insensitive English month abbreviation to [1..12], or -1.
 */
static int parse_http_month(const char *m) {
    static const char *const months[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    for (int i = 0; i < 12; i++) {
        if (tolower((unsigned char)m[0]) == tolower((unsigned char)months[i][0]) &&
            tolower((unsigned char)m[1]) == tolower((unsigned char)months[i][1]) &&
            tolower((unsigned char)m[2]) == tolower((unsigned char)months[i][2])) {
            return i + 1;
        }
    }
    return -1;
}

/**
 * @brief Convert civil UTC date (year, month, day) to days since 1970-01-01.
 *
 * Uses Howard Hinnant's pure-integer algorithm to avoid timezone environment
 * mutations or non-thread-safe libc/TZ locks (such as tzset/mktime).
 *
 * @param y Full year (e.g., 2026).
 * @param m Month [1..12].
 * @param d Day of month [1..31].
 * @return Signed day count relative to the Unix epoch.
 */
static int64_t days_from_civil(int y, int m, int d) {
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

/**
 * @brief Parse an HTTP IMF-fixdate header value into a relative delay in milliseconds.
 *
 * Expects format "Wdy, DD Mon YYYY HH:MM:SS GMT". Past timestamps clamp to 0 ms,
 * and future deltas clamp to 10 days (864,000 seconds) to prevent overflow.
 *
 * @param s NUL-terminated Retry-After header value starting at the weekday token.
 * @return Delay in milliseconds (>= 0), or -1 if the format is invalid.
 */
static int64_t parse_http_date_delta_ms(const char *s) {
    /* Skip weekday prefix "Wdy, " */
    const char *comma = strchr(s, ',');
    if (!comma) return -1;
    const char *p = comma + 1;
    while (*p == ' ' || *p == '\t') p++;
    /* Minimum length check for "DD Mon YYYY HH:MM:SS" (20 chars before optional " GMT") */
    if (strlen(p) < 20) return -1;
    int day = parse_2digits(p);
    if (day < 1 || day > 31 || p[2] != ' ') return -1;
    int mon = parse_http_month(p + 3);
    if (mon < 1 || p[6] != ' ') return -1;
    int year = parse_4digits(p + 7);
    if (year < 1970 || p[11] != ' ') return -1;
    int hh = parse_2digits(p + 12);
    int mm = parse_2digits(p + 15);
    int ss = parse_2digits(p + 18);
    if (hh < 0 || hh > 23 || p[14] != ':' || mm < 0 || mm > 59 ||
        p[17] != ':' || ss < 0 || ss > 60) {
        return -1;
    }
    int64_t target_sec = days_from_civil(year, mon, day) * 86400LL +
                         (int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss;
    int64_t now_sec = (int64_t)time(NULL);
    int64_t delta = target_sec - now_sec;
    if (delta <= 0) return 0;
    if (delta > 864000LL) delta = 864000LL;
    return delta * 1000LL;
}

int64_t cm_transport_parse_retry_after_ms(const cm_http_response_t *resp) {
    if (resp == NULL || resp->headers == NULL) return 0;
    const char *name = "retry-after";
    size_t name_len = strlen(name);
    for (size_t i = 0; i < resp->header_count; i++) {
        const char *line = resp->headers[i];
        if (line == NULL) continue;
        const char *colon = strchr(line, ':');
        if (colon == NULL || (size_t)(colon - line) != name_len) continue;
        bool match = true;
        for (size_t j = 0; j < name_len; j++) {
            if (tolower((unsigned char)line[j]) != name[j]) { match = false; break; }
        }
        if (!match) continue;
        const char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (isdigit((unsigned char)*v)) {
            /* Integer delay-seconds form */
            int64_t secs = 0;
            while (isdigit((unsigned char)*v)) {
                secs = secs * 10 + (int64_t)(*v - '0');
                v++;
                if (secs > 864000) { secs = 864000; break; } /* Cap at 10 days to prevent overflow */
            }
            return secs * 1000;
        }
        /* IMF-fixdate timestamp form */
        int64_t delta_ms = parse_http_date_delta_ms(v);
        if (delta_ms >= 0) return delta_ms;
    }
    return 0;
}

cm_status_t cm_transport_map_curl_error(CURLcode rc, bool *sent) {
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
            return CM_ERR_NETWORK; /* Request may have been sent with unknown outcome */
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
            if (http_status >= 300) return CM_ERR_HTTP;
            return CM_OK;
    }
}

/* ========================================================================
 * Synchronous (non-streaming) request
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
    if (req == NULL || req->url == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "http request or url is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_curl_pool_t *p = (cm_curl_pool_t *)pool;
    CURL *h = cm_curl_pool_borrow(p, error);
    if (h == NULL) return error ? error->code : CM_ERR_NO_MEMORY;

    out->allocator = cm_curl_pool_allocator(p);
    const cm_allocator_t *a = out->allocator ? out->allocator : cm_default_allocator();

    xfer_ctx_t ctx = {0};
    ctx.handle = h;
    ctx.max_bytes = max_response_bytes ? max_response_bytes : CM_DEFAULT_MAX_RESPONSE;
    ctx.cancel = cancel_token;
    ctx.allocator = a;

    struct curl_slist *headers = cm_transport_build_headers(req, endpoint);

    setup_request_method_and_url(h, req, headers);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &ctx);
    apply_common_opts(h, endpoint, &ctx, false);

    CURLcode rc = curl_easy_perform(h);
    double connect_time = -1;
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME, &connect_time);
    out->request_sent = connect_time > 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &out->http_status);

    out->resp.headers = ctx.resp_hdrs;
    out->resp.header_count = ctx.resp_hdr_count;
    ctx.resp_hdrs = NULL;
    out->retry_after_ms = cm_transport_parse_retry_after_ms(&out->resp);

    cm_status_t status;
    if (ctx.aborted && cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        status = CM_ERR_CANCELLED;
    } else if (ctx.aborted_by_size) {
        status = CM_ERR_INTERNAL;
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, "response body exceeded max_response_bytes");
        }
    } else if (rc != CURLE_OK) {
        status = cm_transport_map_curl_error(rc, &out->request_sent);
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, curl_easy_strerror(rc));
        }
    } else if (out->http_status >= 300) {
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

    if (status == CM_OK || out->http_status >= 300) {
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
    if (r->header_list) cm_transport_free_headers(r->header_list);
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
 * Streaming request
 * ======================================================================== */

cm_status_t cm_transport_perform_stream(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    size_t max_total_bytes,
    cm_stream_framer_t *framer,
    cm_sse_callback_fn sse_cb,
    void *sse_userdata,
    long *out_http_status,
    bool *out_request_sent,
    cm_transport_result_t *out_err_resp,
    cm_error_t *error)
{
    if (out_err_resp != NULL) memset(out_err_resp, 0, sizeof(*out_err_resp));

    cm_curl_pool_t *p = (cm_curl_pool_t *)pool;
    CURL *h = cm_curl_pool_borrow(p, error);
    if (h == NULL) return error ? error->code : CM_ERR_NO_MEMORY;

    const cm_allocator_t *a = cm_curl_pool_allocator(p);
    const cm_allocator_t *fa = a ? a : cm_default_allocator();

    xfer_ctx_t ctx = {0};
    ctx.handle = h;
    ctx.max_bytes = max_total_bytes ? max_total_bytes : CM_DEFAULT_MAX_STREAM;
    ctx.cancel = cancel_token;
    ctx.framer = framer;
    ctx.sse_cb = sse_cb;
    ctx.sse_userdata = sse_userdata;
    ctx.allocator = fa;

    struct curl_slist *headers = cm_transport_build_headers(req, endpoint);

    setup_request_method_and_url(h, req, headers);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_stream_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &ctx);
    /* Streaming uses idle low-speed timeout rather than a total request timeout. */
    apply_common_opts(h, endpoint, &ctx, true);

    CURLcode rc = curl_easy_perform(h);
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
    } else if (ctx.stream_err_status != CM_OK) {
        status = ctx.stream_err_status;
        if (error != NULL && error->code == CM_OK) {
            error->code = status;
        }
    } else if (rc != CURLE_OK) {
        status = cm_transport_map_curl_error(rc, &sent);
        if (out_request_sent) *out_request_sent = sent;
        if (error != NULL) {
            error->code = status;
            cm_error_set_message(error, curl_easy_strerror(rc));
        }
    } else if (http_status >= 300) {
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
        /* Stream reached EOF cleanly: flush any buffered trailing SSE event in the framer. */
        cm_status_t frc = cm_stream_framer_flush(framer, sse_cb, sse_userdata);
        if (frc != CM_OK) status = frc;
    }

    if (out_err_resp != NULL && http_status >= 300) {
        /* Transfer ownership of captured error body and headers to out_err_resp. */
        out_err_resp->allocator = fa;
        out_err_resp->http_status = http_status;
        out_err_resp->request_sent = sent;
        out_err_resp->body_buf = ctx.buf;
        out_err_resp->body_cap = ctx.cap;
        out_err_resp->resp.http_status = http_status;
        out_err_resp->resp.body = ctx.buf;
        out_err_resp->resp.body_len = ctx.len;
        out_err_resp->resp.headers = ctx.resp_hdrs;
        out_err_resp->resp.header_count = ctx.resp_hdr_count;
        out_err_resp->retry_after_ms = cm_transport_parse_retry_after_ms(&out_err_resp->resp);
        ctx.buf = NULL;
        ctx.resp_hdrs = NULL;
        ctx.resp_hdr_count = 0;
    } else {
        xfer_clear_headers(&ctx);
        fa->free_fn(fa->ctx, ctx.resp_hdrs);
        fa->free_fn(fa->ctx, ctx.buf);
    }

    cm_transport_free_headers(headers);
    fa->free_fn(fa->ctx, ctx.ca_path_dup);
    fa->free_fn(fa->ctx, ctx.proxy_dup);
    cm_curl_pool_return(p, h);
    return status;
}
