/**
 * @file cm_anthropic.c
 * @brief Anthropic Messages protocol adapter implementation.
 *
 * Endpoint: POST /v1/messages
 * Authentication: @c x-api-key: `<secret>` + @c anthropic-version: 2023-06-01
 */
#include "cm_anthropic.h"
#include "cm_adapter.h"
#include "cm_provider_common.h"
#include "cm_error_internal.h"
#include "cm_transport.h"
#include <yyjson.h>
#include <string.h>
#include <stdio.h>

/* -------------------------------------------------------------------------- */
/* Protocol Constants and Stream State                                        */
/* -------------------------------------------------------------------------- */

/** @brief Default Anthropic Messages endpoint path when base URL omits /v1. */
#define CM_ANTHROPIC_PATH "/v1/messages"
/** @brief Required Anthropic API version header value. */
#define CM_ANTHROPIC_VERSION "2023-06-01"
/** @brief Fallback max_tokens required by Anthropic when omitted by caller and model config. */
#define CM_ANTHROPIC_DEFAULT_MAX_TOKENS 4096
/** @brief Maximum number of concurrent content blocks tracked in an SSE stream. */
#define CM_ANTHROPIC_MAX_BLOCKS 32

/**
 * @brief Content block type tracked per SSE content block index.
 */
typedef enum {
    BLK_NONE = 0,     /**< Uninitialized or unrecognized content block. */
    BLK_TEXT,         /**< Standard assistant text content block. */
    BLK_THINKING,     /**< Thinking or redacted_thinking reasoning block. */
    BLK_TOOL_USE      /**< Tool invocation block accumulating partial JSON arguments. */
} ant_block_kind_t;

/**
 * @brief Per-stream decoder state for Anthropic Messages SSE responses.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator used for stream buffers and strings. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @p allocator. */
    char req_id[256];                /**< Cached Anthropic message ID from message_start. */
    size_t req_id_len;               /**< Byte length of @p req_id. */
    cm_usage_t usage;                /**< Accumulated token usage across message_start/delta. */
    uint64_t raw_input_tokens;       /**< Non-cached base input_tokens from Anthropic usage. */
    uint64_t cache_creation_tokens;  /**< Prompt cache creation input tokens. */
    uint64_t cache_read_tokens;      /**< Prompt cache read input tokens. */
    bool saw_event;                  /**< True once at least one SSE JSON frame has been decoded. */
    bool saw_tool_use;               /**< True if any tool_use content block appeared in the stream. */
    bool usage_emitted;              /**< Guards against duplicate CM_EVENT_USAGE emission. */
    bool finish_emitted;             /**< Guards against duplicate CM_EVENT_FINISH emission. */

    /** @brief Per-index state for active or completed SSE content blocks. */
    struct {
        ant_block_kind_t kind;       /**< Kind of this content block. */
        char *id;                    /**< Tool call ID (for BLK_TOOL_USE). */
        char *name;                  /**< Tool function name (for BLK_TOOL_USE). */
        char *args;                  /**< Accumulated JSON arguments string (for BLK_TOOL_USE). */
        size_t args_len;             /**< Byte length of @p args. */
        bool ready_emitted;          /**< True once CM_EVENT_TOOL_CALL_READY was emitted. */
    } blocks[CM_ANTHROPIC_MAX_BLOCKS];
    size_t block_count;              /**< High-water mark of initialized slots in @p blocks. */
} ant_stream_state_t;

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Extracts a length-delimited string view from a yyjson string node.
 *
 * @param n JSON value node (may be NULL or non-string).
 * @return String view referencing @p n's internal buffer, or empty view if invalid.
 */
static cm_str_view_t yy_v(yyjson_val *n) {
    if (n == NULL) return (cm_str_view_t){0};
    const char *s = yyjson_get_str(n);
    return s ? (cm_str_view_t){ .data = s, .len = yyjson_get_len(n) } : (cm_str_view_t){0};
}

/**
 * @brief Maps an Anthropic stop_reason string to the unified cm_finish_reason_t enum.
 *
 * @param s Anthropic stop_reason value (e.g., "end_turn", "max_tokens", "tool_use", "refusal").
 * @return Mapped finish reason, defaulting to CM_FINISH_STOP.
 */
static cm_finish_reason_t map_ant_stop(const char *s) {
    if (s == NULL) return CM_FINISH_STOP;
    if (strcmp(s, "max_tokens") == 0 ||
        strcmp(s, "model_context_window_exceeded") == 0) {
        return CM_FINISH_LENGTH;
    }
    if (strcmp(s, "tool_use") == 0) return CM_FINISH_TOOL_CALL;
    if (strcmp(s, "refusal") == 0) return CM_FINISH_CONTENT_FILTER;
    return CM_FINISH_STOP;
}

/**
 * @brief Constructs the Anthropic Messages endpoint URL without duplicating a trailing /v1 segment.
 *
 * @param a    Allocator for the resulting URL string.
 * @param base Base URL configured for the provider.
 * @return Newly allocated endpoint URL string, or NULL on allocation failure.
 */
static char *anthropic_build_url(const cm_allocator_t *a, cm_str_view_t base) {
    size_t blen = base.data ? base.len : 0;
    while (blen > 0 && base.data[blen - 1] == '/') blen--;
    /* Avoid producing .../v1/v1/messages when the caller already supplied a /v1 base URL. */
    bool has_v1 = (blen >= 3 && memcmp(base.data + blen - 3, "/v1", 3) == 0);
    cm_str_view_t trimmed = { .data = base.data, .len = blen };
    return cm_url_join(a, trimmed, has_v1 ? "/messages" : CM_ANTHROPIC_PATH);
}

/**
 * @brief Encodes an image or document content part into an Anthropic media block.
 *
 * @param doc Target mutable yyjson document.
 * @param arr Target content block array to append to.
 * @param p   Source content part (URL or inline binary data).
 * @param a   Allocator used for temporary base64 encoding.
 * @return true on success (or unsupported/empty part skipped), false on allocation failure.
 */
static bool encode_ant_media_block(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                                   const cm_content_part_t *p,
                                   const cm_allocator_t *a) {
    bool is_doc = (p->type == CM_PART_FILE_URL || p->type == CM_PART_FILE_DATA);
    const char *block_type = is_doc ? "document" : "image";
    if ((p->type == CM_PART_IMAGE_URL || p->type == CM_PART_FILE_URL) &&
        p->as.media_url.url.data != NULL) {
        cm_str_view_t def_mime = is_doc ? CM_STR_LIT("application/pdf") : CM_STR_LIT("image/png");
        cm_str_view_t data_mime = {0}, data_b64 = {0};
        yyjson_mut_val *b = yyjson_mut_obj(doc);
        yyjson_mut_val *src = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, b, "type", block_type);
        if (cm_parse_base64_data_uri(p->as.media_url.url, &data_mime, &data_b64)) {
            cm_str_view_t mime = (data_mime.data && data_mime.len > 0) ? data_mime : def_mime;
            yyjson_mut_obj_add_strcpy(doc, src, "type", "base64");
            cm_yy_add_view(doc, src, "media_type", mime);
            cm_yy_add_view(doc, src, "data", data_b64);
        } else {
            yyjson_mut_obj_add_strcpy(doc, src, "type", "url");
            cm_yy_add_view(doc, src, "url", p->as.media_url.url);
        }
        yyjson_mut_obj_add_val(doc, b, "source", src);
        yyjson_mut_arr_add_val(arr, b);
        return true;
    }
    if ((p->type == CM_PART_IMAGE_DATA || p->type == CM_PART_FILE_DATA) &&
        p->as.media_data.bytes.data != NULL) {
        size_t b64_len = 0;
        char *b64 = cm_base64_encode(a, p->as.media_data.bytes.data,
                                     p->as.media_data.bytes.len, &b64_len);
        if (b64 == NULL) return false;
        /* Fall back to application/pdf for documents and image/png for images when MIME is omitted. */
        cm_str_view_t def_mime = is_doc ? CM_STR_LIT("application/pdf") : CM_STR_LIT("image/png");
        cm_str_view_t mime = (p->as.media_data.mime_type.data && p->as.media_data.mime_type.len > 0)
            ? p->as.media_data.mime_type : def_mime;
        yyjson_mut_val *b = yyjson_mut_obj(doc);
        yyjson_mut_val *src = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, b, "type", block_type);
        yyjson_mut_obj_add_strcpy(doc, src, "type", "base64");
        cm_yy_add_view(doc, src, "media_type", mime);
        yyjson_mut_obj_add_strncpy(doc, src, "data", b64, b64_len);
        a->free_fn(a->ctx, b64);
        yyjson_mut_obj_add_val(doc, b, "source", src);
        yyjson_mut_arr_add_val(arr, b);
        return true;
    }
    return true;
}

/**
 * @brief Encodes content parts and assistant tool calls for a user or assistant message.
 *
 * @param doc  Target mutable yyjson document.
 * @param carr Target "content" array of the encoded message object.
 * @param msg  Source unified message.
 * @param a    Allocator used for base64 encoding.
 * @param alc  yyjson allocator for parsing tool call argument JSON.
 * @return true on success, false on memory allocation failure.
 */
static bool encode_ant_user_or_asst_parts(
    yyjson_mut_doc *doc, yyjson_mut_val *carr,
    const cm_message_t *msg, const cm_allocator_t *a, const yyjson_alc *alc)
{
    for (size_t i = 0; i < msg->part_count; i++) {
        const cm_content_part_t *p = &msg->parts[i];
        if ((p->type == CM_PART_TEXT || p->type == CM_PART_JSON) && p->as.text.data != NULL) {
            yyjson_mut_val *b = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, b, "type", "text");
            cm_yy_add_view(doc, b, "text", p->as.text);
            yyjson_mut_arr_add_val(carr, b);
        } else if (p->type == CM_PART_THINKING) {
            /*
             * Preserve opaque redacted_thinking blocks (signature/data with empty text)
             * separately from standard thinking blocks, keeping signatures intact for multi-turn verification.
             */
            if (p->as.thinking.text.len == 0 && p->as.thinking.signature.data != NULL &&
                p->as.thinking.signature.len > 0) {
                yyjson_mut_val *b = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, b, "type", "redacted_thinking");
                cm_yy_add_view(doc, b, "data", p->as.thinking.signature);
                yyjson_mut_arr_add_val(carr, b);
            } else {
                yyjson_mut_val *b = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, b, "type", "thinking");
                cm_yy_add_view(doc, b, "thinking", p->as.thinking.text);
                if (p->as.thinking.signature.data != NULL && p->as.thinking.signature.len > 0) {
                    cm_yy_add_view(doc, b, "signature", p->as.thinking.signature);
                }
                yyjson_mut_arr_add_val(carr, b);
            }
        } else if (p->type == CM_PART_IMAGE_URL || p->type == CM_PART_IMAGE_DATA ||
                   p->type == CM_PART_FILE_URL || p->type == CM_PART_FILE_DATA) {
            if (!encode_ant_media_block(doc, carr, p, a)) return false;
        }
    }
    if (msg->role == CM_ROLE_ASSISTANT && msg->tool_call_count > 0 && msg->tool_calls != NULL) {
        for (size_t i = 0; i < msg->tool_call_count; i++) {
            const cm_tool_call_t *tc = &msg->tool_calls[i];
            yyjson_mut_val *b = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, b, "type", "tool_use");
            cm_yy_add_view(doc, b, "id", tc->id);
            cm_yy_add_view(doc, b, "name", tc->name);
            /* Anthropic expects parsed JSON object for "input"; fall back to {} if empty/invalid. */
            yyjson_doc *idoc = cm_yy_read_view(tc->arguments_json, alc);
            yyjson_mut_val *inp = idoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(idoc)) : NULL;
            if (idoc) yyjson_doc_free(idoc);
            if (inp == NULL) inp = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_val(doc, b, "input", inp);
            yyjson_mut_arr_add_val(carr, b);
        }
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Request Encoding                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Encodes a unified chat operation into an Anthropic Messages HTTP request.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param op          Operation descriptor containing chat request, model, and endpoints.
 * @param cred        Resolved credential providing the API key for x-api-key header.
 * @param out         Output HTTP request populated on success.
 * @param error       Optional error object populated on failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t ant_encode_request(
    void *adapter_ctx,
    const cm_operation_t *op,
    const cm_credential_t *cred,
    cm_http_request_t *out,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    if (op == NULL || op->op_type != CM_OP_CHAT || op->chat_request == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "operation not supported by anthropic");
        }
        return CM_ERR_UNSUPPORTED;
    }

    const cm_allocator_t *a = cm_resolve_allocator(op->allocator);
    yyjson_alc alc = cm_yyjson_alc_from(a);

    out->url = anthropic_build_url(a, op->base_url);
    if (out->url == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->method = (char *)"POST";
    out->allocator = a;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
    if (doc == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const cm_chat_request_t *req = op->chat_request;
    if (op->remote_model.data != NULL && op->remote_model.len > 0) {
        cm_yy_add_view(doc, root, "model", op->remote_model);
    }

    /* Anthropic requires max_tokens on every /v1/messages request. */
    int64_t max_tokens = req->options.has_max_output_tokens
        ? req->options.max_output_tokens
        : (op->model_max_output_tokens > 0 ? op->model_max_output_tokens : CM_ANTHROPIC_DEFAULT_MAX_TOKENS);
    yyjson_mut_obj_add_int(doc, root, "max_tokens", max_tokens);
    if (op->stream) yyjson_mut_obj_add_bool(doc, root, "stream", true);

    yyjson_mut_val *sys_arr = yyjson_mut_arr(doc);
    yyjson_mut_val *msgs = yyjson_mut_arr(doc);
    const char *last_role = NULL;
    yyjson_mut_val *last_carr = NULL;

    for (size_t i = 0; i < req->message_count; i++) {
        const cm_message_t *m = &req->messages[i];
        /* Anthropic places system/developer prompts in a top-level "system" block array rather than in "messages". */
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER) {
            for (size_t j = 0; j < m->part_count; j++) {
                if ((m->parts[j].type == CM_PART_TEXT || m->parts[j].type == CM_PART_JSON) &&
                    m->parts[j].as.text.data != NULL) {
                    yyjson_mut_val *sb = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, sb, "type", "text");
                    cm_yy_add_view(doc, sb, "text", m->parts[j].as.text);
                    yyjson_mut_arr_add_val(sys_arr, sb);
                }
            }
            continue;
        }

        if (m->role == CM_ROLE_TOOL) {
            /* Anthropic requires strictly alternating user/assistant turns; reuse trailing user content array if consecutive. */
            yyjson_mut_val *carr = NULL;
            if (last_role != NULL && strcmp(last_role, "user") == 0 && last_carr != NULL) {
                carr = last_carr;
            } else {
                yyjson_mut_val *mobj = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, mobj, "role", "user");
                carr = yyjson_mut_arr(doc);
                yyjson_mut_obj_add_val(doc, mobj, "content", carr);
                yyjson_mut_arr_add_val(msgs, mobj);
                last_role = "user";
                last_carr = carr;
            }
            while (i < req->message_count && req->messages[i].role == CM_ROLE_TOOL) {
                const cm_message_t *tm = &req->messages[i];
                yyjson_mut_val *tr = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, tr, "type", "tool_result");
                cm_yy_add_view(doc, tr, "tool_use_id", tm->tool_call_id);
                bool has_media = false;
                for (size_t j = 0; j < tm->part_count; j++) {
                    if (tm->parts[j].type == CM_PART_IMAGE_URL ||
                        tm->parts[j].type == CM_PART_IMAGE_DATA ||
                        tm->parts[j].type == CM_PART_FILE_URL ||
                        tm->parts[j].type == CM_PART_FILE_DATA) {
                        has_media = true;
                        break;
                    }
                }
                if (has_media) {
                    /* Encode structured content array when tool results contain images or documents. */
                    yyjson_mut_val *tarr = yyjson_mut_arr(doc);
                    for (size_t j = 0; j < tm->part_count; j++) {
                        const cm_content_part_t *tp = &tm->parts[j];
                        if ((tp->type == CM_PART_TEXT || tp->type == CM_PART_JSON) &&
                            tp->as.text.data != NULL) {
                            yyjson_mut_val *tb = yyjson_mut_obj(doc);
                            yyjson_mut_obj_add_strcpy(doc, tb, "type", "text");
                            cm_yy_add_view(doc, tb, "text", tp->as.text);
                            yyjson_mut_arr_add_val(tarr, tb);
                        } else if (tp->type == CM_PART_IMAGE_URL || tp->type == CM_PART_IMAGE_DATA ||
                                   tp->type == CM_PART_FILE_URL || tp->type == CM_PART_FILE_DATA) {
                            if (!encode_ant_media_block(doc, tarr, tp, a)) {
                                yyjson_mut_doc_free(doc);
                                cm_http_request_free_common(out);
                                if (error != NULL) error->code = CM_ERR_NO_MEMORY;
                                return CM_ERR_NO_MEMORY;
                            }
                        }
                    }
                    yyjson_mut_obj_add_val(doc, tr, "content", tarr);
                } else {
                    size_t tlen = 0;
                    char *tbuf = cm_msg_concat_text(a, tm, &tlen);
                    if (tbuf == NULL) {
                        yyjson_mut_doc_free(doc);
                        cm_http_request_free_common(out);
                        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
                        return CM_ERR_NO_MEMORY;
                    }
                    yyjson_mut_obj_add_strncpy(doc, tr, "content", tbuf, tlen);
                    a->free_fn(a->ctx, tbuf);
                }
                yyjson_mut_arr_add_val(carr, tr);
                i++;
            }
            i--; /* Outer for-loop will increment i past the last merged tool message. */
            continue;
        }

        const char *wire_role = (m->role == CM_ROLE_ASSISTANT) ? "assistant" : "user";
        yyjson_mut_val *carr = yyjson_mut_arr(doc);
        if (!encode_ant_user_or_asst_parts(doc, carr, m, a, &alc)) {
            yyjson_mut_doc_free(doc);
            cm_http_request_free_common(out);
            if (error != NULL) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
        if (yyjson_mut_arr_size(carr) == 0) {
            continue;
        }
        if (last_role != NULL && strcmp(last_role, wire_role) == 0 && last_carr != NULL) {
            size_t add_n = yyjson_mut_arr_size(carr);
            for (size_t k = 0; k < add_n; k++) {
                yyjson_mut_val *blk = yyjson_mut_arr_remove_first(carr);
                if (blk != NULL) yyjson_mut_arr_add_val(last_carr, blk);
            }
        } else {
            yyjson_mut_val *mobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, mobj, "role", wire_role);
            yyjson_mut_obj_add_val(doc, mobj, "content", carr);
            yyjson_mut_arr_add_val(msgs, mobj);
            last_role = wire_role;
            last_carr = carr;
        }
    }

    if (yyjson_mut_arr_size(sys_arr) > 0) {
        yyjson_mut_obj_add_val(doc, root, "system", sys_arr);
    }
    yyjson_mut_obj_add_val(doc, root, "messages", msgs);

    const cm_generation_options_t *o = &req->options;
    if (o->has_temperature) yyjson_mut_obj_add_real(doc, root, "temperature", o->temperature);
    if (o->has_top_p) yyjson_mut_obj_add_real(doc, root, "top_p", o->top_p);
    if (o->stop_sequence_count > 0 && o->stop_sequences != NULL) {
        yyjson_mut_val *stops = yyjson_mut_arr(doc);
        for (size_t i = 0; i < o->stop_sequence_count; i++) {
            cm_yy_arr_add_view(doc, stops, o->stop_sequences[i]);
        }
        yyjson_mut_obj_add_val(doc, root, "stop_sequences", stops);
    }

    if (req->tool_count > 0 && req->tools != NULL) {
        yyjson_mut_val *tarr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, tobj, "name", t->name);
            if (t->description.data != NULL && t->description.len > 0) {
                cm_yy_add_view(doc, tobj, "description", t->description);
            }
            yyjson_doc *sdoc = cm_yy_read_view(t->parameters_json_schema, &alc);
            yyjson_mut_val *schema = sdoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(sdoc)) : NULL;
            if (sdoc) yyjson_doc_free(sdoc);
            if (schema == NULL) {
                schema = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, schema, "type", "object");
            }
            yyjson_mut_obj_add_val(doc, tobj, "input_schema", schema);
            yyjson_mut_arr_add_val(tarr, tobj);
        }
        yyjson_mut_obj_add_val(doc, root, "tools", tarr);

        /* Map unified tool_choice modes to Anthropic's auto / any / tool / none objects. */
        yyjson_mut_val *tc = yyjson_mut_obj(doc);
        switch (req->tool_choice.type) {
            case CM_TOOL_CHOICE_NONE:
                yyjson_mut_obj_add_strcpy(doc, tc, "type", "none");
                break;
            case CM_TOOL_CHOICE_REQUIRED:
                yyjson_mut_obj_add_strcpy(doc, tc, "type", "any");
                break;
            case CM_TOOL_CHOICE_NAMED:
                yyjson_mut_obj_add_strcpy(doc, tc, "type", "tool");
                cm_yy_add_view(doc, tc, "name", req->tool_choice.function_name);
                break;
            case CM_TOOL_CHOICE_AUTO:
            default:
                yyjson_mut_obj_add_strcpy(doc, tc, "type", "auto");
                break;
        }
        yyjson_mut_obj_add_val(doc, root, "tool_choice", tc);
    }

    /* Structured output uses Anthropic's output_config.format.type = "json_schema". */
    bool is_json_mode = false;
    yyjson_mut_val *schema = cm_extract_json_schema(req->response_format_json, doc, &alc, &is_json_mode);
    if (schema != NULL) {
        yyjson_mut_val *ocfg = yyjson_mut_obj(doc);
        yyjson_mut_val *fmt = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, fmt, "type", "json_schema");
        yyjson_mut_obj_add_val(doc, fmt, "schema", schema);
        yyjson_mut_obj_add_val(doc, ocfg, "format", fmt);
        yyjson_mut_obj_add_val(doc, root, "output_config", ocfg);
    }

    /* Merge request-level and model-level Anthropic provider overrides (e.g., thinking budget). */
    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "anthropic", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "anthropic", &alc);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (out->body == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    /* Inject Content-Type, anthropic-version, and optional x-api-key authentication header. */
    bool has_key = (cred != NULL && cred->raw_secret != NULL && cred->raw_secret_len > 0);
    size_t hcount = has_key ? 3 : 2;
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcount);
    if (out->headers == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hcount);
    out->header_count = hcount;
    out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    out->headers[1] = cm_str_dup_n(a, "anthropic-version: " CM_ANTHROPIC_VERSION,
                                   19 + sizeof(CM_ANTHROPIC_VERSION) - 1);
    if (has_key) {
        out->headers[2] = cm_str_cat_n(a, "x-api-key: ", 11,
                                       cred->raw_secret, cred->raw_secret_len);
    }
    for (size_t i = 0; i < hcount; i++) {
        if (out->headers[i] == NULL) {
            cm_http_request_free_common(out);
            if (error != NULL) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    return CM_OK;
}

/**
 * @brief Releases an HTTP request previously encoded by ant_encode_request().
 *
 * @param adapter_ctx Adapter context (unused).
 * @param req         HTTP request to free and scrub.
 */
static void ant_free_http_request(void *adapter_ctx, cm_http_request_t *req) {
    (void)adapter_ctx;
    cm_http_request_free_common(req);
}

/* -------------------------------------------------------------------------- */
/* Error and Response Decoding                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Decodes an Anthropic HTTP error body into a unified cm_error_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response containing status code and optional JSON error body.
 * @param error       Output error struct to populate.
 * @return Mapped cm_status_t derived from the HTTP status code.
 */
/** @brief Refine HTTP/stream status code using Anthropic error.type string. */
static cm_status_t map_ant_error_status(cm_status_t base, cm_str_view_t pcode) {
    if (cm_str_view_eq(pcode, CM_STR_LIT("authentication_error")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("permission_error"))) {
        return CM_ERR_AUTH;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("rate_limit_error"))) {
        return CM_ERR_RATE_LIMIT;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("billing_error")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("insufficient_quota"))) {
        return CM_ERR_QUOTA;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("invalid_request_error")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("request_too_large"))) {
        return CM_ERR_PROTOCOL;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("overloaded_error"))) {
        return CM_ERR_PROVIDER;
    }
    return base != CM_OK ? base : CM_ERR_PROVIDER;
}

static cm_status_t ant_decode_error(
    void *adapter_ctx,
    const cm_http_response_t *http,
    cm_error_t *error)
{
    (void)adapter_ctx;
    if (http == NULL || error == NULL) return CM_OK;
    cm_status_t status = cm_status_from_http(http->http_status);
    const cm_allocator_t *a = cm_error_allocator(error);
    yyjson_alc alc = cm_yyjson_alc_from(a);
    yyjson_doc *doc = (http->body && http->body_len > 0)
        ? yyjson_read_opts((char *)(uintptr_t)http->body, http->body_len, 0, &alc, NULL)
        : NULL;

    const char *msg = NULL, *pcode = NULL;
    size_t msg_len = 0, pcode_len = 0;
    cm_str_view_t rid = {0};
    if (doc != NULL) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_obj(root)) {
            rid = yy_v(yyjson_obj_get(root, "request_id"));
            yyjson_val *err = yyjson_obj_get(root, "error");
            if (err && yyjson_is_obj(err)) {
                cm_str_view_t t = yy_v(yyjson_obj_get(err, "type"));
                cm_str_view_t m = yy_v(yyjson_obj_get(err, "message"));
                pcode = t.data; pcode_len = t.len;
                msg = m.data; msg_len = m.len;
                if (t.data && t.len > 0) {
                    status = map_ant_error_status(status, t);
                }
            }
        }
    }
    cm_populate_error_common(error, http, status, pcode, pcode_len, msg, msg_len,
                             rid.data, rid.len);
    if (doc) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Decodes a non-streaming Anthropic Messages JSON response into cm_result_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response returned by the transport layer.
 * @param out         Output unified result structure.
 * @param allocator   Allocator for result strings and tool call arrays.
 * @param error       Optional error object populated on protocol or provider failure.
 * @return CM_OK on success, or CM_ERR_PROTOCOL / CM_ERR_PROVIDER on failure.
 */
static cm_status_t ant_decode_response(
    void *adapter_ctx,
    const cm_http_response_t *http,
    cm_result_t *out,
    const cm_allocator_t *allocator,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    out->op_type = CM_OP_CHAT;
    out->allocator = cm_resolve_allocator(allocator);
    out->finish_reason = CM_FINISH_STOP;

    yyjson_alc alc = cm_yyjson_alc_from(out->allocator);
    yyjson_doc *doc = (http->body && http->body_len > 0)
        ? yyjson_read_opts((char *)(uintptr_t)http->body, http->body_len, 0, &alc, NULL)
        : NULL;
    if (doc == NULL) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse anthropic response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error) error->code = CM_ERR_PROTOCOL;
        return CM_ERR_PROTOCOL;
    }

    /* Anthropic may return an error envelope with HTTP 200; dispatch to error decoder. */
    cm_str_view_t rtype = yy_v(yyjson_obj_get(root, "type"));
    if (rtype.data && rtype.len == 5 && memcmp(rtype.data, "error", 5) == 0) {
        yyjson_doc_free(doc);
        ant_decode_error(NULL, http, error);
        if (error && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    cm_str_view_t id = yy_v(yyjson_obj_get(root, "id"));
    if (id.data && id.len > 0) {
        size_t n = id.len < sizeof(out->request_id_buf) - 1 ? id.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, id.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }
    static const char *const meta_keys[] = { "model", "stop_reason", "stop_sequence" };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    yyjson_val *sr = yyjson_obj_get(root, "stop_reason");
    if (sr && yyjson_is_str(sr)) out->finish_reason = map_ant_stop(yyjson_get_str(sr));

    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (usage && yyjson_is_obj(usage)) {
        yyjson_val *it = yyjson_obj_get(usage, "input_tokens");
        yyjson_val *ot = yyjson_obj_get(usage, "output_tokens");
        yyjson_val *cc = yyjson_obj_get(usage, "cache_creation_input_tokens");
        yyjson_val *cr = yyjson_obj_get(usage, "cache_read_input_tokens");
        uint64_t raw_in = it ? yyjson_get_uint(it) : 0;
        uint64_t cache_create = cc ? yyjson_get_uint(cc) : 0;
        uint64_t cache_read = cr ? yyjson_get_uint(cr) : 0;
        out->usage.input_tokens = raw_in + cache_create + cache_read;
        out->usage.output_tokens = ot ? yyjson_get_uint(ot) : 0;
        out->usage.total_tokens = out->usage.input_tokens + out->usage.output_tokens;
        out->usage.cached_tokens = cache_read;
        out->usage.available = true;
    }

    yyjson_val *content = yyjson_obj_get(root, "content");
    if (yyjson_is_arr(content)) {
        size_t n = yyjson_arr_size(content);
        size_t tc_cap = 0;
        size_t text_len = 0;
        size_t think_len = 0;
        char *think_buf = NULL;

        for (size_t i = 0; i < n; i++) {
            yyjson_val *blk = yyjson_arr_get(content, i);
            const char *bt = yyjson_get_str(yyjson_obj_get(blk, "type"));
            if (!bt) continue;
            if (strcmp(bt, "text") == 0) {
                cm_str_view_t tv = yy_v(yyjson_obj_get(blk, "text"));
                cm_str_append_n(out->allocator, &out->text_buf, &text_len, tv.data, tv.len);
            } else if (strcmp(bt, "thinking") == 0) {
                /* Accumulate thinking text and preserve the verification signature if present. */
                cm_str_view_t th = yy_v(yyjson_obj_get(blk, "thinking"));
                cm_str_view_t sig = yy_v(yyjson_obj_get(blk, "signature"));
                cm_str_append_n(out->allocator, &think_buf, &think_len, th.data, th.len);
                if (sig.data && sig.len > 0) {
                    out->thinking_signature = cm_result_store_str(out, sig.data, sig.len);
                }
            } else if (strcmp(bt, "redacted_thinking") == 0) {
                /* Store opaque redacted_thinking payload in thinking_signature for round-tripping. */
                cm_str_view_t rdata = yy_v(yyjson_obj_get(blk, "data"));
                if (rdata.data && rdata.len > 0 && out->thinking_signature.data == NULL) {
                    out->thinking_signature = cm_result_store_str(out, rdata.data, rdata.len);
                }
            } else if (strcmp(bt, "tool_use") == 0) {
                tc_cap++;
            }
        }
        if (out->text_buf != NULL) {
            out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = text_len };
        }
        if (think_buf != NULL) {
            out->thinking_text = cm_result_store_str(out, think_buf, think_len);
            out->allocator->free_fn(out->allocator->ctx, think_buf);
        }
        if (tc_cap > 0) {
            out->tool_calls = out->allocator->malloc_fn(
                out->allocator->ctx, sizeof(cm_tool_call_t) * tc_cap);
            if (out->tool_calls != NULL) {
                memset(out->tool_calls, 0, sizeof(cm_tool_call_t) * tc_cap);
                size_t idx = 0;
                for (size_t i = 0; i < n; i++) {
                    yyjson_val *blk = yyjson_arr_get(content, i);
                    const char *bt = yyjson_get_str(yyjson_obj_get(blk, "type"));
                    if (!bt || strcmp(bt, "tool_use") != 0) continue;
                    cm_str_view_t tid = yy_v(yyjson_obj_get(blk, "id"));
                    cm_str_view_t tnm = yy_v(yyjson_obj_get(blk, "name"));
                    out->tool_calls[idx].id = cm_result_store_str(out, tid.data, tid.len);
                    out->tool_calls[idx].name = cm_result_store_str(out, tnm.data, tnm.len);
                    yyjson_val *inp = yyjson_obj_get(blk, "input");
                    if (inp) {
                        size_t jlen = 0;
                        char *j = yyjson_val_write_opts(inp, 0, &alc, &jlen, NULL);
                        if (j) {
                            out->tool_calls[idx].arguments_json = cm_result_store_str(out, j, jlen);
                            out->allocator->free_fn(out->allocator->ctx, j);
                        }
                    } else {
                        out->tool_calls[idx].arguments_json = cm_result_store_str(out, "{}", 2);
                    }
                    idx++;
                }
                out->tool_call_count = idx;
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/* -------------------------------------------------------------------------- */
/* SSE Streaming State and Event Decoding                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief Allocates and initializes per-stream state for Anthropic SSE decoding.
 *
 * @param adapter_ctx      Adapter context (unused).
 * @param allocator        Allocator for stream state and dynamic block buffers.
 * @param out_stream_state Output pointer receiving the allocated state handle.
 * @param error            Optional error object populated on allocation failure.
 * @return CM_OK on success, or CM_ERR_NO_MEMORY on allocation failure.
 */
static cm_status_t ant_stream_state_create(
    void *adapter_ctx, const cm_allocator_t *allocator,
    void **out_stream_state, cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    ant_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
    if (!st) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(st, 0, sizeof(*st));
    st->allocator = a;
    st->alc = cm_yyjson_alc_from(a);
    *out_stream_state = st;
    return CM_OK;
}

/**
 * @brief Frees all per-block buffers and destroys an Anthropic stream state handle.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle created by ant_stream_state_create().
 */
static void ant_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    ant_stream_state_t *st = (ant_stream_state_t *)stream_state;
    if (!st) return;
    const cm_allocator_t *a = st->allocator;
    for (size_t i = 0; i < st->block_count; i++) {
        a->free_fn(a->ctx, st->blocks[i].id);
        a->free_fn(a->ctx, st->blocks[i].name);
        a->free_fn(a->ctx, st->blocks[i].args);
    }
    a->free_fn(a->ctx, st);
}

/**
 * @brief Emits fallback usage and finish events if the stream stopped without message_delta.
 *
 * @param st       Anthropic stream decoder state.
 * @param emit     Callback invoked for emitted terminal events.
 * @param emit_ctx Opaque caller context passed to @p emit.
 * @return CM_OK on success, or CM_ERR_CANCELLED if @p emit stops the stream.
 */
static cm_status_t ant_emit_fallback_terminal(
    ant_stream_state_t *st, cm_event_emit_fn emit, void *emit_ctx)
{
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};

    for (size_t i = 0; i < st->block_count; i++) {
        if (st->blocks[i].kind == BLK_TOOL_USE && !st->blocks[i].ready_emitted &&
            st->blocks[i].name != NULL) {
            st->blocks[i].ready_emitted = true;
            cm_event_t ev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
            if (st->blocks[i].id) ev.as.tool_call.id = cm_str_from_cstr(st->blocks[i].id);
            ev.as.tool_call.name = cm_str_from_cstr(st->blocks[i].name);
            if (st->blocks[i].args) {
                ev.as.tool_call.arguments_json = (cm_str_view_t){
                    .data = st->blocks[i].args, .len = st->blocks[i].args_len
                };
            } else {
                ev.as.tool_call.arguments_json = CM_STR_LIT("{}");
            }
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                return CM_ERR_CANCELLED;
            }
        }
    }

    if (st->usage.available && !st->usage_emitted) {
        if (st->usage.total_tokens == 0) {
            st->usage.total_tokens = st->usage.input_tokens + st->usage.output_tokens;
        }
        st->usage_emitted = true;
        cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
        uev.as.usage = st->usage;
        if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    if (!st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
        fev.as.finish_reason = st->saw_tool_use ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP;
        if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    return CM_OK;
}

/**
 * @brief Decodes a single Anthropic SSE event frame and emits unified stream events.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by ant_stream_state_create().
 * @param sse          Parsed SSE frame containing optional event name and JSON data.
 * @param emit         Callback invoked for each decoded unified stream event.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object populated on parse or mid-stream provider errors.
 * @return CM_OK on success, CM_ERR_CANCELLED if @p emit stops the stream, or an error code.
 */
static cm_status_t ant_decode_stream_event(
    void *adapter_ctx, void *stream_state, const cm_sse_event_t *sse,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx;
    ant_stream_state_t *st = (ant_stream_state_t *)stream_state;
    if (!st || !sse || !sse->data) return CM_OK;

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse anthropic SSE JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return CM_OK; }
    st->saw_event = true;

    const char *ev_type = sse->event;
    if (!ev_type) ev_type = yyjson_get_str(yyjson_obj_get(root, "type"));
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};

    /* Handle mid-stream error events delivered inside SSE frames. */
    if (ev_type && strcmp(ev_type, "error") == 0) {
        yyjson_val *err = yyjson_obj_get(root, "error");
        cm_str_view_t msg = err ? yy_v(yyjson_obj_get(err, "message")) : (cm_str_view_t){0};
        cm_str_view_t pcode = err ? yy_v(yyjson_obj_get(err, "type")) : (cm_str_view_t){0};
        cm_status_t est = map_ant_error_status(CM_ERR_PROVIDER, pcode);
        if (error) {
            error->code = est;
            cm_error_set_provider_code_n(error, pcode.data, pcode.len);
            cm_error_set_message_n(error, msg.data, msg.len);
        }
        yyjson_doc_free(doc);
        return est;
    } else if (ev_type && strcmp(ev_type, "message_start") == 0) {
        /* Capture the request/message ID and initial input/cached token counts. */
        yyjson_val *msg = yyjson_obj_get(root, "message");
        if (msg && yyjson_is_obj(msg)) {
            cm_str_view_t id = yy_v(yyjson_obj_get(msg, "id"));
            if (id.data && id.len > 0) {
                size_t n = id.len < sizeof(st->req_id) - 1 ? id.len : sizeof(st->req_id) - 1;
                memcpy(st->req_id, id.data, n);
                st->req_id[n] = '\0';
                st->req_id_len = n;
            }
            yyjson_val *u = yyjson_obj_get(msg, "usage");
            if (u) {
                yyjson_val *it = yyjson_obj_get(u, "input_tokens");
                yyjson_val *ot = yyjson_obj_get(u, "output_tokens");
                yyjson_val *cc = yyjson_obj_get(u, "cache_creation_input_tokens");
                yyjson_val *cr = yyjson_obj_get(u, "cache_read_input_tokens");
                if (it) st->raw_input_tokens = yyjson_get_uint(it);
                if (cc) st->cache_creation_tokens = yyjson_get_uint(cc);
                if (cr) st->cache_read_tokens = yyjson_get_uint(cr);
                if (ot) st->usage.output_tokens = yyjson_get_uint(ot);
                st->usage.input_tokens = st->raw_input_tokens + st->cache_creation_tokens + st->cache_read_tokens;
                st->usage.cached_tokens = st->cache_read_tokens;
                st->usage.total_tokens = st->usage.input_tokens + st->usage.output_tokens;
                st->usage.available = true;
            }
        }
    } else if (ev_type && strcmp(ev_type, "content_block_start") == 0) {
        uint64_t idx = yyjson_get_uint(yyjson_obj_get(root, "index"));
        yyjson_val *cb = yyjson_obj_get(root, "content_block");
        if (idx < CM_ANTHROPIC_MAX_BLOCKS && cb) {
            while (st->block_count <= idx) {
                memset(&st->blocks[st->block_count], 0, sizeof(st->blocks[0]));
                st->block_count++;
            }
            const char *bt = yyjson_get_str(yyjson_obj_get(cb, "type"));
            if (bt && strcmp(bt, "tool_use") == 0) {
                st->saw_tool_use = true;
                st->blocks[idx].kind = BLK_TOOL_USE;
                cm_str_view_t id = yy_v(yyjson_obj_get(cb, "id"));
                cm_str_view_t nm = yy_v(yyjson_obj_get(cb, "name"));
                st->blocks[idx].id = cm_str_dup_n(st->allocator, id.data, id.len);
                st->blocks[idx].name = cm_str_dup_n(st->allocator, nm.data, nm.len);
                /* Some relays include pre-populated input object in content_block_start. */
                yyjson_val *init_inp = yyjson_obj_get(cb, "input");
                if (init_inp && yyjson_is_obj(init_inp) && yyjson_obj_size(init_inp) > 0) {
                    size_t jlen = 0;
                    char *j = yyjson_val_write_opts(init_inp, 0, &st->alc, &jlen, NULL);
                    if (j) {
                        st->blocks[idx].args = j;
                        st->blocks[idx].args_len = jlen;
                    }
                }
                cm_event_t ev = {0};
                ev.type = CM_EVENT_TOOL_CALL_START;
                ev.request_id = req_id_v;
                if (st->blocks[idx].id) ev.as.tool_call.id = cm_str_from_cstr(st->blocks[idx].id);
                if (st->blocks[idx].name) ev.as.tool_call.name = cm_str_from_cstr(st->blocks[idx].name);
                if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            } else if (bt && strcmp(bt, "thinking") == 0) {
                st->blocks[idx].kind = BLK_THINKING;
            } else if (bt && strcmp(bt, "redacted_thinking") == 0) {
                /* Emit redacted_thinking payload immediately as a thinking signature event. */
                st->blocks[idx].kind = BLK_THINKING;
                cm_str_view_t rdata = yy_v(yyjson_obj_get(cb, "data"));
                if (rdata.data && rdata.len > 0) {
                    cm_event_t ev = { .type = CM_EVENT_THINKING_SIGNATURE, .request_id = req_id_v };
                    ev.as.text = rdata;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            } else {
                st->blocks[idx].kind = BLK_TEXT;
            }
        }
    } else if (ev_type && strcmp(ev_type, "content_block_delta") == 0) {
        uint64_t idx = yyjson_get_uint(yyjson_obj_get(root, "index"));
        yyjson_val *delta = yyjson_obj_get(root, "delta");
        if (delta && yyjson_is_obj(delta)) {
            const char *dt = yyjson_get_str(yyjson_obj_get(delta, "type"));
            if (dt && strcmp(dt, "text_delta") == 0) {
                cm_str_view_t txt = yy_v(yyjson_obj_get(delta, "text"));
                if (txt.data && txt.len > 0) {
                    cm_event_t ev = { .type = CM_EVENT_TEXT_DELTA, .request_id = req_id_v };
                    ev.as.text = txt;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            } else if (dt && strcmp(dt, "thinking_delta") == 0) {
                cm_str_view_t th = yy_v(yyjson_obj_get(delta, "thinking"));
                if (th.data && th.len > 0) {
                    cm_event_t ev = { .type = CM_EVENT_THINKING_DELTA, .request_id = req_id_v };
                    ev.as.text = th;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            } else if (dt && strcmp(dt, "signature_delta") == 0) {
                cm_str_view_t sig = yy_v(yyjson_obj_get(delta, "signature"));
                if (sig.data && sig.len > 0) {
                    cm_event_t ev = { .type = CM_EVENT_THINKING_SIGNATURE, .request_id = req_id_v };
                    ev.as.text = sig;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            } else if (dt && strcmp(dt, "input_json_delta") == 0 && idx < st->block_count) {
                /* Append partial JSON argument chunks and emit incremental tool call delta. */
                cm_str_view_t pj = yy_v(yyjson_obj_get(delta, "partial_json"));
                if (pj.data && pj.len > 0) {
                    cm_str_append_n(st->allocator, &st->blocks[idx].args,
                                    &st->blocks[idx].args_len, pj.data, pj.len);
                    cm_event_t ev = { .type = CM_EVENT_TOOL_CALL_DELTA, .request_id = req_id_v };
                    if (st->blocks[idx].id) ev.as.tool_call.id = cm_str_from_cstr(st->blocks[idx].id);
                    if (st->blocks[idx].name) ev.as.tool_call.name = cm_str_from_cstr(st->blocks[idx].name);
                    ev.as.tool_call.arguments_json = pj;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            }
        }
    } else if (ev_type && strcmp(ev_type, "content_block_stop") == 0) {
        /* Finalize accumulated tool_use arguments when its content block closes. */
        uint64_t idx = yyjson_get_uint(yyjson_obj_get(root, "index"));
        if (idx < st->block_count && st->blocks[idx].kind == BLK_TOOL_USE &&
            !st->blocks[idx].ready_emitted) {
            st->blocks[idx].ready_emitted = true;
            cm_event_t ev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
            if (st->blocks[idx].id) ev.as.tool_call.id = cm_str_from_cstr(st->blocks[idx].id);
            if (st->blocks[idx].name) ev.as.tool_call.name = cm_str_from_cstr(st->blocks[idx].name);
            if (st->blocks[idx].args) {
                ev.as.tool_call.arguments_json = (cm_str_view_t){
                    .data = st->blocks[idx].args, .len = st->blocks[idx].args_len
                };
            } else {
                ev.as.tool_call.arguments_json = CM_STR_LIT("{}");
            }
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (ev_type && strcmp(ev_type, "message_delta") == 0) {
        /* Update cumulative usage (preserving message_start input_tokens if omitted) and emit finish reason. */
        yyjson_val *u = yyjson_obj_get(root, "usage");
        if (u) {
            yyjson_val *it = yyjson_obj_get(u, "input_tokens");
            yyjson_val *ot = yyjson_obj_get(u, "output_tokens");
            yyjson_val *cc = yyjson_obj_get(u, "cache_creation_input_tokens");
            yyjson_val *cr = yyjson_obj_get(u, "cache_read_input_tokens");
            if (it) st->raw_input_tokens = yyjson_get_uint(it);
            if (cc) st->cache_creation_tokens = yyjson_get_uint(cc);
            if (cr) st->cache_read_tokens = yyjson_get_uint(cr);
            if (ot) st->usage.output_tokens = yyjson_get_uint(ot);
            st->usage.input_tokens = st->raw_input_tokens + st->cache_creation_tokens + st->cache_read_tokens;
            st->usage.cached_tokens = st->cache_read_tokens;
            st->usage.total_tokens = st->usage.input_tokens + st->usage.output_tokens;
            st->usage.available = true;
            st->usage_emitted = true;
            cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
            uev.as.usage = st->usage;
            if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
        yyjson_val *delta = yyjson_obj_get(root, "delta");
        if (delta) {
            yyjson_val *sr = yyjson_obj_get(delta, "stop_reason");
            if (sr && yyjson_is_str(sr)) {
                st->finish_emitted = true;
                cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
                fev.as.finish_reason = map_ant_stop(yyjson_get_str(sr));
                if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            }
        }
    } else if (ev_type && strcmp(ev_type, "message_stop") == 0) {
        cm_status_t trc = ant_emit_fallback_terminal(st, emit, emit_ctx);
        yyjson_doc_free(doc);
        return trc;
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Finalizes an Anthropic SSE stream when the transport reaches EOF.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle (unused).
 * @param emit         Event emission callback (unused).
 * @param emit_ctx     Caller context (unused).
 * @param error        Optional error object (unused).
 * @return CM_OK.
 */
static cm_status_t ant_stream_state_finish(
    void *adapter_ctx, void *stream_state,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx; (void)error;
    ant_stream_state_t *st = (ant_stream_state_t *)stream_state;
    if (st && st->saw_event) {
        return ant_emit_fallback_terminal(st, emit, emit_ctx);
    }
    return CM_OK;
}

/**
 * @brief Destroys adapter-level resources (no-op for stateless Anthropic adapter).
 *
 * @param adapter_ctx Adapter context (unused).
 */
static void ant_destroy(void *adapter_ctx) { (void)adapter_ctx; }

/* -------------------------------------------------------------------------- */
/* Adapter VTable and Registration                                            */
/* -------------------------------------------------------------------------- */

/** @brief Protocol adapter virtual table for Anthropic Messages. */
static const cm_protocol_adapter_vtable_t g_anthropic_vtable = {
    .abi_version = 3,
    .name = { .data = "anthropic", .len = 9 },
    .protocol = CM_PROTOCOL_ANTHROPIC,
    .stream_framing = CM_STREAM_FRAMING_SSE,
    .encode_request = ant_encode_request,
    .decode_response = ant_decode_response,
    .decode_error = ant_decode_error,
    .free_http_request = ant_free_http_request,
    .stream_state_create = ant_stream_state_create,
    .decode_stream_event = ant_decode_stream_event,
    .stream_state_finish = ant_stream_state_finish,
    .stream_state_destroy = ant_stream_state_destroy,
    .destroy = ant_destroy,
};

/**
 * @brief Registers the Anthropic Messages adapter with the global registry.
 */
void cm_anthropic_adapter_register(void) {
    cm_adapter_register(&g_anthropic_vtable);
}
