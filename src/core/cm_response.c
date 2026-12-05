#include "cmod/cm_response.h"
#include <string.h>
#include <stdlib.h>

struct cm_chat_response {
    char* id;
    char* object;
    int created;
    char* model;
    cm_message_t* choices;
    size_t choices_count;
    cm_usage_t usage;
    cm_finish_reason_t finish_reason;
};

cm_str_view_t cm_response_id(const cm_chat_response_t* resp) {
    if (!resp || !resp->id) return (cm_str_view_t){0};
    cm_str_view_t v = {0};
    const char* p = resp->id;
    while (*p++) v.len++;
    v.data = resp->id;
    return v;
}

cm_finish_reason_t cm_response_finish_reason(const cm_chat_response_t* resp) {
    return resp ? resp->finish_reason : CM_FINISH_UNKNOWN;
}

cm_usage_t cm_response_usage(const cm_chat_response_t* resp) {
    return resp ? resp->usage : (cm_usage_t){0};
}

size_t cm_response_choices_count(const cm_chat_response_t* resp) {
    return resp ? resp->choices_count : 0;
}

void cm_chat_response_destroy(cm_chat_response_t* resp) {
    if (!resp) return;
    free(resp->id);
    free(resp->object);
    free(resp->model);
    free(resp->choices);
    free(resp);
}