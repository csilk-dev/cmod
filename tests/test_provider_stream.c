/**
 * @file test_provider_stream.c
 * @brief Tests for Anthropic and Gemini streaming SSE handlers,
 *        fed with payloads matching the official API docs.
 */

#include "cmod/cmod.h"
#include "cmod/cm_provider.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

typedef struct {
    int text_events;
    char text[8192];
    int finish_events;
    cm_finish_reason_t finish_reason;
    int usage_events;
    uint64_t prompt_tokens, completion_tokens, total_tokens;
    int tool_ready;
    char tool_name[256];
    char tool_args[4096];
    int error_events;
    char error_msg[512];
    int thinking_events;
} stream_acc_t;

static cm_stream_action_t acc_cb(const cm_event_t* ev, void* ud)
{
    stream_acc_t* a = (stream_acc_t*)ud;
    switch (ev->type) {
    case CM_EVENT_TEXT_DELTA:
        a->text_events++;
        if (ev->as.text.len > 0) {
            size_t off = strlen(a->text);
            size_t n = ev->as.text.len;
            if (off + n >= sizeof(a->text))
                n = sizeof(a->text) - 1 - off;
            memcpy(a->text + off, ev->as.text.data, n);
            a->text[off + n] = '\0';
        }
        break;
    case CM_EVENT_THINKING_DELTA:
        a->thinking_events++;
        break;
    case CM_EVENT_FINISH:
        a->finish_events++;
        a->finish_reason = ev->as.finish.reason;
        break;
    case CM_EVENT_USAGE:
        a->usage_events++;
        a->prompt_tokens += ev->as.usage.prompt_tokens;
        a->completion_tokens += ev->as.usage.completion_tokens;
        a->total_tokens += ev->as.usage.total_tokens;
        break;
    case CM_EVENT_TOOL_CALL_READY:
        a->tool_ready++;
        if (ev->as.tool_call.function_name.len > 0) {
            size_t n = ev->as.tool_call.function_name.len;
            if (n >= sizeof(a->tool_name))
                n = sizeof(a->tool_name) - 1;
            memcpy(a->tool_name, ev->as.tool_call.function_name.data, n);
            a->tool_name[n] = '\0';
        }
        if (ev->as.tool_call.arguments_json.len > 0) {
            size_t n = ev->as.tool_call.arguments_json.len;
            if (n >= sizeof(a->tool_args))
                n = sizeof(a->tool_args) - 1;
            memcpy(a->tool_args, ev->as.tool_call.arguments_json.data, n);
            a->tool_args[n] = '\0';
        }
        break;
    case CM_EVENT_ERROR:
        a->error_events++;
        if (ev->as.error.message.len > 0) {
            size_t n = ev->as.error.message.len;
            if (n >= sizeof(a->error_msg))
                n = sizeof(a->error_msg) - 1;
            memcpy(a->error_msg, ev->as.error.message.data, n);
            a->error_msg[n] = '\0';
        }
        break;
    default:
        break;
    }
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    /* ========== Anthropic official stream events ==========
     * Frames exactly as in docs.anthropic.com/en/api/messages-streaming */
    {
        stream_acc_t a = {0};
        const char* sse =
            "event: message_start\n"
            "data: "
            "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\",\"usage\":{\"input_"
            "tokens\":25,\"output_tokens\":1}}}\n"
            "\n"
            "event: content_block_start\n"
            "data: "
            "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\","
            "\"text\":\"\"}}\n"
            "\n"
            "event: content_block_delta\n"
            "data: "
            "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
            "\"text\":\"Hello\"}}\n"
            "\n"
            "event: content_block_delta\n"
            "data: "
            "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
            "\"text\":\" world\"}}\n"
            "\n"
            "event: content_block_delta\n"
            "data: "
            "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"thinking_delta\","
            "\"thinking\":\"hmm\"}}\n"
            "\n"
            "event: content_block_start\n"
            "data: "
            "{\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_"
            "use\",\"id\":\"toolu_01\",\"name\":\"get_weather\",\"input\":{}}}\n"
            "\n"
            "event: content_block_delta\n"
            "data: "
            "{\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_"
            "delta\",\"partial_json\":\"{\\\"city\\\":\"\"}}\n"
            "\n"
            "event: content_block_delta\n"
            "data: "
            "{\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_"
            "delta\",\"partial_json\":\"Paris\\\"}\"}}\n"
            "\n"
            "event: content_block_stop\n"
            "data: {\"type\":\"content_block_stop\",\"index\":2}\n"
            "\n"
            "event: message_delta\n"
            "data: "
            "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\",\"stop_sequence\":"
            "null},\"usage\":{\"output_tokens\":45}}\n"
            "\n"
            "event: message_stop\n"
            "data: {\"type\":\"message_stop\"}\n"
            "\n";
        int rc = cm_test_anthropic_sse_stream(sse, acc_cb, &a);
        assert(rc == (int)strlen(sse));

        /* message_start -> USAGE(input_tokens), message_delta -> USAGE(output_tokens) */
        assert(a.usage_events == 2);
        assert(a.prompt_tokens == 25);
        assert(a.text_events == 2);
        assert(strcmp(a.text, "Hello world") == 0);
        assert(a.thinking_events == 1);
        assert(a.finish_events == 1);
        assert(a.finish_reason == CM_FINISH_TOOL_CALLS);
        assert(a.completion_tokens == 45);
        assert(a.tool_ready == 1);
        assert(strcmp(a.tool_name, "get_weather") == 0);
        assert(strstr(a.tool_args, "Paris") != NULL);

        /* error event */
        stream_acc_t e = {0};
        const char* err_sse = "event: error\n"
                              "data: "
                              "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
                              "\"message\":\"Overloaded\"}}\n"
                              "\n";
        cm_test_anthropic_sse_stream(err_sse, acc_cb, &e);
        assert(e.error_events == 1);
        assert(strcmp(e.error_msg, "Overloaded") == 0);
    }

    /* ========== Gemini official stream chunks (alt=sse) ========== */
    {
        stream_acc_t a = {0};
        const char* sse =
            "data: "
            "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Hello\"}]},"
            "\"index\":0}]}\n"
            "\n"
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\" from "
            "Gemini\"}]},\"index\":0}]}\n"
            "\n"
            "data: "
            "{\"candidates\":[{\"content\":{\"parts\":[{\"functionCall\":{\"name\":\"get_weather\","
            "\"args\":{\"city\":\"Paris\"}}}]},\"index\":0}]}\n"
            "\n"
            "data: "
            "{\"candidates\":[{\"content\":{\"parts\":[]},\"finishReason\":\"STOP\",\"index\":0}],"
            "\"usageMetadata\":{\"promptTokenCount\":9,\"candidatesTokenCount\":5,"
            "\"totalTokenCount\":14}}\n"
            "\n";
        int rc = cm_test_gemini_sse_stream(sse, acc_cb, &a);
        assert(rc == (int)strlen(sse));

        assert(a.text_events == 2);
        assert(strcmp(a.text, "Hello from Gemini") == 0);
        assert(a.finish_events == 1);
        assert(a.finish_reason == CM_FINISH_STOP);
        assert(a.usage_events == 1);
        assert(a.prompt_tokens == 9);
        assert(a.completion_tokens == 5);
        assert(a.total_tokens == 14);
        assert(a.tool_ready == 1);
        assert(strcmp(a.tool_name, "get_weather") == 0);

        /* error chunk */
        stream_acc_t e = {0};
        const char* err_sse = "data: {\"error\":{\"code\":400,\"message\":\"Invalid "
                              "model\",\"status\":\"INVALID_ARGUMENT\"}}\n"
                              "\n";
        cm_test_gemini_sse_stream(err_sse, acc_cb, &e);
        assert(e.error_events == 1);
        assert(strcmp(e.error_msg, "Invalid model") == 0);
    }

    printf("test_provider_stream passed.\n");
    return 0;
}
