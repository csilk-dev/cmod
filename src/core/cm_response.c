#include "cmod/cm_response.h"
#include <string.h>
#include <stdlib.h>

cm_str_view_t cm_response_id(const cm_chat_response_t* resp)
{
    if (!resp || !resp->id)
        return (cm_str_view_t){0};
    cm_str_view_t v = {0};
    const char* p = resp->id;
    while (*p++)
        v.len++;
    v.data = resp->id;
    return v;
}

cm_finish_reason_t cm_response_finish_reason(const cm_chat_response_t* resp)
{
    return resp ? resp->finish_reason : CM_FINISH_UNKNOWN;
}

cm_usage_t cm_response_usage(const cm_chat_response_t* resp)
{
    return resp ? resp->usage : (cm_usage_t){0};
}

size_t cm_response_choices_count(const cm_chat_response_t* resp)
{
    return resp ? resp->choices_count : 0;
}

void cm_chat_response_destroy(cm_chat_response_t* resp)
{
    if (!resp)
        return;
    free(resp->id);
    free(resp->object);
    free(resp->model);
    /* Deep-free choices: each message owns its parts array and each
       part may own a strdup'd text payload. */
    if (resp->choices) {
        for (size_t i = 0; i < resp->choices_count; ++i) {
            cm_message_t* m = &resp->choices[i];
            if (m->parts) {
                for (size_t j = 0; j < m->part_count; ++j) {
                    /* Parts decoded by providers own their text via strdup.
                       We detect ownership by checking if data points to a
                       heap allocation we made — in Phase 1 all provider-
                       decoded parts are owned. */
                    cm_content_part_t* p = (cm_content_part_t*)&m->parts[j];
                    if (p->type == CM_PART_TEXT && p->as.text.data) {
                        /* Owned if it was strdup'd by a provider adapter.
                           Provider-decoded responses always own; to be safe
                           we free unconditionally since the SDK is the only
                           writer of choices in a response. */
                        free((void*)p->as.text.data);
                    }
                }
                free((void*)m->parts);
            }
        }
        free(resp->choices);
    }
    free(resp);
}