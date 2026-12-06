#include "cmod/cmod.h"
#include "cmod/cm_provider.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

int main(void)
{
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    /* --- Request init --- */
    cm_embed_request_t ereq = {0};
    cm_embed_request_init(&ereq);
    assert(ereq.struct_size == sizeof(cm_embed_request_t));
    assert(ereq.input_count == 0);

    cm_rerank_request_t rreq = {0};
    cm_rerank_request_init(&rreq);
    assert(rreq.struct_size == sizeof(cm_rerank_request_t));
    assert(rreq.top_n == 0);

    /* --- Client with registry; cm_embed/cm_rerank routing --- */
    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    assert(client);

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("text-embedding-3-small");
    model.endpoint_id = CM_STR_LIT("ep");
    model.remote_model = CM_STR_LIT("text-embedding-3-small");
    assert(cm_client_add_model(client, &model, &err) == CM_OK);

    cm_model_config_t rerank_model = {0};
    cm_model_config_init(&rerank_model);
    rerank_model.id = CM_STR_LIT("rerank-v1");
    rerank_model.endpoint_id = CM_STR_LIT("ep");
    rerank_model.remote_model = CM_STR_LIT("rerank-v1");
    assert(cm_client_add_model(client, &rerank_model, &err) == CM_OK);

    cm_client_start(client, &err);

    /* --- cm_embed with unknown model -> INVALID_ARG --- */
    cm_str_view_t inputs[2] = {CM_STR_LIT("hello"), CM_STR_LIT("world")};
    ereq.model_id = CM_STR_LIT("unknown");
    ereq.inputs = inputs;
    ereq.input_count = 2;

    cm_embed_response_t* eresp = NULL;
    cm_status_t rc = cm_embed(client, &ereq, &eresp, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    assert(eresp == NULL);

    /* --- cm_embed with valid model but unreachable -> network error --- */
    ereq.model_id = CM_STR_LIT("text-embedding-3-small");
    rc = cm_embed(client, &ereq, &eresp, &err);
    assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT || rc == CM_ERR_HTTP);

    /* --- cm_rerank routing --- */
    cm_str_view_t docs[3] = {CM_STR_LIT("doc1"), CM_STR_LIT("doc2"), CM_STR_LIT("doc3")};
    rreq.model_id = CM_STR_LIT("rerank-v1");
    rreq.query = CM_STR_LIT("query");
    rreq.documents = docs;
    rreq.document_count = 3;
    rreq.top_n = 2;

    cm_rerank_response_t* rresp = NULL;
    rc = cm_rerank(client, &rreq, &rresp, &err);
    assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT || rc == CM_ERR_HTTP);

    /* --- cm_embed with Anthropic endpoint -> PROVIDER error --- */
    cm_endpoint_config_t ep2 = {0};
    cm_endpoint_config_init(&ep2);
    /* can't add after start, so create a new client */
    cm_client_destroy(client);

    client = cm_client_create(&cfg, &err);
    ep2.id = CM_STR_LIT("ep2");
    ep2.base_url = CM_STR_LIT("http://127.0.0.1:1");
    ep2.protocol = CM_PROTOCOL_ANTHROPIC_MESSAGES;
    assert(cm_client_add_endpoint(client, &ep2, &err) == CM_OK);
    cm_model_config_t m2 = {0};
    cm_model_config_init(&m2);
    m2.id = CM_STR_LIT("emb");
    m2.endpoint_id = CM_STR_LIT("ep2");
    m2.remote_model = CM_STR_LIT("emb");
    assert(cm_client_add_model(client, &m2, &err) == CM_OK);
    cm_client_start(client, &err);

    ereq.model_id = CM_STR_LIT("emb");
    rc = cm_embed(client, &ereq, &eresp, &err);
    assert(rc == CM_ERR_PROVIDER);

    /* --- Response destroy is safe on NULL --- */
    cm_embed_response_destroy(NULL);
    cm_rerank_response_destroy(NULL);
    /* Heap-allocated zeroed response: destroy should free it cleanly */
    cm_embed_response_t* heap_e = (cm_embed_response_t*)calloc(1, sizeof(cm_embed_response_t));
    cm_embed_response_destroy(heap_e);
    cm_rerank_response_t* heap_r = (cm_rerank_response_t*)calloc(1, sizeof(cm_rerank_response_t));
    cm_rerank_response_destroy(heap_r);

    /* --- NULL args --- */
    rc = cm_embed(NULL, &ereq, &eresp, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    rc = cm_rerank(client, NULL, &rresp, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    cm_client_destroy(client);
    cm_error_cleanup(&err);

    /* --- Embeddings body: official OpenAI schema --- */
    {
        cm_str_view_t inputs[2] = {CM_STR_LIT("hello"), CM_STR_LIT("world")};
        cm_embed_request_t er = {0};
        cm_embed_request_init(&er);
        er.inputs = inputs;
        er.input_count = 2;
        er.dimensions = 256;
        er.encoding_format = CM_STR_LIT("base64");
        char* b = cm_test_build_embed_body(&er, "text-embedding-3-small");
        assert(b != NULL);
        /* input as array for multiple, dimensions + encoding_format */
        assert(strstr(b, "\"model\":\"text-embedding-3-small\"") != NULL);
        assert(strstr(b, "\"input\":[\"hello\",\"world\"]") != NULL);
        assert(strstr(b, "\"dimensions\":256") != NULL);
        assert(strstr(b, "\"encoding_format\":\"base64\"") != NULL);
        free(b);

        /* single input -> bare string (official spec allows both) */
        er.input_count = 1;
        er.dimensions = 0;
        er.encoding_format = (cm_str_view_t){0};
        b = cm_test_build_embed_body(&er, "text-embedding-3-small");
        assert(b != NULL);
        assert(strstr(b, "\"input\":\"hello\"") != NULL);
        assert(strstr(b, "dimensions") == NULL);
        assert(strstr(b, "encoding_format") == NULL);
        free(b);
    }

    /* --- Rerank body: official Cohere schema --- */
    {
        cm_str_view_t docs[2] = {CM_STR_LIT("Paris is in France"),
                                 CM_STR_LIT("Berlin is in Germany")};
        cm_rerank_request_t rr = {0};
        cm_rerank_request_init(&rr);
        rr.query = CM_STR_LIT("capital of France");
        rr.documents = docs;
        rr.document_count = 2;
        rr.top_n = 1;
        char* b = cm_test_build_rerank_body(&rr, "rerank-v3.5");
        assert(b != NULL);
        assert(strstr(b, "\"model\":\"rerank-v3.5\"") != NULL);
        assert(strstr(b, "\"query\":\"capital of France\"") != NULL);
        assert(strstr(b, "\"documents\":[\"Paris is in France\",\"Berlin is in Germany\"]") !=
               NULL);
        assert(strstr(b, "\"top_n\":1") != NULL);
        assert(strstr(b, "\"return_documents\":true") != NULL);
        free(b);
    }

    printf("test_embed passed.\n");
    return 0;
}
