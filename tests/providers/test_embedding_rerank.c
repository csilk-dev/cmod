#include "cmodel.h"
#include "cm_adapter.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#define P_MAGIC 0xABCD1234567890EFULL
typedef struct { uint64_t magic; } p_hdr_t;
typedef struct { size_t live; } p_ctx_t;

static void *pmalloc(void *ctx, size_t sz) {
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = (p_hdr_t *)malloc(sizeof(p_hdr_t) + (sz ? sz : 1));
    if (!h) return NULL;
    h->magic = P_MAGIC; c->live++;
    return (void *)(h + 1);
}
static void *prealloc(void *ctx, void *ptr, size_t sz) {
    if (!ptr) return pmalloc(ctx, sz);
    p_hdr_t *old = ((p_hdr_t *)ptr) - 1;
    if (old->magic != P_MAGIC) abort();
    p_hdr_t *nh = (p_hdr_t *)realloc(old, sizeof(p_hdr_t) + (sz ? sz : 1));
    return nh ? (void *)(nh + 1) : NULL;
}
static void pfree(void *ctx, void *ptr) {
    if (!ptr) return;
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = ((p_hdr_t *)ptr) - 1;
    if (h->magic != P_MAGIC) abort();
    h->magic = 0; c->live--; free(h);
}

static int approx(double a, double b) {
    return fabs(a - b) < 1e-9;
}

static int test_openai_embedding(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    const char *inputs[] = { "alpha", "beta" };
    cm_embedding_request_t ereq;
    cm_embedding_request_init(&ereq);
    ereq.inputs = inputs;
    ereq.input_count = 2;

    cm_operation_t op = {
        .op_type = CM_OP_EMBEDDING,
        .embedding_request = &ereq,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("text-embedding-3-small"),
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-e", .raw_secret_len = 4 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
    int ok = strcmp(hreq.url, "https://api.openai.com/v1/embeddings") == 0;
    v->free_http_request(NULL, &hreq);

    const char *rbody =
        "{\"data\":[{\"index\":1,\"embedding\":[0.3,0.4]},"
        "{\"index\":0,\"embedding\":[0.1,0.2]}],"
        "\"usage\":{\"prompt_tokens\":4,\"total_tokens\":4}}";
    cm_http_response_t hresp = { .http_status = 200, .body = rbody, .body_len = strlen(rbody) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hresp, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.embedding_count == 2 && res.embedding_dimension == 2 &&
         approx(res.embeddings[0], 0.1) && approx(res.embeddings[1], 0.2) &&
         approx(res.embeddings[2], 0.3) && approx(res.embeddings[3], 0.4);
    cm_result_free(&res);

    /* OpenAI 不支持 Rerank */
    cm_rerank_request_t rreq; cm_rerank_request_init(&rreq);
    cm_operation_t rop = { .op_type = CM_OP_RERANK, .rerank_request = &rreq, .allocator = &alloc };
    ok = ok && v->encode_request(NULL, &rop, &cred, &hreq, &err) == CM_ERR_UNSUPPORTED;

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_gemini_dashscope_ollama_emb_rerank(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);

    /* Gemini batch embed */
    const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
    const char *inputs[] = { "a", "b" };
    cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
    ereq.inputs = inputs; ereq.input_count = 2;
    cm_operation_t gop = {
        .op_type = CM_OP_EMBEDDING, .embedding_request = &ereq,
        .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
        .remote_model = CM_STR_LIT("text-embedding-004"),
        .allocator = &alloc,
    };
    cm_http_request_t hreq;
    if (vg->encode_request(NULL, &gop, NULL, &hreq, &err) != CM_OK) return 1;
    int ok = strstr(hreq.url, ":batchEmbedContents") != NULL;
    vg->free_http_request(NULL, &hreq);

    const char *gb = "{\"embeddings\":[{\"values\":[1.0,2.0]},{\"values\":[3.0,4.0]}]}";
    cm_http_response_t gr = { .http_status = 200, .body = gb, .body_len = strlen(gb) };
    cm_result_t res = {0};
    if (vg->decode_response(NULL, &gr, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.embedding_count == 2 && approx(res.embeddings[3], 4.0);
    cm_result_free(&res);

    /* DashScope Rerank */
    const cm_protocol_adapter_vtable_t *vd = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
    const char *docs[] = { "doc0", "doc1" };
    cm_rerank_request_t rr; cm_rerank_request_init(&rr);
    rr.query = CM_STR_LIT("q"); rr.documents = docs; rr.document_count = 2; rr.top_n = 1;
    cm_operation_t dop = {
        .op_type = CM_OP_RERANK, .rerank_request = &rr,
        .base_url = CM_STR_LIT("https://dashscope.aliyuncs.com"),
        .remote_model = CM_STR_LIT("gte-rerank"),
        .allocator = &alloc,
    };
    if (vd->encode_request(NULL, &dop, NULL, &hreq, &err) != CM_OK) return 1;
    ok = ok && strstr(hreq.url, "/text-rerank/text-rerank") != NULL;
    vd->free_http_request(NULL, &hreq);

    const char *db = "{\"request_id\":\"rr1\",\"output\":{\"results\":[{\"index\":1,\"relevance_score\":0.92}]}}";
    cm_http_response_t dr = { .http_status = 200, .body = db, .body_len = strlen(db) };
    if (vd->decode_response(NULL, &dr, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.rerank_count == 1 && res.rerank_results[0].document_index == 1 &&
         approx(res.rerank_results[0].relevance_score, 0.92);
    cm_result_free(&res);

    /* Ollama Embed */
    const cm_protocol_adapter_vtable_t *vo = cm_adapter_lookup(CM_PROTOCOL_OLLAMA);
    cm_operation_t oop = {
        .op_type = CM_OP_EMBEDDING, .embedding_request = &ereq,
        .base_url = CM_STR_LIT("http://127.0.0.1:11434"),
        .remote_model = CM_STR_LIT("nomic-embed-text"),
        .allocator = &alloc,
    };
    if (vo->encode_request(NULL, &oop, NULL, &hreq, &err) != CM_OK) return 1;
    ok = ok && strcmp(hreq.url, "http://127.0.0.1:11434/api/embed") == 0;
    vo->free_http_request(NULL, &hreq);

    const char *ob = "{\"embeddings\":[[0.5,0.6],[0.7,0.8]]}";
    cm_http_response_t orsp = { .http_status = 200, .body = ob, .body_len = strlen(ob) };
    if (vo->decode_response(NULL, &orsp, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.embedding_count == 2 && approx(res.embeddings[2], 0.7);
    cm_result_free(&res);

    /* Anthropic 不支持 Embedding */
    const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
    ok = ok && va->encode_request(NULL, &gop, NULL, &hreq, &err) == CM_ERR_UNSUPPORTED;

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_client_capability_rejection(void) {
    cm_client_t *c = cm_client_create(NULL, NULL);
    cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep"); ep.base_url = CM_STR_LIT("http://127.0.0.1:9999");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    cm_client_add_endpoint(c, &ep, NULL);

    cm_model_config_t m; cm_model_config_init(&m);
    m.id = CM_STR_LIT("chat-only"); m.endpoint_id = CM_STR_LIT("ep");
    m.remote_model = CM_STR_LIT("gpt-4o");
    m.capabilities.known = CM_CAP_CHAT | CM_CAP_EMBEDDING | CM_CAP_RERANK;
    m.capabilities.supported = CM_CAP_CHAT;
    cm_client_add_model(c, &m, NULL);
    cm_client_start(c, NULL);

    cm_error_t err; cm_error_init(&err, NULL);
    const char *in[] = { "hi" };
    cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
    ereq.model_id = CM_STR_LIT("chat-only"); ereq.inputs = in; ereq.input_count = 1;
    cm_embedding_response_t *eresp = NULL;
    cm_status_t rc1 = cm_embeddings(c, &ereq, NULL, &eresp, &err);

    const char *docs[] = { "d1" };
    cm_rerank_request_t rreq; cm_rerank_request_init(&rreq);
    rreq.model_id = CM_STR_LIT("chat-only"); rreq.query = CM_STR_LIT("q");
    rreq.documents = docs; rreq.document_count = 1;
    cm_rerank_response_t *rresp = NULL;
    cm_status_t rc2 = cm_rerank(c, &rreq, NULL, &rresp, &err);

    cm_error_cleanup(&err);
    cm_client_destroy(c);
    return (rc1 == CM_ERR_UNSUPPORTED && rc2 == CM_ERR_UNSUPPORTED &&
            eresp == NULL && rresp == NULL) ? 0 : 1;
}

static int test_malformed_embeddings_rejected(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    struct {
        cm_protocol_t proto;
        const char *body;
    } cases[] = {
        /* OpenAI: empty, ragged, non-numeric, out-of-range index, duplicate index */
        { CM_PROTOCOL_OPENAI_CHAT, "{\"data\":[]}" },
        { CM_PROTOCOL_OPENAI_CHAT, "{\"data\":[{\"index\":0,\"embedding\":[1.0,2.0]},{\"index\":1,\"embedding\":[3.0]}]}" },
        { CM_PROTOCOL_OPENAI_CHAT, "{\"data\":[{\"index\":0,\"embedding\":[1.0,\"x\"]}]}" },
        { CM_PROTOCOL_OPENAI_CHAT, "{\"data\":[{\"index\":5,\"embedding\":[1.0,2.0]}]}" },
        { CM_PROTOCOL_OPENAI_CHAT, "{\"data\":[{\"index\":0,\"embedding\":[1.0]},{\"index\":0,\"embedding\":[2.0]}]}" },
        /* Gemini: empty single/batch, ragged, non-numeric */
        { CM_PROTOCOL_GEMINI, "{\"embedding\":{\"values\":[]}}" },
        { CM_PROTOCOL_GEMINI, "{\"embeddings\":[]}" },
        { CM_PROTOCOL_GEMINI, "{\"embeddings\":[{\"values\":[1.0,2.0]},{\"values\":[3.0]}]}" },
        { CM_PROTOCOL_GEMINI, "{\"embeddings\":[{\"values\":[1.0,null]}]}" },
        /* DashScope: empty, ragged, non-numeric, oob/duplicate text_index */
        { CM_PROTOCOL_DASHSCOPE, "{\"output\":{\"embeddings\":[]}}" },
        { CM_PROTOCOL_DASHSCOPE, "{\"output\":{\"embeddings\":[{\"text_index\":0,\"embedding\":[1.0,2.0]},{\"text_index\":1,\"embedding\":[3.0]}]}}" },
        { CM_PROTOCOL_DASHSCOPE, "{\"output\":{\"embeddings\":[{\"text_index\":2,\"embedding\":[1.0]}]}}" },
        { CM_PROTOCOL_DASHSCOPE, "{\"output\":{\"embeddings\":[{\"text_index\":0,\"embedding\":[1.0]},{\"text_index\":0,\"embedding\":[2.0]}]}}" },
        /* Ollama: empty, ragged, non-numeric */
        { CM_PROTOCOL_OLLAMA, "{\"embeddings\":[]}" },
        { CM_PROTOCOL_OLLAMA, "{\"embeddings\":[[1.0,2.0],[3.0]]}" },
        { CM_PROTOCOL_OLLAMA, "{\"embeddings\":[[1.0,\"bad\"]]}" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(cases[i].proto);
        cm_http_response_t hr = { .http_status = 200, .body = cases[i].body, .body_len = strlen(cases[i].body) };
        cm_result_t res = {0};
        cm_error_reset(&err);
        cm_status_t rc = v->decode_response(NULL, &hr, &res, &alloc, &err);
        ok = ok && rc == CM_ERR_PROTOCOL && res.embeddings == NULL && err.code == CM_ERR_PROTOCOL;
        cm_result_free(&res);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

int main(void) {
    if (test_openai_embedding() != 0) { fprintf(stderr, "openai emb failed\n"); return 1; }
    if (test_gemini_dashscope_ollama_emb_rerank() != 0) { fprintf(stderr, "multi emb/rerank failed\n"); return 1; }
    if (test_client_capability_rejection() != 0) { fprintf(stderr, "cap rejection failed\n"); return 1; }
    if (test_malformed_embeddings_rejected() != 0) { fprintf(stderr, "malformed embeddings check failed\n"); return 1; }
    printf("test_embedding_rerank: all checks passed\n");
    return 0;
}
