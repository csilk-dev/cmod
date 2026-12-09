/**
 * @file cm_openai_responses.c
 * @brief OpenAI Responses API protocol adapter.
 *
 * Targets the @c POST /responses endpoint using Bearer token authentication
 * and typed SSE event streaming (@c CM_STREAM_FRAMING_SSE).
 */
#include "cm_openai_responses.h"
#include "cm_adapter.h"
#include "cm_provider_common.h"
#include "cm_error_internal.h"
#include "cm_transport.h"
#include <yyjson.h>
#include <string.h>
#include <stdio.h>

#define CM_OPENAI_RESPONSES_PATH "/responses"
#define CM_RESP_MAX_PARALLEL_TOOLS 16

/**
 * @brief Per-stream state for decoding OpenAI Responses API SSE events.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator for tool slots and this state struct. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @c allocator. */
    char req_id[256];                /**< Response ID captured from @c response.created / @c in_progress. */
    size_t req_id_len;               /**< Byte length of @c req_id. */
    bool saw_event;                  /**< True once at least one non-error SSE JSON frame has been decoded. */
    bool usage_emitted;              /**< Guards against duplicate @c CM_EVENT_USAGE emission. */
    bool finish_emitted;             /**< Guards against duplicate @c CM_EVENT_FINISH emission. */
    bool emitted_tool;               /**< True if any @c function_call output item was observed. */

    /** Parallel tool-call slots keyed by Responses output @c item_id. */
    struct {
        char *item_id;               /**< Responses output item ID (e.g., "fc_..."). */
        char *call_id;               /**< Tool call ID passed back in @c function_call_output. */
        char *name;                  /**< Function name. */
        char *args;                  /**< Accumulated JSON argument deltas. */
        size_t args_len;             /**< Byte length of @c args. */
        bool started_emitted;        /**< True once @c CM_EVENT_TOOL_CALL_START was emitted. */
        bool ready_emitted;          /**< True once @c CM_EVENT_TOOL_CALL_READY was emitted. */
    } tools[CM_RESP_MAX_PARALLEL_TOOLS];
    size_t tool_count;               /**< Number of active slots in @c tools. */
} resp_stream_state_t;

/**
 * @brief Convert a yyjson string node to a @c cm_str_view_t (zero-copy).
 *
 * @param n Parsed yyjson value (may be NULL or non-string).
 * @return View referencing @p n's string buffer, or empty view.
 */
static cm_str_view_t rv(yyjson_val *n) {
    if (!n) return (cm_str_view_t){0};
    const char *s = yyjson_get_str(n);
    return s ? (cm_str_view_t){ .data = s, .len = yyjson_get_len(n) } : (cm_str_view_t){0};
}

/**
 * @brief Map a Responses API @c response object and tool flag to @c cm_finish_reason_t.
 *
 * @param resp_obj  Parsed @c response JSON object (may be NULL).
 * @param has_tools True when at least one @c function_call output item occurred.
 * @return Normalized @c cm_finish_reason_t.
 */
static cm_finish_reason_t map_resp_finish(yyjson_val *resp_obj, bool has_tools) {
    if (resp_obj && yyjson_is_obj(resp_obj)) {
        const char *st = yyjson_get_str(yyjson_obj_get(resp_obj, "status"));
        if (st && strcmp(st, "failed") == 0) return CM_FINISH_ERROR;
        if (st && strcmp(st, "incomplete") == 0) {
            yyjson_val *inc = yyjson_obj_get(resp_obj, "incomplete_details");
            const char *reason = (inc && yyjson_is_obj(inc))
                ? yyjson_get_str(yyjson_obj_get(inc, "reason")) : NULL;
            if (reason && strcmp(reason, "max_output_tokens") == 0) return CM_FINISH_LENGTH;
            if (reason && strcmp(reason, "content_filter") == 0) return CM_FINISH_CONTENT_FILTER;
        }
    }
    if (has_tools) return CM_FINISH_TOOL_CALL;
    return CM_FINISH_STOP;
}

/**
 * @brief Encode content parts of a user or assistant message for @c input[].
 *
 * Assistant text uses @c output_text, while user parts support @c input_text,
 * @c input_image (URL or data URI), @c input_file (URL or Base64 data URI),
 * and @c input_audio (Base64 + mapped format).
 *
 * @param doc     Mutable JSON document.
 * @param carr    Target @c content mutable array.
 * @param m       Source message.
 * @param a       Allocator used for temporary data URI / Base64 staging.
 * @param is_asst True when encoding an assistant history turn.
 * @return True on success, false on allocation failure.
 */
static bool encode_resp_input_parts(yyjson_mut_doc *doc, yyjson_mut_val *carr,
                                    const cm_message_t *m, const cm_allocator_t *a,
                                    bool is_asst) {
    /* Responses API distinguishes assistant history ("output_text") from user input ("input_text"). */
    const char *text_type = is_asst ? "output_text" : "input_text";
    for (size_t i = 0; i < m->part_count; i++) {
        const cm_content_part_t *p = &m->parts[i];
        if ((p->type == CM_PART_TEXT || p->type == CM_PART_JSON) && p->as.text.data) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", text_type);
            cm_yy_add_view(doc, item, "text", p->as.text);
            yyjson_mut_arr_add_val(carr, item);
        } else if (is_asst && p->type == CM_PART_REFUSAL && p->as.text.data) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "refusal");
            cm_yy_add_view(doc, item, "refusal", p->as.text);
            yyjson_mut_arr_add_val(carr, item);
        } else if (!is_asst && p->type == CM_PART_IMAGE_URL && p->as.media_url.url.data) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "input_image");
            cm_yy_add_view(doc, item, "image_url", p->as.media_url.url);
            if (p->as.media_url.detail.data && p->as.media_url.detail.len > 0) {
                cm_yy_add_view(doc, item, "detail", p->as.media_url.detail);
            }
            yyjson_mut_arr_add_val(carr, item);
        } else if (!is_asst && p->type == CM_PART_IMAGE_DATA && p->as.media_data.bytes.data) {
            size_t uri_len = 0;
            char *uri = cm_build_image_data_uri(a, &p->as.media_data, &uri_len);
            if (!uri) return false;
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "input_image");
            yyjson_mut_obj_add_strncpy(doc, item, "image_url", uri, uri_len);
            a->free_fn(a->ctx, uri);
            yyjson_mut_arr_add_val(carr, item);
        } else if (!is_asst && p->type == CM_PART_FILE_URL && p->as.media_url.url.data) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "input_file");
            cm_yy_add_view(doc, item, "file_url", p->as.media_url.url);
            yyjson_mut_arr_add_val(carr, item);
        } else if (!is_asst && p->type == CM_PART_FILE_DATA && p->as.media_data.bytes.data) {
            size_t uri_len = 0;
            char *uri = cm_build_media_data_uri(a, &p->as.media_data,
                                                CM_STR_LIT("application/pdf"), &uri_len);
            if (!uri) return false;
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "input_file");
            yyjson_mut_obj_add_strcpy(doc, item, "filename",
                                      cm_default_filename_for_mime(p->as.media_data.mime_type));
            yyjson_mut_obj_add_strncpy(doc, item, "file_data", uri, uri_len);
            a->free_fn(a->ctx, uri);
            yyjson_mut_arr_add_val(carr, item);
        } else if (!is_asst && p->type == CM_PART_AUDIO_DATA && p->as.media_data.bytes.data) {
            size_t b64_len = 0;
            char *b64 = cm_base64_encode(a, p->as.media_data.bytes.data,
                                         p->as.media_data.bytes.len, &b64_len);
            if (!b64) return false;
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_val *ia = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "input_audio");
            yyjson_mut_obj_add_strncpy(doc, ia, "data", b64, b64_len);
            yyjson_mut_obj_add_strcpy(doc, ia, "format",
                                      cm_audio_format_from_mime(p->as.media_data.mime_type));
            a->free_fn(a->ctx, b64);
            yyjson_mut_obj_add_val(doc, item, "input_audio", ia);
            yyjson_mut_arr_add_val(carr, item);
        }
    }
    return true;
}

/**
 * @brief Encode a @c CM_OP_CHAT operation into an OpenAI Responses HTTP POST request.
 *
 * Folds system/developer messages into @c instructions, encodes user/assistant/tool
 * turns as typed @c input[] items (@c message, @c function_call,
 * @c function_call_output), maps @c response_format_json into @c text.format,
 * merges @c "openai_responses" before @c "openai" provider options, and
 * injects @c Authorization: Bearer credentials.
 *
 * @param adapter_ctx Unused adapter context.
 * @param op          Operation descriptor (must be @c CM_OP_CHAT).
 * @param cred        Optional ephemeral credential for Bearer auth header.
 * @param out         Output HTTP request struct.
 * @param error       Optional error sink on unsupported operation or OOM.
 * @return @c CM_OK on success or an error status code.
 */
static cm_status_t resp_encode_request(
    void *adapter_ctx,
    const cm_operation_t *op,
    const cm_credential_t *cred,
    cm_http_request_t *out,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    if (op == NULL || op->op_type != CM_OP_CHAT || op->chat_request == NULL) {
        if (error) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "operation not supported by openai-responses");
        }
        return CM_ERR_UNSUPPORTED;
    }

    const cm_allocator_t *a = cm_resolve_allocator(op->allocator);
    yyjson_alc alc = cm_yyjson_alc_from(a);

    out->url = cm_url_join(a, op->base_url, CM_OPENAI_RESPONSES_PATH);
    if (!out->url) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->method = (char *)"POST";
    out->allocator = a;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
    if (!doc) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const cm_chat_request_t *req = op->chat_request;
    if (op->remote_model.data && op->remote_model.len > 0) {
        cm_yy_add_view(doc, root, "model", op->remote_model);
    }
    if (op->stream) {
        yyjson_mut_obj_add_bool(doc, root, "stream", true);
    }

    char *instr_buf = NULL;
    size_t instr_len = 0;
    yyjson_mut_val *input_arr = yyjson_mut_arr(doc);

    for (size_t i = 0; i < req->message_count; i++) {
        const cm_message_t *m = &req->messages[i];
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER) {
            /* Aggregate system and developer turns into the top-level "instructions" string. */
            size_t tlen = 0;
            char *tbuf = cm_msg_concat_text(a, m, &tlen);
            if (!tbuf) {
                if (instr_buf) a->free_fn(a->ctx, instr_buf);
                yyjson_mut_doc_free(doc);
                cm_http_request_free_common(out);
                if (error) error->code = CM_ERR_NO_MEMORY;
                return CM_ERR_NO_MEMORY;
            }
            if (tlen > 0) {
                if (instr_len > 0) cm_str_append_n(a, &instr_buf, &instr_len, "\n", 1);
                cm_str_append_n(a, &instr_buf, &instr_len, tbuf, tlen);
            }
            a->free_fn(a->ctx, tbuf);
            continue;
        }

        if (m->role == CM_ROLE_TOOL || (m->tool_call_id.data && m->tool_call_id.len > 0)) {
            /* Tool results map to standalone "function_call_output" input items keyed by call_id. */
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, item, "type", "function_call_output");
            cm_yy_add_view(doc, item, "call_id", m->tool_call_id);
            size_t tlen = 0;
            char *tbuf = cm_msg_concat_text(a, m, &tlen);
            if (!tbuf) {
                if (instr_buf) a->free_fn(a->ctx, instr_buf);
                yyjson_mut_doc_free(doc);
                cm_http_request_free_common(out);
                if (error) error->code = CM_ERR_NO_MEMORY;
                return CM_ERR_NO_MEMORY;
            }
            yyjson_mut_obj_add_strncpy(doc, item, "output", tbuf, tlen);
            a->free_fn(a->ctx, tbuf);
            yyjson_mut_arr_add_val(input_arr, item);
            continue;
        }

        bool is_asst = (m->role == CM_ROLE_ASSISTANT);
        if (is_asst && m->part_count > 0) {
            /* Round-trip assistant reasoning items before the assistant message item. */
            for (size_t j = 0; j < m->part_count; j++) {
                const cm_content_part_t *tp = &m->parts[j];
                if (tp->type != CM_PART_THINKING) continue;
                bool has_sig = (tp->as.thinking.signature.data && tp->as.thinking.signature.len > 0);
                bool has_txt = (tp->as.thinking.text.data && tp->as.thinking.text.len > 0);
                if (!has_sig && !has_txt) continue;
                yyjson_mut_val *ritem = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, ritem, "type", "reasoning");
                if (has_sig) {
                    cm_yy_add_view(doc, ritem, "encrypted_content", tp->as.thinking.signature);
                }
                yyjson_mut_val *sum_arr = yyjson_mut_arr(doc);
                if (has_txt) {
                    yyjson_mut_val *so = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, so, "type", "summary_text");
                    cm_yy_add_view(doc, so, "text", tp->as.thinking.text);
                    yyjson_mut_arr_add_val(sum_arr, so);
                }
                yyjson_mut_obj_add_val(doc, ritem, "summary", sum_arr);
                yyjson_mut_arr_add_val(input_arr, ritem);
            }
        }
        if (m->part_count > 0) {
            yyjson_mut_val *carr = yyjson_mut_arr(doc);
            if (!encode_resp_input_parts(doc, carr, m, a, is_asst)) {
                if (instr_buf) a->free_fn(a->ctx, instr_buf);
                yyjson_mut_doc_free(doc);
                cm_http_request_free_common(out);
                if (error) error->code = CM_ERR_NO_MEMORY;
                return CM_ERR_NO_MEMORY;
            }
            if (yyjson_mut_arr_size(carr) > 0) {
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, item, "type", "message");
                yyjson_mut_obj_add_strcpy(doc, item, "role", is_asst ? "assistant" : "user");
                yyjson_mut_obj_add_val(doc, item, "content", carr);
                yyjson_mut_arr_add_val(input_arr, item);
            }
        }
        if (is_asst && m->tool_call_count > 0 && m->tool_calls != NULL) {
            /* Assistant tool calls are emitted as separate "function_call" items in input[]. */
            for (size_t j = 0; j < m->tool_call_count; j++) {
                const cm_tool_call_t *tc = &m->tool_calls[j];
                yyjson_mut_val *fc = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, fc, "type", "function_call");
                if (tc->id.data && tc->id.len >= 3 && memcmp(tc->id.data, "fc_", 3) == 0) {
                    size_t id_len = tc->id.len > 64 ? 64 : tc->id.len;
                    yyjson_mut_obj_add_strncpy(doc, fc, "id", tc->id.data, id_len);
                } else if (tc->id.data && tc->id.len > 0) {
                    char fc_id[65];
                    size_t copy_len = tc->id.len > 61 ? 61 : tc->id.len;
                    memcpy(fc_id, "fc_", 3);
                    memcpy(fc_id + 3, tc->id.data, copy_len);
                    fc_id[3 + copy_len] = '\0';
                    yyjson_mut_obj_add_strncpy(doc, fc, "id", fc_id, 3 + copy_len);
                } else {
                    char fc_id[64];
                    int n = snprintf(fc_id, sizeof(fc_id), "fc_%zu_%zu", i, j);
                    if (n > 0) {
                        size_t len = (size_t)n < sizeof(fc_id) ? (size_t)n : sizeof(fc_id) - 1;
                        yyjson_mut_obj_add_strncpy(doc, fc, "id", fc_id, len);
                    }
                }
                cm_yy_add_view(doc, fc, "call_id", tc->id);
                cm_yy_add_view(doc, fc, "name", tc->name);
                if (tc->arguments_json.data && tc->arguments_json.len > 0) {
                    cm_yy_add_view(doc, fc, "arguments", tc->arguments_json);
                } else {
                    yyjson_mut_obj_add_strcpy(doc, fc, "arguments", "{}");
                }
                yyjson_mut_arr_add_val(input_arr, fc);
            }
        }
    }

    if (instr_buf && instr_len > 0) {
        yyjson_mut_obj_add_strncpy(doc, root, "instructions", instr_buf, instr_len);
    }
    if (instr_buf) a->free_fn(a->ctx, instr_buf);
    yyjson_mut_obj_add_val(doc, root, "input", input_arr);

    const cm_generation_options_t *o = &req->options;
    if (o->has_temperature) yyjson_mut_obj_add_real(doc, root, "temperature", o->temperature);
    if (o->has_top_p) yyjson_mut_obj_add_real(doc, root, "top_p", o->top_p);
    if (o->has_max_output_tokens || op->model_max_output_tokens > 0) {
        int64_t max_toks = o->has_max_output_tokens
            ? o->max_output_tokens : op->model_max_output_tokens;
        yyjson_mut_obj_add_int(doc, root, "max_output_tokens", max_toks);
    }

    if (req->tool_count > 0 && req->tools != NULL) {
        yyjson_mut_val *tarr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            cm_yy_add_view(doc, tobj, "name", t->name);
            if (t->description.data && t->description.len > 0) {
                cm_yy_add_view(doc, tobj, "description", t->description);
            }
            if (t->parameters_json_schema.data && t->parameters_json_schema.len > 0) {
                yyjson_doc *sdoc = cm_yy_read_view(t->parameters_json_schema, &alc);
                yyjson_mut_val *schema = sdoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(sdoc)) : NULL;
                if (sdoc) yyjson_doc_free(sdoc);
                if (schema) yyjson_mut_obj_add_val(doc, tobj, "parameters", schema);
            }
            if (t->strict) yyjson_mut_obj_add_bool(doc, tobj, "strict", true);
            yyjson_mut_arr_add_val(tarr, tobj);
        }
        yyjson_mut_obj_add_val(doc, root, "tools", tarr);

        switch (req->tool_choice.type) {
            case CM_TOOL_CHOICE_NONE:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "none");
                break;
            case CM_TOOL_CHOICE_REQUIRED:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "required");
                break;
            case CM_TOOL_CHOICE_NAMED:
                if (req->tool_choice.function_name.data && req->tool_choice.function_name.len > 0) {
                    yyjson_mut_val *tc = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, tc, "type", "function");
                    cm_yy_add_view(doc, tc, "name", req->tool_choice.function_name);
                    yyjson_mut_obj_add_val(doc, root, "tool_choice", tc);
                }
                break;
            case CM_TOOL_CHOICE_AUTO:
            default:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "auto");
                break;
        }
    }

    if (req->response_format_json.data && req->response_format_json.len > 0) {
        /* Responses API nests structured output settings under root.text.format. */
        bool is_json_mode = false;
        yyjson_mut_val *schema = cm_extract_json_schema(req->response_format_json, doc, &alc, &is_json_mode);
        if (schema != NULL || is_json_mode) {
            yyjson_mut_val *txt = yyjson_mut_obj(doc);
            yyjson_mut_val *fmt = yyjson_mut_obj(doc);
            if (schema != NULL) {
                char fmt_name[128];
                bool has_strict = false, strict_val = false;
                cm_extract_response_format_meta(req->response_format_json, &alc,
                                                fmt_name, sizeof(fmt_name),
                                                &has_strict, &strict_val);
                yyjson_mut_obj_add_strcpy(doc, fmt, "type", "json_schema");
                yyjson_mut_obj_add_strcpy(doc, fmt, "name",
                                          fmt_name[0] ? fmt_name : "response_schema");
                if (has_strict) {
                    yyjson_mut_obj_add_bool(doc, fmt, "strict", strict_val);
                }
                yyjson_mut_obj_add_val(doc, fmt, "schema", schema);
            } else {
                yyjson_mut_obj_add_strcpy(doc, fmt, "type", "json_object");
            }
            yyjson_mut_obj_add_val(doc, txt, "format", fmt);
            yyjson_mut_obj_add_val(doc, root, "text", txt);
        }
    }

    /* Merge more-specific "openai_responses" options before generic "openai" fallback,
     * and request-level overrides before model-level defaults. */
    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "openai_responses", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "openai_responses", &alc);
    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "openai", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "openai", &alc);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (!out->body) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    bool has_auth = (cred && cred->raw_secret && cred->raw_secret_len > 0);
    size_t hcnt = has_auth ? 2 : 1;
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcnt);
    if (!out->headers) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hcnt);
    out->header_count = hcnt;
    out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    if (has_auth) {
        /* Inject Bearer secret into a heap-allocated header scrubbed on free. */
        static const char bp[] = "Authorization: Bearer ";
        out->headers[1] = cm_str_cat_n(a, bp, sizeof(bp) - 1, cred->raw_secret, cred->raw_secret_len);
    }
    for (size_t i = 0; i < hcnt; i++) {
        if (!out->headers[i]) {
            cm_http_request_free_common(out);
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    return CM_OK;
}

/**
 * @brief Scrub sensitive headers and release HTTP request buffers.
 *
 * @param adapter_ctx Unused adapter context.
 * @param req         HTTP request populated by @c resp_encode_request().
 */
static void resp_free_http_request(void *adapter_ctx, cm_http_request_t *req) {
    (void)adapter_ctx;
    cm_http_request_free_common(req);
}

/**
 * @brief Decode an OpenAI Responses HTTP error payload into @p error.
 *
 * @param adapter_ctx Unused adapter context.
 * @param http        HTTP error response.
 * @param error       Error sink populated with status, provider code, and message.
 * @return Mapped @c cm_status_t corresponding to @c http->http_status.
 */
/** @brief Refine HTTP/stream error status using OpenAI error.code / error.type. */
static cm_status_t map_resp_error_status(cm_status_t base,
                                         cm_str_view_t code,
                                         cm_str_view_t type) {
    if (cm_str_view_eq(code, CM_STR_LIT("insufficient_quota")) ||
        cm_str_view_eq(type, CM_STR_LIT("insufficient_quota")) ||
        cm_str_view_eq(code, CM_STR_LIT("billing_hard_limit_reached")) ||
        cm_str_view_eq(type, CM_STR_LIT("billing_hard_limit_reached"))) {
        return CM_ERR_QUOTA;
    }
    if (cm_str_view_eq(code, CM_STR_LIT("invalid_api_key")) ||
        cm_str_view_eq(type, CM_STR_LIT("invalid_api_key")) ||
        cm_str_view_eq(code, CM_STR_LIT("authentication_error")) ||
        cm_str_view_eq(type, CM_STR_LIT("authentication_error"))) {
        return CM_ERR_AUTH;
    }
    if (cm_str_view_eq(code, CM_STR_LIT("rate_limit_exceeded")) ||
        cm_str_view_eq(type, CM_STR_LIT("rate_limit_exceeded"))) {
        return CM_ERR_RATE_LIMIT;
    }
    return base != CM_OK ? base : CM_ERR_PROVIDER;
}

static cm_status_t resp_decode_error(
    void *adapter_ctx, const cm_http_response_t *http, cm_error_t *error)
{
    (void)adapter_ctx;
    if (!http || !error) return CM_OK;
    cm_status_t status = cm_status_from_http(http->http_status);
    const cm_allocator_t *a = cm_error_allocator(error);
    yyjson_alc alc = cm_yyjson_alc_from(a);
    yyjson_doc *doc = (http->body && http->body_len > 0)
        ? yyjson_read_opts((char *)(uintptr_t)http->body, http->body_len, 0, &alc, NULL)
        : NULL;

    cm_str_view_t msg = {0}, pcode = {0};
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *err = yyjson_is_obj(root) ? yyjson_obj_get(root, "error") : NULL;
        if (err && yyjson_is_obj(err)) {
            msg = rv(yyjson_obj_get(err, "message"));
            cm_str_view_t cv = rv(yyjson_obj_get(err, "code"));
            cm_str_view_t tv = rv(yyjson_obj_get(err, "type"));
            pcode = (cv.data && cv.len > 0) ? cv : tv;
            if ((cv.data && cv.len > 0) || (tv.data && tv.len > 0)) {
                status = map_resp_error_status(status, cv, tv);
            }
        }
    }
    cm_populate_error_common(error, http, status, pcode.data, pcode.len, msg.data, msg.len, NULL, 0);
    if (doc) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Parse a Responses API @c usage object into @c cm_usage_t.
 *
 * @param usage Parsed JSON @c usage object.
 * @param u     Output usage structure.
 */
static void parse_resp_usage(yyjson_val *usage, cm_usage_t *u) {
    if (!usage || !yyjson_is_obj(usage)) return;
    yyjson_val *it = yyjson_obj_get(usage, "input_tokens");
    yyjson_val *ot = yyjson_obj_get(usage, "output_tokens");
    yyjson_val *tt = yyjson_obj_get(usage, "total_tokens");
    yyjson_val *id = yyjson_obj_get(usage, "input_tokens_details");
    yyjson_val *od = yyjson_obj_get(usage, "output_tokens_details");
    u->input_tokens = it ? yyjson_get_uint(it) : 0;
    u->output_tokens = ot ? yyjson_get_uint(ot) : 0;
    u->total_tokens = tt ? yyjson_get_uint(tt) : (u->input_tokens + u->output_tokens);
    if (id && yyjson_is_obj(id)) {
        yyjson_val *cc = yyjson_obj_get(id, "cached_tokens");
        yyjson_val *au = yyjson_obj_get(id, "audio_tokens");
        yyjson_val *im = yyjson_obj_get(id, "image_tokens");
        if (cc) u->cached_tokens = yyjson_get_uint(cc);
        if (au) u->audio_tokens = yyjson_get_uint(au);
        if (im) u->image_tokens = yyjson_get_uint(im);
    }
    if (od && yyjson_is_obj(od)) {
        yyjson_val *rr = yyjson_obj_get(od, "reasoning_tokens");
        if (rr) u->reasoning_tokens = yyjson_get_uint(rr);
    }
    u->available = true;
}

/**
 * @brief Decode a non-streaming OpenAI Responses API HTTP response.
 *
 * Parses @c output[] items (@c reasoning, @c message, and @c function_call),
 * extracts reasoning signatures (@c encrypted_content) and summaries,
 * collects assistant text/refusals, materializes tool calls, and maps
 * completion status / incomplete details to @c cm_finish_reason_t.
 *
 * @param adapter_ctx Unused adapter context.
 * @param http        Raw HTTP response from transport.
 * @param out         Decoded result structure (owned by caller until @c cm_result_free()).
 * @param allocator   Client allocator used via @c yyjson_alc and result buffers.
 * @param error       Optional error sink on protocol or provider error.
 * @return @c CM_OK on success or an error status code.
 */
static cm_status_t resp_decode_response(
    void *adapter_ctx, const cm_http_response_t *http,
    cm_result_t *out, const cm_allocator_t *allocator, cm_error_t *error)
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
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse openai responses JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error) error->code = CM_ERR_PROTOCOL;
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *err_obj = yyjson_obj_get(root, "error");
    if (err_obj != NULL && !yyjson_is_null(err_obj)) {
        /* Handle responses that embed an error object inside an HTTP 200 payload. */
        yyjson_doc_free(doc);
        resp_decode_error(NULL, http, error);
        if (error && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    cm_str_view_t id = rv(yyjson_obj_get(root, "id"));
    if (id.data && id.len > 0) {
        size_t n = id.len < sizeof(out->request_id_buf) - 1 ? id.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, id.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }
    static const char *const meta_keys[] = { "model", "status", "service_tier", "incomplete_details" };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    parse_resp_usage(yyjson_obj_get(root, "usage"), &out->usage);

    yyjson_val *output = yyjson_obj_get(root, "output");
    if (yyjson_is_arr(output)) {
        size_t n = yyjson_arr_size(output);
        size_t text_len = 0, think_len = 0, ref_len = 0;
        char *think_buf = NULL, *ref_buf = NULL;
        size_t tc_cap = 0;

        for (size_t i = 0; i < n; i++) {
            yyjson_val *item = yyjson_arr_get(output, i);
            const char *itype = item ? yyjson_get_str(yyjson_obj_get(item, "type")) : NULL;
            if (!itype) continue;
            if (strcmp(itype, "function_call") == 0) {
                /* Defer tool_call array allocation until output[] item count is known. */
                tc_cap++;
            } else if (strcmp(itype, "reasoning") == 0) {
                /* Preserve encrypted_content as thinking_signature and join summary texts. */
                cm_str_view_t enc = rv(yyjson_obj_get(item, "encrypted_content"));
                if (enc.data && enc.len > 0) {
                    out->thinking_signature = cm_result_store_str(out, enc.data, enc.len);
                }
                yyjson_val *sum = yyjson_obj_get(item, "summary");
                if (yyjson_is_arr(sum)) {
                    size_t sn = yyjson_arr_size(sum);
                    for (size_t j = 0; j < sn; j++) {
                        yyjson_val *sp = yyjson_arr_get(sum, j);
                        cm_str_view_t st = sp ? rv(yyjson_obj_get(sp, "text")) : (cm_str_view_t){0};
                        if (st.data && st.len > 0) {
                            cm_str_append_n(out->allocator, &think_buf, &think_len, st.data, st.len);
                        }
                    }
                }
            } else if (strcmp(itype, "message") == 0) {
                yyjson_val *carr = yyjson_obj_get(item, "content");
                if (yyjson_is_arr(carr)) {
                    size_t cn = yyjson_arr_size(carr);
                    for (size_t j = 0; j < cn; j++) {
                        yyjson_val *c = yyjson_arr_get(carr, j);
                        const char *ct = c ? yyjson_get_str(yyjson_obj_get(c, "type")) : NULL;
                        if (!ct) continue;
                        if (strcmp(ct, "output_text") == 0 || strcmp(ct, "text") == 0) {
                            cm_str_view_t tv = rv(yyjson_obj_get(c, "text"));
                            if (tv.data && tv.len > 0) {
                                cm_str_append_n(out->allocator, &out->text_buf, &text_len, tv.data, tv.len);
                            }
                        } else if (strcmp(ct, "refusal") == 0) {
                            cm_str_view_t rf = rv(yyjson_obj_get(c, "refusal"));
                            if (rf.data && rf.len > 0) {
                                cm_str_append_n(out->allocator, &ref_buf, &ref_len, rf.data, rf.len);
                            }
                        }
                    }
                }
            }
        }

        if (out->text_buf) {
            out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = text_len };
        }
        if (think_buf) {
            out->thinking_text = cm_result_store_str(out, think_buf, think_len);
            out->allocator->free_fn(out->allocator->ctx, think_buf);
        }
        if (ref_buf) {
            out->refusal_text = cm_result_store_str(out, ref_buf, ref_len);
            out->allocator->free_fn(out->allocator->ctx, ref_buf);
        }
        if (tc_cap > 0) {
            out->tool_calls = out->allocator->malloc_fn(
                out->allocator->ctx, sizeof(cm_tool_call_t) * tc_cap);
            if (out->tool_calls) {
                memset(out->tool_calls, 0, sizeof(cm_tool_call_t) * tc_cap);
                size_t idx = 0;
                for (size_t i = 0; i < n; i++) {
                    yyjson_val *item = yyjson_arr_get(output, i);
                    const char *itype = item ? yyjson_get_str(yyjson_obj_get(item, "type")) : NULL;
                    if (!itype || strcmp(itype, "function_call") != 0) continue;
                    cm_str_view_t cid = rv(yyjson_obj_get(item, "call_id"));
                    if (!cid.data || cid.len == 0) cid = rv(yyjson_obj_get(item, "id"));
                    cm_str_view_t nm = rv(yyjson_obj_get(item, "name"));
                    cm_str_view_t ar = rv(yyjson_obj_get(item, "arguments"));
                    out->tool_calls[idx].id = cm_result_store_str(out, cid.data, cid.len);
                    out->tool_calls[idx].name = cm_result_store_str(out, nm.data, nm.len);
                    out->tool_calls[idx].arguments_json = (ar.data && ar.len > 0)
                        ? cm_result_store_str(out, ar.data, ar.len)
                        : cm_result_store_str(out, "{}", 2);
                    idx++;
                }
                out->tool_call_count = idx;
            }
        }
    }

    out->finish_reason = map_resp_finish(root, out->tool_call_count > 0);
    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Allocate and initialize per-stream state for OpenAI Responses SSE decoding.
 *
 * @param adapter_ctx      Unused adapter context.
 * @param allocator        Allocator for stream state and yyjson scratch memory.
 * @param out_stream_state Receives the newly allocated @c resp_stream_state_t.
 * @param error            Optional error sink on OOM.
 * @return @c CM_OK on success or @c CM_ERR_NO_MEMORY.
 */
static cm_status_t resp_stream_state_create(
    void *adapter_ctx, const cm_allocator_t *allocator,
    void **out_stream_state, cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    resp_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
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
 * @brief Free per-stream state and any accumulated parallel tool-call buffers.
 *
 * @param adapter_ctx  Unused adapter context.
 * @param stream_state Stream state pointer (safe to pass NULL).
 */
static void resp_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    resp_stream_state_t *st = (resp_stream_state_t *)stream_state;
    if (!st) return;
    const cm_allocator_t *a = st->allocator;
    for (size_t i = 0; i < st->tool_count; i++) {
        a->free_fn(a->ctx, st->tools[i].item_id);
        a->free_fn(a->ctx, st->tools[i].call_id);
        a->free_fn(a->ctx, st->tools[i].name);
        a->free_fn(a->ctx, st->tools[i].args);
    }
    a->free_fn(a->ctx, st);
}

/**
 * @brief Locate an existing tool slot by @p item_id or allocate a new one.
 *
 * @param st          Active stream state.
 * @param item_id     Responses output item ID string.
 * @param item_id_len Byte length of @p item_id.
 * @return Slot index in @c st->tools, or -1 if @c CM_RESP_MAX_PARALLEL_TOOLS is reached.
 */
static int find_or_alloc_tool_slot(resp_stream_state_t *st, const char *item_id, size_t item_id_len) {
    if (item_id && item_id_len > 0) {
        for (size_t i = 0; i < st->tool_count; i++) {
            if (st->tools[i].item_id && strlen(st->tools[i].item_id) == item_id_len &&
                memcmp(st->tools[i].item_id, item_id, item_id_len) == 0) {
                return (int)i;
            }
        }
    }
    if (st->tool_count >= CM_RESP_MAX_PARALLEL_TOOLS) return -1;
    int idx = (int)st->tool_count++;
    memset(&st->tools[idx], 0, sizeof(st->tools[0]));
    if (item_id && item_id_len > 0) {
        st->tools[idx].item_id = cm_str_dup_n(st->allocator, item_id, item_id_len);
    }
    return idx;
}

/**
 * @brief Decode one typed SSE event from an OpenAI Responses API stream.
 *
 * Resolves event type from @c sse->event (falling back to JSON @c type),
 * handles mid-stream @c error / @c response.failed events, captures the
 * response ID, emits text/refusal/reasoning deltas, tracks parallel tool calls
 * by @c item_id, and emits usage + finish on @c response.completed / @c incomplete.
 *
 * @param adapter_ctx  Unused adapter context.
 * @param stream_state Per-stream state created by @c resp_stream_state_create().
 * @param sse          Parsed SSE frame event.
 * @param emit         Callback receiving normalized stream events.
 * @param emit_ctx     Opaque context forwarded to @p emit.
 * @param error        Optional error sink on invalid JSON or mid-stream error.
 * @return @c CM_OK, @c CM_ERR_CANCELLED, @c CM_ERR_PROTOCOL, or @c CM_ERR_PROVIDER.
 */
static cm_status_t resp_decode_stream_event(
    void *adapter_ctx, void *stream_state, const cm_sse_event_t *sse,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx;
    resp_stream_state_t *st = (resp_stream_state_t *)stream_state;
    if (!st || !sse || !sse->data) return CM_OK;
    if (strcmp(sse->data, "[DONE]") == 0) return CM_OK;

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse openai responses SSE JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return CM_OK; }

    /* Prefer SSE event: header when present; fall back to root.type for gateways that omit it. */
    const char *ev_type = sse->event;
    if (!ev_type) ev_type = yyjson_get_str(yyjson_obj_get(root, "type"));
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};

    if (ev_type && (strcmp(ev_type, "error") == 0 || strcmp(ev_type, "response.failed") == 0)) {
        /* Mid-stream error may sit at root.error, response.error, or top-level code/message. */
        yyjson_val *err = yyjson_obj_get(root, "error");
        if (!err) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            if (resp && yyjson_is_obj(resp)) err = yyjson_obj_get(resp, "error");
        }
        cm_str_view_t cv = (err && yyjson_is_obj(err)) ? rv(yyjson_obj_get(err, "code")) : rv(yyjson_obj_get(root, "code"));
        cm_str_view_t tv = (err && yyjson_is_obj(err)) ? rv(yyjson_obj_get(err, "type")) : rv(yyjson_obj_get(root, "type"));
        cm_str_view_t pcode = (cv.data && cv.len > 0) ? cv : tv;
        cm_str_view_t msg = (err && yyjson_is_obj(err)) ? rv(yyjson_obj_get(err, "message")) : rv(yyjson_obj_get(root, "message"));
        cm_status_t est = map_resp_error_status(CM_ERR_PROVIDER, cv, tv);
        if (error) {
            error->code = est;
            if (pcode.data && pcode.len > 0) cm_error_set_provider_code_n(error, pcode.data, pcode.len);
            if (msg.data && msg.len > 0) cm_error_set_message_n(error, msg.data, msg.len);
        }
        yyjson_doc_free(doc);
        return est;
    }
    st->saw_event = true;

    if (ev_type && (strcmp(ev_type, "response.created") == 0 || strcmp(ev_type, "response.in_progress") == 0)) {
        yyjson_val *resp = yyjson_obj_get(root, "response");
        cm_str_view_t id = (resp && yyjson_is_obj(resp)) ? rv(yyjson_obj_get(resp, "id")) : (cm_str_view_t){0};
        if (id.data && id.len > 0 && st->req_id_len == 0) {
            size_t n = id.len < sizeof(st->req_id) - 1 ? id.len : sizeof(st->req_id) - 1;
            memcpy(st->req_id, id.data, n);
            st->req_id[n] = '\0';
            st->req_id_len = n;
        }
    } else if (ev_type && (strcmp(ev_type, "response.output_text.delta") == 0 ||
                           strcmp(ev_type, "response.refusal.delta") == 0)) {
        cm_str_view_t delta = rv(yyjson_obj_get(root, "delta"));
        if (delta.data && delta.len > 0) {
            cm_event_t ev = { .type = CM_EVENT_TEXT_DELTA, .request_id = req_id_v };
            ev.as.text = delta;
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (ev_type && (strcmp(ev_type, "response.reasoning_summary_text.delta") == 0 ||
                           strcmp(ev_type, "response.reasoning_text.delta") == 0)) {
        cm_str_view_t delta = rv(yyjson_obj_get(root, "delta"));
        if (delta.data && delta.len > 0) {
            cm_event_t ev = { .type = CM_EVENT_THINKING_DELTA, .request_id = req_id_v };
            ev.as.text = delta;
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (ev_type && strcmp(ev_type, "response.output_item.added") == 0) {
        yyjson_val *item = yyjson_obj_get(root, "item");
        const char *itype = item ? yyjson_get_str(yyjson_obj_get(item, "type")) : NULL;
        if (itype && strcmp(itype, "function_call") == 0) {
            cm_str_view_t iid = rv(yyjson_obj_get(item, "id"));
            int slot = find_or_alloc_tool_slot(st, iid.data, iid.len);
            if (slot >= 0) {
                st->emitted_tool = true;
                st->tools[slot].started_emitted = true;
                cm_str_view_t cid = rv(yyjson_obj_get(item, "call_id"));
                if (!cid.data || cid.len == 0) cid = iid;
                cm_str_view_t nm = rv(yyjson_obj_get(item, "name"));
                st->tools[slot].call_id = cm_str_dup_n(st->allocator, cid.data ? cid.data : "", cid.len);
                st->tools[slot].name = cm_str_dup_n(st->allocator, nm.data ? nm.data : "", nm.len);

                cm_event_t sev = { .type = CM_EVENT_TOOL_CALL_START, .request_id = req_id_v };
                sev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].call_id);
                sev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
                if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            }
        }
    } else if (ev_type && strcmp(ev_type, "response.output_item.done") == 0) {
        yyjson_val *item = yyjson_obj_get(root, "item");
        const char *itype = item ? yyjson_get_str(yyjson_obj_get(item, "type")) : NULL;
        if (itype && strcmp(itype, "reasoning") == 0) {
            cm_str_view_t enc = rv(yyjson_obj_get(item, "encrypted_content"));
            if (enc.data && enc.len > 0) {
                cm_event_t sev = { .type = CM_EVENT_THINKING_SIGNATURE, .request_id = req_id_v };
                sev.as.text = enc;
                if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            }
        } else if (itype && strcmp(itype, "function_call") == 0) {
            cm_str_view_t iid = rv(yyjson_obj_get(item, "id"));
            int slot = find_or_alloc_tool_slot(st, iid.data, iid.len);
            if (slot >= 0) {
                st->emitted_tool = true;
                if (!st->tools[slot].call_id) {
                    cm_str_view_t cid = rv(yyjson_obj_get(item, "call_id"));
                    if (!cid.data || cid.len == 0) cid = iid;
                    st->tools[slot].call_id = cm_str_dup_n(st->allocator, cid.data ? cid.data : "", cid.len);
                }
                if (!st->tools[slot].name) {
                    cm_str_view_t nm = rv(yyjson_obj_get(item, "name"));
                    st->tools[slot].name = cm_str_dup_n(st->allocator, nm.data ? nm.data : "", nm.len);
                }
                if (!st->tools[slot].started_emitted) {
                    st->tools[slot].started_emitted = true;
                    cm_event_t sev = { .type = CM_EVENT_TOOL_CALL_START, .request_id = req_id_v };
                    if (st->tools[slot].call_id) sev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].call_id);
                    if (st->tools[slot].name) sev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
                    if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
                if (!st->tools[slot].ready_emitted) {
                    st->tools[slot].ready_emitted = true;
                    cm_str_view_t full_args = rv(yyjson_obj_get(item, "arguments"));
                    cm_event_t rev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
                    if (st->tools[slot].call_id) rev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].call_id);
                    if (st->tools[slot].name) rev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
                    if (full_args.data && full_args.len > 0) {
                        rev.as.tool_call.arguments_json = full_args;
                    } else if (st->tools[slot].args) {
                        rev.as.tool_call.arguments_json = (cm_str_view_t){
                            .data = st->tools[slot].args, .len = st->tools[slot].args_len
                        };
                    } else {
                        rev.as.tool_call.arguments_json = CM_STR_LIT("{}");
                    }
                    if (emit && emit(&rev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            }
        }
    } else if (ev_type && strcmp(ev_type, "response.function_call_arguments.delta") == 0) {
        cm_str_view_t iid = rv(yyjson_obj_get(root, "item_id"));
        cm_str_view_t delta = rv(yyjson_obj_get(root, "delta"));
        int slot = find_or_alloc_tool_slot(st, iid.data, iid.len);
        if (slot >= 0 && delta.data && delta.len > 0) {
            cm_str_append_n(st->allocator, &st->tools[slot].args, &st->tools[slot].args_len,
                            delta.data, delta.len);
            cm_event_t dev = { .type = CM_EVENT_TOOL_CALL_DELTA, .request_id = req_id_v };
            if (st->tools[slot].call_id) dev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].call_id);
            if (st->tools[slot].name) dev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
            dev.as.tool_call.arguments_json = delta;
            if (emit && emit(&dev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (ev_type && strcmp(ev_type, "response.function_call_arguments.done") == 0) {
        /* Prefer canonical arguments from .done if present; fall back to accumulated deltas or "{}". */
        cm_str_view_t iid = rv(yyjson_obj_get(root, "item_id"));
        cm_str_view_t full_args = rv(yyjson_obj_get(root, "arguments"));
        int slot = find_or_alloc_tool_slot(st, iid.data, iid.len);
        if (slot >= 0 && !st->tools[slot].ready_emitted) {
            st->tools[slot].ready_emitted = true;
            cm_event_t rev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
            if (st->tools[slot].call_id) rev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].call_id);
            if (st->tools[slot].name) rev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
            if (full_args.data && full_args.len > 0) {
                rev.as.tool_call.arguments_json = full_args;
            } else if (st->tools[slot].args) {
                rev.as.tool_call.arguments_json = (cm_str_view_t){
                    .data = st->tools[slot].args, .len = st->tools[slot].args_len
                };
            } else {
                rev.as.tool_call.arguments_json = CM_STR_LIT("{}");
            }
            if (emit && emit(&rev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (ev_type && (strcmp(ev_type, "response.completed") == 0 ||
                           strcmp(ev_type, "response.incomplete") == 0)) {
        yyjson_val *resp = yyjson_obj_get(root, "response");
        yyjson_val *u = (resp && yyjson_is_obj(resp)) ? yyjson_obj_get(resp, "usage") : NULL;
        if (u && yyjson_is_obj(u) && !st->usage_emitted) {
            cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
            parse_resp_usage(u, &uev.as.usage);
            st->usage_emitted = true;
            if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
        if (!st->finish_emitted) {
            st->finish_emitted = true;
            cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
            fev.as.finish_reason = map_resp_finish(resp, st->emitted_tool);
            if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Flush pending @c CM_EVENT_TOOL_CALL_READY events and emit fallback @c CM_EVENT_FINISH.
 *
 * Emits @c CM_EVENT_TOOL_CALL_READY for any tool slots without a @c .done event,
 * and emits a fallback @c CM_EVENT_FINISH if the stream closed without
 * @c response.completed or @c response.incomplete.
 *
 * @param adapter_ctx  Unused adapter context.
 * @param stream_state Per-stream state.
 * @param emit         Callback receiving final tool-ready and finish events.
 * @param emit_ctx     Opaque context forwarded to @p emit.
 * @param error        Unused error sink.
 * @return @c CM_OK or @c CM_ERR_CANCELLED if @p emit returns @c CM_STREAM_STOP.
 */
static cm_status_t resp_stream_state_finish(
    void *adapter_ctx, void *stream_state,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx; (void)error;
    resp_stream_state_t *st = (resp_stream_state_t *)stream_state;
    if (!st) return CM_OK;
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};
    for (size_t i = 0; i < st->tool_count; i++) {
        if (!st->tools[i].ready_emitted && st->tools[i].name) {
            st->tools[i].ready_emitted = true;
            cm_event_t rev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
            if (st->tools[i].call_id) rev.as.tool_call.id = cm_str_from_cstr(st->tools[i].call_id);
            rev.as.tool_call.name = cm_str_from_cstr(st->tools[i].name);
            rev.as.tool_call.arguments_json = st->tools[i].args
                ? (cm_str_view_t){ .data = st->tools[i].args, .len = st->tools[i].args_len }
                : CM_STR_LIT("{}");
            if (emit && emit(&rev, emit_ctx) == CM_STREAM_STOP) return CM_ERR_CANCELLED;
        }
    }
    if (st->saw_event && !st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
        fev.as.finish_reason = st->emitted_tool ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP;
        if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) return CM_ERR_CANCELLED;
    }
    return CM_OK;
}

/**
 * @brief Teardown hook for stateless OpenAI Responses adapter instances (no-op).
 *
 * @param adapter_ctx Unused adapter context.
 */
static void resp_destroy(void *adapter_ctx) { (void)adapter_ctx; }

static const cm_protocol_adapter_vtable_t g_openai_responses_vtable = {
    .abi_version = 3,
    .name = { .data = "openai-responses", .len = 16 },
    .protocol = CM_PROTOCOL_OPENAI_RESPONSES,
    .stream_framing = CM_STREAM_FRAMING_SSE,
    .encode_request = resp_encode_request,
    .decode_response = resp_decode_response,
    .decode_error = resp_decode_error,
    .free_http_request = resp_free_http_request,
    .stream_state_create = resp_stream_state_create,
    .decode_stream_event = resp_decode_stream_event,
    .stream_state_finish = resp_stream_state_finish,
    .stream_state_destroy = resp_stream_state_destroy,
    .destroy = resp_destroy,
};

/**
 * @brief Register the OpenAI Responses API vtable in the static adapter registry.
 */
void cm_openai_responses_adapter_register(void) {
    cm_adapter_register(&g_openai_responses_vtable);
}
