#include "cmod/cm_request.h"
#include <string.h>
#include <stdlib.h>

void cm_content_part_init(cm_content_part_t* part)
{
    memset(part, 0, sizeof(*part));
    part->struct_size = sizeof(cm_content_part_t);
}

void cm_message_init(cm_message_t* msg)
{
    memset(msg, 0, sizeof(*msg));
    msg->struct_size = sizeof(cm_message_t);
    msg->role = CM_ROLE_USER;
}

void cm_tool_init(cm_tool_t* tool)
{
    memset(tool, 0, sizeof(*tool));
    tool->struct_size = sizeof(cm_tool_t);
    tool->strict = false;
}

void cm_tool_cleanup(cm_tool_t* tool)
{
    if (!tool)
        return;
    /* _storage is a single block holding all owned strings */
    free(tool->_storage);
    tool->_storage = NULL;
    tool->name = (cm_str_view_t){0};
    tool->description = (cm_str_view_t){0};
    tool->parameters_json_schema = (cm_str_view_t){0};
}

void cm_generation_options_init(cm_generation_options_t* opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->struct_size = sizeof(cm_generation_options_t);
    opts->temperature = 0.7;
    opts->max_output_tokens = -1;
    opts->seed = 0;
}

void cm_chat_request_init(cm_chat_request_t* req)
{
    memset(req, 0, sizeof(*req));
    req->struct_size = sizeof(cm_chat_request_t);
    req->tool_choice = CM_TOOL_CHOICE_AUTO;
    req->stream = 0;
}