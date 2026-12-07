#include "cmodel.h"
#include "cm_sse_parser.h"
#include "cm_transport.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ========================================================================
 * SSE parser 事件收集器
 * ======================================================================== */
#define MAX_EV 16
typedef struct {
    int n;
    char data[MAX_EV][128];
    int has_retry[MAX_EV];
} ev_sink_t;

static cm_status_t ev_cb(const cm_sse_event_t *e, void *ud) {
    ev_sink_t *s = (ev_sink_t *)ud;
    if (e->data != NULL && s->n < MAX_EV) {
        size_t len = strlen(e->data);
        if (len > sizeof(s->data[0]) - 1) len = sizeof(s->data[0]) - 1;
        memcpy(s->data[s->n], e->data, len);
        s->data[s->n][len] = '\0';
    }
    if (s->n < MAX_EV) s->has_retry[s->n] = e->has_retry ? 1 : 0;
    s->n++;
    return CM_OK;
}

static int t_sse_chunked(void) {
    /* 数据按 5 字节碎片喂入，跨行/跨事件边界都能正确分帧 */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    const char *feed = "data: hello\n\ndata: world\n\n";
    size_t total = strlen(feed);
    for (size_t i = 0; i < total; i += 5) {
        size_t n = total - i < 5 ? total - i : 5;
        if (cm_sse_parser_feed(p, feed + i, n, ev_cb, &sink) != CM_OK) return 1;
    }
    int ok = sink.n == 2 && strcmp(sink.data[0], "hello") == 0 &&
             strcmp(sink.data[1], "world") == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_multi_data_flush(void) {
    /* 多行 data 以 '\n' 拼接；EOF 未闭合行由 flush 冲刷 */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_sse_parser_feed(p, "data: a\ndata: b\n\n", 17, ev_cb, &sink);
    if (!(sink.n == 1 && strcmp(sink.data[0], "a\nb") == 0)) {
        cm_sse_parser_destroy(p);
        return 1;
    }
    cm_sse_parser_feed(p, "data: x", 7, ev_cb, &sink); /* 无换行尾 */
    if (cm_sse_parser_flush(p, ev_cb, &sink) != CM_OK) {
        cm_sse_parser_destroy(p);
        return 1;
    }
    int ok = sink.n == 2 && strcmp(sink.data[1], "x") == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_crlf_comments(void) {
    /* CRLF 行尾 + 注释/心跳行忽略 */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_sse_parser_feed(p, ": ping\r\ndata: crlf\r\n\r\n", 22, ev_cb, &sink);
    int ok = sink.n == 1 && strcmp(sink.data[0], "crlf") == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_retry_overflow(void) {
    /* retry 数值超 int 范围时不得溢出 UB；视为无效 */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_status_t rc = cm_sse_parser_feed(
        p, "retry: 99999999999999999999\ndata: ok\n\n", 38, ev_cb, &sink);
    int ok = (rc == CM_OK) && sink.n == 1 && sink.has_retry[0] == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_event_limit(void) {
    /* 单事件 data 超限返回 CM_ERR_PROTOCOL（20 字节 data > 16 上限） */
    cm_sse_parser_config_t cfg;
    cm_sse_parser_config_init(&cfg);
    cfg.max_event_bytes = 16;
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_sse_parser_t *p = cm_sse_parser_create(&cfg, &err);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_status_t rc = cm_sse_parser_feed(
        p, "data: 0123456789ABCDEFGHIJ\n\n", 28, ev_cb, &sink);
    int ok = (rc == CM_ERR_PROTOCOL);
    cm_sse_parser_destroy(p);
    cm_error_cleanup(&err);
    return ok ? 0 : 1;
}

static int t_http_status_map(void) {
    int ok = cm_status_from_http(401) == CM_ERR_AUTH &&
             cm_status_from_http(429) == CM_ERR_RATE_LIMIT &&
             cm_status_from_http(503) == CM_ERR_PROVIDER &&
             cm_status_from_http(200) == CM_OK &&
             cm_status_from_http(404) == CM_ERR_HTTP;
    return ok ? 0 : 1;
}

int main(void) {
    cm_str_view_t a = CM_STR_LIT("hello");
    cm_str_view_t b = cm_str_from_cstr("hello");
    if (!cm_str_view_eq(a, b)) {
        fprintf(stderr, "str_view_eq failed\n");
        return 1;
    }
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_error_set_message(&err, "test message");
    if (err.message.len != 12) {
        fprintf(stderr, "error message len mismatch\n");
        return 1;
    }
    cm_error_cleanup(&err);

    cm_cancel_token_t *tok = cm_cancel_token_create(NULL);
    if (tok == NULL || cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_cancel(tok);
    if (!cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_destroy(tok);

    struct { const char *name; int (*fn)(void); } sse_tests[] = {
        {"sse_chunked", t_sse_chunked},
        {"sse_multi_data_flush", t_sse_multi_data_flush},
        {"sse_crlf_comments", t_sse_crlf_comments},
        {"sse_retry_overflow", t_sse_retry_overflow},
        {"sse_event_limit", t_sse_event_limit},
        {"http_status_map", t_http_status_map},
    };
    for (size_t i = 0; i < sizeof(sse_tests) / sizeof(sse_tests[0]); i++) {
        if (sse_tests[i].fn() != 0) {
            fprintf(stderr, "%s failed\n", sse_tests[i].name);
            return 1;
        }
    }

    printf("unit_main: all checks passed\n");
    return 0;
}
