/* Embedding 与 Rerank 示例 */
#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t env_cred_by_name(void *ud, cm_str_view_t ep_id,
                                    char *out_buf, size_t cap, size_t *out_len) {
    (void)ep_id;
    const char *key = getenv((const char *)ud);
    if (!key || !key[0]) return CM_ERR_AUTH;
    size_t n = strlen(key);
    if (n >= cap) return CM_ERR_NO_MEMORY;
    memcpy(out_buf, key, n);
    *out_len = n;
    return CM_OK;
}

int main(void) {
    const char *openai_key = getenv("OPENAI_API_KEY");
    const char *dash_key = getenv("DASHSCOPE_API_KEY");
    if ((!openai_key || !openai_key[0]) && (!dash_key || !dash_key[0])) {
        fprintf(stderr, "Usage: OPENAI_API_KEY=... and/or DASHSCOPE_API_KEY=... cm_example_embedding_rerank\n");
        return EXIT_SUCCESS;
    }

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) {
        cm_error_cleanup(&err);
        return EXIT_FAILURE;
    }

    if (openai_key && openai_key[0]) {
        cm_endpoint_config_t ep;
        cm_endpoint_config_init(&ep);
        ep.id = CM_STR_LIT("oa");
        ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
        ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
        ep.credential_provider = env_cred_by_name;
        ep.credential_userdata = (void *)"OPENAI_API_KEY";

        cm_model_config_t m;
        cm_model_config_init(&m);
        m.id = CM_STR_LIT("emb");
        m.endpoint_id = CM_STR_LIT("oa");
        m.remote_model = CM_STR_LIT("text-embedding-3-small");
        m.capabilities.known = CM_CAP_EMBEDDING;
        m.capabilities.supported = CM_CAP_EMBEDDING;

        cm_client_add_endpoint(client, &ep, &err);
        cm_client_add_model(client, &m, &err);
    }

    if (dash_key && dash_key[0]) {
        cm_endpoint_config_t ep;
        cm_endpoint_config_init(&ep);
        ep.id = CM_STR_LIT("ds");
        ep.protocol = CM_PROTOCOL_DASHSCOPE;
        ep.base_url = CM_STR_LIT("https://dashscope.aliyuncs.com");
        ep.credential_provider = env_cred_by_name;
        ep.credential_userdata = (void *)"DASHSCOPE_API_KEY";

        cm_model_config_t m;
        cm_model_config_init(&m);
        m.id = CM_STR_LIT("rerank");
        m.endpoint_id = CM_STR_LIT("ds");
        m.remote_model = CM_STR_LIT("gte-rerank");
        m.capabilities.known = CM_CAP_RERANK;
        m.capabilities.supported = CM_CAP_RERANK;

        cm_client_add_endpoint(client, &ep, &err);
        cm_client_add_model(client, &m, &err);
    }

    if (cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "start failed: %s\n", cm_status_str(err.code));
        cm_error_cleanup(&err);
        cm_client_destroy(client);
        return EXIT_FAILURE;
    }

    if (openai_key && openai_key[0]) {
        const char *inputs[] = { "cmodel SDK", "C23 async HTTP" };
        cm_embedding_request_t req;
        cm_embedding_request_init(&req);
        req.model_id = CM_STR_LIT("emb");
        req.inputs = inputs;
        req.input_count = 2;

        cm_embedding_response_t *resp = NULL;
        if (cm_embeddings(client, &req, NULL, &resp, &err) == CM_OK && resp) {
            printf("embeddings: count=%zu dim=%zu v0[0]=%f\n",
                   cm_embedding_response_get_count(resp),
                   cm_embedding_response_get_dimension(resp),
                   cm_embedding_response_get_vector(resp, 0)[0]);
            cm_embedding_response_destroy(resp);
        } else {
            fprintf(stderr, "embeddings failed: %s\n", cm_status_str(err.code));
        }
    }

    if (dash_key && dash_key[0]) {
        const char *docs[] = { "C language HTTP SDK", "Unrelated recipe" };
        cm_rerank_request_t req;
        cm_rerank_request_init(&req);
        req.model_id = CM_STR_LIT("rerank");
        req.query = CM_STR_LIT("C model SDK");
        req.documents = docs;
        req.document_count = 2;
        req.top_n = 2;

        cm_rerank_response_t *resp = NULL;
        if (cm_rerank(client, &req, NULL, &resp, &err) == CM_OK && resp) {
            size_t cnt = cm_rerank_response_get_count(resp);
            for (size_t i = 0; i < cnt; i++) {
                const cm_rerank_result_t *r = cm_rerank_response_get_result(resp, i);
                printf("rerank[%zu]: doc=%zu score=%.4f\n",
                       i, r->document_index, r->relevance_score);
            }
            cm_rerank_response_destroy(resp);
        } else {
            fprintf(stderr, "rerank failed: %s\n", cm_status_str(err.code));
        }
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
    return EXIT_SUCCESS;
}
