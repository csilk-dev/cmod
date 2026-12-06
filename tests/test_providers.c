#include "cmod/cmod.h"
#include "cmod/cm_provider.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

/* Build a simple request with one user message + one tool */
static void
make_req(cm_chat_request_t* req, cm_message_t* msg, cm_content_part_t* part, cm_tool_t* tool)
{
    cm_message_init(msg);
    msg->role = CM_ROLE_USER;
    cm_content_part_init(part);
    part->type = CM_PART_TEXT;
    part->as.text = CM_STR_LIT("What is the weather in Paris?");
    msg->parts = part;
    msg->part_count = 1;

    cm_tool_init(tool);
    cm_tool_set_name(tool, "get_weather");
    cm_tool_set_description(tool, "Get weather for a city");
    cm_tool_set_schema(tool,
                       "{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}}}");

    cm_chat_request_init(req);
    req->model_id = CM_STR_LIT("test-model");
    req->messages = msg;
    req->message_count = 1;
    req->tools = tool;
    req->tool_count = 1;
    req->tool_choice = CM_TOOL_CHOICE_AUTO;
    req->options.has_temperature = true;
    req->options.temperature = 0.5;
}

int main(void)
{
    cm_message_t msg;
    cm_content_part_t part;
    cm_tool_t tool;
    cm_chat_request_t req;
    make_req(&req, &msg, &part, &tool);

    /* --- OpenAI body --- */
    char* body = cm_test_build_openai_body(&req);
    assert(body != NULL);
    assert(strstr(body, "\"model\":\"test-model\"") != NULL);
    assert(strstr(body, "\"role\":\"user\"") != NULL);
    assert(strstr(body, "What is the weather in Paris?") != NULL);
    assert(strstr(body, "\"stream\":false") != NULL);
    assert(strstr(body, "\"temperature\":0.5") != NULL);
    assert(strstr(body, "\"tools\":[") != NULL);
    assert(strstr(body, "\"name\":\"get_weather\"") != NULL);
    assert(strstr(body, "\"tool_choice\":\"auto\"") != NULL);
    /* JSON should be balanced */
    {
        int depth = 0;
        for (char* p = body; *p; ++p) {
            if (*p == '{')
                depth++;
            else if (*p == '}')
                depth--;
        }
        assert(depth == 0);
    }
    free(body);

    /* --- OpenAI body with stream=true --- */
    req.stream = 1;
    body = cm_test_build_openai_body(&req);
    assert(body != NULL);
    assert(strstr(body, "\"stream\":true") != NULL);
    free(body);
    req.stream = 0;

    /* --- OpenAI body with all generation options --- */
    {
        cm_str_view_t stops[2] = {CM_STR_LIT("STOP"), CM_STR_LIT("END")};
        req.options.has_top_p = true;
        req.options.top_p = 0.9;
        req.options.has_max_output_tokens = true;
        req.options.max_output_tokens = 1024;
        req.options.has_seed = true;
        req.options.seed = 42;
        req.options.stop_sequences = stops;
        req.options.stop_sequence_count = 2;
        req.response_format_json = CM_STR_LIT("{\"type\":\"json_object\"}");

        body = cm_test_build_openai_body(&req);
        assert(body != NULL);
        assert(strstr(body, "\"top_p\":0.9") != NULL);
        assert(strstr(body, "\"max_tokens\":1024") != NULL);
        assert(strstr(body, "\"seed\":42") != NULL);
        assert(strstr(body, "\"stop\":[\"STOP\",\"END\"]") != NULL);
        assert(strstr(body, "\"response_format\":{\"type\":\"json_object\"}") != NULL);
        /* brace balance */
        int depth = 0;
        for (char* q = body; *q; ++q) {
            if (*q == '{')
                depth++;
            else if (*q == '}')
                depth--;
        }
        assert(depth == 0);
        free(body);

        /* reset */
        req.options.has_top_p = false;
        req.options.has_max_output_tokens = false;
        req.options.has_seed = false;
        req.options.stop_sequences = NULL;
        req.options.stop_sequence_count = 0;
        req.response_format_json = (cm_str_view_t){0};
    }

    /* --- Anthropic body --- */
    body = cm_test_build_anthropic_body(&req, "claude-3-5-sonnet-latest");
    assert(body != NULL);
    assert(strstr(body, "\"model\":\"claude-3-5-sonnet-latest\"") != NULL);
    assert(strstr(body, "\"max_tokens\":4096") != NULL);
    assert(strstr(body, "\"role\":\"user\"") != NULL);
    assert(strstr(body, "What is the weather in Paris?") != NULL);
    assert(strstr(body, "\"stream\":false") != NULL);
    free(body);

    /* Anthropic with system message */
    {
        cm_message_t sys_msg, user_msg;
        cm_content_part_t sys_part, user_part;
        cm_message_init(&sys_msg);
        sys_msg.role = CM_ROLE_SYSTEM;
        cm_content_part_init(&sys_part);
        sys_part.type = CM_PART_TEXT;
        sys_part.as.text = CM_STR_LIT("You are helpful.");
        sys_msg.parts = &sys_part;
        sys_msg.part_count = 1;

        cm_message_init(&user_msg);
        user_msg.role = CM_ROLE_USER;
        cm_content_part_init(&user_part);
        user_part.type = CM_PART_TEXT;
        user_part.as.text = CM_STR_LIT("Hi");
        user_msg.parts = &user_part;
        user_msg.part_count = 1;

        cm_message_t msgs[2] = {sys_msg, user_msg};
        cm_chat_request_t r2 = {0};
        cm_chat_request_init(&r2);
        r2.model_id = CM_STR_LIT("claude");
        r2.messages = msgs;
        r2.message_count = 2;

        body = cm_test_build_anthropic_body(&r2, "claude-3");
        assert(body != NULL);
        assert(strstr(body, "\"system\":\"You are helpful.\"") != NULL);
        /* system message should NOT appear in messages array as role:system */
        assert(strstr(body, "\"role\":\"system\"") == NULL);
        free(body);
    }

    /* --- Gemini body --- */
    body = cm_test_build_gemini_body(&req);
    assert(body != NULL);
    assert(strstr(body, "\"contents\":[") != NULL);
    assert(strstr(body, "\"role\":\"user\"") != NULL);
    assert(strstr(body, "\"text\":\"What is the weather in Paris?\"") != NULL);
    assert(strstr(body, "\"generationConfig\":{\"temperature\":0.5}") != NULL);
    free(body);

    /* Gemini with system message */
    {
        cm_message_t sys_msg, user_msg;
        cm_content_part_t sys_part, user_part;
        cm_message_init(&sys_msg);
        sys_msg.role = CM_ROLE_SYSTEM;
        cm_content_part_init(&sys_part);
        sys_part.type = CM_PART_TEXT;
        sys_part.as.text = CM_STR_LIT("Be brief.");
        sys_msg.parts = &sys_part;
        sys_msg.part_count = 1;

        cm_message_init(&user_msg);
        user_msg.role = CM_ROLE_USER;
        cm_content_part_init(&user_part);
        user_part.type = CM_PART_TEXT;
        user_part.as.text = CM_STR_LIT("Hello");
        user_msg.parts = &user_part;
        user_msg.part_count = 1;

        cm_message_t msgs[2] = {sys_msg, user_msg};
        cm_chat_request_t r2 = {0};
        cm_chat_request_init(&r2);
        r2.model_id = CM_STR_LIT("gemini");
        r2.messages = msgs;
        r2.message_count = 2;

        body = cm_test_build_gemini_body(&r2);
        assert(body != NULL);
        assert(strstr(body, "\"systemInstruction\":{\"parts\":[{\"text\":\"Be brief.\"}]}") !=
               NULL);
        free(body);
    }

    /* --- Protocol routing in client --- */
    {
        cm_error_t err = {0};
        cm_error_init(&err, NULL);
        cm_client_config_t cfg = {0};
        cm_client_config_init(&cfg);
        cm_client_t* client = cm_client_create(&cfg, &err);
        assert(client);

        /* Register three endpoints with different protocols */
        const char* urls[] = {"http://127.0.0.1:1/openai",
                              "http://127.0.0.1:1/anthropic",
                              "http://127.0.0.1:1/gemini"};
        const cm_protocol_t protos[] = {
            CM_PROTOCOL_OPENAI_CHAT, CM_PROTOCOL_ANTHROPIC_MESSAGES, CM_PROTOCOL_GEMINI_GENERATE};
        const char* ep_ids[] = {"ep-openai", "ep-anthropic", "ep-gemini"};
        for (int i = 0; i < 3; ++i) {
            cm_endpoint_config_t ep = {0};
            cm_endpoint_config_init(&ep);
            ep.id = cm_str_from_cstr(ep_ids[i]);
            ep.base_url = cm_str_from_cstr(urls[i]);
            ep.protocol = protos[i];
            ep.api_key = CM_STR_LIT("test-key");
            if (protos[i] == CM_PROTOCOL_ANTHROPIC_MESSAGES)
                ep.api_version = CM_STR_LIT("2023-06-01");
            cm_status_t rc = cm_client_add_endpoint(client, &ep, &err);
            assert(rc == CM_OK);

            cm_model_config_t model = {0};
            cm_model_config_init(&model);
            char mid[32], rid[32];
            snprintf(mid, sizeof(mid), "model-%d", i);
            snprintf(rid, sizeof(rid), "remote-%d", i);
            model.id = cm_str_from_cstr(mid);
            model.endpoint_id = cm_str_from_cstr(ep_ids[i]);
            model.remote_model = cm_str_from_cstr(rid);
            rc = cm_client_add_model(client, &model, &err);
            assert(rc == CM_OK);
        }
        cm_client_start(client, &err);

        /* Each model should route to its protocol; unreachable host -> network error */
        for (int i = 0; i < 3; ++i) {
            char mid[32];
            snprintf(mid, sizeof(mid), "model-%d", i);
            cm_chat_request_t r = {0};
            cm_chat_request_init(&r);
            r.model_id = cm_str_from_cstr(mid);
            r.messages = &msg;
            r.message_count = 1;
            cm_chat_response_t* resp = NULL;
            cm_status_t rc = cm_chat(client, &r, NULL, &resp, &err);
            /* Should fail with network error (unreachable), not INVALID_ARG */
            assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT || rc == CM_ERR_HTTP);
        }

        cm_client_destroy(client);
        cm_error_cleanup(&err);
    }

    cm_tool_cleanup(&tool);

    printf("test_providers passed.\n");
    return 0;
}
