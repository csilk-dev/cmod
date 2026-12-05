#include "cmod/cmod.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

static int g_cb_count = 0;
static cm_status_t g_last_status = CM_ERR_UNKNOWN;

static void on_done(cm_status_t status, cm_chat_response_t* resp,
                    cm_error_t* error, void* userdata) {
    (void)error;
    int* counter = (int*)userdata;
    (*counter)++;
    g_cb_count++;
    g_last_status = status;
    if (resp) cm_chat_response_destroy(resp);
}

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    assert(client);
    assert(cm_client_pending_count(client) == 0);

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1"); /* unreachable */
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("ep");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    assert(cm_client_add_model(client, &model, &err) == CM_OK);
    cm_client_start(client, &err);

    /* Build request */
    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hello async");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;

    /* --- Submit 3 async requests --- */
    int counter = 0;
    for (int i = 0; i < 3; ++i) {
        cm_status_t rc = cm_chat_async(client, &req, on_done, &counter, &err);
        assert(rc == CM_OK);
    }
    assert(cm_client_pending_count(client) == 3);

    /* --- Poll until all complete --- */
    for (int iter = 0; iter < 100 && counter < 3; ++iter) {
        cm_client_poll(client, 100);
    }
    assert(counter == 3);
    assert(cm_client_pending_count(client) == 0);
    /* All should fail with network error (unreachable host) */
    assert(g_last_status == CM_ERR_NETWORK || g_last_status == CM_ERR_TIMEOUT);

    /* --- NULL args --- */
    cm_status_t rc = cm_chat_async(NULL, &req, on_done, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    rc = cm_chat_async(client, NULL, on_done, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    rc = cm_chat_async(client, &req, NULL, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Unknown model --- */
    req.model_id = CM_STR_LIT("nope");
    rc = cm_chat_async(client, &req, on_done, &counter, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Poll with no pending --- */
    int n = cm_client_poll(client, 0);
    assert(n == 0);

    cm_client_destroy(client);
    cm_error_cleanup(&err);

    printf("test_async passed.\n");
    return 0;
}
