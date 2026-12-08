/* 同步 Chat 示例：通过环境变量配置 OpenAI 兼容端点 */
#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t env_credential_provider(void *userdata,
                                           cm_str_view_t endpoint_id,
                                           char *out_buf,
                                           size_t buf_cap,
                                           size_t *out_len) {
    (void)endpoint_id;
    const char *env_name = (const char *)userdata;
    const char *val = getenv(env_name ? env_name : "OPENAI_API_KEY");
    if (val == NULL || val[0] == '\0') {
        return CM_ERR_AUTH;
    }
    size_t n = strlen(val);
    if (n >= buf_cap) return CM_ERR_NO_MEMORY;
    memcpy(out_buf, val, n);
    *out_len = n;
    return CM_OK;
}

int main(void) {
    const char *api_key = getenv("OPENAI_API_KEY");
    if (api_key == NULL || api_key[0] == '\0') {
        fprintf(stderr, "Usage: OPENAI_API_KEY=... [OPENAI_BASE_URL=...] [OPENAI_MODEL=...] cm_example_sync\n");
        return EXIT_SUCCESS;
    }

    const char *base_url = getenv("OPENAI_BASE_URL");
    if (!base_url || !base_url[0]) base_url = "https://api.openai.com/v1";
    const char *model_name = getenv("OPENAI_MODEL");
    if (!model_name || !model_name[0]) model_name = "gpt-4o-mini";

    cm_error_t error;
    cm_error_init(&error, NULL);

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    cm_client_t *client = cm_client_create(&cfg, &error);
    if (!client) {
        fprintf(stderr, "client_create failed: %.*s\n",
                (int)error.message.len, error.message.data ? error.message.data : "");
        cm_error_cleanup(&error);
        return EXIT_FAILURE;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(base_url);
    ep.credential_provider = env_credential_provider;
    ep.credential_userdata = (void *)"OPENAI_API_KEY";

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("default");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = cm_str_from_cstr(model_name);
    model.capabilities.known = CM_CAP_CHAT;
    model.capabilities.supported = CM_CAP_CHAT;

    int exit_code = EXIT_FAILURE;
    if (cm_client_add_endpoint(client, &ep, &error) != CM_OK ||
        cm_client_add_model(client, &model, &error) != CM_OK ||
        cm_client_start(client, &error) != CM_OK) {
        fprintf(stderr, "setup failed (%s): %.*s\n", cm_status_str(error.code),
                (int)error.message.len, error.message.data ? error.message.data : "");
        goto cleanup;
    }

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("Say hello in one short sentence.");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("default");
    req.messages = &msg;
    req.message_count = 1;

    cm_chat_response_t *resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &error);
    if (rc == CM_OK && resp) {
        const cm_message_t *reply = cm_chat_response_get_message(resp);
        if (reply) {
            for (size_t i = 0; i < reply->part_count; i++) {
                if (reply->parts[i].type == CM_PART_TEXT) {
                    printf("%.*s\n",
                           (int)reply->parts[i].as.text.len,
                           reply->parts[i].as.text.data);
                }
            }
        }
        const cm_usage_t *u = cm_chat_response_get_usage(resp);
        if (u && u->available) {
            printf("tokens: in=%llu out=%llu total=%llu\n",
                   (unsigned long long)u->input_tokens,
                   (unsigned long long)u->output_tokens,
                   (unsigned long long)u->total_tokens);
        }
        cm_chat_response_destroy(resp);
        exit_code = EXIT_SUCCESS;
    } else {
        fprintf(stderr, "chat failed (%s): %.*s\n", cm_status_str(rc),
                (int)error.message.len, error.message.data ? error.message.data : "");
    }

cleanup:
    cm_error_cleanup(&error);
    cm_client_destroy(client);
    return exit_code;
}
