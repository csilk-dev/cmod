/**
 * @file examples/async_demo.c
 * @brief Example: submit multiple async chat requests and poll for completion.
 */

#include <cmod/cmod.h>
#include <stdio.h>
#include <string.h>

static int g_done = 0;

static void on_done(cm_status_t status, cm_chat_response_t* resp, cm_error_t* error, void* userdata)
{
    const char* tag = (const char*)userdata;
    g_done++;
    if (status == CM_OK) {
        printf("[%s] OK, id=%.*s\n", tag, (int)cm_response_id(resp).len, cm_response_id(resp).data);
        cm_chat_response_destroy(resp);
    } else {
        printf("[%s] failed: %s (http=%ld)\n", tag, cm_strerror(error->code), error->http_status);
    }
}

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
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    cm_client_add_model(client, &model, &err);
    cm_client_start(client, &err);

    /* Submit 3 async requests */
    const char* prompts[3] = {"Say 1", "Say 2", "Say 3"};
    for (int i = 0; i < 3; ++i) {
        cm_message_t msg = {0};
        cm_message_init(&msg);
        msg.role = CM_ROLE_USER;
        cm_content_part_t part = {0};
        cm_content_part_init(&part);
        part.type = CM_PART_TEXT;
        part.as.text = cm_str_from_cstr(prompts[i]);
        msg.parts = &part;
        msg.part_count = 1;

        cm_chat_request_t req = {0};
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("gpt-4o-mini");
        req.messages = &msg;
        req.message_count = 1;

        /* Note: msg/part are stack-local; in real code keep them alive
           until the callback fires. Here we leak them intentionally for
           the demo (process exits right after). */
        cm_status_t rc = cm_chat_async(client, &req, on_done, (void*)prompts[i], &err);
        if (rc != CM_OK) {
            fprintf(stderr, "submit %d failed: %s\n", i, cm_strerror(err.code));
        }
    }

    printf("pending: %zu\n", cm_client_pending_count(client));

    /* Poll until all done */
    for (int iter = 0; iter < 600 && g_done < 3; ++iter) {
        cm_client_poll(client, 100);
    }
    printf("completed: %d\n", g_done);

    cm_client_destroy(client);
    cm_error_cleanup(&err);
    return g_done == 3 ? 0 : 1;
}
