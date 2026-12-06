/**
 * @file examples/tool_loop.c
 * @brief Agentic tool-calling loop: send a chat request with tools, execute
 *        any returned tool calls locally, append the results as tool
 *        messages, and repeat until the model stops calling tools.
 *
 * Demonstrates the standard pattern for function calling with cmod:
 *   1. register tools (name + JSON schema) on the request
 *   2. cm_chat() -> response with finish_reason == CM_FINISH_TOOL_CALLS
 *   3. run each tool locally, build CM_ROLE_TOOL messages
 *   4. resubmit with the conversation so far; loop (bounded)
 *
 * Run (real API):
 *   CMOD_BASE_URL=https://api.openai.com/v1 CMOD_API_KEY=sk-... \
 *   CMOD_MODEL=gpt-4o ./build/examples/tool_loop
 *
 * Run against the test mock server (tests/mock_server.py) — the mock always
 * returns a get_weather tool call on the first turn:
 *   python3 tests/mock_server.py 18080 &
 *   CMOD_BASE_URL=http://127.0.0.1:18080 CMOD_API_KEY=dummy CMOD_MODEL=mock \
 *     ./build/examples/tool_loop
 */

#include <cmod/cmod.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TURNS 8
#define MAX_MSGS 32

/* A tiny local "tool": get_weather(city) -> fake JSON result */
static char* exec_get_weather(const char* args_json, char* out, size_t out_sz)
{
    /* Real code would parse args_json (yyjson) and call an API.
     * Here we just echo a canned answer. */
    (void)args_json;
    snprintf(out, out_sz, "{\"city\":\"Paris\",\"temp_c\":18,\"condition\":\"sunny\"}");
    return out;
}

static void print_text(const cm_chat_response_t* r)
{
    for (size_t i = 0; i < r->choices_count; ++i)
        for (size_t j = 0; j < r->choices[i].part_count; ++j)
            if (r->choices[i].parts[j].type == CM_PART_TEXT)
                printf("assistant: %.*s\n",
                       (int)r->choices[i].parts[j].as.text.len,
                       r->choices[i].parts[j].as.text.data);
}

int main(void)
{
    const char* base_url = getenv("CMOD_BASE_URL");
    const char* api_key = getenv("CMOD_API_KEY");
    const char* model = getenv("CMOD_MODEL");
    if (!base_url)
        base_url = "https://api.openai.com/v1";
    if (!api_key)
        api_key = "";
    if (!model)
        model = "gpt-4o";

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    if (!client) {
        fprintf(stderr,
                "create: %.*s\n",
                (int)err.message.len,
                err.message.data ? err.message.data : "");
        return 1;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = cm_str_from_cstr(base_url);
    ep.api_key = cm_str_from_cstr(api_key);
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK) {
        fprintf(stderr, "add_endpoint failed\n");
        return 1;
    }

    cm_model_config_t mc;
    cm_model_config_init(&mc);
    mc.id = CM_STR_LIT("m");
    mc.endpoint_id = CM_STR_LIT("ep");
    mc.remote_model = cm_str_from_cstr(model);
    if (cm_client_add_model(client, &mc, &err) != CM_OK) {
        fprintf(stderr, "add_model failed\n");
        return 1;
    }

    /* Tool definition (JSON schema for the arguments) */
    static cm_tool_t tools[1];
    cm_tool_init(&tools[0]);
    tools[0].name = CM_STR_LIT("get_weather");
    tools[0].description = CM_STR_LIT("Get current weather for a city");
    tools[0].parameters_json_schema =
        CM_STR_LIT("{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},"
                   "\"required\":[\"city\"]}");

    /* Conversation state */
    static cm_message_t msgs[MAX_MSGS];
    static cm_content_part_t parts[MAX_MSGS];
    static char tool_results[MAX_MSGS][256];                  /* backing store for tool results */
    static cm_tool_call_ref_t tool_call_copies[MAX_MSGS * 4]; /* deep copies */
    static char tool_call_strings[MAX_MSGS * 4][3][128];      /* id/name/args storage */
    size_t nmsgs = 0;

    cm_message_init(&msgs[nmsgs]);
    cm_content_part_init(&parts[nmsgs]);
    parts[nmsgs].type = CM_PART_TEXT;
    parts[nmsgs].as.text = CM_STR_LIT("What's the weather in Paris?");
    msgs[nmsgs].role = CM_ROLE_USER;
    msgs[nmsgs].parts = &parts[nmsgs];
    msgs[nmsgs].part_count = 1;
    nmsgs++;

    for (int turn = 0; turn < MAX_TURNS; ++turn) {
        cm_chat_request_t req;
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("m");
        req.messages = msgs;
        req.message_count = nmsgs;
        req.tools = tools;
        req.tool_count = 1;
        req.tool_choice = CM_TOOL_CHOICE_AUTO;

        cm_chat_response_t* resp = NULL;
        cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
        if (rc != CM_OK) {
            fprintf(stderr,
                    "turn %d: cm_chat failed: %s (http=%ld)\n",
                    turn,
                    cm_strerror(rc),
                    err.http_status);
            if (err.message.data)
                fprintf(stderr,
                        "  provider: %.*s (code=%.*s, req=%.*s)\n",
                        (int)err.message.len,
                        err.message.data,
                        (int)err.provider_code.len,
                        err.provider_code.data ? err.provider_code.data : "",
                        (int)err.request_id.len,
                        err.request_id.data ? err.request_id.data : "");
            return 1;
        }

        const cm_message_t* asst = &resp->choices[0];
        printf("turn %d: finish_reason=%d tool_calls=%zu\n",
               turn,
               resp->finish_reason,
               asst->tool_call_count);
        print_text(resp);

        if (resp->finish_reason != CM_FINISH_TOOL_CALLS || asst->tool_call_count == 0) {
            cm_chat_response_destroy(resp);
            break; /* model is done */
        }

        /* Append the assistant message to the history. The response owns its
         * tool_calls strings, so deep-copy them before destroying resp. */
        if (nmsgs < MAX_MSGS) {
            cm_message_init(&msgs[nmsgs]);
            msgs[nmsgs].role = CM_ROLE_ASSISTANT;
            msgs[nmsgs].part_count = 0; /* text parts already printed */
            msgs[nmsgs].tool_call_count = asst->tool_call_count;
            if (asst->tool_call_count > 0) {
                size_t base = nmsgs * 4;
                msgs[nmsgs].tool_calls = &tool_call_copies[base];
                for (size_t j = 0; j < asst->tool_call_count; ++j) {
                    cm_tool_call_ref_t* dst = &tool_call_copies[base + j];
                    const cm_tool_call_ref_t* src = &asst->tool_calls[j];
                    dst->struct_size = sizeof(*dst);
                    dst->type = CM_STR_LIT("function");
                    snprintf(tool_call_strings[base + j][0],
                             128,
                             "%.*s",
                             (int)src->id.len,
                             src->id.data);
                    snprintf(tool_call_strings[base + j][1],
                             128,
                             "%.*s",
                             (int)src->function_name.len,
                             src->function_name.data);
                    snprintf(tool_call_strings[base + j][2],
                             128,
                             "%.*s",
                             (int)src->arguments_json.len,
                             src->arguments_json.data);
                    dst->id = cm_str_from_cstr(tool_call_strings[base + j][0]);
                    dst->function_name = cm_str_from_cstr(tool_call_strings[base + j][1]);
                    dst->arguments_json = cm_str_from_cstr(tool_call_strings[base + j][2]);
                }
            }
            nmsgs++;
        }

        /* Execute each tool call and append a tool result message */
        for (size_t t = 0; t < asst->tool_call_count && nmsgs < MAX_MSGS; ++t) {
            /* use the deep-copied tool call (resp is destroyed after this turn) */
            const cm_tool_call_ref_t* tc = &tool_call_copies[(nmsgs - 1) * 4 + t];
            char* result = tool_results[nmsgs]; /* stable storage per message slot */
            printf("tool_call: %.*s(%.*s)\n",
                   (int)tc->function_name.len,
                   tc->function_name.data,
                   (int)tc->arguments_json.len,
                   tc->arguments_json.data);
            if (tc->function_name.len == strlen("get_weather") &&
                strncmp(tc->function_name.data, "get_weather", tc->function_name.len) == 0) {
                exec_get_weather(tc->arguments_json.data, result, sizeof(result));
            } else {
                snprintf(result, sizeof(result), "{\"error\":\"unknown tool\"}");
            }
            printf("tool_result: %s\n", result);

            cm_content_part_init(&parts[nmsgs]);
            parts[nmsgs].type = CM_PART_TEXT;
            parts[nmsgs].as.text = cm_str_from_cstr(result); /* backed by tool_results[] */
            cm_message_init(&msgs[nmsgs]);
            msgs[nmsgs].role = CM_ROLE_TOOL;
            msgs[nmsgs].tool_call_id = tc->id;
            msgs[nmsgs].parts = &parts[nmsgs];
            msgs[nmsgs].part_count = 1;
            nmsgs++;
            /* cm_str_view_t does not copy — tool_results[] keeps the string
             * alive for the lifetime of the conversation here. */
        }

        cm_chat_response_destroy(resp);
    }

    cm_client_destroy(client);
    cm_error_cleanup(&err);
    printf("done\n");
    return 0;
}
