#include "cmodel.h"
#include "cm_sse_parser.h"
#include "cm_stream_framer.h"
#include "cm_transport.h"
#include "cm_adapter.h"
#include "cm_response_internal.h"
#include "cm_error_internal.h"
#include "cm_credential.h"
#include "cm_orchestration_internal.h"
#include "../../src/providers/common/cm_provider_common.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

/* ========================================================================
 * 毒丸计数分配器：检测泄漏与跨分配器误释放
 * ======================================================================== */
#define POISON_MAGIC 0xCAFEBABE12345678ULL

typedef struct {
    uint64_t magic;
    size_t size;
} poison_hdr_t;

typedef struct {
    size_t live_allocs;
    size_t total_allocs;
} poison_ctx_t;

static void *poison_malloc(void *ctx, size_t size) {
    poison_ctx_t *c = (poison_ctx_t *)ctx;
    poison_hdr_t *h = (poison_hdr_t *)malloc(sizeof(poison_hdr_t) + (size ? size : 1));
    if (!h) return NULL;
    h->magic = POISON_MAGIC;
    h->size = size;
    c->live_allocs++;
    c->total_allocs++;
    return (void *)(h + 1);
}

static void *poison_realloc(void *ctx, void *ptr, size_t size) {
    if (ptr == NULL) return poison_malloc(ctx, size);
    (void)ctx;
    poison_hdr_t *old = ((poison_hdr_t *)ptr) - 1;
    if (old->magic != POISON_MAGIC) {
        fprintf(stderr, "POISON VIOLATION: realloc on non-custom pointer!\n");
        abort();
    }
    poison_hdr_t *nh = (poison_hdr_t *)realloc(old, sizeof(poison_hdr_t) + (size ? size : 1));
    if (!nh) return NULL;
    nh->size = size;
    return (void *)(nh + 1);
}

static void poison_free(void *ctx, void *ptr) {
    if (ptr == NULL) return;
    poison_ctx_t *c = (poison_ctx_t *)ctx;
    poison_hdr_t *h = ((poison_hdr_t *)ptr) - 1;
    if (h->magic != POISON_MAGIC) {
        fprintf(stderr, "POISON VIOLATION: free on non-custom pointer!\n");
        abort();
    }
    h->magic = 0;
    c->live_allocs--;
    free(h);
}

/* ========================================================================
 * SSE / NDJSON 测试收集器
 * ======================================================================== */
#define MAX_EV 16
typedef struct {
    int n;
    char data[MAX_EV][256];
    char id[MAX_EV][64];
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
    if (e->id != NULL && s->n < MAX_EV) {
        size_t len = strlen(e->id);
        if (len > sizeof(s->id[0]) - 1) len = sizeof(s->id[0]) - 1;
        memcpy(s->id[s->n], e->id, len);
        s->id[s->n][len] = '\0';
    }
    if (s->n < MAX_EV) s->has_retry[s->n] = e->has_retry ? 1 : 0;
    s->n++;
    return CM_OK;
}

static int t_sse_chunked(void) {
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

static int t_sse_partial_less_than_half(void) {
    /* 回归：第一次 feed 消费的行 < buf_len/2 且尾部存在长不完整行时，
     * 第二次 feed 不得重复解析第一条事件 */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    const char *chunk1 = "data: one\n\ndata: 0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    const char *chunk2 = "_end\n\n";
    if (cm_sse_parser_feed(p, chunk1, strlen(chunk1), ev_cb, &sink) != CM_OK) return 1;
    if (sink.n != 1 || strcmp(sink.data[0], "one") != 0) {
        cm_sse_parser_destroy(p);
        return 1;
    }
    if (cm_sse_parser_feed(p, chunk2, strlen(chunk2), ev_cb, &sink) != CM_OK) return 1;
    int ok = (sink.n == 2) &&
             (strcmp(sink.data[0], "one") == 0) &&
             (strcmp(sink.data[1], "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_end") == 0);
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_multi_data_flush(void) {
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_sse_parser_feed(p, "data: a\ndata: b\n\n", 17, ev_cb, &sink);
    if (!(sink.n == 1 && strcmp(sink.data[0], "a\nb") == 0)) {
        cm_sse_parser_destroy(p);
        return 1;
    }
    cm_sse_parser_feed(p, "data: x", 7, ev_cb, &sink);
    if (cm_sse_parser_flush(p, ev_cb, &sink) != CM_OK) {
        cm_sse_parser_destroy(p);
        return 1;
    }
    int ok = sink.n == 2 && strcmp(sink.data[1], "x") == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_crlf_comments(void) {
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    ev_sink_t sink = {0};
    cm_sse_parser_feed(p, ": ping\r\ndata: crlf\r\n\r\n", 22, ev_cb, &sink);
    int ok = sink.n == 1 && strcmp(sink.data[0], "crlf") == 0;
    cm_sse_parser_destroy(p);
    if (!ok) return 1;

    /* 回归："\r\n" 恰好在 TCP 分包边界被拆开时，不得误判为两个换行（伪事件边界） */
    p = cm_sse_parser_create(NULL, NULL);
    if (p == NULL) return 1;
    memset(&sink, 0, sizeof(sink));
    const char *p1 = "data: line1\r";
    const char *p2 = "\ndata: line2\r\n\r\n";
    cm_sse_parser_feed(p, p1, strlen(p1), ev_cb, &sink);
    ok = sink.n == 0;
    cm_sse_parser_feed(p, p2, strlen(p2), ev_cb, &sink);
    ok = ok && sink.n == 1 && strcmp(sink.data[0], "line1\nline2") == 0;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_sse_retry_overflow(void) {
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

static int t_ndjson_framer(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };
    cm_stream_framer_config_t cfg;
    cm_stream_framer_config_init(&cfg);
    cfg.framing = CM_STREAM_FRAMING_NDJSON;
    cfg.allocator = &alloc;

    cm_stream_framer_t *f = cm_stream_framer_create(&cfg, NULL);
    if (!f) return 1;
    ev_sink_t sink = {0};
    const char *nd = "{\"a\":1}\r\n\n{\"b\":2}\n{\"c\":3}";
    size_t len = strlen(nd);
    for (size_t i = 0; i < len; i += 3) {
        size_t n = len - i < 3 ? len - i : 3;
        if (cm_stream_framer_feed(f, nd + i, n, ev_cb, &sink) != CM_OK) return 1;
    }
    if (cm_stream_framer_flush(f, ev_cb, &sink) != CM_OK) return 1;
    int ok = sink.n == 3 &&
             strcmp(sink.data[0], "{\"a\":1}") == 0 &&
             strcmp(sink.data[1], "{\"b\":2}") == 0 &&
             strcmp(sink.data[2], "{\"c\":3}") == 0;
    cm_stream_framer_destroy(f);
    return (ok && pctx.live_allocs == 0) ? 0 : 1;
}

static int t_error_multi_fields_and_chunks(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };
    cm_error_t err;
    cm_error_init(&err, &alloc);

    cm_error_set_message(&err, "rate limit exceeded");
    cm_error_set_provider_code_n(&err, "rate_limit", 10);
    cm_error_set_request_id_n(&err, "req_abc123", 10);
    char big[512];
    memset(big, 'x', sizeof(big));
    cm_error_set_raw_json_n(&err, big, sizeof(big));

    int ok = err.message.len == 19 && strcmp(err.message.data, "rate limit exceeded") == 0 &&
             err.provider_code.len == 10 && strcmp(err.provider_code.data, "rate_limit") == 0 &&
             err.request_id.len == 10 && strcmp(err.request_id.data, "req_abc123") == 0 &&
             err.raw_error_json.len == 512 && err.raw_error_json.data[511] == 'x';

    cm_error_reset(&err);
    ok = ok && err.message.data == NULL && err.provider_code.data == NULL;
    cm_error_set_message(&err, "after reset");
    ok = ok && strcmp(err.message.data, "after reset") == 0;
    cm_error_cleanup(&err);
    return (ok && pctx.live_allocs == 0) ? 0 : 1;
}

static int t_response_deep_copy_and_result_chunks(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };

    cm_result_t res = {0};
    res.allocator = &alloc;
    res.tool_calls = alloc.malloc_fn(alloc.ctx, sizeof(cm_tool_call_t) * 2);
    res.tool_call_count = 2;

    /* 插入超过 1KB 的字符串强制触发 str_chunks 分配新块，验证旧指针不悬空 */
    char long_arg[1500];
    memset(long_arg, 'a', sizeof(long_arg));
    res.tool_calls[0].id = cm_result_store_str(&res, "call_1", 6);
    res.tool_calls[0].name = cm_result_store_str(&res, "fn_one", 6);
    res.tool_calls[0].arguments_json = cm_result_store_str(&res, long_arg, sizeof(long_arg));
    res.tool_calls[1].id = cm_result_store_str(&res, "call_2", 6);
    res.tool_calls[1].name = cm_result_store_str(&res, "fn_two", 6);
    res.tool_calls[1].arguments_json = cm_result_store_str(&res, "{\"k\":1}", 7);

    cm_chat_response_t *resp = cm_chat_response_create(&alloc);
    if (!resp) return 1;
    cm_chat_response_add_thinking(resp, "think...", 8, "sig_1", 5);
    cm_chat_response_set_content(resp, "answer", 6);
    cm_chat_response_set_tool_calls(resp, res.tool_calls, res.tool_call_count);

    /* 释放 res 后，resp 仍必须完全有效（无 UAF） */
    cm_result_free(&res);

    const cm_message_t *m = cm_chat_response_get_message(resp);
    int ok = m != NULL && m->part_count == 2 &&
             m->parts[0].type == CM_PART_THINKING &&
             strncmp(m->parts[0].as.thinking.text.data, "think...", 8) == 0 &&
             strncmp(m->parts[0].as.thinking.signature.data, "sig_1", 5) == 0 &&
             m->parts[1].type == CM_PART_TEXT &&
             strcmp(m->parts[1].as.text.data, "answer") == 0 &&
             m->tool_call_count == 2 &&
             strcmp(m->tool_calls[0].id.data, "call_1") == 0 &&
             m->tool_calls[0].arguments_json.len == 1500 &&
             strcmp(m->tool_calls[1].name.data, "fn_two") == 0;

    cm_chat_response_destroy(resp);
    return (ok && pctx.live_allocs == 0) ? 0 : 1;
}

static int t_client_config_deep_copy(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };
    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    cfg.allocator = alloc;

    cm_client_t *c = cm_client_create(&cfg, NULL);
    if (!c) return 1;

    char ep_id[] = "ep1";
    char base[] = "https://api.example.com/v1";
    char mod_id[] = "m1";
    char rmod[] = "gpt-4o";

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = cm_str_from_cstr(ep_id);
    ep.base_url = cm_str_from_cstr(base);
    if (cm_client_add_endpoint(c, &ep, NULL) != CM_OK) return 1;

    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = cm_str_from_cstr(mod_id);
    m.endpoint_id = cm_str_from_cstr(ep_id);
    m.remote_model = cm_str_from_cstr(rmod);
    m.capabilities.known = CM_CAP_CHAT;
    m.capabilities.supported = CM_CAP_CHAT;
    if (cm_client_add_model(c, &m, NULL) != CM_OK) return 1;

    /* 破坏调用方栈上字符串 */
    memset(ep_id, 'X', sizeof(ep_id) - 1);
    memset(base, 'X', sizeof(base) - 1);
    memset(mod_id, 'X', sizeof(mod_id) - 1);
    memset(rmod, 'X', sizeof(rmod) - 1);

    cm_client_destroy(c);
    return pctx.live_allocs == 0 ? 0 : 1;
}

static int t_http_status_map(void) {
    int ok = cm_status_from_http(401) == CM_ERR_AUTH &&
             cm_status_from_http(429) == CM_ERR_RATE_LIMIT &&
             cm_status_from_http(503) == CM_ERR_PROVIDER &&
             cm_status_from_http(200) == CM_OK &&
             cm_status_from_http(204) == CM_OK &&
             cm_status_from_http(301) == CM_ERR_HTTP &&
             cm_status_from_http(302) == CM_ERR_HTTP &&
             cm_status_from_http(307) == CM_ERR_HTTP &&
             cm_status_from_http(404) == CM_ERR_HTTP;
    return ok ? 0 : 1;
}

static int t_secure_zero_and_endpoint_abi(void) {
    unsigned char buf[64];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (unsigned char)(i + 1);
    cm_secure_zero(buf, sizeof(buf));
    for (size_t i = 0; i < sizeof(buf); i++) {
        if (buf[i] != 0) return 1;
    }
    cm_secure_zero(NULL, 8);
    cm_secure_zero(buf, 0);

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    if (ep.follow_redirects != false) return 1;

    /* Simulate a legacy caller whose struct_size omits follow_redirects. */
    ep.id = CM_STR_LIT("legacy-ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
    ep.follow_redirects = true;
    ep.struct_size = (uint32_t)offsetof(cm_endpoint_config_t, follow_redirects);

    cm_client_t *c = cm_client_create(NULL, NULL);
    if (c == NULL) return 1;
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_status_t rc = cm_client_add_endpoint(c, &ep, &err);
    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return rc == CM_OK ? 0 : 1;
}

static cm_status_t overflow_cred_fn(void *ud, cm_str_view_t ep,
                                    char *buf, size_t cap, size_t *out_len) {
    (void)ud; (void)ep;
    if (cap > 0) buf[0] = 's';
    *out_len = cap; /* 故意等于 buf_cap 触发溢出保护 */
    return CM_OK;
}

static int t_error_allocator_and_credential_guard(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };
    cm_error_t err;
    cm_error_init(&err, &alloc);
    int ok = (cm_error_allocator(&err) == &alloc);
    ok = ok && (cm_error_allocator(NULL) == cm_default_allocator());

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.credential_provider = overflow_cred_fn;

    char sec[16] = {0};
    size_t slen = 0;
    cm_status_t rc = cm_credential_fetch(&ep, sec, sizeof(sec), &slen, &err);
    ok = ok && rc == CM_ERR_NO_MEMORY && slen == 0 && sec[0] == '\0' &&
         err.code == CM_ERR_NO_MEMORY;

    cm_error_cleanup(&err);
    return (ok && pctx.live_allocs == 0) ? 0 : 1;
}

static int t_capability_checks(void) {
    cm_client_t *c = cm_client_create(NULL, NULL);
    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
    cm_client_add_endpoint(c, &ep, NULL);

    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = CM_STR_LIT("strict-chat");
    m.endpoint_id = CM_STR_LIT("ep");
    m.remote_model = CM_STR_LIT("m1");
    m.capabilities.known = CM_CAP_CHAT | CM_CAP_TOOL_CALL | CM_CAP_VISION | CM_CAP_JSON_SCHEMA;
    m.capabilities.supported = CM_CAP_CHAT;
    cm_client_add_model(c, &m, NULL);
    cm_client_start(c, NULL);

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_endpoint_config_t bad_ep;
    cm_endpoint_config_init(&bad_ep);
    int ok = cm_client_add_endpoint(c, &bad_ep, &err) == CM_ERR_INVALID_ARGUMENT;

    cm_model_config_t bad_m;
    cm_model_config_init(&bad_m);
    bad_m.id = CM_STR_LIT("bad-caps");
    bad_m.endpoint_id = CM_STR_LIT("ep");
    bad_m.capabilities.known = CM_CAP_CHAT;
    bad_m.capabilities.supported = CM_CAP_CHAT | CM_CAP_VISION;
    ok = ok && cm_client_add_model(c, &bad_m, &err) == CM_ERR_INVALID_ARGUMENT;

    cm_content_part_t tp; cm_content_part_init(&tp, CM_PART_TEXT);
    tp.as.text = CM_STR_LIT("hi");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &tp; msg.part_count = 1;

    cm_tool_t tool; cm_tool_init(&tool); tool.name = CM_STR_LIT("f");
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("strict-chat");
    req.messages = &msg; req.message_count = 1;
    req.tools = &tool; req.tool_count = 1;

    cm_chat_response_t *resp = NULL;
    ok = ok && cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_UNSUPPORTED && resp == NULL;

    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("strict-chat");
    req.messages = &msg; req.message_count = 1;
    req.response_format_json = CM_STR_LIT("{\"type\":\"json_object\"}");
    ok = ok && cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_UNSUPPORTED;

    cm_content_part_t ip; cm_content_part_init(&ip, CM_PART_IMAGE_URL);
    ip.as.media_url.url = CM_STR_LIT("https://img.test/a.png");
    msg.parts = &ip; msg.part_count = 1;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("strict-chat");
    req.messages = &msg; req.message_count = 1;
    ok = ok && cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_UNSUPPORTED;

    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return ok ? 0 : 1;
}

static int t_retry_after_http_date_and_budget(void) {
    /* 1. 秒数形式 Retry-After */
    char s_sec[] = "Retry-After: 12";
    char *h_sec[] = { s_sec };
    cm_http_response_t r_sec = { .headers = h_sec, .header_count = 1 };
    if (cm_transport_parse_retry_after_ms(&r_sec) != 12000) return 1;

    /* 2. 过去 HTTP-date 应钳位为 0 */
    char s_past[] = "retry-after: Wed, 21 Oct 2015 07:28:00 GMT";
    char *h_past[] = { s_past };
    cm_http_response_t r_past = { .headers = h_past, .header_count = 1 };
    if (cm_transport_parse_retry_after_ms(&r_past) != 0) return 1;

    /* 3. 未来 IMF-fixdate 应解析为正毫秒数 */
    char s_future[] = "Retry-After: Wed, 21 Oct 2037 07:28:00 GMT";
    char *h_future[] = { s_future };
    cm_http_response_t r_future = { .headers = h_future, .header_count = 1 };
    int64_t delta = cm_transport_parse_retry_after_ms(&r_future);
    if (delta <= 1000000LL) return 1;

    /* 4. 自定义策略：base_delay_ms=10, max_delay_ms=20 -> 延迟在 [20, 40] */
    cm_retry_policy_t pol = {
        .base_delay_ms = 10,
        .max_delay_ms = 20,
        .max_attempts = 2,
        .total_budget_ms = 500,
    };
    int64_t d = cm_retry_compute_delay_ms(3, -1, &pol);
    if (d < 20 || d > 40) return 1;
    int64_t d_hi = cm_retry_compute_delay_ms(100, -1, &pol);
    if (d_hi < 20 || d_hi > 40) return 1;
    return 0;
}

static int t_dynamic_tables_and_media_caps(void) {
    poison_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, poison_malloc, poison_realloc, poison_free };
    cm_client_config_t cfg; cm_client_config_init(&cfg);
    cfg.allocator = alloc;
    cm_client_t *c = cm_client_create(&cfg, NULL);
    if (!c) return 1;

    char ep_name[32], m_name[32];
    for (int i = 0; i < 80; i++) {
        snprintf(ep_name, sizeof(ep_name), "ep_%d", i);
        cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
        ep.id = cm_str_from_cstr(ep_name);
        ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
        if (cm_client_add_endpoint(c, &ep, NULL) != CM_OK) return 1;
    }
    for (int i = 0; i < 300; i++) {
        snprintf(ep_name, sizeof(ep_name), "ep_%d", i % 80);
        snprintf(m_name, sizeof(m_name), "mod_%d", i);
        cm_model_config_t m; cm_model_config_init(&m);
        m.id = cm_str_from_cstr(m_name);
        m.endpoint_id = cm_str_from_cstr(ep_name);
        m.remote_model = cm_str_from_cstr(m_name);
        m.capabilities.known = CM_CAP_CHAT | CM_CAP_AUDIO_INPUT | CM_CAP_FILE_INPUT;
        m.capabilities.supported = CM_CAP_CHAT;
        if (cm_client_add_model(c, &m, NULL) != CM_OK) return 1;
    }
    if (cm_client_start(c, NULL) != CM_OK) return 1;

    cm_error_t err; cm_error_init(&err, &alloc);
    cm_content_part_t ap; cm_content_part_init(&ap, CM_PART_AUDIO_DATA);
    ap.as.media_data.bytes.data = (const uint8_t *)"aud"; ap.as.media_data.bytes.len = 3;
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &ap; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("mod_299");
    req.messages = &msg; req.message_count = 1;
    cm_chat_response_t *resp = NULL;
    int ok = (cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_UNSUPPORTED && resp == NULL);

    cm_content_part_t fp; cm_content_part_init(&fp, CM_PART_FILE_DATA);
    fp.as.media_data.bytes.data = (const uint8_t *)"pdf"; fp.as.media_data.bytes.len = 3;
    msg.parts = &fp;
    cm_error_reset(&err);
    ok = ok && (cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_UNSUPPORTED && resp == NULL);

    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return (ok && pctx.live_allocs == 0) ? 0 : 1;
}

static int t_sse_spec_edge_cases(void) {
    /* 1. UTF-8 BOM stripped even when fed byte-by-byte */
    cm_sse_parser_t *p = cm_sse_parser_create(NULL, NULL);
    if (!p) return 1;
    ev_sink_t sink = {0};
    const char bom_stream[] = "\xEF\xBB\xBF" "data: hi\n\n";
    for (size_t i = 0; i < sizeof(bom_stream) - 1; i++) {
        if (cm_sse_parser_feed(p, &bom_stream[i], 1, ev_cb, &sink) != CM_OK) {
            cm_sse_parser_destroy(p);
            return 1;
        }
    }
    int ok = (sink.n == 1 && strcmp(sink.data[0], "hi") == 0);
    cm_sse_parser_destroy(p);

    /* 2. Non-digit / empty retry ignored; NUL in id ignored */
    p = cm_sse_parser_create(NULL, NULL);
    memset(&sink, 0, sizeof(sink));
    const char bad_fields[] = "retry: 12abc\nretry:\nid: a\0b\ndata: ok\n\n";
    ok = ok && cm_sse_parser_feed(p, bad_fields, sizeof(bad_fields) - 1, ev_cb, &sink) == CM_OK;
    ok = ok && sink.n == 1 && sink.has_retry[0] == 0 && sink.id[0][0] == '\0';
    cm_sse_parser_destroy(p);

    /* 3. event: field exceeding max_event_bytes triggers CM_ERR_PROTOCOL */
    cm_sse_parser_config_t cfg;
    cm_sse_parser_config_init(&cfg);
    cfg.max_event_bytes = 8;
    p = cm_sse_parser_create(&cfg, NULL);
    cm_status_t rc = cm_sse_parser_feed(p, "event: too_long_event_name\n\n", 28, ev_cb, &sink);
    ok = ok && rc == CM_ERR_PROTOCOL;
    cm_sse_parser_destroy(p);
    return ok ? 0 : 1;
}

static int t_retry_policy_alignment(void) {
    int ok = cm_should_retry(CM_ERR_PROVIDER, 529, true, false) == true &&
             cm_should_retry(CM_ERR_QUOTA, 429, true, false) == false &&
             cm_should_retry(CM_ERR_QUOTA, 402, true, false) == false &&
             cm_should_retry(CM_ERR_RATE_LIMIT, 429, true, false) == true;
    return ok ? 0 : 1;
}

static int t_provider_common_v3(void) {
    cm_str_view_t mime = {0}, b64 = {0};
    int ok = cm_parse_base64_data_uri(CM_STR_LIT("data:image/jpeg;base64,/9j/4AAQ"), &mime, &b64) &&
             cm_str_view_eq(mime, CM_STR_LIT("image/jpeg")) &&
             cm_str_view_eq(b64, CM_STR_LIT("/9j/4AAQ"));
    ok = ok && cm_parse_base64_data_uri(CM_STR_LIT("DATA:application/pdf;base64,JVBERi0="), &mime, &b64) &&
         cm_str_view_eq(mime, CM_STR_LIT("application/pdf")) &&
         cm_str_view_eq(b64, CM_STR_LIT("JVBERi0="));
    ok = ok && cm_parse_base64_data_uri(CM_STR_LIT("data:;base64,AAAA"), &mime, &b64) &&
         mime.len == 0 && cm_str_view_eq(b64, CM_STR_LIT("AAAA"));
    ok = ok && !cm_parse_base64_data_uri(CM_STR_LIT("data:image/png;base64,"), &mime, &b64) &&
         !cm_parse_base64_data_uri(CM_STR_LIT("https://example.com/a.png"), &mime, &b64) &&
         !cm_parse_base64_data_uri(CM_STR_LIT("data:text/plain,hello"), &mime, &b64);

    double row[2] = {0};
    yyjson_doc *d_ok = yyjson_read("[1.5, -2]", 9, 0);
    yyjson_doc *d_str = yyjson_read("[1.5, \"bad\"]", 12, 0);
    yyjson_doc *d_len = yyjson_read("[1.5]", 5, 0);
    ok = ok && cm_yy_copy_f64_row(yyjson_doc_get_root(d_ok), row, 2) &&
         row[0] == 1.5 && row[1] == -2.0 &&
         !cm_yy_copy_f64_row(yyjson_doc_get_root(d_str), row, 2) &&
         !cm_yy_copy_f64_row(yyjson_doc_get_root(d_len), row, 2);
    yyjson_doc_free(d_ok);
    yyjson_doc_free(d_str);
    yyjson_doc_free(d_len);
    return ok ? 0 : 1;
}

int main(void) {
    cm_str_view_t a = CM_STR_LIT("hello");
    cm_str_view_t b = cm_str_from_cstr("hello");
    if (!cm_str_view_eq(a, b)) return 1;

    cm_cancel_token_t *tok = cm_cancel_token_create(NULL);
    if (tok == NULL || cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_cancel(tok);
    if (!cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_destroy(tok);

    struct { const char *name; int (*fn)(void); } tests[] = {
        {"sse_chunked", t_sse_chunked},
        {"sse_partial_less_than_half", t_sse_partial_less_than_half},
        {"sse_multi_data_flush", t_sse_multi_data_flush},
        {"sse_crlf_comments", t_sse_crlf_comments},
        {"sse_retry_overflow", t_sse_retry_overflow},
        {"sse_event_limit", t_sse_event_limit},
        {"ndjson_framer", t_ndjson_framer},
        {"error_multi_fields_and_chunks", t_error_multi_fields_and_chunks},
        {"response_deep_copy_and_result_chunks", t_response_deep_copy_and_result_chunks},
        {"client_config_deep_copy", t_client_config_deep_copy},
        {"http_status_map", t_http_status_map},
        {"secure_zero_and_endpoint_abi", t_secure_zero_and_endpoint_abi},
        {"error_allocator_and_credential_guard", t_error_allocator_and_credential_guard},
        {"capability_checks", t_capability_checks},
        {"retry_after_http_date_and_budget", t_retry_after_http_date_and_budget},
        {"dynamic_tables_and_media_caps", t_dynamic_tables_and_media_caps},
        {"sse_spec_edge_cases", t_sse_spec_edge_cases},
        {"retry_policy_alignment", t_retry_policy_alignment},
        {"provider_common_v3", t_provider_common_v3},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (tests[i].fn() != 0) {
            fprintf(stderr, "%s failed\n", tests[i].name);
            return 1;
        }
    }

    printf("unit_main: all %zu checks passed\n", sizeof(tests) / sizeof(tests[0]));
    return 0;
}
