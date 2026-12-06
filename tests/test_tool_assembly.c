#include "cmod/cmod.h"
#include "../src/stream/tool_assembly.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

/* Collect events */
static int g_start_count;
static int g_delta_count;
static int g_ready_count;
static char g_ready_args[4096];
static char g_ready_name[256];
static char g_ready_id[128];

static cm_stream_action_t on_event(const cm_event_t* ev, void* userdata)
{
    (void)userdata;
    switch (ev->type) {
    case CM_EVENT_TOOL_CALL_START:
        g_start_count++;
        break;
    case CM_EVENT_TOOL_CALL_DELTA:
        g_delta_count++;
        break;
    case CM_EVENT_TOOL_CALL_READY:
        g_ready_count++;
        if (ev->as.tool_call.arguments_json.data)
            strncpy(g_ready_args, ev->as.tool_call.arguments_json.data, sizeof(g_ready_args) - 1);
        if (ev->as.tool_call.function_name.data)
            strncpy(g_ready_name, ev->as.tool_call.function_name.data, sizeof(g_ready_name) - 1);
        if (ev->as.tool_call.id.data)
            strncpy(g_ready_id, ev->as.tool_call.id.data, sizeof(g_ready_id) - 1);
        break;
    default:
        break;
    }
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    assert(asm != NULL);

    /* Simulate OpenAI streaming tool call: 3 chunks for index 0 */
    g_start_count = 0;
    g_delta_count = 0;
    g_ready_count = 0;
    g_ready_args[0] = g_ready_name[0] = g_ready_id[0] = '\0';

    /* chunk 1: id + name + empty args */
    cm_tool_assembler_feed(asm,
                           0,
                           CM_STR_LIT("call_abc123"),
                           CM_STR_LIT("get_weather"),
                           (cm_str_view_t){0},
                           on_event,
                           NULL);
    assert(g_start_count == 1);
    assert(g_delta_count == 0);

    /* chunk 2: args fragment 1 */
    cm_tool_assembler_feed(
        asm, 0, (cm_str_view_t){0}, (cm_str_view_t){0}, CM_STR_LIT("{\"city\":"), on_event, NULL);
    assert(g_delta_count == 1);
    assert(g_start_count == 1); /* no new START */

    /* chunk 3: args fragment 2 */
    cm_tool_assembler_feed(
        asm, 0, (cm_str_view_t){0}, (cm_str_view_t){0}, CM_STR_LIT("\"Paris\"}"), on_event, NULL);
    assert(g_delta_count == 2);

    /* Flush -> TOOL_CALL_READY with complete args */
    cm_tool_assembler_flush(asm, on_event, NULL);
    assert(g_ready_count == 1);
    assert(strcmp(g_ready_args, "{\"city\":\"Paris\"}") == 0);
    assert(strcmp(g_ready_name, "get_weather") == 0);
    assert(strcmp(g_ready_id, "call_abc123") == 0);

    /* --- Parallel tool calls (2 indices) --- */
    g_start_count = 0;
    g_delta_count = 0;
    g_ready_count = 0;
    g_ready_args[0] = '\0';

    cm_tool_assembler_feed(asm,
                           0,
                           CM_STR_LIT("call_1"),
                           CM_STR_LIT("func_a"),
                           CM_STR_LIT("{\"x\":1}"),
                           on_event,
                           NULL);
    cm_tool_assembler_feed(asm,
                           1,
                           CM_STR_LIT("call_2"),
                           CM_STR_LIT("func_b"),
                           CM_STR_LIT("{\"y\":2}"),
                           on_event,
                           NULL);
    assert(g_start_count == 2);
    assert(g_delta_count == 2);

    cm_tool_assembler_flush(asm, on_event, NULL);
    assert(g_ready_count == 2);

    /* After flush, slots are inactive; feeding again starts new calls */
    g_start_count = 0;
    cm_tool_assembler_feed(
        asm, 0, CM_STR_LIT("call_3"), CM_STR_LIT("func_c"), (cm_str_view_t){0}, on_event, NULL);
    assert(g_start_count == 1);

    cm_tool_assembler_destroy(asm);
    cm_tool_assembler_destroy(NULL); /* safe */

    printf("test_tool_assembly passed.\n");
    return 0;
}
