/* libuv 异步 Chat 示例：通过 curl_multi + uv_loop_t 非阻塞并发请求 */
#define _POSIX_C_SOURCE 200809L
#include <cmodel/cmodel.h>
#include <uv.h>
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

static void on_async_done(cm_request_t *request,
                          cm_status_t status,
                          const cm_chat_response_t *response,
                          const cm_error_t *error,
                          void *userdata) {
    int *pending = (int *)userdata;
    (*pending)--;
    if (status == CM_OK && response) {
        const cm_message_t *m = cm_chat_response_get_message(response);
        if (m) {
            for (size_t i = 0; i < m->part_count; i++) {
                if (m->parts[i].type == CM_PART_TEXT && m->parts[i].as.text.data) {
                    printf("async reply: %.*s\n",
                           (int)m->parts[i].as.text.len, m->parts[i].as.text.data);
                }
            }
        }
    } else {
        fprintf(stderr, "async error (%s): %.*s\n", cm_status_str(status),
                error && error->message.data ? (int)error->message.len : 0,
                error && error->message.data ? error->message.data : "");
    }
    cm_request_destroy(request);
}

int main(void) {
    const char *api_key = getenv("OPENAI_API_KEY");
    if (!api_key || !api_key[0]) {
        fprintf(stderr, "Usage: OPENAI_API_KEY=... [OPENAI_BASE_URL=...] [OPENAI_MODEL=...] cm_example_async_uv\n");
        return EXIT_SUCCESS;
    }

    const char *base_url = getenv("OPENAI_BASE_URL");
    if (!base_url || !base_url[0]) base_url = "https://api.openai.com/v1";
    const char *model_name = getenv("OPENAI_MODEL");
    if (!model_name || !model_name[0]) model_name = "gpt-4o-mini";

    uv_loop_t loop;
    uv_loop_init(&loop);

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) {
        uv_loop_close(&loop);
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
    model.capabilities.known = CM_CAP_CHAT;
    model.capabilities.supported = CM_CAP_CHAT;

    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK ||
        cm_client_add_model(client, &model, &err) != CM_OK ||
        cm_client_start(client, &err) != CM_OK ||
        cm_uv_attach(client, &loop, &err) != CM_OK) {
        fprintf(stderr, "setup failed: %s\n", cm_status_str(err.code));
        cm_error_cleanup(&err);
        cm_client_destroy(client);
        uv_loop_close(&loop);
        return EXIT_FAILURE;
    }

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("Say hi asynchronously.");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m");
    req.messages = &msg;
    req.message_count = 1;

    int pending = 1;
    cm_request_t *async_req = NULL;
    if (cm_chat_async(client, &req, on_async_done, &pending, &async_req, &err) != CM_OK) {
        fprintf(stderr, "cm_chat_async failed: %s\n", cm_status_str(err.code));
        pending = 0;
    }

    while (pending > 0) {
        uv_run(&loop, UV_RUN_ONCE);
    }

    cm_uv_detach(client, &err);
    uv_run(&loop, UV_RUN_DEFAULT);

    cm_error_cleanup(&err);
    cm_client_destroy(client);
    uv_loop_close(&loop);
    return EXIT_SUCCESS;
}
