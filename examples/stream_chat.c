/* 流式 Chat 示例：增量输出文本与推理块 */
#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t env_cred(void *ud, cm_str_view_t ep_id,
                            char *out_buf, size_t cap, size_t *out_len) {
    (void)ud;
    (void)ep_id;
    const char *key = getenv("OPENAI_API_KEY");
    if (!key || !key[0]) return CM_ERR_AUTH;
    size_t n = strlen(key);
    if (n >= cap) return CM_ERR_NO_MEMORY;
    memcpy(out_buf, key, n);
    *out_len = n;
    return CM_OK;
}

static cm_stream_action_t on_stream_event(const cm_event_t *ev, void *userdata) {
    (void)userdata;
    switch (ev->type) {
        case CM_EVENT_THINKING_DELTA:
            printf("\033[2m%.*s\033[0m", (int)ev->as.text.len, ev->as.text.data);
            fflush(stdout);
            break;
        case CM_EVENT_TEXT_DELTA:
            printf("%.*s", (int)ev->as.text.len, ev->as.text.data);
            fflush(stdout);
            break;
        case CM_EVENT_USAGE:
            if (ev->as.usage.available) {
                printf("\n[usage] total=%llu\n", (unsigned long long)ev->as.usage.total_tokens);
            }
            break;
        case CM_EVENT_FINISH:
            printf("\n[finish] reason=%d\n", (int)ev->as.finish_reason);
            break;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

int main(void) {
    const char *api_key = getenv("OPENAI_API_KEY");
    if (!api_key || !api_key[0]) {
        fprintf(stderr, "Usage: OPENAI_API_KEY=... [OPENAI_BASE_URL=...] [OPENAI_MODEL=...] cm_example_stream\n");
        return EXIT_SUCCESS;
    }

    const char *base_url = getenv("OPENAI_BASE_URL");
    if (!base_url || !base_url[0]) base_url = "https://api.openai.com/v1";
    const char *model_name = getenv("OPENAI_MODEL");
    if (!model_name || !model_name[0]) model_name = "gpt-4o-mini";

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) {
        cm_error_cleanup(&err);
        return EXIT_FAILURE;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(base_url);
    ep.credential_provider = env_cred;

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("m");
    model.endpoint_id = CM_STR_LIT("ep");
    model.remote_model = cm_str_from_cstr(model_name);
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;

    int exit_code = EXIT_FAILURE;
    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK ||
        cm_client_add_model(client, &model, &err) != CM_OK ||
        cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "setup failed: %s\n", cm_status_str(err.code));
        goto cleanup;
    }

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("Count from 1 to 5.");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m");
    req.messages = &msg;
    req.message_count = 1;

    cm_status_t rc = cm_chat_stream(client, &req, NULL, on_stream_event, NULL, &err);
    if (rc == CM_OK) {
        exit_code = EXIT_SUCCESS;
    } else {
        fprintf(stderr, "stream failed (%s): %.*s\n", cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

cleanup:
    cm_error_cleanup(&err);
    cm_client_destroy(client);
    return exit_code;
}
