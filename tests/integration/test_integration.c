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

    cm_model_config_t mds; cm_model_config_init(&mds);
    mds.id = CM_STR_LIT("ds-chat"); mds.endpoint_id = CM_STR_LIT("ds");
    mds.remote_model = CM_STR_LIT("qwen-plus");
    mds.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mds.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mds, NULL);

#ifdef CMODEL_HAVE_OPENAI_RESPONSES
    cm_endpoint_config_t ep_or; cm_endpoint_config_init(&ep_or);
    ep_or.id = CM_STR_LIT("or"); ep_or.protocol = CM_PROTOCOL_OPENAI_RESPONSES;
    ep_or.base_url = cm_str_from_cstr(url_v1); ep_or.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_or, NULL);
    cm_model_config_t mor; cm_model_config_init(&mor);
    mor.id = CM_STR_LIT("resp-ok"); mor.endpoint_id = CM_STR_LIT("or");
    mor.remote_model = CM_STR_LIT("gpt-4.1");
    mor.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mor.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mor, NULL);
#endif

#ifdef CMODEL_HAVE_ANTHROPIC
    cm_endpoint_config_t ep_ant; cm_endpoint_config_init(&ep_ant);
    ep_ant.id = CM_STR_LIT("ant"); ep_ant.protocol = CM_PROTOCOL_ANTHROPIC;
    ep_ant.base_url = cm_str_from_cstr(url_ds); ep_ant.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_ant, NULL);
    cm_model_config_t mant; cm_model_config_init(&mant);
    mant.id = CM_STR_LIT("ant-ok"); mant.endpoint_id = CM_STR_LIT("ant");
    mant.remote_model = CM_STR_LIT("claude-sonnet");
    mant.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mant.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mant, NULL);
#endif

#ifdef CMODEL_HAVE_GEMINI
    cm_endpoint_config_t ep_gem; cm_endpoint_config_init(&ep_gem);
    ep_gem.id = CM_STR_LIT("gem"); ep_gem.protocol = CM_PROTOCOL_GEMINI;
    ep_gem.base_url = cm_str_from_cstr(url_ds); ep_gem.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_gem, NULL);
    cm_model_config_t mgem; cm_model_config_init(&mgem);
    mgem.id = CM_STR_LIT("gem-ok"); mgem.endpoint_id = CM_STR_LIT("gem");
    mgem.remote_model = CM_STR_LIT("gemini-2.5-flash");
    mgem.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mgem.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mgem, NULL);
#endif

#ifdef CMODEL_HAVE_OLLAMA
    cm_endpoint_config_t ep_ol; cm_endpoint_config_init(&ep_ol);
    ep_ol.id = CM_STR_LIT("ol"); ep_ol.protocol = CM_PROTOCOL_OLLAMA;
    ep_ol.base_url = cm_str_from_cstr(url_ds); /* 无凭证本地调用 */
    cm_client_add_endpoint(c, &ep_ol, NULL);
    cm_model_config_t mol; cm_model_config_init(&mol);
    mol.id = CM_STR_LIT("ol-ok"); mol.endpoint_id = CM_STR_LIT("ol");
    mol.remote_model = CM_STR_LIT("qwen3");
    mol.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mol.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mol, NULL);
#endif

    cm_endpoint_config_t ep_cfg; cm_endpoint_config_init(&ep_cfg);
    ep_cfg.id = CM_STR_LIT("oa-cfg"); ep_cfg.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep_cfg.base_url = cm_str_from_cstr(url_v1); ep_cfg.credential_provider = cred_provider;
    ep_cfg.request_timeout_ms = 80;
    ep_cfg.extra_headers_json = CM_STR_LIT("{\"X-Custom-Trace\":\"trace-123\"}");
    cm_client_add_endpoint(c, &ep_cfg, NULL);
    cm_model_config_t m_hdr; cm_model_config_init(&m_hdr);
    m_hdr.id = CM_STR_LIT("check-extra-hdr"); m_hdr.endpoint_id = CM_STR_LIT("oa-cfg");
    m_hdr.remote_model = CM_STR_LIT("check-extra-hdr");
    m_hdr.capabilities.known = CM_CAP_CHAT; m_hdr.capabilities.supported = CM_CAP_CHAT;
    cm_client_add_model(c, &m_hdr, NULL);
    cm_model_config_t m_to; cm_model_config_init(&m_to);
    m_to.id = CM_STR_LIT("timeout-slow"); m_to.endpoint_id = CM_STR_LIT("oa-cfg");
    m_to.remote_model = CM_STR_LIT("timeout-slow");
    m_to.capabilities.known = CM_CAP_CHAT; m_to.capabilities.supported = CM_CAP_CHAT;
    cm_client_add_model(c, &m_to, NULL);

    cm_model_config_t m_sretry; cm_model_config_init(&m_sretry);
    m_sretry.id = CM_STR_LIT("stream-retry-429"); m_sretry.endpoint_id = CM_STR_LIT("oa");
    m_sretry.remote_model = CM_STR_LIT("stream-retry-429");
    m_sretry.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    m_sretry.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &m_sretry, NULL);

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

    /* 8. extra_headers_json 与 provider_metadata_json 端到端 */
    cm_error_reset(&err);
    req.model_id = CM_STR_LIT("check-extra-hdr");
    resp = NULL;
    rc = cm_chat(c, &req, NULL, &resp, &err);
    if (rc == CM_OK && resp) {
        const cm_message_t *m = cm_chat_response_get_message(resp);
        cm_str_view_t meta = cm_chat_response_get_provider_metadata(resp);
        ok = ok && m && m->part_count == 1 && strcmp(m->parts[0].as.text.data, "hdr ok") == 0 &&
             meta.data && strstr(meta.data, "\"gpt-4o\"") != NULL;
        cm_chat_response_destroy(resp);
    } else {
        ok = 0;
    }

    /* 9. request_timeout_ms 超时映射为 CM_ERR_TIMEOUT */
    cm_error_reset(&err);
    req.model_id = CM_STR_LIT("timeout-slow");
    resp = NULL;
    ok = ok && cm_chat(c, &req, NULL, &resp, &err) == CM_ERR_TIMEOUT && resp == NULL;

    /* 10. 其余 5 大协议真实 HTTP 同步 + 流式端到端 */
    struct {
        const char *model;
        const char *expect_sync;
        const char *expect_stream;
    } proto_cases[] = {
        { "ds-chat", "ok ds", "hi ds" },
#ifdef CMODEL_HAVE_OPENAI_RESPONSES
        { "resp-ok", "ok resp", "hi resp" },
#endif
#ifdef CMODEL_HAVE_ANTHROPIC
        { "ant-ok", "ok ant", "hi ant" },
#endif
#ifdef CMODEL_HAVE_GEMINI
        { "gem-ok", "ok gem", "hi gem" },
#endif
#ifdef CMODEL_HAVE_OLLAMA
        { "ol-ok", "ok ollama", "hi ollama" },
#endif
    };
    for (size_t i = 0; i < sizeof(proto_cases) / sizeof(proto_cases[0]); i++) {
        cm_error_reset(&err);
        req.model_id = cm_str_from_cstr(proto_cases[i].model);
        resp = NULL;
        rc = cm_chat(c, &req, NULL, &resp, &err);
        if (rc != CM_OK || !resp) {
            fprintf(stderr, "proto %s sync failed: %d\n", proto_cases[i].model, rc);
            ok = 0;
            break;
        }
        const cm_message_t *pm = cm_chat_response_get_message(resp);
        bool text_match = false;
        if (pm) {
            for (size_t j = 0; j < pm->part_count; j++) {
                if (pm->parts[j].type == CM_PART_TEXT &&
                    strcmp(pm->parts[j].as.text.data, proto_cases[i].expect_sync) == 0) {
                    text_match = true;
                }
            }
        }
        cm_chat_response_destroy(resp);
        if (!text_match) { ok = 0; break; }

        cm_error_reset(&err);
        sync_stream_acc_t pacc = {0};
        rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &pacc, &err);
        if (rc != CM_OK || strcmp(pacc.text, proto_cases[i].expect_stream) != 0 || !pacc.got_finish) {
            fprintf(stderr, "proto %s stream failed: rc=%d text='%s' fin=%d\n",
                    proto_cases[i].model, rc, pacc.text, pacc.got_finish);
            ok = 0;
            break;
        }
    }

    /* 11. 同步流式首包前 429 重试成功 */
    if (ok) {
        cm_mock_server_reset_counts(srv);
        cm_error_reset(&err);
        req.model_id = CM_STR_LIT("stream-retry-429");
        sync_stream_acc_t sacc_r = {0};
        rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc_r, &err);
        if (rc != CM_OK || strcmp(sacc_r.text, "hi retried") != 0 ||
            !sacc_r.got_finish || cm_mock_server_request_count(srv) != 2) {
            fprintf(stderr, "sync stream retry failed: rc=%d text='%s' reqs=%d\n",
                    rc, sacc_r.text, cm_mock_server_request_count(srv));
            ok = 0;
        }
    }

    /* 12. total_budget_ms 拦截超出预算的重试（Retry-After: 1s > budget 50ms） */
    if (ok) {
        uint16_t port = cm_mock_server_port(srv);
        char url_v1[128];
        snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);
        cm_client_config_t bcfg; cm_client_config_init(&bcfg);
        bcfg.retry_max_attempts = 3;
        bcfg.retry_base_delay_ms = 5;
        bcfg.retry_total_budget_ms = 50;
        cm_client_t *bc = cm_client_create(&bcfg, &err);
        cm_endpoint_config_t bep; cm_endpoint_config_init(&bep);
        bep.id = CM_STR_LIT("oa"); bep.protocol = CM_PROTOCOL_OPENAI_CHAT;
        bep.base_url = cm_str_from_cstr(url_v1); bep.credential_provider = cred_provider;
        cm_model_config_t bm; cm_model_config_init(&bm);
        bm.id = CM_STR_LIT("budget-429"); bm.endpoint_id = CM_STR_LIT("oa");
        bm.remote_model = CM_STR_LIT("budget-429");
        bm.capabilities.known = CM_CAP_CHAT; bm.capabilities.supported = CM_CAP_CHAT;
        if (!bc || cm_client_add_endpoint(bc, &bep, &err) != CM_OK ||
            cm_client_add_model(bc, &bm, &err) != CM_OK ||
            cm_client_start(bc, &err) != CM_OK) {
            ok = 0;
        } else {
            cm_mock_server_reset_counts(srv);
            cm_error_reset(&err);
            req.model_id = CM_STR_LIT("budget-429");
            resp = NULL;
            rc = cm_chat(bc, &req, NULL, &resp, &err);
            if (rc != CM_ERR_RATE_LIMIT || resp != NULL ||
                cm_mock_server_request_count(srv) != 1) {
                fprintf(stderr, "budget limit failed: rc=%d reqs=%d\n",
                        rc, cm_mock_server_request_count(srv));
                ok = 0;
            }
        }
        cm_client_destroy(bc);
    }

    cm_error_cleanup(&err);
    return ok ? 0 : 1;
}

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

#define E2E_MAGIC 0xABCD9876543210EFULL
typedef struct { uint64_t magic; } e2e_hdr_t;
typedef struct { size_t live; } e2e_pctx_t;

static void *e2e_malloc(void *ctx, size_t sz) {
    e2e_pctx_t *c = (e2e_pctx_t *)ctx;
    e2e_hdr_t *h = (e2e_hdr_t *)malloc(sizeof(e2e_hdr_t) + (sz ? sz : 1));
    if (!h) return NULL;
    h->magic = E2E_MAGIC;
    c->live++;
    return (void *)(h + 1);
}
static void *e2e_realloc(void *ctx, void *ptr, size_t sz) {
    if (!ptr) return e2e_malloc(ctx, sz);
    e2e_hdr_t *old = ((e2e_hdr_t *)ptr) - 1;
    if (old->magic != E2E_MAGIC) abort();
    e2e_hdr_t *nh = (e2e_hdr_t *)realloc(old, sizeof(e2e_hdr_t) + (sz ? sz : 1));
    return nh ? (void *)(nh + 1) : NULL;
}
static void e2e_free(void *ctx, void *ptr) {
    if (!ptr) return;
    e2e_pctx_t *c = (e2e_pctx_t *)ctx;
    e2e_hdr_t *h = ((e2e_hdr_t *)ptr) - 1;
    if (h->magic != E2E_MAGIC) abort();
    h->magic = 0;
    c->live--;
    free(h);
}

typedef struct {
    int done_count;
    cm_status_t status;
    size_t count;
    size_t dim;
    double v0;
    double v1;
} emb_async_res_t;

static void on_async_emb_done(cm_request_t *req, cm_status_t status,
                              const cm_embedding_response_t *resp,
                              const cm_error_t *err, void *ud) {
    (void)req; (void)err;
    emb_async_res_t *r = (emb_async_res_t *)ud;
    r->done_count++;
    r->status = status;
    if (status == CM_OK && resp) {
        r->count = cm_embedding_response_get_count(resp);
        r->dim = cm_embedding_response_get_dimension(resp);
        const double *v = cm_embedding_response_get_vector(resp, 0);
        if (v && r->dim >= 2) {
            r->v0 = v[0];
            r->v1 = v[1];
        }
    }
}

typedef struct {
    int done_count;
    cm_status_t status;
    size_t count;
    size_t doc_idx;
    double score;
} rerank_async_res_t;

static void on_async_rerank_done(cm_request_t *req, cm_status_t status,
                                 const cm_rerank_response_t *resp,
                                 const cm_error_t *err, void *ud) {
    (void)req; (void)err;
    rerank_async_res_t *r = (rerank_async_res_t *)ud;
    r->done_count++;
    r->status = status;
    if (status == CM_OK && resp) {
        r->count = cm_rerank_response_get_count(resp);
        const cm_rerank_result_t *r0 = cm_rerank_response_get_result(resp, 0);
        if (r0) {
            r->doc_idx = r0->document_index;
            r->score = r0->relevance_score;
        }
    }
}

static int test_standalone_poll(cm_mock_server_t *srv) {
    cm_mock_server_reset_counts(srv);
    e2e_pctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, e2e_malloc, e2e_realloc, e2e_free };
    cm_error_t err; cm_error_init(&err, &alloc);

    cm_client_config_t cfg; cm_client_config_init(&cfg);
    cfg.allocator = alloc;
    cm_client_t *c = cm_client_create(&cfg, &err);
    if (!c) return 1;

    uint16_t port = cm_mock_server_port(srv);
    char url_v1[128], url_ds[128];
    snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);
    snprintf(url_ds, sizeof(url_ds), "http://127.0.0.1:%u", port);

    cm_endpoint_config_t ep_oa; cm_endpoint_config_init(&ep_oa);
    ep_oa.id = CM_STR_LIT("oa"); ep_oa.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep_oa.base_url = cm_str_from_cstr(url_v1); ep_oa.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_oa, &err);

    cm_endpoint_config_t ep_ds; cm_endpoint_config_init(&ep_ds);
    ep_ds.id = CM_STR_LIT("ds"); ep_ds.protocol = CM_PROTOCOL_DASHSCOPE;
    ep_ds.base_url = cm_str_from_cstr(url_ds); ep_ds.credential_provider = cred_provider;
    cm_client_add_endpoint(c, &ep_ds, &err);

    struct { const char *id; const char *ep; cm_capability_bits_t caps; } mods[] = {
        { "gpt-ok", "oa", CM_CAP_CHAT | CM_CAP_STREAM },
        { "retry-429", "oa", CM_CAP_CHAT },
        { "stream-slow", "oa", CM_CAP_CHAT | CM_CAP_STREAM },
        { "emb", "oa", CM_CAP_EMBEDDING },
        { "rerank", "ds", CM_CAP_RERANK },
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        cm_model_config_t m; cm_model_config_init(&m);
        m.id = cm_str_from_cstr(mods[i].id);
        m.endpoint_id = cm_str_from_cstr(mods[i].ep);
        m.remote_model = m.id;
        m.capabilities.known = mods[i].caps;
        m.capabilities.supported = mods[i].caps;
        cm_client_add_model(c, &m, &err);
    }
    cm_client_start(c, &err);

    async_res_t r_ok = {0}, r_retry = {0};
    stream_async_pair_t r_stream = {0}, r_cancel = {0};
    emb_async_res_t r_emb = {0};
    rerank_async_res_t r_rerank = {0}, r_roob = {0};
    cm_request_t *h_cancel = NULL;

    {
        char txt[] = "poll async";
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = cm_str_from_cstr(txt);
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &m; req.message_count = 1;

        req.model_id = CM_STR_LIT("gpt-ok");
        if (cm_chat_async(c, &req, on_async_chat_done, &r_ok, NULL, &err) != CM_OK) return 1;
        req.model_id = CM_STR_LIT("retry-429");
        if (cm_chat_async(c, &req, on_async_chat_done, &r_retry, NULL, &err) != CM_OK) return 1;
        req.model_id = CM_STR_LIT("gpt-ok");
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_stream, NULL, &err) != CM_OK) return 1;
        req.model_id = CM_STR_LIT("stream-slow");
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_cancel, &h_cancel, &err) != CM_OK) return 1;
        memset(txt, 'Z', sizeof(txt) - 1);

        const char *ein[] = { "hello" };
        cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
        ereq.model_id = CM_STR_LIT("emb"); ereq.inputs = ein; ereq.input_count = 1;
        if (cm_embeddings_async(c, &ereq, on_async_emb_done, &r_emb, NULL, &err) != CM_OK) return 1;

        const char *docs[] = { "d0", "d1" };
        cm_rerank_request_t rreq; cm_rerank_request_init(&rreq);
        rreq.model_id = CM_STR_LIT("rerank"); rreq.query = CM_STR_LIT("q");
        rreq.documents = docs; rreq.document_count = 2;
        if (cm_rerank_async(c, &rreq, on_async_rerank_done, &r_rerank, NULL, &err) != CM_OK) return 1;

        rreq.query = CM_STR_LIT("oob");
        if (cm_rerank_async(c, &rreq, on_async_rerank_done, &r_roob, NULL, &err) != CM_OK) return 1;
    }

    pthread_t cth;
    cancel_arg_t carg = { .req = h_cancel };
    pthread_create(&cth, NULL, cancel_thread_fn, &carg);

    int ok = 1, active = 0;
    do {
        if (cm_client_poll(c, -1, &active, &err) != CM_OK) { ok = 0; break; }
    } while (active > 0);
    pthread_join(cth, NULL);
    cm_request_destroy(h_cancel);

    ok = ok &&
         r_ok.done_count == 1 && r_ok.status == CM_OK && strcmp(r_ok.text, "hello ok") == 0 &&
         r_retry.done_count == 1 && r_retry.status == CM_OK && strcmp(r_retry.text, "recovered") == 0 &&
         r_stream.done.done_count == 1 && r_stream.done.status == CM_OK &&
         strcmp(r_stream.stream.text, "hi sse") == 0 && r_stream.stream.got_finish &&
         r_cancel.done.done_count == 1 && r_cancel.done.status == CM_ERR_CANCELLED &&
         r_emb.done_count == 1 && r_emb.status == CM_OK && r_emb.count == 1 && r_emb.dim == 2 &&
         fabs(r_emb.v0 - 0.25) < 1e-9 && fabs(r_emb.v1 - 0.75) < 1e-9 &&
         r_rerank.done_count == 1 && r_rerank.status == CM_OK && r_rerank.count == 1 &&
         r_rerank.doc_idx == 1 && fabs(r_rerank.score - 0.88) < 1e-9 &&
         r_roob.done_count == 1 && r_roob.status == CM_ERR_PROTOCOL;

    if (!ok) {
        fprintf(stderr, "standalone poll failed: ok=(%d,%d) retry=(%d,%d) emb=(%d,%d) rerank=(%d,%d) oob=%d cancel=%d\n",
                r_ok.done_count, r_ok.status, r_retry.done_count, r_retry.status,
                r_emb.done_count, r_emb.status, r_rerank.done_count, r_rerank.status,
                r_roob.status, r_cancel.done.status);
    }

    cm_client_destroy(c);
    cm_error_cleanup(&err);
    if (pctx.live != 0) {
        fprintf(stderr, "standalone poll leaked %zu allocations!\n", pctx.live);
        ok = 0;
    }
    return ok ? 0 : 1;
}

#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV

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
    /* 绑定外部 libuv 循环时禁止再调用 cm_client_poll */
    if (cm_client_poll(c, 0, NULL, &err) != CM_ERR_INVALID_ARGUMENT) return 1;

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

    /* 异步流式首包前 429 重试成功 */
    {
        cm_mock_server_reset_counts(srv);
        cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("sretry");
        cm_message_t m; cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("stream-retry-429");
        req.messages = &m; req.message_count = 1;
        stream_async_pair_t r_sretry = {0};
        cm_error_reset(&err);
        if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                                 &r_sretry, NULL, &err) != CM_OK) {
            ok = 0;
        } else {
            uv_run(&loop, UV_RUN_DEFAULT);
            if (r_sretry.done.done_count != 1 || r_sretry.done.status != CM_OK ||
                strcmp(r_sretry.stream.text, "hi retried") != 0 ||
                !r_sretry.stream.got_finish ||
                cm_mock_server_request_count(srv) != 2) {
                fprintf(stderr, "async stream retry failed: done=%d st=%d text='%s' reqs=%d\n",
                        r_sretry.done.done_count, r_sretry.done.status,
                        r_sretry.stream.text, cm_mock_server_request_count(srv));
                ok = 0;
            }
        }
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

static int test_poison_client_e2e(cm_mock_server_t *srv) {
    e2e_pctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, e2e_malloc, e2e_realloc, e2e_free };
    cm_error_t err; cm_error_init(&err, &alloc);

    cm_client_config_t cfg; cm_client_config_init(&cfg);
    cfg.allocator = alloc;
    cm_client_t *c = cm_client_create(&cfg, &err);
    if (!c) return 1;

    uint16_t port = cm_mock_server_port(srv);
    char url_v1[128], url_root[128];
    snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);
    snprintf(url_root, sizeof(url_root), "http://127.0.0.1:%u", port);

    cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("oa"); ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(url_v1); ep.credential_provider = cred_provider;
    ep.extra_headers_json = CM_STR_LIT("{\"X-Custom-Trace\":\"trace-123\"}");
    cm_client_add_endpoint(c, &ep, &err);

    cm_model_config_t mc; cm_model_config_init(&mc);
    mc.id = CM_STR_LIT("gpt-ok"); mc.endpoint_id = CM_STR_LIT("oa");
    mc.remote_model = CM_STR_LIT("gpt-ok");
    mc.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mc.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mc, &err);

#ifdef CMODEL_HAVE_OLLAMA
    cm_endpoint_config_t ep_ol; cm_endpoint_config_init(&ep_ol);
    ep_ol.id = CM_STR_LIT("ol"); ep_ol.protocol = CM_PROTOCOL_OLLAMA;
    ep_ol.base_url = cm_str_from_cstr(url_root);
    cm_client_add_endpoint(c, &ep_ol, &err);
    cm_model_config_t mol; cm_model_config_init(&mol);
    mol.id = CM_STR_LIT("ol-ok"); mol.endpoint_id = CM_STR_LIT("ol");
    mol.remote_model = CM_STR_LIT("qwen3");
    mol.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    mol.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    cm_client_add_model(c, &mol, &err);
#endif

    cm_client_start(c, &err);

    cm_content_part_t part; cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("poison");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-ok");
    req.messages = &msg; req.message_count = 1;

    int ok = 1;
    cm_chat_response_t *resp = NULL;
    if (cm_chat(c, &req, NULL, &resp, &err) != CM_OK || !resp) ok = 0;
    cm_chat_response_destroy(resp);

    sync_stream_acc_t sacc = {0};
    if (cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc, &err) != CM_OK ||
        strcmp(sacc.text, "hi sse") != 0) ok = 0;

    uv_loop_t loop; uv_loop_init(&loop);
    if (cm_uv_attach(c, &loop, &err) != CM_OK) ok = 0;

    async_res_t ar = {0};
    if (cm_chat_async(c, &req, on_async_chat_done, &ar, NULL, &err) != CM_OK) ok = 0;
#ifdef CMODEL_HAVE_OLLAMA
    req.model_id = CM_STR_LIT("ol-ok");
    stream_async_pair_t ol_pair = {0};
    if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                             &ol_pair, NULL, &err) != CM_OK) ok = 0;
#endif
    uv_run(&loop, UV_RUN_DEFAULT);
    ok = ok && ar.done_count == 1 && ar.status == CM_OK && strcmp(ar.text, "hello ok") == 0;
#ifdef CMODEL_HAVE_OLLAMA
    ok = ok && ol_pair.done.done_count == 1 && ol_pair.done.status == CM_OK &&
         strcmp(ol_pair.stream.text, "hi ollama") == 0 && ol_pair.stream.got_finish;
#endif

    if (cm_uv_detach(c, &err) != CM_OK) ok = 0;
    uv_run(&loop, UV_RUN_DEFAULT);
    if (uv_loop_close(&loop) != 0) ok = 0;

    cm_client_destroy(c);
    cm_error_cleanup(&err);
    if (pctx.live != 0) {
        fprintf(stderr, "poison client e2e leaked %zu allocations!\n", pctx.live);
        ok = 0;
    }
    return ok ? 0 : 1;
}
#endif

static int test_transport_hardening(cm_mock_server_t *srv) {
    uint16_t port = cm_mock_server_port(srv);
    char url_v1[128];
    snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_t *c = cm_client_create(NULL, &err);
    if (!c) return 1;

    cm_endpoint_config_t ep_def;
    cm_endpoint_config_init(&ep_def);
    ep_def.id = CM_STR_LIT("def");
    ep_def.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep_def.base_url = cm_str_from_cstr(url_v1);
    ep_def.credential_provider = cred_provider;
    if (cm_client_add_endpoint(c, &ep_def, &err) != CM_OK) return 1;

    cm_endpoint_config_t ep_redir;
    cm_endpoint_config_init(&ep_redir);
    ep_redir.id = CM_STR_LIT("redir");
    ep_redir.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep_redir.base_url = cm_str_from_cstr(url_v1);
    ep_redir.credential_provider = cred_provider;
    ep_redir.follow_redirects = true;
    if (cm_client_add_endpoint(c, &ep_redir, &err) != CM_OK) return 1;

    struct { const char *id; const char *ep; } mods[] = {
        { "redirect-302", "def" },
        { "check-accept-encoding", "def" },
        { "redirect-307", "redir" },
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        cm_model_config_t m;
        cm_model_config_init(&m);
        m.id = cm_str_from_cstr(mods[i].id);
        m.endpoint_id = cm_str_from_cstr(mods[i].ep);
        m.remote_model = m.id;
        m.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
        m.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
        if (cm_client_add_model(c, &m, &err) != CM_OK) return 1;
    }
    if (cm_client_start(c, &err) != CM_OK) return 1;

    int ok = 1;
    cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
    p.as.text = CM_STR_LIT("hardening");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &p; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;

    /* 1. Default endpoint blocks 302 redirects (sync chat, sync stream, async poll). */
    req.model_id = CM_STR_LIT("redirect-302");
    cm_chat_response_t *resp = NULL;
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    cm_status_t rc = cm_chat(c, &req, NULL, &resp, &err);
    ok = ok && rc == CM_ERR_HTTP && resp == NULL && err.http_status == 302 &&
         cm_mock_server_request_count(srv) == 1;

    sync_stream_acc_t sacc = {0};
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc, &err);
    ok = ok && rc == CM_ERR_HTTP && err.http_status == 302 &&
         cm_mock_server_request_count(srv) == 1;

    async_res_t ar = {0};
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    if (cm_chat_async(c, &req, on_async_chat_done, &ar, NULL, &err) != CM_OK) return 1;
    for (;;) {
        int active = 0;
        if (cm_client_poll(c, 200, &active, &err) != CM_OK) { ok = 0; break; }
        if (active == 0) break;
    }
    ok = ok && ar.done_count == 1 && ar.status == CM_ERR_HTTP &&
         cm_mock_server_request_count(srv) == 1;

    /* 2. Accept-Encoding enabled for buffered requests and omitted for streams. */
    req.model_id = CM_STR_LIT("check-accept-encoding");
    cm_error_reset(&err);
    rc = cm_chat(c, &req, NULL, &resp, &err);
    ok = ok && rc == CM_OK && resp != NULL &&
         cm_chat_response_get_message(resp) != NULL &&
         cm_str_view_eq(cm_chat_response_get_message(resp)->parts[0].as.text,
                        CM_STR_LIT("enc ok"));
    cm_chat_response_destroy(resp);
    resp = NULL;

    memset(&sacc, 0, sizeof(sacc));
    cm_error_reset(&err);
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc, &err);
    ok = ok && rc == CM_OK && strcmp(sacc.text, "no enc") == 0;

    /* 3. Opt-in endpoint follows 307 POST redirect cleanly. */
    req.model_id = CM_STR_LIT("redirect-307");
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    rc = cm_chat(c, &req, NULL, &resp, &err);
    ok = ok && rc == CM_OK && resp != NULL &&
         cm_chat_response_get_message(resp) != NULL &&
         cm_str_view_eq(cm_chat_response_get_message(resp)->parts[0].as.text,
                        CM_STR_LIT("redirected ok")) &&
         cm_mock_server_request_count(srv) == 2;
    cm_chat_response_destroy(resp);

    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return ok ? 0 : 1;
}

typedef struct {
    cm_cancel_token_t *tok;
} cancel_tok_arg_t;

static void *cancel_token_thread_fn(void *arg) {
    cancel_tok_arg_t *a = (cancel_tok_arg_t *)arg;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 80000000L };
    nanosleep(&ts, NULL);
    cm_cancel_token_cancel(a->tok);
    return NULL;
}

typedef struct {
    int done_count;
    cm_status_t status;
    bool err_retryable;
} quota_async_res_t;

static void on_quota_async_done(cm_request_t *req, cm_status_t status,
                                const cm_chat_response_t *resp,
                                const cm_error_t *err, void *ud) {
    (void)req; (void)resp;
    quota_async_res_t *r = (quota_async_res_t *)ud;
    r->done_count++;
    r->status = status;
    if (err) r->err_retryable = err->retryable;
}

static int test_retry_and_quota_hardening(cm_mock_server_t *srv) {
    uint16_t port = cm_mock_server_port(srv);
    char url_v1[128];
    snprintf(url_v1, sizeof(url_v1), "http://127.0.0.1:%u/v1", port);

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_config_t cfg; cm_client_config_init(&cfg);
    cfg.retry_max_attempts = 3;
    cfg.retry_base_delay_ms = 20;
    cfg.retry_total_budget_ms = 10000;
    cm_client_t *c = cm_client_create(&cfg, &err);
    if (!c) return 1;

    cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("oa");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(url_v1);
    ep.credential_provider = cred_provider;
    if (cm_client_add_endpoint(c, &ep, &err) != CM_OK) return 1;

    const char *mods[] = { "quota-429", "stream-retry-429", "cancel-backoff-429" };
    for (size_t i = 0; i < 3; i++) {
        cm_model_config_t m; cm_model_config_init(&m);
        m.id = cm_str_from_cstr(mods[i]);
        m.endpoint_id = CM_STR_LIT("oa");
        m.remote_model = m.id;
        m.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
        m.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
        if (cm_client_add_model(c, &m, &err) != CM_OK) return 1;
    }
    if (cm_client_start(c, &err) != CM_OK) return 1;

    int ok = 1;
    cm_content_part_t p; cm_content_part_init(&p, CM_PART_TEXT);
    p.as.text = CM_STR_LIT("probe");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &p; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;

    /* 1. Quota 429 must never retry (sync, stream, and async). */
    req.model_id = CM_STR_LIT("quota-429");
    cm_chat_response_t *resp = NULL;
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    cm_status_t rc = cm_chat(c, &req, NULL, &resp, &err);
    ok = ok && rc == CM_ERR_QUOTA && resp == NULL &&
         err.code == CM_ERR_QUOTA && !err.retryable &&
         cm_mock_server_request_count(srv) == 1;

    sync_stream_acc_t sacc = {0};
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    rc = cm_chat_stream(c, &req, NULL, on_sync_ev, &sacc, &err);
    ok = ok && rc == CM_ERR_QUOTA && err.code == CM_ERR_QUOTA &&
         !err.retryable && cm_mock_server_request_count(srv) == 1;

    quota_async_res_t qar = {0};
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    if (cm_chat_async(c, &req, on_quota_async_done, &qar, NULL, &err) != CM_OK) return 1;
    for (;;) {
        int active = 0;
        if (cm_client_poll(c, 200, &active, &err) != CM_OK) { ok = 0; break; }
        if (active == 0) break;
    }
    ok = ok && qar.done_count == 1 && qar.status == CM_ERR_QUOTA &&
         !qar.err_retryable && cm_mock_server_request_count(srv) == 1;

    /* 2. Async streaming pre-emit retry recreates framer + stream_state cleanly. */
    req.model_id = CM_STR_LIT("stream-retry-429");
    stream_async_pair_t sap = {0};
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    if (cm_chat_stream_async(c, &req, on_async_stream_ev, on_async_stream_done,
                             &sap, NULL, &err) != CM_OK) return 1;
    for (;;) {
        int active = 0;
        if (cm_client_poll(c, 200, &active, &err) != CM_OK) { ok = 0; break; }
        if (active == 0) break;
    }
    ok = ok && sap.done.done_count == 1 && sap.done.status == CM_OK &&
         sap.stream.got_finish && strcmp(sap.stream.text, "hi retried") == 0 &&
         cm_mock_server_request_count(srv) == 2;

    /* 3. Cancel token wakes sync backoff sleep promptly without waiting full Retry-After (5s). */
    req.model_id = CM_STR_LIT("cancel-backoff-429");
    cm_cancel_token_t *tok = cm_cancel_token_create(NULL);
    cancel_tok_arg_t carg = { .tok = tok };
    pthread_t ctid;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_create(&ctid, NULL, cancel_token_thread_fn, &carg);
    cm_mock_server_reset_counts(srv);
    cm_error_reset(&err);
    resp = NULL;
    rc = cm_chat(c, &req, tok, &resp, &err);
    pthread_join(ctid, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    int64_t elapsed_ms = ((int64_t)t1.tv_sec - (int64_t)t0.tv_sec) * 1000LL +
                         ((int64_t)t1.tv_nsec - (int64_t)t0.tv_nsec) / 1000000LL;
    ok = ok && rc == CM_ERR_CANCELLED && resp == NULL && elapsed_ms < 1000 &&
         cm_mock_server_request_count(srv) == 1;
    cm_cancel_token_destroy(tok);

    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return ok ? 0 : 1;
}

int main(void) {
    cm_mock_server_t *srv = cm_mock_server_start();
    if (!srv) return 1;
    cm_client_t *c = make_test_client(cm_mock_server_port(srv));
    if (!c) { cm_mock_server_stop(srv); return 1; }

    int rc = test_sync_e2e(srv, c);
    if (rc == 0) rc = test_standalone_poll(srv);
    if (rc == 0) rc = test_transport_hardening(srv);
    if (rc == 0) rc = test_retry_and_quota_hardening(srv);
#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
    if (rc == 0) rc = test_async_libuv(srv, c);
    if (rc == 0) rc = test_poison_client_e2e(srv);
#endif

    cm_client_destroy(c);
    cm_mock_server_stop(srv);
    if (rc == 0) printf("test_integration: all checks passed\n");
    return rc;
}
