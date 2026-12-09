/**
 * @file cm_message.h
 * @brief Conversation roles, multimodal content parts, tool calls, and messages.
 *
 * Defines the tagged-union `cm_content_part_t` model (supporting text,
 * images, audio, video, PDF/file inputs, reasoning/thinking with signatures,
 * refusals, and JSON blocks), `cm_tool_call_t`, and `cm_message_t`.
 *
 * @note All `cm_str_view_t`, `cm_bytes_view_t`, `parts`, and `tool_calls`
 *       fields are borrowed (non-owning) and not guaranteed NUL-terminated.
 *       Keep caller-supplied buffers valid until synchronous calls return;
 *       async calls deep-copy message graphs internally.
 * @note `CM_PART_VIDEO_FRAME` is a reserved future ABI placeholder; multimodal
 *       inputs are gated by `cm_capabilities_t` checks on the model.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_MESSAGE_H
#define CM_MESSAGE_H

#include "cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Conversation roles
 * ======================================================================== */

/**
 * @brief Participant role for a conversation message.
 */
typedef enum {
    CM_ROLE_SYSTEM,    /**< System-level behavioral instructions. */
    CM_ROLE_DEVELOPER, /**< Developer-priority instructions (mapped to system where unsupported). */
    CM_ROLE_USER,      /**< End-user input turn. */
    CM_ROLE_ASSISTANT, /**< Model-generated assistant turn (may include tool calls). */
    CM_ROLE_TOOL       /**< Tool execution result turn paired with a `tool_call_id`. */
} cm_role_t;

/* ========================================================================
 * Content part types (tagged union)
 * ======================================================================== */

/**
 * @brief Discriminator tag for `cm_content_part_t.as`.
 */
typedef enum {
    CM_PART_TEXT,        /**< Plain UTF-8 text (`as.text`). */
    CM_PART_IMAGE_URL,   /**< Image referenced by HTTP(S) or data URL (`as.media_url`). */
    CM_PART_IMAGE_DATA,  /**< Inline binary image payload + MIME type (`as.media_data`). */
    CM_PART_AUDIO_URL,   /**< Audio referenced by URL (`as.media_url`). */
    CM_PART_AUDIO_DATA,  /**< Inline binary audio payload + MIME type (`as.media_data`). */
    CM_PART_VIDEO_URL,   /**< Video referenced by URL (`as.media_url`). */
    CM_PART_VIDEO_FRAME, /**< Reserved future ABI placeholder for video frame inputs. */
    CM_PART_FILE_URL,    /**< File/document (e.g., PDF) referenced by URL (`as.media_url`). */
    CM_PART_FILE_DATA,   /**< Inline binary file/document payload + MIME type (`as.media_data`). */
    CM_PART_THINKING,    /**< Model reasoning/thinking content and optional signature (`as.thinking`). */
    CM_PART_REFUSAL,     /**< Model safety refusal text (`as.text`). */
    CM_PART_JSON         /**< Structured JSON text payload (`as.text`). */
} cm_part_type_t;

/* ========================================================================
 * Content part sub-structures
 * ======================================================================== */

/**
 * @brief URL-referenced media or document content part payload.
 */
typedef struct {
    cm_str_view_t url;    /**< Remote URL or data URI for the media/file resource. */
    cm_str_view_t detail; /**< Optional provider detail hint (e.g., `"auto"`, `"low"`, `"high"`). */
} cm_media_url_part_t;

/**
 * @brief Inline binary media or document content part payload.
 */
typedef struct {
    cm_str_view_t mime_type; /**< IANA media type (e.g., `"image/png"`, `"application/pdf"`, `"audio/wav"`). */
    cm_bytes_view_t bytes;   /**< Non-owning raw binary payload bytes. */
} cm_media_data_part_t;

/**
 * @brief Reasoning / thinking content block with optional verification signature.
 */
typedef struct {
    cm_str_view_t text;      /**< Reasoning/thinking text produced by or passed back to the model. */
    cm_str_view_t signature; /**< Opaque cryptographic signature required for multi-turn round-tripping on Anthropic/Gemini. */
} cm_thinking_part_t;

/* ========================================================================
 * Content part: tagged union avoiding raw void* casts
 * ======================================================================== */

/**
 * @brief Multimodal content block within a `cm_message_t`.
 *
 * @note Initialize with `cm_content_part_init()` to set `struct_size` for ABI
 *       versioning and zero-initialize the union before populating `as`.
 */
typedef struct {
    uint32_t struct_size;   /**< ABI size guard; set to `sizeof(cm_content_part_t)` by `cm_content_part_init()`. */
    cm_part_type_t type;    /**< Active union variant tag. */
    union {
        cm_str_view_t text;              /**< Payload for `CM_PART_TEXT`, `CM_PART_REFUSAL`, and `CM_PART_JSON`. */
        cm_media_url_part_t media_url;   /**< Payload for `CM_PART_IMAGE_URL`, `CM_PART_AUDIO_URL`, `CM_PART_VIDEO_URL`, and `CM_PART_FILE_URL`. */
        cm_media_data_part_t media_data; /**< Payload for `CM_PART_IMAGE_DATA`, `CM_PART_AUDIO_DATA`, and `CM_PART_FILE_DATA`. */
        cm_thinking_part_t thinking;     /**< Payload for `CM_PART_THINKING`. */
    } as; /**< Tagged union holding the content payload selected by `type`. */
} cm_content_part_t;

/**
 * @brief Initializes a `cm_content_part_t` with its ABI size and part type.
 *
 * Zeroes the entire struct, sets `struct_size` to `sizeof(cm_content_part_t)`,
 * and assigns `part->type = type`.
 *
 * @param part Content part to initialize; safe no-op if `NULL`.
 * @param type Discriminator tag selecting the active union member.
 */
CM_API void cm_content_part_init(cm_content_part_t *part, cm_part_type_t type);

/* ========================================================================
 * Tool call representation (modeled by SDK, never executed by SDK)
 * ======================================================================== */

/**
 * @brief Tool/function invocation requested by the assistant or replayed in history.
 */
typedef struct {
    cm_str_view_t id;             /**< Provider-assigned tool call identifier used to correlate `CM_ROLE_TOOL` replies. */
    cm_str_view_t name;           /**< Name of the invoked tool/function. */
    cm_str_view_t arguments_json; /**< JSON-encoded argument object (may be partial during `CM_EVENT_TOOL_CALL_DELTA`). */
} cm_tool_call_t;

/* ========================================================================
 * Message
 * ======================================================================== */

/**
 * @brief Single conversation message containing role, content parts, and tool calls.
 *
 * @note Initialize with `cm_message_init()` to populate `struct_size` and
 *       zero-initialize all fields.
 * @note All arrays (`parts`, `tool_calls`) and `cm_str_view_t` fields are
 *       borrowed from the caller during synchronous calls, or from the owning
 *       `cm_chat_response_t` when returned by `cm_chat_response_get_message()`.
 */
typedef struct {
    uint32_t struct_size;                 /**< ABI size guard; set to `sizeof(cm_message_t)` by `cm_message_init()`. */
    cm_role_t role;                       /**< Message sender role. */
    cm_str_view_t name;                   /**< Optional participant or tool name. */
    const cm_content_part_t *parts;       /**< Borrowed array of `part_count` content parts (must remain valid during sync calls). */
    size_t part_count;                    /**< Number of entries in `parts`. */
    const cm_tool_call_t *tool_calls;     /**< Borrowed array of `tool_call_count` tool calls (for assistant history or responses). */
    size_t tool_call_count;               /**< Number of entries in `tool_calls`. */
    cm_str_view_t tool_call_id;           /**< Correlating tool call ID when `role == CM_ROLE_TOOL`. */
    cm_str_view_t provider_metadata_json; /**< Optional namespaced provider-specific metadata JSON. */
} cm_message_t;

/**
 * @brief Initializes a `cm_message_t` with its ABI size and role.
 *
 * Zeroes all fields, sets `struct_size` to `sizeof(cm_message_t)`, and assigns
 * `msg->role = role`.
 *
 * @param msg  Message structure to initialize; safe no-op if `NULL`.
 * @param role Sender role for the message.
 */
CM_API void cm_message_init(cm_message_t *msg, cm_role_t role);

#ifdef __cplusplus
}
#endif

#endif /* CM_MESSAGE_H */
