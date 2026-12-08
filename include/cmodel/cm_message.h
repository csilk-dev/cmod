#ifndef CM_MESSAGE_H
#define CM_MESSAGE_H

#include "cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 角色
 * ======================================================================== */

typedef enum {
    CM_ROLE_SYSTEM,
    CM_ROLE_DEVELOPER,
    CM_ROLE_USER,
    CM_ROLE_ASSISTANT,
    CM_ROLE_TOOL
} cm_role_t;

/* ========================================================================
 * 内容块类型（tagged union）
 * ======================================================================== */

typedef enum {
    CM_PART_TEXT,
    CM_PART_IMAGE_URL,
    CM_PART_IMAGE_DATA,
    CM_PART_AUDIO_URL,
    CM_PART_AUDIO_DATA,
    CM_PART_VIDEO_URL,
    CM_PART_VIDEO_FRAME,
    CM_PART_FILE_URL,
    CM_PART_FILE_DATA,
    CM_PART_THINKING,
    CM_PART_REFUSAL,
    CM_PART_JSON
} cm_part_type_t;

/* ========================================================================
 * 内容块子结构
 * ======================================================================== */

typedef struct {
    cm_str_view_t url;
    cm_str_view_t detail; /* 可选，如 auto / low / high */
} cm_media_url_part_t;

typedef struct {
    cm_str_view_t mime_type;
    cm_bytes_view_t bytes;
} cm_media_data_part_t;

typedef struct {
    cm_str_view_t text;
    cm_str_view_t signature; /* Anthropic / Gemini 多轮回传必需签名 */
} cm_thinking_part_t;

/* ========================================================================
 * 内容块：带标签联合体，避免裸 const void * 强转
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_part_type_t type;
    union {
        cm_str_view_t text;             /* TEXT / REFUSAL / JSON */
        cm_media_url_part_t media_url;  /* IMAGE_URL / AUDIO_URL / VIDEO_URL / FILE_URL */
        cm_media_data_part_t media_data;/* IMAGE_DATA / AUDIO_DATA / FILE_DATA */
        cm_thinking_part_t thinking;    /* THINKING */
    } as;
} cm_content_part_t;

CM_API void cm_content_part_init(cm_content_part_t *part, cm_part_type_t type);

/* ========================================================================
 * 工具调用表达（SDK 层统一表示，不执行工具）
 * ======================================================================== */

typedef struct {
    cm_str_view_t id;
    cm_str_view_t name;
    cm_str_view_t arguments_json;
} cm_tool_call_t;

/* ========================================================================
 * 消息
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_role_t role;
    cm_str_view_t name;                 /* 可选，工具结果/具名消息 */
    const cm_content_part_t *parts;     /* 调用方借用，调用期间必须有效 */
    size_t part_count;
    const cm_tool_call_t *tool_calls;   /* 调用方借用，调用期间必须有效 */
    size_t tool_call_count;
    cm_str_view_t tool_call_id;         /* 工具结果消息关联 ID */
    cm_str_view_t provider_metadata_json; /* 厂商特有元数据，namespaced */
} cm_message_t;

CM_API void cm_message_init(cm_message_t *msg, cm_role_t role);

#ifdef __cplusplus
}
#endif

#endif /* CM_MESSAGE_H */
