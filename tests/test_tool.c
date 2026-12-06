#include "cmod/cmod.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

int main(void)
{
    /* --- cm_tool_init + cm_tool_set_* --- */
    cm_tool_t tool = {0};
    cm_tool_init(&tool);
    assert(tool.struct_size == sizeof(cm_tool_t));
    assert(tool.strict == false);

    cm_tool_set_name(&tool, "get_weather");
    assert(tool.name.len == 11);
    assert(memcmp(tool.name.data, "get_weather", 11) == 0);

    cm_tool_set_description(&tool, "Get current weather for a city");
    assert(tool.description.len == 30);
    /* name should be preserved */
    assert(tool.name.len == 11);
    assert(memcmp(tool.name.data, "get_weather", 11) == 0);

    cm_tool_set_schema(&tool, "{\"type\":\"object\"}");
    assert(tool.parameters_json_schema.len == 17);
    /* name and description preserved */
    assert(tool.name.len == 11);
    assert(tool.description.len == 30);

    cm_tool_set_strict(&tool, true);
    assert(tool.strict == true);

    /* Overwrite name */
    cm_tool_set_name(&tool, "get_time");
    assert(tool.name.len == 8);
    assert(memcmp(tool.name.data, "get_time", 8) == 0);
    /* description and schema preserved */
    assert(tool.description.len == 30);
    assert(tool.parameters_json_schema.len == 17);

    cm_tool_cleanup(&tool);
    assert(tool.name.data == NULL);
    assert(tool.description.data == NULL);
    assert(tool._storage == NULL);

    /* --- cm_version --- */
    const char* v = cm_version();
    assert(v != NULL);
    assert(strcmp(v, "0.1.0") == 0);

    /* --- cm_default_allocator --- */
    void* p = cm_default_allocator.malloc_fn(cm_default_allocator.ctx, 64);
    assert(p != NULL);
    p = cm_default_allocator.realloc_fn(cm_default_allocator.ctx, p, 128);
    assert(p != NULL);
    cm_default_allocator.free_fn(cm_default_allocator.ctx, p);

    printf("test_tool passed.\n");
    return 0;
}
