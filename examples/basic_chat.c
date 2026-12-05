/**
 * @file examples/basic_chat.c
 * @brief Minimal example: create a cmod client, register an endpoint/model,
 *        and send a chat request.
 *
 * Build:
 *   cmake -B build -DCMODEL_BUILD_EXAMPLES=ON
 *   cmake --build build --target basic_chat
 *
 * Run:
 *   ./build/examples/basic_chat
 */

#include <cmod/cmod.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    /* --- Client config --- */
    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);

    cm_client_t* client = cm_client_create(&cfg, &err);
    if (!client) {
        fprintf(stderr, "cm_client_create failed: %s\n", cm_strerror(err.code));
        cm_error_cleanup(&err);
        return 1;
    }

    /* --- Register endpoint --- */
    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
    ep.api_key = CM_STR_LIT(""); /* set your API key here */
    ep.timeout_ms = 30000;

    cm_status_t rc = cm_client_add_endpoint(client, &ep, &err);
    if (rc != CM_OK) {
        fprintf(stderr, "add_endpoint failed: %s\n", cm_strerror(err.code));
        cm_client_destroy(client);
        cm_error_cleanup(&err);
        return 1;
    }

    /* --- Register model --- */
    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;
    model.context_window = 128000;

    rc = cm_client_add_model(client, &model, &err);
    if (rc != CM_OK) {
        fprintf(stderr, "add_model failed: %s\n", cm_strerror(err.code));
        cm_client_destroy(client);
        cm_error_cleanup(&err);
        return 1;
    }

    /* --- Start client (freezes registry) --- */
    rc = cm_client_start(client, &err);
    if (rc != CM_OK) {
        fprintf(stderr, "cm_client_start failed: %s\n", cm_strerror(err.code));
        cm_client_destroy(client);
        cm_error_cleanup(&err);
        return 1;
    }

    /* --- Build chat request --- */
    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;

    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("Hello from cmod!");

    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;
    req.stream = 0;

    /* --- Send chat request --- */
    cm_chat_response_t* resp = NULL;
    rc = cm_chat(client, &req, NULL, &resp, &err);
    if (rc != CM_OK) {
        fprintf(stderr, "cm_chat failed: %s\n", cm_strerror(err.code));
        cm_client_destroy(client);
        cm_error_cleanup(&err);
        return 1;
    }

    /* --- Print response --- */
    printf("Response ID: %.*s\n",
           (int)cm_response_id(resp).len, cm_response_id(resp).data);
    printf("Finish reason: %d\n", cm_response_finish_reason(resp));
    cm_usage_t usage = cm_response_usage(resp);
    printf("Usage: %llu prompt + %llu completion = %llu total\n",
           (unsigned long long)usage.prompt_tokens,
           (unsigned long long)usage.completion_tokens,
           (unsigned long long)usage.total_tokens);

    cm_chat_response_destroy(resp);
    cm_client_destroy(client);
    cm_error_cleanup(&err);

    printf("basic_chat example completed.\n");
    return 0;
}
