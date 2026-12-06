/**
 * @file examples/embed_demo.c
 * @brief Example: compute embeddings with cm_embed().
 */

#include <cmod/cmod.h>
#include <stdio.h>

int main(void)
{
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    if (!client)
        return 1;

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
    ep.api_key = CM_STR_LIT(""); /* set your key */
    cm_client_add_endpoint(client, &ep, &err);

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("text-embedding-3-small");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("text-embedding-3-small");
    model.capabilities.supported = CM_CAP_EMBEDDING;
    cm_client_add_model(client, &model, &err);
    cm_client_start(client, &err);

    cm_str_view_t inputs[2] = {CM_STR_LIT("hello world"), CM_STR_LIT("goodbye world")};
    cm_embed_request_t req = {0};
    cm_embed_request_init(&req);
    req.model_id = CM_STR_LIT("text-embedding-3-small");
    req.inputs = inputs;
    req.input_count = 2;

    cm_embed_response_t* resp = NULL;
    cm_status_t rc = cm_embed(client, &req, &resp, &err);
    if (rc == CM_OK) {
        printf("Got %zu embeddings, dimension=%zu\n", resp->count, resp->dimension);
        if (resp->count > 0 && resp->embeddings) {
            printf("First 3 dims of embedding[0]: %.4f %.4f %.4f\n",
                   resp->embeddings[0],
                   resp->dimension > 1 ? resp->embeddings[1] : 0.0f,
                   resp->dimension > 2 ? resp->embeddings[2] : 0.0f);
        }
        printf("Usage: %llu tokens\n", (unsigned long long)resp->usage.total_tokens);
        cm_embed_response_destroy(resp);
    } else {
        fprintf(stderr, "cm_embed failed: %s\n", cm_strerror(err.code));
    }

    cm_client_destroy(client);
    cm_error_cleanup(&err);
    return rc == CM_OK ? 0 : 1;
}
