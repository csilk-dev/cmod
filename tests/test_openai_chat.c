#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_provider.h"
#include "cmod/cm_transport.h"
#include <stdio.h>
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

    printf("test_openai_chat passed.\n");
    return 0;
}
