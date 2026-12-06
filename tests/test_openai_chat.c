#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_provider.h"
#include "cmod/cm_transport.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

int main(void)
{
    /* --- Build a chat request compatible with OpenAI adapter --- */
    cm_str_view_t model = CM_STR_LIT("gpt-4o-mini");
    assert(model.len == 11);

    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;

    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("Hello, OpenAI adapter!");

    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = model;
    req.messages = &msg;
    req.message_count = 1;
    req.stream = 0;

    assert(req.model_id.len == 11);
    assert(req.message_count == 1);
    assert(req.messages[0].role == CM_ROLE_USER);
    assert(req.messages[0].part_count == 1);
    assert(req.messages[0].parts[0].type == CM_PART_TEXT);

    /* --- Tool definition --- */
    cm_tool_t tool = {0};
    cm_tool_init(&tool);
    tool.name = CM_STR_LIT("get_weather");
    tool.description = CM_STR_LIT("Get current weather for a city");
    tool.parameters_json_schema =
        CM_STR_LIT("{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}}}");
    tool.strict = false;

    assert(tool.struct_size == sizeof(cm_tool_t));
    assert(tool.name.len == 11);
    assert(tool.strict == false);

    /* --- Tool choice --- */
    req.tools = &tool;
    req.tool_count = 1;
    req.tool_choice = CM_TOOL_CHOICE_AUTO;

    assert(req.tool_count == 1);
    assert(req.tool_choice == CM_TOOL_CHOICE_AUTO);

    /* --- openai_http_chat is declared and linkable --- */
    /* We do not call it here since it requires network access.
     * Just verify the symbol compiles and the function pointer type is sane. */
    int (*chat_fn)(cm_http_client_t*,
                   const char*,
                   const char*,
                   const cm_chat_request_t*,
                   const char*,
                   cm_chat_response_t**,
                   cm_error_t*) = openai_http_chat;
    (void)chat_fn;

    /* --- cm_http_client lifecycle --- */
    cm_http_client_t* http = cm_http_client_create();
    assert(http != NULL);

    cm_http_response_t resp = {0};
    const char* hdrs[] = {"Authorization: Bearer test", NULL};
    int rc = cm_http_post(http,
                          CM_STR_LIT("https://api.openai.com/v1/chat/completions"),
                          CM_STR_LIT("application/json"),
                          CM_STR_LIT("{\"model\":\"gpt-4o-mini\",\"messages\":[]}"),
                          hdrs,
                          1,
                          &resp,
                          5000);
    /* Expect network failure (no connectivity in test env), not a crash */
    (void)rc;

    cm_http_response_free(&resp);
    cm_http_client_destroy(http);

    /* --- Body builder: full official surface --- */
    {
        /* multi-part content (text + image_url) -> content parts array */
        cm_content_part_t parts[2];
        cm_content_part_init(&parts[0]);
        parts[0].type = CM_PART_TEXT;
        parts[0].as.text = CM_STR_LIT("describe this");
        cm_content_part_init(&parts[1]);
        parts[1].type = CM_PART_IMAGE_URL;
        parts[1].as.image_url.url = CM_STR_LIT("https://example.com/cat.png");
        parts[1].as.image_url.detail = CM_STR_LIT("high");

        cm_message_t m2;
        cm_message_init(&m2);
        m2.role = CM_ROLE_USER;
        m2.parts = parts;
        m2.part_count = 2;

        /* assistant message with tool_calls + tool result message */
        cm_tool_call_ref_t tc = {0};
        tc.struct_size = sizeof(tc);
        tc.id = CM_STR_LIT("call_1");
        static const char fn[] = "function";
        tc.type.data = fn;
        tc.type.len = 8;
        tc.function_name = CM_STR_LIT("get_weather");
        tc.arguments_json = CM_STR_LIT("{\"city\":\"Paris\"}");

        cm_message_t m3;
        cm_message_init(&m3);
        m3.role = CM_ROLE_ASSISTANT;
        m3.tool_calls = &tc;
        m3.tool_call_count = 1;

        cm_message_t m4;
        cm_message_init(&m4);
        m4.role = CM_ROLE_TOOL;
        m4.tool_call_id = CM_STR_LIT("call_1");
        cm_content_part_t tp;
        cm_content_part_init(&tp);
        tp.type = CM_PART_TEXT;
        tp.as.text = CM_STR_LIT("sunny, 22C");
        m4.parts = &tp;
        m4.part_count = 1;

        cm_message_t msgs[3] = {m2, m3, m4};

        cm_tool_t tool;
        cm_tool_init(&tool);
        tool.name = CM_STR_LIT("get_weather");
        tool.description = CM_STR_LIT("Get weather");
        tool.parameters_json_schema = CM_STR_LIT("{\"type\":\"object\"}");
        tool.strict = true;

        cm_chat_request_t r2;
        cm_chat_request_init(&r2);
        r2.model_id = CM_STR_LIT("gpt-4o");
        r2.messages = msgs;
        r2.message_count = 3;
        r2.tools = &tool;
        r2.tool_count = 1;
        r2.tool_choice = CM_TOOL_CHOICE_NAMED;
        r2.tool_choice_name = CM_STR_LIT("get_weather");
        r2.options.has_temperature = true;
        r2.options.temperature = 0.7;
        r2.options.has_top_p = true;
        r2.options.top_p = 0.9;
        r2.options.has_max_output_tokens = true;
        r2.options.max_output_tokens = 512;
        r2.options.has_frequency_penalty = true;
        r2.options.frequency_penalty = 0.5;
        r2.options.has_presence_penalty = true;
        r2.options.presence_penalty = -0.5;
        r2.options.has_seed = true;
        r2.options.seed = 42;
        cm_str_view_t stops[2] = {CM_STR_LIT("END"), CM_STR_LIT("STOP")};
        r2.options.stop_sequences = stops;
        r2.options.stop_sequence_count = 2;
        r2.response_format_json = CM_STR_LIT("{\"type\":\"json_object\"}");
        r2.stream = 1;

        char* body = cm_test_build_openai_body(&r2);
        assert(body != NULL);
        /* content parts array with image_url */
        assert(strstr(body, "\"content\":[{") != NULL);
        assert(strstr(body, "\"type\":\"text\"") != NULL);
        assert(strstr(body, "\"type\":\"image_url\"") != NULL);
        assert(strstr(body, "\"url\":\"https://example.com/cat.png\"") != NULL);
        assert(strstr(body, "\"detail\":\"high\"") != NULL);
        /* assistant tool_calls */
        assert(strstr(body, "\"tool_calls\":[{") != NULL);
        assert(strstr(body, "\"id\":\"call_1\"") != NULL);
        assert(strstr(body,
                      "\"function\":{\"name\":\"get_weather\",\"arguments\":\"{\\\"city\\\":"
                      "\\\"Paris\\\"}\"}") != NULL);
        /* tool message */
        assert(strstr(body, "\"role\":\"tool\",\"tool_call_id\":\"call_1\"") != NULL);
        /* tools with strict */
        assert(strstr(body, "\"type\":\"function\",\"function\":{\"name\":\"get_weather\"") !=
               NULL);
        assert(strstr(body, "\"parameters\":{\"type\":\"object\"}") != NULL);
        assert(strstr(body, "\"strict\":true") != NULL);
        /* named tool_choice */
        assert(strstr(body,
                      "\"tool_choice\":{\"type\":\"function\",\"function\":{\"name\":\"get_"
                      "weather\"}}") != NULL);
        /* options */
        assert(strstr(body, "\"temperature\":0.7") != NULL);
        assert(strstr(body, "\"top_p\":0.9") != NULL);
        assert(strstr(body, "\"max_tokens\":512") != NULL);
        assert(strstr(body, "\"frequency_penalty\":0.5") != NULL);
        assert(strstr(body, "\"presence_penalty\":-0.5") != NULL);
        assert(strstr(body, "\"seed\":42") != NULL);
        assert(strstr(body, "\"stop\":[\"END\",\"STOP\"]") != NULL);
        assert(strstr(body, "\"response_format\":{\"type\":\"json_object\"}") != NULL);
        /* stream + stream_options.include_usage (required by official API for usage chunk) */
        assert(strstr(body, "\"stream\":true") != NULL);
        assert(strstr(body, "\"stream_options\":{\"include_usage\":true}") != NULL);
        /* JSON balanced */
        {
            int depth = 0, in_str = 0, esc = 0;
            for (char* p = body; *p; ++p) {
                if (esc) {
                    esc = 0;
                    continue;
                }
                if (*p == '\\' && in_str) {
                    esc = 1;
                    continue;
                }
                if (*p == '"') {
                    in_str = !in_str;
                    continue;
                }
                if (in_str)
                    continue;
                if (*p == '{' || *p == '[')
                    depth++;
                if (*p == '}' || *p == ']')
                    depth--;
                assert(depth >= 0);
            }
            assert(depth == 0);
            assert(!in_str);
        }
        free(body);
        cm_tool_cleanup(&tool);
    }

    /* --- Body builder: single text part stays a plain string --- */
    {
        cm_chat_request_t r3;
        cm_chat_request_init(&r3);
        r3.model_id = CM_STR_LIT("m");
        r3.messages = &msg;
        r3.message_count = 1;
        char* body = cm_test_build_openai_body(&r3);
        assert(body != NULL);
        assert(strstr(body, "\"content\":\"Hello, OpenAI adapter!\"") != NULL);
        assert(strstr(body, "\"stream\":false") != NULL);
        assert(strstr(body, "stream_options") == NULL); /* no stream_options when not streaming */
        free(body);
    }

    /* --- Body builder: image_data becomes a data: URL --- */
    {
        cm_content_part_t ip;
        cm_content_part_init(&ip);
        ip.type = CM_PART_IMAGE_DATA;
        ip.as.image_data.mime_type = CM_STR_LIT("image/png");
        ip.as.image_data.base64_data = CM_STR_LIT("iVBORw0KGgo=");
        cm_message_t mi;
        cm_message_init(&mi);
        mi.role = CM_ROLE_USER;
        mi.parts = &ip;
        mi.part_count = 1;
        cm_chat_request_t r4;
        cm_chat_request_init(&r4);
        r4.model_id = CM_STR_LIT("gpt-4o");
        r4.messages = &mi;
        r4.message_count = 1;
        char* body = cm_test_build_openai_body(&r4);
        assert(body != NULL);
        assert(strstr(body, "\"url\":\"data:image/png;base64,iVBORw0KGgo=\"") != NULL);
        free(body);
    }

    printf("test_openai_chat passed.\n");
    return 0;
}
