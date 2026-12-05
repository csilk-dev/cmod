#include "cmod/cmod.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    /* --- Create client --- */
    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    assert(cfg.struct_size == sizeof(cm_client_config_t));
    assert(cfg.max_idle_connections == 16);
    assert(cfg.timeout_ms == 30000);
    assert(cfg.max_retries == 3);

    cm_client_t* client = cm_client_create(&cfg, &err);
    assert(client != NULL);

    /* --- Register endpoint --- */
    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
    ep.api_key = CM_STR_LIT("sk-test-key");
    ep.timeout_ms = 30000;

    cm_status_t rc = cm_client_add_endpoint(client, &ep, &err);
    assert(rc == CM_OK);

    /* --- Register model referencing the endpoint --- */
    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_TOOL_CALL;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    model.context_window = 128000;

    rc = cm_client_add_model(client, &model, &err);
    assert(rc == CM_OK);

    /* --- Registering model with unknown endpoint should fail --- */
    cm_model_config_t bad_model = {0};
    cm_model_config_init(&bad_model);
    bad_model.id = CM_STR_LIT("bad");
    bad_model.endpoint_id = CM_STR_LIT("nonexistent");
    bad_model.remote_model = CM_STR_LIT("bad");
    rc = cm_client_add_model(client, &bad_model, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Start client --- */
    rc = cm_client_start(client, &err);
    assert(rc == CM_OK);

    /* --- Adding endpoint after start should fail --- */
    rc = cm_client_add_endpoint(client, &ep, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- cm_chat with unregistered model should fail --- */
    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hi");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("unknown-model");
    req.messages = &msg;
    req.message_count = 1;

    cm_chat_response_t* resp = NULL;
    rc = cm_chat(client, &req, NULL, &resp, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    assert(resp == NULL);

    /* --- Cancel token --- */
    cm_cancel_token_t* token = cm_cancel_token_create();
    assert(token != NULL);
    assert(!cm_cancel_token_is_cancelled(token));
    cm_cancel_token_cancel(token);
    assert(cm_cancel_token_is_cancelled(token));

    /* cm_chat with cancelled token should fail immediately */
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    rc = cm_chat(client, &req, token, &resp, &err);
    assert(rc == CM_ERR_CANCELLED);

    cm_cancel_token_destroy(token);

    /* --- Destroy --- */
    cm_client_destroy(client);
    cm_error_cleanup(&err);

    printf("test_client_registry passed.\n");
    return 0;
}
