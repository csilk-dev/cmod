#ifndef CM_REQUEST_H
#define CM_REQUEST_H

#include "cm_types.h"
#include "cm_message.h"
#include "cm_tools.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 生成选项：has_xxx + value 区分“未设置”与“显式 0”
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;

    bool has_temperature;
    double temperature;

    bool has_top_p;
    double top_p;

    bool has_max_output_tokens;
    int64_t max_output_tokens;

    bool has_frequency_penalty;
    double frequency_penalty;

    bool has_presence_penalty;
    double presence_penalty;

    bool has_seed;
    uint64_t seed;

    const cm_str_view_t *stop_sequences;
    size_t stop_sequence_count;
} cm_generation_options_t;

CM_API void cm_generation_options_init(cm_generation_options_t *opts);

/* ========================================================================
 * Chat 请求
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    const cm_message_t *messages;
    size_t message_count;
    const cm_tool_t *tools;
    size_t tool_count;
    cm_tool_choice_t tool_choice;
    cm_generation_options_t options;
    cm_str_view_t response_format_json;   /* JSON mode 原始字符串 */
    cm_str_view_t provider_options_json;  /* namespaced 厂商选项，不得含凭证 */
} cm_chat_request_t;

CM_API void cm_chat_request_init(cm_chat_request_t *req);

/* ========================================================================
 * Finish Reason
 * ======================================================================== */

typedef enum {
    CM_FINISH_STOP,
    CM_FINISH_LENGTH,
    CM_FINISH_TOOL_CALL,
    CM_FINISH_CONTENT_FILTER,
    CM_FINISH_ERROR,
    CM_FINISH_UNKNOWN
} cm_finish_reason_t;

/* ========================================================================
 * Usage
 * ======================================================================== */

typedef struct {
    uint64_t input_tokens;
    uint64_t output_tokens;
    uint64_t total_tokens;
    uint64_t reasoning_tokens;
    uint64_t cached_tokens;
    bool available;
} cm_usage_t;

#ifdef __cplusplus
}
#endif

#endif /* CM_REQUEST_H */
