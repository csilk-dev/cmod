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
    CM_PART_IMAGE_DATA, /**< base64 data + mime_type */
    CM_PART_FILE_URL,
    CM_PART_FILE_DATA,
    CM_PART_THINKING,
    CM_PART_REFUSAL,
    CM_PART_JSON,
} cm_part_type_t;

/** @brief Forward declare for tool  */
typedef struct cm_tool_t cm_tool_t;

/* A tool call made by the assistant (for multi-turn tool conversations) */
/** @brief A complete tool call made by the assistant.  */
/** @brief A complete tool call made by the assistant. */
typedef struct {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
    cm_str_view_t id;
    cm_str_view_t type; /* always "function" for OpenAI */
    cm_str_view_t function_name;
    cm_str_view_t arguments_json;
} cm_tool_call_ref_t;

/* Content part (tagged union) */
/** @brief One content part of a message (text, image, file, thinking, ...).  */
/** @brief One content part of a message (text, image, file, thinking, ...). */
typedef struct {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
    cm_part_type_t type;
    union {
        cm_str_view_t text; /* TEXT, REFUSAL, JSON */
        struct {
            cm_str_view_t url;
            cm_str_view_t detail; /* auto|low|high */
        } image_url;
        struct {
            cm_str_view_t mime_type; /* e.g. "image/png" */
            cm_str_view_t base64_data;
        } image_data;
        struct {
            cm_str_view_t url;
        } file_url;
        struct {
            cm_str_view_t mime_type;
            cm_str_view_t base64_data;
            cm_str_view_t filename;
        } file_data;
        struct {
            cm_str_view_t text;
            cm_str_view_t signature;
        } thinking;
    } as;
} cm_content_part_t;

/* Message */
/** @brief One conversation message (role, parts, tool calls/results).  */
/** @brief One conversation message. */
typedef struct {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
    cm_role_t role;
    cm_str_view_t name;
    const cm_content_part_t* parts;
    size_t part_count;
    /* For role=assistant: tool calls it made */
    const cm_tool_call_ref_t* tool_calls;
    size_t tool_call_count;
    /* For role=tool: which tool call this result answers */
    cm_str_view_t tool_call_id;
} cm_message_t;

/* Tool definition */
typedef /** @brief Tool definition: name, description, JSON schema. */
    struct cm_tool_t {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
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
    CM_TOOL_CHOICE_NAMED = 3, /**< Force a specific tool (OpenAI/Anthropic) */
} cm_tool_choice_type_t;

/* Generation options */
/** @brief Sampling/generation options (temperature, penalties, stop, o-series).  */
/** @brief Sampling/generation options. */
typedef struct {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
    bool has_temperature;
    double temperature;
    bool has_top_p;
    double top_p;
    bool has_max_output_tokens;
    int64_t max_output_tokens;
    /* OpenAI o-series (o1/o3/o4...): send max_completion_tokens instead of
     * max_tokens, and an optional reasoning_effort ("low"|"medium"|"high"). */
    bool has_max_completion_tokens;
    int64_t max_completion_tokens;
    bool has_reasoning_effort;
    cm_str_view_t reasoning_effort;
    bool has_frequency_penalty;
    double frequency_penalty; /* -2.0 .. 2.0 */
    bool has_presence_penalty;
    double presence_penalty; /* -2.0 .. 2.0 */
    bool has_seed;
    uint64_t seed;
    const cm_str_view_t* stop_sequences;
    size_t stop_sequence_count;
} cm_generation_options_t;

/** @brief Chat request  */
typedef struct {
    uint32_t struct_size; /**< Must equal sizeof of this struct */
    cm_str_view_t model_id;
    const cm_message_t* messages;
    size_t message_count;
    const cm_tool_t* tools;
    size_t tool_count;
    cm_tool_choice_type_t tool_choice;
    cm_str_view_t tool_choice_name; /**< Used when tool_choice == CM_TOOL_CHOICE_NAMED */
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