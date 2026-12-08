#define _POSIX_C_SOURCE 200809L
#include "cmodel.h"
#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
#   include <uv.h>
#endif
#include "mock_http_server.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include <math.h>

static cm_status_t cred_provider(void *ud, cm_str_view_t ep_id,
                                 char *out_buf, size_t cap, size_t *out_len) {
    (void)ud; (void)ep_id;
    static const char k[] = "sk-live";
    if (cap < sizeof(k)) return CM_ERR_NO_MEMORY;
    memcpy(out_buf, k, sizeof(k) - 1);
    *out_len = sizeof(k) - 1;
    return CM_OK;
}

static cm_client_t *make_test_client(uint16_t port) {
    cm_client_t *c = cm_client_create(NULL, NULL);
    if (!c) return NULL;

    char url_v1[128];
    snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);
    char url_ds[128];
    snprintf(url_ds, sizeof(url_ds), "http://127.0.0.1:%u", port);

    cm_endpoint_config_t ep_oa;
    cm_endpoint_config_init(&ep_oa);
    ep_oa.id = CM_STR_LIT("oa");
    ep_oa.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep_oa.base_url = cm_str_from_cstr(url_v1);
    ep_oa.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_oa, NULL);

    cm_endpoint_config_t ep_ds;
    cm_endpoint_config_init(&ep_ds);
    ep_ds.id = CM_STR_LIT("ds");
    ep_ds.protocol = CM_PROTOCOL_DASHSCOPE;
    ep_ds.base_url = cm_str_from_cstr(url_ds);
    ep_ds.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_ds, NULL);

    const char *oa_models[] = { "gpt-ok", "retry-429", "stream-err-429", "stream-slow", "stream-mid-error" };
    for (size_t i = 0; i < 5; i++) {
        cm_model_config_t m;
        cm_model_config_init(&m);
        m.id = cm_str_from_cstr(oa_models[i]);
        m.endpoint_id = CM_STR_LIT("oa");
        m.remote_model = cm_str_from_cstr(oa_models[i]);
        m.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
        m.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
        cm_client_add_model(c, &m, NULL);
    }

    cm_model_config_t me; cm_model_config_init(&me);
    me.id = CM_STR_LIT("emb"); me.endpoint_id = CM_STR_LIT("oa");
    me.remote_model = CM_STR_LIT("text-embedding-3-small");
    me.capabilities.known = CM_CAP_EMBEDDING;
    me.capabilities.supported = CM_CAP_EMBEDDING;
    cm_client_add_model(c, &me, NULL);

    cm_model_config_t mr; cm_model_config_init(&mr);
    mr.id = CM_STR_LIT("rerank"); mr.endpoint_id = CM_STR_LIT("ds");
    mr.remote_model = CM_STR_LIT("gte-rerank");
    mr.capabilities.known = CM_CAP_RERANK;
    mr.capabilities.supported = CM_CAP_RERANK;
    cm_client_add_model(c, &mr, NULL);

    cm_client_start(c, NULL);
    return c;
}

typedef struct {
    char text[128];
    bool got_start;
    bool got_finish;
    int delta_count;
    bool stop_on_delta;
    bool stop_on_start;
} sync_stream_acc_t;

static cm_stream_action_t on_sync_ev(const cm_event_t *ev, void *ud) {
    sync_stream_acc_t *a = (sync_stream_acc_t *)ud;
    if (ev->type == CM_EVENT_START) {
        a->got_start = true;
        if (a->stop_on_start) return CM_STREAM_STOP;
    } else if (ev->type == CM_EVENT_TEXT_DELTA && ev->as.text.data) {
        a->delta_count++;
        size_t cur = strlen(a->text);
        size_t rem = sizeof(a->text) - 1 - cur;
        size_t n = ev->as.text.len < rem ? ev->as.text.len : rem;
        memcpy(a->text + cur, ev->as.text.data, n);
        a->text[cur + n] = '\0';
        if (a->stop_on_delta) return CM_STREAM_STOP;
    } else if (ev->type == CM_EVENT_FINISH) {
        a->got_finish = true;
    }
    return CM_STREAM_CONTINUE;
}

static int test_sync_e2e(cm_mock_server_t *srv, cm_client_t *c) {
    cm_mock_server_reset_counts(srv);
    cm_error_t err; cm_error_init(&err, NULL);

    cm_content_part_t part; cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("ping");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part; msg.part_count = 1;

    /* 1. 429 重试且第二次保留 Bearer sk-live */
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("retry-429");
    req.messages = &msg; req.message_count = 1;
    cm_chat_response_t *resp = NULL;
    cm_status_t rc = cm_chat(c, &req, NULL, &resp, &err);
    if (rc != CM_OK || !resp) { fprintf(stderr, "sync retry failed: %d\n", rc); return 1; }
    const cm_message_t *rm = cm_chat_response_get_message(resp);
    int ok = rm && rm->part_count == 1 &&
             strcmp(rm->parts[0].as.text.data, "recovered") == 0 &&
             cm_mock_server_request_count(srv) == 2;
    cm_chat_response_destroy(resp);
    if (!ok) return 1;

    /* 2. 正常 SSE 流 */
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-ok");
    req.messages = &msg; req.message_count = 1;
    sync_stream_acc_t sacc = {0};
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc, &err);
    if (rc != CM_OK || strcmp(sacc.text, "hi sse") != 0 || !sacc.got_finish) return 1;

    /* 3. 流式 HTTP 429 错误体解包 */
    cm_error_reset(&err);
    req.model_id = CM_STR_LIT("stream-err-429");
    sync_stream_acc_t sacc2 = {0};
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc2, &err);
    if (rc != CM_ERR_RATE_LIMIT || !err.provider_code.data ||
        strcmp(err.provider_code.data, "rate_limit_stream") != 0 ||
        !err.request_id.data || strcmp(err.request_id.data, "req_stream_429") != 0) {
        fprintf(stderr, "stream 429 decode failed: rc=%d\n", rc);
        return 1;
    }

    /* 4. Embedding & Rerank 端到端 HTTP */
    const char *ein[] = { "hello" };
    cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
    ereq.model_id = CM_STR_LIT("emb"); ereq.inputs = ein; ereq.input_count = 1;
    cm_embedding_response_t *eresp = NULL;
    if (cm_embeddings(c, &ereq, NULL, &eresp, &err) != CM_OK || !eresp) return 1;
    const double *v0 = cm_embedding_response_get_vector(eresp, 0);
    ok = cm_embedding_response_get_count(eresp) == 1 &&
         cm_embedding_response_get_dimension(eresp) == 2 &&
         fabs(v0[0] - 0.25) < 1e-9 && fabs(v0[1] - 0.75) < 1e-9;
    cm_embedding_response_destroy(eresp);
    if (!ok) return 1;

    const char *docs[] = { "d0", "d1" };
    cm_rerank_request_t rreq; cm_rerank_request_init(&rreq);
    rreq.model_id = CM_STR_LIT("rerank"); rreq.query = CM_STR_LIT("q");
    rreq.documents = docs; rreq.document_count = 2;
    cm_rerank_response_t *rresp = NULL;
    if (cm_rerank(c, &rreq, NULL, &rresp, &err) != CM_OK || !rresp) return 1;
    const cm_rerank_result_t *rr0 = cm_rerank_response_get_result(rresp, 0);
    ok = cm_rerank_response_get_count(rresp) == 1 && rr0 &&
         rr0->document_index == 1 && fabs(rr0->relevance_score - 0.88) < 1e-9;
    cm_rerank_response_destroy(rresp);

    /* 5. Rerank 越界 document_index 拦截 */
    cm_error_reset(&err);
    rreq.query = CM_STR_LIT("oob");
    rresp = NULL;
    ok = ok && cm_rerank(c, &rreq, NULL, &rresp, &err) == CM_ERR_PROTOCOL && rresp == NULL;

    /* 6. 同步流式 CM_STREAM_STOP 必须返回 CM_ERR_CANCELLED（非 CM_ERR_NETWORK） */
    cm_error_reset(&err);
    req.model_id = CM_STR_LIT("gpt-ok");
    sync_stream_acc_t sacc_stop = { .stop_on_delta = true };
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc_stop, &err);
    ok = ok && rc == CM_ERR_CANCELLED && sacc_stop.got_start && sacc_stop.delta_count == 1;

    /* 7. 同步流式半途协议错误必须返回 CM_ERR_PROTOCOL */
    cm_error_reset(&err);
    req.model_id = CM_STR_LIT("stream-mid-error");
    sync_stream_acc_t sacc_mid = {0};
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc_mid, &err);
    ok = ok && rc == CM_ERR_PROTOCOL;

    cm_error_cleanup(&err);
    return ok ? 0 : 1;
}

#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV

typedef struct {
    int done_count;
    cm_status_t status;
    char text[128];
} async_res_t;

static void on_async_chat_done(cm_request_t *req, cm_status_t status,
                               const cm_chat_response_t *resp,
                               const cm_error_t *err, void *ud) {
    (void)req; (void)err;
    async_res_t *r = (async_res_t *)ud;
    r->done_count++;
    r->status = status;
    if (status == CM_OK && resp) {
        const cm_message_t *m = cm_chat_response_get_message(resp);
        if (m && m->part_count > 0 && m->parts[0].as.text.data) {
            snprintf(r->text, sizeof(r->text), "%.*s",
                     (int)m->parts[0].as.text.len, m->parts[0].as.text.data);
        }
    }
}

typedef struct {
    cm_request_t *req;
} cancel_arg_t;

static void *cancel_thread_fn(void *arg) {
    cancel_arg_t *ca = (cancel_arg_t *)arg;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 80000000L };
    nanosleep(&ts, NULL);
    cm_request_cancel(ca->req);
    return NULL;
}

typedef struct {
    sync_stream_acc_t stream;
    async_res_t done;
} stream_async_pair_t;

static cm_stream_action_t on_async_stream_ev(const cm_event_t *ev, void *ud) {
    stream_async_pair_t *p = (stream_async_pair_t *)ud;
    return on_sync_ev(ev, &p->stream);
}

static void on_async_stream_done(cm_request_t *req, cm_status_t status,
                                 const cm_chat_response_t *resp,
                                 const cm_error_t *err, void *ud) {
    stream_async_pair_t *p = (stream_async_pair_t *)ud;
    on_async_chat_done(req, status, resp, err, &p->done);
}

typedef struct {
    cm_client_t *client;
    int done_count;
    cm_status_t status;
    cm_status_t detach_rc;
} reentrant_detach_ctx_t;

static void on_reentrant_detach_done(cm_request_t *req, cm_status_t status,
                                     const cm_chat_response_t *resp,
                                     const cm_error_t *err, void *ud) {
    (void)req; (void)resp; (void)err;
    reentrant_detach_ctx_t *r = (reentrant_detach_ctx_t *)ud;
    r->done_count++;
    r->status = status;
    r->detach_rc = cm_uv_detach(r->client, NULL);
}

static int test_async_libuv(cm_mock_server_t *srv, cm_client_t *c) {
    cm_mock_server_reset_counts(srv);
    uv_loop_t loop;
    uv_loop_init(&loop);
    cm_error_t err; cm_error_init(&err, NULL);

    if (cm_uv_attach(c, &loop, &err) != CM_OK) return 1;

    /* 栈上构造请求，提交后立即覆写栈缓冲，验证 cm_chat_async 深拷贝 */
    async_res_t r_ok = {0}, r_retry = {0};
    stream_async_pair_t r_stream = {0}, r_cancel = {0};
    cm_request_t *h_ok = NULL, *h_retry = NULL, *h_cancel = NULL;

    {
        char txt[] = "hello async";
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = cm_str_from_cstr(txt);
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &m; req.message_count = 1;

        req.model_id = CM_STR_LIT("gpt-ok");
        if (cm_chat_async(c, &req, on_async_chat_done, &r_ok, &h_ok, &err) != CM_OK) return 1;

        req.model_id = CM_STR_LIT("retry-429");
        if (cm_chat_async(c, &req, on_async_chat_done, &r_retry, &h_retry, &err) != CM_OK) return 1;

        req.model_id = CM_STR_LIT("gpt-ok");
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_stream, NULL, &err) != CM_OK) return 1;
        memset(txt, 'Z', sizeof(txt) - 1);
    }

    /* 验证存在在途请求时拒绝 detach */
    if (cm_uv_detach(c, &err) != CM_ERR_INVALID_ARGUMENT) return 1;

    /* 启动跨线程取消测试 */
    {
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("slow");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("stream-slow");
        req.messages = &m; req.message_count = 1;
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_cancel, &h_cancel, &err) != CM_OK) return 1;
    }

    pthread_t cth;
    cancel_arg_t carg = { .req = h_cancel };
    pthread_create(&cth, NULL, cancel_thread_fn, &carg);

    uv_run(&loop, UV_RUN_DEFAULT);
    pthread_join(cth, NULL);

    int ok = r_ok.done_count == 1 && r_ok.status == CM_OK &&
             strcmp(r_ok.text, "hello ok") == 0 &&
             r_retry.done_count == 1 && r_retry.status == CM_OK &&
             strcmp(r_retry.text, "recovered") == 0 &&
             r_stream.done.done_count == 1 && r_stream.done.status == CM_OK &&
             strcmp(r_stream.stream.text, "hi sse") == 0 && r_stream.stream.got_finish &&
             r_cancel.done.done_count == 1 && r_cancel.done.status == CM_ERR_CANCELLED;
    if (!ok) {
        fprintf(stderr,
                "async check failed: ok=(%d,%d,'%s') retry=(%d,%d,'%s') "
                "stream=(%d,%d,'%s',fin=%d) cancel=(%d,%d)\n",
                r_ok.done_count, r_ok.status, r_ok.text,
                r_retry.done_count, r_retry.status, r_retry.text,
                r_stream.done.done_count, r_stream.done.status, r_stream.stream.text, r_stream.stream.got_finish,
                r_cancel.done.done_count, r_cancel.done.status);
    }

    cm_request_destroy(h_ok);
    cm_request_destroy(h_retry);
    cm_request_destroy(h_cancel);

    /* 异步流式 CM_STREAM_STOP 于 START 事件（不发 HTTP） */
    cm_mock_server_reset_counts(srv);
    {
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("start-stop");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("gpt-ok");
        req.messages = &m; req.message_count = 1;
        stream_async_pair_t r_start_stop = { .stream = { .stop_on_start = true } };
        cm_error_reset(&err);
        cm_status_t src = cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                               &r_start_stop, NULL, &err);
        ok = ok && src == CM_ERR_CANCELLED && r_start_stop.stream.got_start &&
             cm_mock_server_request_count(srv) == 0;
    }

    /* 异步流式 CM_STREAM_STOP 于 TEXT_DELTA 以及中途协议错误 */
    stream_async_pair_t r_delta_stop = { .stream = { .stop_on_delta = true } };
    stream_async_pair_t r_mid_err = {0};
    {
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("edge");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &m; req.message_count = 1;

        req.model_id = CM_STR_LIT("gpt-ok");
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_delta_stop, NULL, &err) != CM_OK) return 1;

        req.model_id = CM_STR_LIT("stream-mid-error");
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_mid_err, NULL, &err) != CM_OK) return 1;
    }
    uv_run(&loop, UV_RUN_DEFAULT);
    ok = ok && r_delta_stop.done.done_count == 1 &&
         r_delta_stop.done.status == CM_ERR_CANCELLED &&
         r_delta_stop.stream.got_start && r_delta_stop.stream.delta_count == 1 &&
         r_stream.stream.got_start &&
         r_mid_err.done.done_count == 1 && r_mid_err.done.status == CM_ERR_PROTOCOL;

    /* 并发提交 + 立即取消，压力验证 cancel_head UAF 修复 */
    for (int i = 0; i < 8; i++) {
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("race");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("gpt-ok");
        req.messages = &m; req.message_count = 1;
        async_res_t r_race = {0};
        cm_request_t *hr = NULL;
        if (cm_chat_async(c, &req, on_async_chat_done, &r_race, &hr, &err) != CM_OK) return 1;
        cm_request_cancel(hr);
        uv_run(&loop, UV_RUN_DEFAULT);
        ok = ok && r_race.done_count == 1;
        cm_request_destroy(hr);
    }

    cm_status_t drc = cm_uv_detach(c, &err);
    if (drc != CM_OK) {
        fprintf(stderr, "detach failed: %d (%s)\n", drc,
                err.message.data ? err.message.data : "");
        ok = 0;
    }
    uv_run(&loop, UV_RUN_DEFAULT);

    /* 在 done 回调中重入调用 cm_uv_detach，验证无 UAF */
    if (ok && cm_uv_attach(c, &loop, &err) == CM_OK) {
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("reentrant detach");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("gpt-ok");
        req.messages = &m; req.message_count = 1;
        reentrant_detach_ctx_t rdc = { .client = c, .detach_rc = CM_ERR_INTERNAL };
        if (cm_chat_async(c, &req, on_reentrant_detach_done, &rdc, NULL, &err) != CM_OK) {
            ok = 0;
        }
        uv_run(&loop, UV_RUN_DEFAULT);
        ok = ok && rdc.done_count == 1 && rdc.status == CM_OK && rdc.detach_rc == CM_OK;
    } else {
        ok = 0;
    }

    int lrc = uv_loop_close(&loop);
    if (lrc != 0) {
        fprintf(stderr, "uv_loop_close failed: %d (%s)\n", lrc, uv_strerror(lrc));
        ok = 0;
    }
    cm_error_cleanup(&err);
    return ok ? 0 : 1;
}
#endif

int main(void) {
    cm_mock_server_t *srv = cm_mock_server_start();
    if (!srv) return 1;
    cm_client_t *c = make_test_client(cm_mock_server_port(srv));
    if (!c) { cm_mock_server_stop(srv); return 1; }

    int rc = test_sync_e2e(srv, c);
#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
    if (rc == 0) rc = test_async_libuv(srv, c);
#endif

    cm_client_destroy(c);
    cm_mock_server_stop(srv);
    if (rc == 0) printf("test_integration: all checks passed\n");
    return rc;
}
