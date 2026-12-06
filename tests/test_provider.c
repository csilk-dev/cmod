#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_transport.h"
#include <stdio.h>
#include <assert.h>

/* Simple test: compile-time check that provider types are compatible */
int main(void)
{
    cm_str_view_t model = CM_STR_LIT("gpt-4o-mini");
    assert(model.len == 11);

    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;

    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("Hello, test!");

    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = model;
    req.messages = &msg;
    req.message_count = 1;

    printf("test_provider types compile OK.\n");
    return 0;
}