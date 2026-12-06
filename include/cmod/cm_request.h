/**
 * @file cm_request.h
 * @brief Chat request structures for cmod SDK.
 *
 * Defines message format, content parts, tools, and generation options.
 */

#ifndef CMOD_CM_REQUEST_H
#define CMOD_CM_REQUEST_H

#include "cm_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Role enumeration */
typedef enum {
    CM_ROLE_SYSTEM,
    CM_ROLE_DEVELOPER,
    CM_ROLE_USER,
    CM_ROLE_ASSISTANT,
    CM_ROLE_TOOL
} cm_role_t;

/* Content part type */
typedef enum {
    CM_PART_TEXT,
    CM_PART_IMAGE_URL,
    CM_PART_IMAGE_DATA,
    CM_PART_THINKING,
    CM_PART_JSON,
} cm_part_type_t;

/* Forward declare for tool */
typedef struct cm_tool_t cm_tool_t;

/* Content part (tagged union) */
typedef struct {
    uint32_t struct_size;
    cm_part_type_t type;
    union {
        cm_str_view_t text; /* TEXT, JSON */
        struct {
            cm_str_view_t url;
            cm_str_view_t detail;
        } image_url;
        struct {
            cm_str_view_t text;
            cm_str_view_t signature;
        } thinking;
    } as;
} cm_content_part_t;

/* Message */
typedef struct {
    uint32_t struct_size;
    cm_role_t role;
    cm_str_view_t name;
    const cm_content_part_t* parts;
    size_t part_count;
} cm_message_t;

/* Tool definition */
typedef struct cm_tool_t {
    uint32_t struct_size;
    cm_str_view_t name;
    cm_str_view_t description;
    cm_str_view_t parameters_json_schema;
    bool strict;
    void* _storage; /**< Internal: owned copies when set via cm_tool_set_* */
} cm_tool_t;

/* Tool choice */
typedef enum {
    CM_TOOL_CHOICE_AUTO = 0,
    CM_TOOL_CHOICE_NONE = 1,
    CM_TOOL_CHOICE_REQUIRED = 2,
} cm_tool_choice_type_t;

/* Generation options */
typedef struct {
    uint32_t struct_size;
    bool has_temperature;
    double temperature;
    bool has_top_p;
    double top_p;
    bool has_max_output_tokens;
    int64_t max_output_tokens;
    bool has_seed;
    uint64_t seed;
    const cm_str_view_t* stop_sequences;
    size_t stop_sequence_count;
} cm_generation_options_t;

/* Chat request */
typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    const cm_message_t* messages;
    size_t message_count;
    const cm_tool_t* tools;
    size_t tool_count;
    cm_tool_choice_type_t tool_choice;
    cm_generation_options_t options;
    cm_str_view_t response_format_json; /**< e.g. {"type":"json_object"} (OpenAI) */
    int stream;                         /* 0 = sync, 1 = stream */
} cm_chat_request_t;

/* Initializers */
void cm_content_part_init(cm_content_part_t* part);
void cm_message_init(cm_message_t* msg);
void cm_tool_init(cm_tool_t* tool);
void cm_tool_cleanup(cm_tool_t* tool);
void cm_generation_options_init(cm_generation_options_t* opts);
void cm_chat_request_init(cm_chat_request_t* req);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_REQUEST_H */