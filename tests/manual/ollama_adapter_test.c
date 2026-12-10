/* ========================================================================
 * Ollama Native 适配层综合测试程序
 *
 * 测试本地 ollama 部署的模型与 cmodel SDK Ollama 适配层的集成：
 *  1. 同步非流式聊天 (CM_OP_CHAT, stream=false)
 *  2. 流式聊天 (CM_OP_CHAT, stream=true, NDJSON)
 *  3. 工具/函数调用 (CM_CAP_TOOL_CALL)
 *  4. 嵌入向量 (CM_OP_EMBEDDING, /api/embed)
 *
 * 前提：本地 ollama 服务运行在 http://localhost:11434
 *       且已拉取 qwen4:latest 与 nomic-embed-text:latest 模型
 * ======================================================================== */

#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 本地 ollama 部署通常不需要凭据；返回 CM_OK 但不填充任何 secret，
 * 使适配层省略 Authorization: Bearer 头，符合本地无认证场景。 */
static cm_status_t noop_credential_provider(void *userdata,
                                            cm_str_view_t endpoint_id,
                                            char *out_buf, size_t buf_cap,
                                            size_t *out_len) {
    (void)userdata; (void)endpoint_id; (void)out_buf; (void)buf_cap; (void)out_len;
    return CM_OK;
}

static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
        g_failures++; \
    } else { \
        printf("  [ ok ] %s\n", msg); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* 1. 同步非流式聊天测试                                              */
/* ------------------------------------------------------------------ */
static void test_sync_chat(void) {
    printf("\n=== Test 1: 同步非流式聊天 (qwen4) ===\n");

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_t *client = cm_client_create(NULL, &err);
    CHECK(client != NULL, "client_create 成功");

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-local");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_credential_provider;
    ep.request_timeout_ms = 600000;  /* 10分钟：qwen4 56B 推理较慢 */

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("default");
    model.endpoint_id = CM_STR_LIT("ollama-local");
    model.remote_model = CM_STR_LIT("qwen4");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_REASONING;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_REASONING;

    CHECK(cm_client_add_endpoint(client, &ep, &err) == CM_OK, "add_endpoint 成功");
    CHECK(cm_client_add_model(client, &model, &err) == CM_OK, "add_model 成功");
    CHECK(cm_client_start(client, &err) == CM_OK, "client_start 成功");

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("用一句话介绍你自己，不超过20个中文字。");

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
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
    CHECK(rc == CM_OK && resp != NULL, "cm_chat 返回 CM_OK 且有响应");

    if (resp) {
        const cm_message_t *reply = cm_chat_response_get_message(resp);
        CHECK(reply != NULL, "获取回复消息成功");
        if (reply) {
            bool has_text = false;
            for (size_t i = 0; i < reply->part_count; i++) {
                if (reply->parts[i].type == CM_PART_TEXT) {
                    printf("      回复文本: %.*s\n",
                           (int)reply->parts[i].as.text.len,
                           reply->parts[i].as.text.data);
                    has_text = true;
                }
                if (reply->parts[i].type == CM_PART_THINKING) {
                    printf("      推理块: %.*s\n",
                           (int)reply->parts[i].as.thinking.text.len,
                           reply->parts[i].as.thinking.text.data);
                }
            }
            CHECK(has_text, "回复中包含文本内容");
        }

        const cm_usage_t *u = cm_chat_response_get_usage(resp);
        if (u && u->available) {
            printf("      Token: in=%llu out=%llu total=%llu\n",
                   (unsigned long long)u->input_tokens,
                   (unsigned long long)u->output_tokens,
                   (unsigned long long)u->total_tokens);
        }

        const char *finish = cm_chat_response_get_finish_reason ? NULL : NULL;
        (void)finish;
        cm_chat_response_destroy(resp);
    } else {
        fprintf(stderr, "      chat 失败: %s (%.*s)\n",
                cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
}

/* ------------------------------------------------------------------ */
/* 2. 流式聊天测试 (NDJSON)                                           */
/* ------------------------------------------------------------------ */
static cm_stream_action_t stream_event_cb(const cm_event_t *ev, void *userdata) {
    (void)userdata;
    switch (ev->type) {
        case CM_EVENT_TEXT_DELTA:
            fwrite(ev->as.text.data, 1, ev->as.text.len, stdout);
            fflush(stdout);
            break;
        case CM_EVENT_THINKING_DELTA:
            printf("\033[2m%.*s\033[0m", (int)ev->as.text.len, ev->as.text.data);
            fflush(stdout);
            break;
        case CM_EVENT_USAGE:
            if (ev->as.usage.available) {
                printf("\n      [usage] in=%llu out=%llu total=%llu\n",
                       (unsigned long long)ev->as.usage.input_tokens,
                       (unsigned long long)ev->as.usage.output_tokens,
                       (unsigned long long)ev->as.usage.total_tokens);
            }
            break;
        case CM_EVENT_FINISH:
            printf("\n      [finish] reason=%d\n", (int)ev->as.finish_reason);
            break;
        case CM_EVENT_TOOL_CALL_START:
            printf("\n      [tool.start] id=%.*s name=%.*s\n",
                   (int)ev->as.tool_call.id.len, ev->as.tool_call.id.data,
                   (int)ev->as.tool_call.name.len, ev->as.tool_call.name.data);
            break;
        case CM_EVENT_TOOL_CALL_READY:
            printf("      [tool.ready] id=%.*s args=%.*s\n",
                   (int)ev->as.tool_call.id.len, ev->as.tool_call.id.data,
                   (int)ev->as.tool_call.arguments_json.len,
                   ev->as.tool_call.arguments_json.data);
            break;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

static void test_stream_chat(void) {
    printf("\n=== Test 2: 流式聊天 NDJSON (qwen4) ===\n");

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_t *client = cm_client_create(NULL, &err);
    CHECK(client != NULL, "client_create 成功");

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-local");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_credential_provider;

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("default");
    model.endpoint_id = CM_STR_LIT("ollama-local");
    model.remote_model = CM_STR_LIT("qwen4");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_REASONING;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_REASONING;

    cm_client_add_endpoint(client, &ep, &err);
    cm_client_add_model(client, &model, &err);
    CHECK(cm_client_start(client, &err) == CM_OK, "client_start 成功");

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("从1数到5，每个数字单独一行。");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("default");
    req.messages = &msg;
    req.message_count = 1;

    printf("      流式输出: ");
    cm_status_t rc = cm_chat_stream(client, &req, NULL, stream_event_cb, NULL, &err);
    CHECK(rc == CM_OK, "cm_chat_stream 返回 CM_OK");
    if (rc != CM_OK) {
        fprintf(stderr, "      stream 失败: %s (%.*s)\n",
                cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
}

/* ------------------------------------------------------------------ */
/* 3. 工具调用测试                                                    */
/* ------------------------------------------------------------------ */
static void test_tool_calling(void) {
    printf("\n=== Test 3: 工具/函数调用 (qwen4) ===\n");

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_t *client = cm_client_create(NULL, &err);
    CHECK(client != NULL, "client_create 成功");

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-local");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_credential_provider;

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("default");
    model.endpoint_id = CM_STR_LIT("ollama-local");
    model.remote_model = CM_STR_LIT("qwen4");
    model.capabilities.known = CM_CAP_CHAT | CM_CAP_TOOL_CALL;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_TOOL_CALL;

    cm_client_add_endpoint(client, &ep, &err);
    cm_client_add_model(client, &model, &err);
    CHECK(cm_client_start(client, &err) == CM_OK, "client_start 成功");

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
    CHECK(rc == CM_OK && resp != NULL, "cm_chat (tool) 返回 CM_OK");

    if (resp) {
        const cm_message_t *reply = cm_chat_response_get_message(resp);
        if (reply && reply->tool_call_count > 0) {
            for (size_t i = 0; i < reply->tool_call_count; i++) {
                printf("      tool_call[%zu]: id=%.*s name=%.*s args=%.*s\n",
                       i,
                       (int)reply->tool_calls[i].id.len, reply->tool_calls[i].id.data,
                       (int)reply->tool_calls[i].name.len, reply->tool_calls[i].name.data,
                       (int)reply->tool_calls[i].arguments_json.len,
                       reply->tool_calls[i].arguments_json.data);
            }
        } else if (reply && reply->part_count > 0 &&
                   reply->parts[0].type == CM_PART_TEXT) {
            printf("      模型未调用工具，返回文本: %.*s\n",
                   (int)reply->parts[0].as.text.len,
                   reply->parts[0].as.text.data);
        }
        cm_chat_response_destroy(resp);
    } else {
        fprintf(stderr, "      tool chat 失败: %s (%.*s)\n",
                cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
}

/* ------------------------------------------------------------------ */
/* 4. 嵌入向量测试 (/api/embed)                                       */
/* ------------------------------------------------------------------ */
static void test_embedding(void) {
    printf("\n=== Test 4: 嵌入向量 (nomic-embed-text) ===\n");

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_t *client = cm_client_create(NULL, &err);
    CHECK(client != NULL, "client_create 成功");

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-embed");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_credential_provider;

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("embed");
    model.endpoint_id = CM_STR_LIT("ollama-embed");
    model.remote_model = CM_STR_LIT("nomic-embed-text");
    model.capabilities.known = CM_CAP_EMBEDDING;
    model.capabilities.supported = CM_CAP_EMBEDDING;

    cm_client_add_endpoint(client, &ep, &err);
    cm_client_add_model(client, &model, &err);
    CHECK(cm_client_start(client, &err) == CM_OK, "client_start 成功");

    const char *inputs[] = { "cmodel SDK C23", "ollama embedding test" };
    cm_embedding_request_t req;
    cm_embedding_request_init(&req);
    req.model_id = CM_STR_LIT("embed");
    req.inputs = inputs;
    req.input_count = 2;

    cm_embedding_response_t *resp = NULL;
    cm_status_t rc = cm_embeddings(client, &req, NULL, &resp, &err);
    CHECK(rc == CM_OK && resp != NULL, "cm_embeddings 返回 CM_OK");

    if (resp) {
        printf("      嵌入数量: %zu, 维度: %zu\n",
               cm_embedding_response_get_count(resp),
               cm_embedding_response_get_dimension(resp));
        const double *v0 = cm_embedding_response_get_vector(resp, 0);
        if (v0) {
            printf("      向量[0] 前5个分量: ");
            for (size_t i = 0; i < 5 && i < cm_embedding_response_get_dimension(resp); i++) {
                printf("%.4f ", v0[i]);
            }
            printf("\n");
        }
        cm_embedding_response_destroy(resp);
    } else {
        fprintf(stderr, "      embedding 失败: %s (%.*s)\n",
                cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */
int main(void) {
    printf("cmodel Ollama 适配层集成测试\n");
    printf("目标端点: http://localhost:11434\n");
    printf("模型: qwen4 (聊天/工具/思考), nomic-embed-text (嵌入)\n");

    test_sync_chat();
    test_stream_chat();
    test_tool_calling();
    test_embedding();

    printf("\n========================================\n");
    if (g_failures == 0) {
        printf("所有测试通过 ✓\n");
        return EXIT_SUCCESS;
    } else {
        printf("共 %d 个测试失败 ✗\n", g_failures);
        return EXIT_FAILURE;
    }
}
