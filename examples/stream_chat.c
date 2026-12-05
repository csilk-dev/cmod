/**
 * @file examples/stream_chat.c
 * @brief Example: streaming chat with SSE event callbacks.
 *
 * Build:
 *   cmake -B build -DCMODEL_BUILD_EXAMPLES=ON
 *   cmake --build build --target stream_chat
 *
 * Run:
 *   ./build/examples/stream_chat
 */

#include <cmod/cmod.h>
#include <stdio.h>
#include <string.h>

static cm_stream_action_t on_event(const cm_event_t* ev, void* userdata) {
    (void)userdata;
    switch (ev->type) {
        case CM_EVENT_START:
            printf("[START]\n");
            break;
        case CM_EVENT_TEXT_DELTA:
            printf("%.*s", (int)ev->as.text.len, ev->as.text.data);
            fflush(stdout);
            break;
        case CM_EVENT_USAGE:
            printf("\n[USAGE] prompt=%llu completion=%llu total=%llu\n",
                   (unsigned long long)ev->as.usage.prompt_tokens,
                   (unsigned long long)ev->as.usage.completion_tokens,
                   (unsigned long long)ev->as.usage.total_tokens);
            break;
        case CM_EVENT_FINISH:
            printf("\n[FINISH] reason=%d\n", ev->as.finish.reason);
            break;
        case CM_EVENT_ERROR:
            fprintf(stderr, "[ERROR] code=%d http=%ld\n",
                    ev->as.error.code, ev->as.error.http_status);
            return CM_STREAM_STOP;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);

    cm_client_t* client = cm_client_create(&cfg, &err);
    if (!client) {
        fprintf(stderr, "cm_client_create failed: %s\n", cm_strerror(err.code));
        return 1;
    }

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
    ep.api_key = CM_STR_LIT(""); /* set your API key here */

    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK) goto fail;

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;

    if (cm_client_add_model(client, &model, &err) != CM_OK) goto fail;
    if (cm_client_start(client, &err) != CM_OK) goto fail;

    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("Tell me a short joke.");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;
    req.stream = 1;

    cm_status_t rc = cm_chat_stream(client, &req, NULL, on_event, NULL, &err);
    if (rc != CM_OK) {
        fprintf(stderr, "cm_chat_stream failed: %s\n", cm_strerror(err.code));
    }

    cm_client_destroy(client);
    cm_error_cleanup(&err);
    return rc == CM_OK ? 0 : 1;

fail:
    fprintf(stderr, "setup failed: %s\n", cm_strerror(err.code));
    cm_client_destroy(client);
    cm_error_cleanup(&err);
    return 1;
}
