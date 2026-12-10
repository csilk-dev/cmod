/* 单独测试：工具调用 + 嵌入 */
#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t noop_cred(void *ud, cm_str_view_t ep, char *b, size_t c, size_t *n) {
    (void)ud; (void)ep; (void)b; (void)c; (void)n; return CM_OK;
}

int main(void) {
    cm_error_t err;
    cm_error_init(&err, NULL);

    /* --- 测试 3: 工具调用 --- */
    printf("=== Test 3: 工具/函数调用 (qwen4) ===\n");
    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) { fprintf(stderr, "client_create 失败\n"); return 1; }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-local");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_cred;
    ep.request_timeout_ms = 600000;

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("default");
    model.endpoint_id = CM_STR_LIT("ollama-local");
    model.remote_model = CM_STR_LIT("qwen4");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_TOOL_CALL;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_TOOL_CALL;

    cm_client_add_endpoint(client, &ep, &err);
    cm_client_add_model(client, &model, &err);
    if (cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "start 失败: %s\n", cm_status_str(err.code));
        return 1;
    }

    cm_tool_t tool;
    cm_tool_init(&tool);
    tool.name = CM_STR_LIT("get_weather");
    tool.description = CM_STR_LIT("查询指定城市的当前天气");
    tool.parameters_json_schema = CM_STR_LIT(
        "{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},\"required\":[\"city\"]}");

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("上海今天天气怎么样？");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("default");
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
                printf("  tool_call[%zu]: id=%.*s name=%.*s args=%.*s\n",
                       i, (int)reply->tool_calls[i].id.len, reply->tool_calls[i].id.data,
                       (int)reply->tool_calls[i].name.len, reply->tool_calls[i].name.data,
                       (int)reply->tool_calls[i].arguments_json.len, reply->tool_calls[i].arguments_json.data);
            }
        } else if (reply) {
            for (size_t i = 0; i < reply->part_count; i++) {
                if (reply->parts[i].type == CM_PART_TEXT) {
                    printf("  文本回复: %.*s\n", (int)reply->parts[i].as.text.len, reply->parts[i].as.text.data);
                }
            }
        }
        cm_chat_response_destroy(resp);
    } else {
        fprintf(stderr, "  tool chat 失败: %s (%.*s)\n", cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);

    /* --- 测试 4: 嵌入 --- */
    printf("\n=== Test 4: 嵌入向量 (nomic-embed-text) ===\n");
    cm_error_init(&err, NULL);
    client = cm_client_create(NULL, &err);
    if (!client) { fprintf(stderr, "client_create 失败\n"); return 1; }

    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-embed");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_cred;

    cm_model_config_init(&model);
    model.id = CM_STR_LIT("embed");
    model.endpoint_id = CM_STR_LIT("ollama-embed");
    model.remote_model = CM_STR_LIT("nomic-embed-text");
    model.capabilities.known = CM_CAP_EMBEDDING;
    model.capabilities.supported = CM_CAP_EMBEDDING;

    cm_client_add_endpoint(client, &ep, &err);
    cm_client_add_model(client, &model, &err);
    if (cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "start 失败: %s\n", cm_status_str(err.code));
        return 1;
    }

    const char *inputs[] = { "cmodel SDK C23", "ollama embedding test" };
    cm_embedding_request_t req2;
    cm_embedding_request_init(&req2);
    req2.model_id = CM_STR_LIT("embed");
    req2.inputs = inputs;
    req2.input_count = 2;

    cm_embedding_response_t *resp2 = NULL;
    rc = cm_embeddings(client, &req2, NULL, &resp2, &err);
    if (rc == CM_OK && resp2) {
        printf("  嵌入数量: %zu, 维度: %zu\n",
               cm_embedding_response_get_count(resp2),
               cm_embedding_response_get_dimension(resp2));
        const double *v0 = cm_embedding_response_get_vector(resp2, 0);
        if (v0) {
            size_t dim = cm_embedding_response_get_dimension(resp2);
            printf("  向量[0] 前5个分量: ");
            for (size_t i = 0; i < 5 && i < dim; i++) printf("%.4f ", v0[i]);
            printf("\n");
        }
        cm_embedding_response_destroy(resp2);
    } else {
        fprintf(stderr, "  embedding 失败: %s (%.*s)\n", cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
    printf("\n测试 3、4 完成\n");
    return 0;
}
