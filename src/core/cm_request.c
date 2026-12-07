#include "cm_request.h"
#include <string.h>

void cm_generation_options_init(cm_generation_options_t *opts) {
    if (opts == NULL) return;
    memset(opts, 0, sizeof(*opts));
    opts->struct_size = (uint32_t)sizeof(cm_generation_options_t);
    /* 所有 has_* 保持 false，表示“未设置” */
}

void cm_chat_request_init(cm_chat_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_chat_request_t);
    /* tool_choice 默认 CM_TOOL_CHOICE_AUTO（memset 已置 0） */
}
