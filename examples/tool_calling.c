/* 工具调用示例：声明 cm_tool_t 并解析模型返回的 tool_calls */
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

int main(void) {
    const char *api_key = getenv("OPENAI_API_KEY");
    if (!api_key || !api_key[0]) {
        fprintf(stderr, "Usage: OPENAI_API_KEY=... [OPENAI_BASE_URL=...] [OPENAI_MODEL=...] cm_example_tools\n");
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
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_TOOL_CALL;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_TOOL_CALL;

    int exit_code = EXIT_FAILURE;
    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK ||
        cm_client_add_model(client, &model, &err) != CM_OK ||
        cm_client_start(client, &err) != CM_OK) {
        goto cleanup;
    }

    cm_tool_t tool;
    cm_tool_init(&tool);
    tool.name = CM_STR_LIT("get_weather");
    tool.description = CM_STR_LIT("Get current weather by city name");
    tool.parameters_json_schema = CM_STR_LIT(
        "{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},\"required\":[\"city\"]}");

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("What is the weather in Shanghai?");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m");
    req.messages = &msg;
    req.message_count = 1;
    req.tools = &tool;
    req.tool_count = 1;
    req.tool_choice.type = CM_TOOL_CHOICE_AUTO;

    cm_chat_response_t *resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
    if (rc == CM_OK && resp) {
        const cm_message_t *reply = cm_chat_response_get_message(resp);
        if (reply && reply->tool_call_count > 0) {
            for (size_t i = 0; i < reply->tool_call_count; i++) {
                printf("tool_call[%zu]: id=%.*s name=%.*s args=%.*s\n",
                       i,
                       (int)reply->tool_calls[i].id.len, reply->tool_calls[i].id.data,
                       (int)reply->tool_calls[i].name.len, reply->tool_calls[i].name.data,
                       (int)reply->tool_calls[i].arguments_json.len, reply->tool_calls[i].arguments_json.data);
            }
        } else if (reply && reply->part_count > 0 && reply->parts[0].type == CM_PART_TEXT) {
            printf("text: %.*s\n", (int)reply->parts[0].as.text.len, reply->parts[0].as.text.data);
        }
        cm_chat_response_destroy(resp);
        exit_code = EXIT_SUCCESS;
    } else {
        fprintf(stderr, "tool chat failed: %s\n", cm_status_str(rc));
    }

cleanup:
    cm_error_cleanup(&err);
    cm_client_destroy(client);
    return exit_code;
}
