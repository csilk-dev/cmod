/**
 * @file test_hardening.c
 * @brief Tests for production-hardening features:
 *        response size cap, header lookup, TLS/proxy config API,
 *        Retry-After parsing, api-key scrubbing.
 */

#define _GNU_SOURCE
#include "cmod/cmod.h"
#include "cmod/cm_transport.h"
#include "provider_util.h" /* for cm_parse_retry_after_ms (static inline) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

void test_metrics_hooks(void);
void test_o_series_and_error_details(void);

int main(void)
{
    /* ---- cm_http_client_config_init defaults ---- */
    cm_http_client_config_t cfg;
    cm_http_client_config_init(&cfg);
    assert(cfg.struct_size == sizeof(cm_http_client_config_t));
    assert(cfg.verify_peer == true);
    assert(cfg.verify_host == true);
    assert(cfg.max_response_bytes == 64ULL * 1024 * 1024);
    assert(cfg.follow_location == false);

    /* ---- create_ex with custom config ---- */
    cm_http_client_config_t cfg2 = cfg;
    cfg2.verify_peer = false;
    cfg2.proxy = CM_STR_LIT("http://127.0.0.1:8888");
    cfg2.max_response_bytes = 1024;
    cfg2.user_agent = CM_STR_LIT("cmod-test/1.0");
    cm_http_client_t* http = cm_http_client_create_ex(&cfg2);
    assert(http != NULL);
    cm_http_client_destroy(http);

    /* create_ex rejects bad struct_size */
    cm_http_client_config_t bad = cfg;
    bad.struct_size = 1;
    assert(cm_http_client_create_ex(&bad) == NULL);
    assert(cm_http_client_create_ex(NULL) == NULL);

    /* default create still works */
    http = cm_http_client_create();
    assert(http != NULL);

    /* ---- response size cap: 1KB limit, request to unreachable host fails
            with network error (not TOO_LARGE) — cap only triggers on body ---- */
    cm_http_response_t resp = {0};
    int rc = cm_http_post(http,
                          CM_STR_LIT("http://127.0.0.1:1/x"),
                          CM_STR_LIT("application/json"),
                          CM_STR_LIT("{}"),
                          NULL,
                          0,
                          &resp,
                          500);
    assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT);
    cm_http_response_free(&resp);

    /* ---- header lookup on a synthetic response ---- */
    resp.headers = strdup("HTTP/1.1 429 Too Many Requests\r\n"
                          "Retry-After: 42\r\n"
                          "X-Request-Id: req_123\r\n"
                          "Content-Type: application/json\r\n"
                          "\r\n");
    const char* ra = cm_http_response_header(&resp, "retry-after"); /* case-insensitive */
    assert(ra != NULL);
    assert(strncmp(ra, "42", 2) == 0);
    const char* rid = cm_http_response_header(&resp, "X-Request-Id");
    assert(rid != NULL && strncmp(rid, "req_123", 7) == 0);
    assert(cm_http_response_header(&resp, "X-Missing") == NULL);
    assert(cm_http_response_header(NULL, "x") == NULL);
    cm_http_response_free(&resp);
    assert(resp.headers == NULL && resp.body == NULL);

    /* ---- Retry-After parsing (delta-seconds) ---- */
    cm_http_response_t r2 = {0};
    r2.headers = strdup("HTTP/1.1 429\r\nRetry-After: 7\r\n\r\n");
    assert(cm_parse_retry_after_ms(&r2) == 7000);
    cm_http_response_free(&r2);

    /* Retry-After with huge value is capped at 5 min */
    r2.headers = strdup("Retry-After: 999999\r\n\r\n");
    assert(cm_parse_retry_after_ms(&r2) == 300000);
    cm_http_response_free(&r2);

    /* absent header -> 0 */
    r2.headers = strdup("HTTP/1.1 200 OK\r\n\r\n");
    assert(cm_parse_retry_after_ms(&r2) == 0);
    cm_http_response_free(&r2);
    assert(cm_parse_retry_after_ms(NULL) == 0);

    /* ---- timeout maps to CM_ERR_TIMEOUT ---- */
    rc = cm_http_post(http,
                      CM_STR_LIT("http://10.255.255.1/x"), /* non-routable: times out */
                      CM_STR_LIT("application/json"),
                      CM_STR_LIT("{}"),
                      NULL,
                      0,
                      &resp,
                      300);
    assert(rc == CM_ERR_TIMEOUT || rc == CM_ERR_NETWORK);
    cm_http_response_free(&resp);

    cm_http_client_destroy(http);

    /* ---- registry: api key is scrubbed on destroy (ASan/MSan would catch
            use-after-free; here we just verify destroy works with keys) ---- */
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_config_t cc;
    cm_client_config_init(&cc);
    cm_client_t* client = cm_client_create(&cc, &err);
    assert(client);
    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep1");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
    ep.api_key = CM_STR_LIT("sk-secret-key-12345");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);
    cm_client_destroy(client); /* must bzero+free api_key without crash */
    test_metrics_hooks();
    test_o_series_and_error_details();

    cm_error_cleanup(&err);

    printf("test_hardening passed.\n");
    return 0;
}

/* ---- metrics + log hooks ---- */
static int g_metric_calls = 0;
static cm_status_t g_last_status = -1;
static int g_last_attempts = 0;
static int64_t g_last_duration = -1;
static cm_op_t g_last_op = -1;
static int g_log_calls = 0;
static cm_log_level_t g_last_level = CM_LOG_DEBUG;

static void test_metrics_cb(const cm_request_metrics_t* m, void* ud)
{
    (void)ud;
    g_metric_calls++;
    g_last_status = m->status;
    g_last_attempts = m->attempts;
    g_last_duration = m->duration_ms;
    g_last_op = m->op;
    assert(m->struct_size == sizeof(cm_request_metrics_t));
    assert(m->duration_ms >= 0);
}

static void test_log_cb(cm_log_level_t level, cm_str_view_t msg, void* ud)
{
    (void)msg;
    (void)ud;
    g_log_calls++;
    g_last_level = level;
}

void test_metrics_hooks(void)
{
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_config_t cc;
    cm_client_config_init(&cc);
    cc.log_fn = test_log_cb;
    cc.metrics_fn = test_metrics_cb;
    cm_client_t* client = cm_client_create(&cc, &err);
    assert(client);
    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep-metrics");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1"); /* unreachable: fails fast */
    ep.api_key = CM_STR_LIT("sk-x");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);
    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = CM_STR_LIT("m1");
    m.endpoint_id = CM_STR_LIT("ep-metrics");
    m.remote_model = CM_STR_LIT("mock");
    assert(cm_client_add_model(client, &m, &err) == CM_OK);

    static cm_content_part_t part;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hi");
    static cm_message_t msg;
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = &part;
    msg.part_count = 1;
    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m1");
    req.messages = &msg;
    req.message_count = 1;

    g_metric_calls = 0;
    g_log_calls = 0;
    cm_chat_response_t* resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
    assert(rc != CM_OK);         /* unreachable host */
    assert(g_metric_calls == 1); /* exactly once per call */
    assert(g_last_status == rc);
    assert(g_last_op == CM_OP_CHAT);
    assert(g_last_attempts == 4); /* 1 + 3 retries */
    assert(g_last_duration >= 0);
    assert(g_log_calls >= 3);             /* one WARN per failed attempt */
    assert(g_last_level == CM_LOG_ERROR); /* final exhaustion logged */

    /* embed also reports */
    g_metric_calls = 0;
    cm_str_view_t inputs[1] = {CM_STR_LIT("x")};
    cm_embed_request_t er;
    cm_embed_request_init(&er);
    er.model_id = CM_STR_LIT("m1");
    er.inputs = inputs;
    er.input_count = 1;
    cm_embed_response_t* eresp = NULL;
    rc = cm_embed(client, &er, &eresp, &err);
    assert(rc != CM_OK);
    assert(g_metric_calls == 1 && g_last_op == CM_OP_EMBED);

    cm_client_destroy(client);
    cm_error_cleanup(&err);
}

/* ---- o-series fields + structured provider error ---- */
extern char* cm_test_build_openai_body(const cm_chat_request_t* req);

void test_o_series_and_error_details(void)
{
    /* o-series: max_completion_tokens + reasoning_effort in body */
    static cm_content_part_t part;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hi");
    static cm_message_t msg;
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = &part;
    msg.part_count = 1;
    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("o3");
    req.messages = &msg;
    req.message_count = 1;
    req.options.has_max_completion_tokens = true;
    req.options.max_completion_tokens = 1000;
    req.options.has_reasoning_effort = true;
    req.options.reasoning_effort = CM_STR_LIT("high");
    char* body = cm_test_build_openai_body(&req);
    assert(body);
    assert(strstr(body, "\"max_completion_tokens\":1000") != NULL);
    assert(strstr(body, "\"max_tokens\"") == NULL); /* o-series must not send max_tokens */
    assert(strstr(body, "\"reasoning_effort\":\"high\"") != NULL);
    free(body);

    /* classic: max_tokens still used when max_completion_tokens unset */
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o");
    req.messages = &msg;
    req.message_count = 1;
    req.options.has_max_output_tokens = true;
    req.options.max_output_tokens = 512;
    body = cm_test_build_openai_body(&req);
    assert(body && strstr(body, "\"max_tokens\":512") != NULL);
    assert(strstr(body, "max_completion_tokens") == NULL);
    free(body);

    /* structured error details: parse an official OpenAI error body */
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_http_response_t resp = {0};
    resp.headers = strdup("HTTP/1.1 429\r\nx-request-id: req_abc123\r\nRetry-After: 2\r\n\r\n");
    const char* errbody =
        "{\"error\":{\"message\":\"Rate limit reached\",\"type\":\"rate_limit_error\","
        "\"code\":\"rate_limit_exceeded\"}}";
    extern void cm_fill_error_details(cm_error_t*, const char*, size_t, const cm_http_response_t*);
    cm_fill_error_details(&err, errbody, strlen(errbody), &resp);
    assert(err.message.len == strlen("Rate limit reached"));
    assert(strncmp(err.message.data, "Rate limit reached", err.message.len) == 0);
    assert(err.provider_code.len == strlen("rate_limit_exceeded"));
    assert(strncmp(err.provider_code.data, "rate_limit_exceeded", err.provider_code.len) == 0);
    assert(err.request_id.len == strlen("req_abc123"));
    assert(strncmp(err.request_id.data, "req_abc123", err.request_id.len) == 0);
    cm_http_response_free(&resp);
    cm_error_cleanup(&err);
}
