/**
 * @file cm_openai_chat.c
 * @brief OpenAI Chat Completions (and compatible providers) protocol adapter.
 *
 * Targets OpenAI Chat Completions, NewAPI, DeepSeek, Qwen, and vLLM
 * (`/chat/completions` and `/embeddings`) using Bearer token authentication
 * and SSE streaming framing.
 */
#include "cm_openai_chat.h"
#include "cm_adapter.h"
#include "cm_provider_common.h"
#include "cm_error_internal.h"
#include "cm_response_internal.h"
#include "cm_transport.h"
#include <yyjson.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define CM_OPENAI_CHAT_PATH "/chat/completions"
#define CM_OPENAI_MAX_PARALLEL_TOOLS 16

/**
 * @brief Per-stream state for decoding OpenAI Chat Completions SSE chunks.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator for tool buffers and this state struct. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @c allocator. */
    cm_event_emit_fn emit;           /**< Event callback supplied on the current decode/finish call. */
    void *emit_ctx;                  /**< Opaque caller context forwarded to @c emit. */

    /** Parallel tool-call accumulation slots indexed by @c delta.tool_calls[].index. */
    struct {
        char *id;               /**< Accumulated tool call ID. */
        char *name;             /**< Function name. */
        char *args;             /**< Dynamically grown JSON arguments buffer. */
        size_t args_len;        /**< Current byte length of @c args. */
        bool has_id;            /**< True once a non-empty @c id chunk was observed. */
        bool started_emitted;   /**< True once @c CM_EVENT_TOOL_CALL_START has been emitted. */
        bool ready_emitted;     /**< True once @c CM_EVENT_TOOL_CALL_READY has been emitted. */
    } tools[CM_OPENAI_MAX_PARALLEL_TOOLS];
    size_t tool_count;          /**< High-water count of initialized slots in @c tools. */

    bool saw_event;             /**< True once at least one JSON stream chunk was decoded. */
    bool usage_emitted;         /**< Guards against duplicate @c CM_EVENT_USAGE emission. */
    bool finish_emitted;        /**< Guards against duplicate @c CM_EVENT_FINISH emission. */
    bool has_pending_finish;    /**< True once a chunk reported @c finish_reason. */
    cm_finish_reason_t pending_finish_reason; /**< Deferred finish reason emitted after usage. */
    char req_id[256];           /**< Captured response ID from the first SSE chunk carrying @c id. */
    size_t req_id_len;          /**< Byte length of @c req_id. */
} openai_stream_state_t;

/**
 * @brief Convert a yyjson string node to a @c cm_str_view_t (zero-copy).
 *
 * @param node Parsed yyjson value (may be NULL or non-string).
 * @return View pointing into @p node's document buffer, or empty view.
 */
static cm_str_view_t yy_to_view(yyjson_val *node) {
    if (node == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    const char *val = yyjson_get_str(node);
    if (val == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    return (cm_str_view_t){ .data = val, .len = yyjson_get_len(node) };
}

/**
 * @brief Return true when model name @p m belongs to OpenAI reasoning families.
 *
 * Reasoning models (@c o1, @c o3, @c o4, @c gpt-5) require
 * @c max_completion_tokens instead of the legacy @c max_tokens parameter.
 *
 * @param m Resolved remote model name view.
 * @return True if @p m matches a known reasoning model prefix.
 */
static bool openai_is_reasoning_model(cm_str_view_t m) {
    if (m.data == NULL || m.len == 0) return false;
    static const char *const prefixes[] = { "o1", "o3", "o4", "gpt-5" };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t plen = strlen(prefixes[i]);
        if (m.len >= plen && memcmp(m.data, prefixes[i], plen) == 0 &&
            (m.len == plen || m.data[plen] == '-' || m.data[plen] == '.')) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Check whether @p opts_json defines @p key inside the @c "openai" namespace.
 *
 * @param opts_json Serialized provider options JSON string.
 * @param key       Key name to look up under @c root.openai.
 * @param alc       yyjson allocator for temporary parsing.
 * @return True if `root.openai.<key>` exists.
 */
static bool openai_opts_has_key(cm_str_view_t opts_json, const char *key,
                                const yyjson_alc *alc) {
    yyjson_doc *d = cm_yy_read_view(opts_json, alc);
    if (!d) return false;
    yyjson_val *root = yyjson_doc_get_root(d);
    yyjson_val *ns = yyjson_is_obj(root) ? yyjson_obj_get(root, "openai") : NULL;
    bool found = (ns && yyjson_is_obj(ns) && yyjson_obj_get(ns, key) != NULL);
    yyjson_doc_free(d);
    return found;
}

/**
 * @brief Encode one @c cm_message_t into an OpenAI Chat Completions message object.
 *
 * Handles tool result messages (@c tool_call_id + flattened text), plain-text
 * messages (collapsed to a single string when no rich media is present),
 * multimodal content arrays (@c text, @c image_url, @c input_audio, @c file),
 * and assistant @c tool_calls.
 *
 * @param doc Target mutable JSON document.
 * @param arr Target @c messages mutable JSON array.
 * @param msg Input message to encode.
 * @param a   Allocator used for temporary text/Base64/data-URI staging.
 * @return True on success, false on allocation failure.
 */
static bool encode_message(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                           const cm_message_t *msg, const cm_allocator_t *a) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (obj == NULL) return false;
    yyjson_mut_obj_add_strcpy(doc, obj, "role", cm_role_name(msg->role));
    if (msg->name.data != NULL && msg->name.len > 0) {
        cm_yy_add_view(doc, obj, "name", msg->name);
    }

    if (msg->role == CM_ROLE_TOOL || msg->tool_call_id.data != NULL) {
        /* Tool response turns require tool_call_id and a plain string content body. */
        if (msg->tool_call_id.data != NULL && msg->tool_call_id.len > 0) {
            cm_yy_add_view(doc, obj, "tool_call_id", msg->tool_call_id);
        }
        size_t tlen = 0;
        char *tbuf = cm_msg_concat_text(a, msg, &tlen);
        if (tbuf == NULL) return false;
        yyjson_mut_obj_add_strncpy(doc, obj, "content", tbuf, tlen);
        a->free_fn(a->ctx, tbuf);
    } else if (msg->part_count > 0) {
        /* Collapse text-only parts into a scalar string for broad backend compatibility;
         * switch to a typed part array whenever image, audio, or file parts appear. */
        bool has_rich_media = false;
        size_t text_parts = 0;
        for (size_t i = 0; i < msg->part_count; i++) {
            cm_part_type_t pt = msg->parts[i].type;
            if (pt == CM_PART_IMAGE_URL || pt == CM_PART_IMAGE_DATA ||
                pt == CM_PART_AUDIO_DATA || pt == CM_PART_FILE_DATA) {
                has_rich_media = true;
            } else if ((pt == CM_PART_TEXT || pt == CM_PART_JSON) &&
                       msg->parts[i].as.text.data != NULL) {
                text_parts++;
            }
        }
        if (!has_rich_media) {
            if (text_parts == 1 && msg->part_count == 1) {
                cm_yy_add_view(doc, obj, "content", msg->parts[0].as.text);
            } else if (text_parts > 0) {
                size_t total = 0;
                char *buf = cm_msg_concat_text(a, msg, &total);
                if (buf == NULL) return false;
                yyjson_mut_val *val = yyjson_mut_strncpy(doc, buf, total);
                a->free_fn(a->ctx, buf);
                if (val == NULL) return false;
                yyjson_mut_obj_add(obj, yyjson_mut_str(doc, "content"), val);
            }
        } else {
            yyjson_mut_val *carr = yyjson_mut_arr(doc);
            for (size_t i = 0; i < msg->part_count; i++) {
                const cm_content_part_t *p = &msg->parts[i];
                if ((p->type == CM_PART_TEXT || p->type == CM_PART_JSON) &&
                    p->as.text.data != NULL) {
                    yyjson_mut_val *item = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, item, "type", "text");
                    cm_yy_add_view(doc, item, "text", p->as.text);
                    yyjson_mut_arr_add_val(carr, item);
                } else if (p->type == CM_PART_IMAGE_URL &&
                           p->as.media_url.url.data != NULL) {
                    yyjson_mut_val *item = yyjson_mut_obj(doc);
                    yyjson_mut_val *iu = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, item, "type", "image_url");
                    cm_yy_add_view(doc, iu, "url", p->as.media_url.url);
                    if (p->as.media_url.detail.data != NULL &&
                        p->as.media_url.detail.len > 0) {
                        cm_yy_add_view(doc, iu, "detail", p->as.media_url.detail);
                    }
                    yyjson_mut_obj_add_val(doc, item, "image_url", iu);
                    yyjson_mut_arr_add_val(carr, item);
                } else if (p->type == CM_PART_IMAGE_DATA &&
                           p->as.media_data.bytes.data != NULL) {
                    size_t uri_len = 0;
                    char *uri = cm_build_image_data_uri(a, &p->as.media_data, &uri_len);
                    if (uri == NULL) return false;

                    yyjson_mut_val *item = yyjson_mut_obj(doc);
                    yyjson_mut_val *iu = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, item, "type", "image_url");
                    yyjson_mut_obj_add_strncpy(doc, iu, "url", uri, uri_len);
                    a->free_fn(a->ctx, uri);
                    yyjson_mut_obj_add_val(doc, item, "image_url", iu);
                    yyjson_mut_arr_add_val(carr, item);
                } else if (p->type == CM_PART_AUDIO_DATA &&
                           p->as.media_data.bytes.data != NULL) {
                    size_t b64_len = 0;
                    char *b64 = cm_base64_encode(a, p->as.media_data.bytes.data,
                                                 p->as.media_data.bytes.len, &b64_len);
                    if (b64 == NULL) return false;
                    yyjson_mut_val *item = yyjson_mut_obj(doc);
                    yyjson_mut_val *ia = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, item, "type", "input_audio");
                    yyjson_mut_obj_add_strncpy(doc, ia, "data", b64, b64_len);
                    yyjson_mut_obj_add_strcpy(doc, ia, "format",
                                              cm_audio_format_from_mime(p->as.media_data.mime_type));
                    a->free_fn(a->ctx, b64);
                    yyjson_mut_obj_add_val(doc, item, "input_audio", ia);
                    yyjson_mut_arr_add_val(carr, item);
                } else if (p->type == CM_PART_FILE_DATA &&
                           p->as.media_data.bytes.data != NULL) {
                    size_t uri_len = 0;
                    char *uri = cm_build_media_data_uri(a, &p->as.media_data,
                                                        CM_STR_LIT("application/pdf"), &uri_len);
                    if (uri == NULL) return false;
                    yyjson_mut_val *item = yyjson_mut_obj(doc);
                    yyjson_mut_val *fo = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, item, "type", "file");
                    yyjson_mut_obj_add_strcpy(doc, fo, "filename",
                                              cm_default_filename_for_mime(p->as.media_data.mime_type));
                    yyjson_mut_obj_add_strncpy(doc, fo, "file_data", uri, uri_len);
                    a->free_fn(a->ctx, uri);
                    yyjson_mut_obj_add_val(doc, item, "file", fo);
                    yyjson_mut_arr_add_val(carr, item);
                }
            }
            if (yyjson_mut_arr_size(carr) > 0) {
                yyjson_mut_obj_add_val(doc, obj, "content", carr);
            }
        }
    }

    if (msg->role == CM_ROLE_ASSISTANT && msg->tool_call_count > 0) {
        /* Re-emit prior assistant tool calls alongside message content for multi-turn state. */
        yyjson_mut_val *tc_arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < msg->tool_call_count; i++) {
            const cm_tool_call_t *tc = &msg->tool_calls[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, tobj, "id", tc->id);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            yyjson_mut_val *fn = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, fn, "name", tc->name);
            cm_yy_add_view(doc, fn, "arguments", tc->arguments_json);
            yyjson_mut_obj_add_val(doc, tobj, "function", fn);
            yyjson_mut_arr_add_val(tc_arr, tobj);
        }
        yyjson_mut_obj_add_val(doc, obj, "tool_calls", tc_arr);
    }

    yyjson_mut_arr_add_val(arr, obj);
    return true;
}

/**
 * @brief Encode a chat or embedding @c cm_operation_t into an HTTP POST request.
 *
 * Builds the JSON payload using @c yyjson_alc bound to the operation allocator,
 * merges request- and model-level @c "openai" provider options without
 * overwriting core fields, and injects the @c Authorization: Bearer header.
 *
 * @param adapter_ctx Unused stateless adapter context.
 * @param op          Operation descriptor (@c CM_OP_CHAT or @c CM_OP_EMBEDDING).
 * @param cred        Optional ephemeral credential injected into @c Authorization.
 * @param out         Output HTTP request struct.
 * @param error       Optional error sink on validation or allocation failure.
 * @return @c CM_OK on success or an error status code.
 */
static cm_status_t openai_encode_request(
    void *adapter_ctx,
    const cm_operation_t *op,
    const cm_credential_t *cred,
    cm_http_request_t *out,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));

    if (op == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "operation is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    const cm_allocator_t *a = cm_resolve_allocator(op->allocator);
    yyjson_alc alc = cm_yyjson_alc_from(a);

    if (op->op_type == CM_OP_EMBEDDING) {
        if (op->embedding_request == NULL || op->embedding_request->inputs == NULL ||
            op->embedding_request->input_count == 0) {
            if (error) error->code = CM_ERR_INVALID_ARGUMENT;
            return CM_ERR_INVALID_ARGUMENT;
        }
        out->url = cm_url_join(a, op->base_url, "/embeddings");
        if (!out->url) { if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->method = (char *)"POST";
        out->allocator = a;

        yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
        if (!doc) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        if (op->remote_model.data && op->remote_model.len > 0) {
            cm_yy_add_view(doc, root, "model", op->remote_model);
        }
        yyjson_mut_val *inp = yyjson_mut_arr(doc);
        for (size_t i = 0; i < op->embedding_request->input_count; i++) {
            const char *s = op->embedding_request->inputs[i] ? op->embedding_request->inputs[i] : "";
            yyjson_mut_arr_add_strcpy(doc, inp, s);
        }
        yyjson_mut_obj_add_val(doc, root, "input", inp);
        cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "openai", &alc);

        size_t blen = 0;
        out->body = yyjson_mut_write_opts(doc, 0, &alc, &blen, NULL);
        yyjson_mut_doc_free(doc);
        if (!out->body) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->body_len = blen;

        bool has_auth = (cred != NULL && cred->raw_secret != NULL && cred->raw_secret_len > 0);
        size_t hcnt = has_auth ? 2 : 1;
        out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcnt);
        if (!out->headers) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        memset(out->headers, 0, sizeof(char *) * hcnt);
        out->header_count = hcnt;
        out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
        if (has_auth) {
            static const char bp[] = "Authorization: Bearer ";
            out->headers[1] = cm_str_cat_n(a, bp, sizeof(bp) - 1, cred->raw_secret, cred->raw_secret_len);
        }
        for (size_t i = 0; i < hcnt; i++) {
            if (!out->headers[i]) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        }
        return CM_OK;
    }

    if (op->op_type != CM_OP_CHAT || op->chat_request == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "operation not supported by openai-chat");
        }
        return CM_ERR_UNSUPPORTED;
    }

    out->url = cm_url_join(a, op->base_url, CM_OPENAI_CHAT_PATH);
    if (out->url == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->method = (char *)"POST";
    out->allocator = a;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
    if (doc == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        cm_http_request_free_common(out);
        return CM_ERR_NO_MEMORY;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const cm_chat_request_t *req = op->chat_request;
    if (op->remote_model.data != NULL && op->remote_model.len > 0) {
        cm_yy_add_view(doc, root, "model", op->remote_model);
    }

    yyjson_mut_val *msgs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < req->message_count; i++) {
        if (!encode_message(doc, msgs, &req->messages[i], a)) {
            yyjson_mut_doc_free(doc);
            cm_http_request_free_common(out);
            if (error != NULL) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    yyjson_mut_obj_add_val(doc, root, "messages", msgs);

    if (op->stream) {
        /* Request final chunk usage stats so CM_EVENT_USAGE is emitted before stream end. */
        yyjson_mut_obj_add_bool(doc, root, "stream", true);
        yyjson_mut_val *so = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, so, "include_usage", true);
        yyjson_mut_obj_add_val(doc, root, "stream_options", so);
    }

    const cm_generation_options_t *o = &req->options;
    if (o->has_temperature) yyjson_mut_obj_add_real(doc, root, "temperature", o->temperature);
    if (o->has_top_p) yyjson_mut_obj_add_real(doc, root, "top_p", o->top_p);
    if (o->has_max_output_tokens || op->model_max_output_tokens > 0) {
        /* Skip if user/model provider options explicitly specify max_completion_tokens. */
        bool has_mct = openai_opts_has_key(req->provider_options_json, "max_completion_tokens", &alc) ||
                       openai_opts_has_key(op->model_provider_options_json, "max_completion_tokens", &alc);
        if (!has_mct) {
            int64_t max_toks = o->has_max_output_tokens
                ? o->max_output_tokens : op->model_max_output_tokens;
            const char *key = openai_is_reasoning_model(op->remote_model)
                ? "max_completion_tokens" : "max_tokens";
            yyjson_mut_obj_add_int(doc, root, key, max_toks);
        }
    }
    if (o->has_seed) yyjson_mut_obj_add_uint(doc, root, "seed", o->seed);
    if (o->has_frequency_penalty) yyjson_mut_obj_add_real(doc, root, "frequency_penalty", o->frequency_penalty);
    if (o->has_presence_penalty) yyjson_mut_obj_add_real(doc, root, "presence_penalty", o->presence_penalty);

    if (o->stop_sequence_count > 0 && o->stop_sequences != NULL) {
        yyjson_mut_val *stops = yyjson_mut_arr(doc);
        for (size_t i = 0; i < o->stop_sequence_count; i++) {
            cm_yy_arr_add_view(doc, stops, o->stop_sequences[i]);
        }
        yyjson_mut_obj_add_val(doc, root, "stop", stops);
    }

    if (req->tool_count > 0 && req->tools != NULL) {
        yyjson_mut_val *tools_arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            yyjson_mut_val *fn = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, fn, "name", t->name);
            if (t->description.data != NULL && t->description.len > 0)
                cm_yy_add_view(doc, fn, "description", t->description);
            if (t->parameters_json_schema.data != NULL && t->parameters_json_schema.len > 0) {
                yyjson_doc *parsed_doc = cm_yy_read_view(t->parameters_json_schema, &alc);
                yyjson_mut_val *schema = parsed_doc
                    ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed_doc)) : NULL;
                if (parsed_doc) yyjson_doc_free(parsed_doc);
                if (schema != NULL)
                    yyjson_mut_obj_add_val(doc, fn, "parameters", schema);
            }
            if (t->strict) yyjson_mut_obj_add_bool(doc, fn, "strict", true);
            yyjson_mut_obj_add_val(doc, tobj, "function", fn);
            yyjson_mut_arr_add_val(tools_arr, tobj);
        }
        yyjson_mut_obj_add_val(doc, root, "tools", tools_arr);

        switch (req->tool_choice.type) {
            case CM_TOOL_CHOICE_NONE:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "none");
                break;
            case CM_TOOL_CHOICE_REQUIRED:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "required");
                break;
            case CM_TOOL_CHOICE_NAMED:
                if (req->tool_choice.function_name.data != NULL &&
                    req->tool_choice.function_name.len > 0) {
                    yyjson_mut_val *tc = yyjson_mut_obj(doc);
                    yyjson_mut_val *fn = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, tc, "type", "function");
                    cm_yy_add_view(doc, fn, "name", req->tool_choice.function_name);
                    yyjson_mut_obj_add_val(doc, tc, "function", fn);
                    yyjson_mut_obj_add_val(doc, root, "tool_choice", tc);
                }
                break;
            case CM_TOOL_CHOICE_AUTO:
            default:
                yyjson_mut_obj_add_strcpy(doc, root, "tool_choice", "auto");
                break;
        }
    }

    if (req->response_format_json.data != NULL &&
        req->response_format_json.len > 0) {
        yyjson_doc *parsed_doc = cm_yy_read_view(req->response_format_json, &alc);
        yyjson_mut_val *rf = parsed_doc
            ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed_doc)) : NULL;
        if (parsed_doc) yyjson_doc_free(parsed_doc);
        if (rf != NULL) yyjson_mut_obj_add_val(doc, root, "response_format", rf);
    }

    /* Request-level options are merged before model-level defaults because
     * cm_yy_merge_provider_options skips keys that already exist on root. */
    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "openai", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "openai", &alc);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (out->body == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    bool has_auth = (cred != NULL && cred->raw_secret != NULL && cred->raw_secret_len > 0);
    size_t hdr_count = has_auth ? 2 : 1;
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hdr_count);
    if (out->headers == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hdr_count);
    out->header_count = hdr_count;

    out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    if (out->headers[0] == NULL) {
        cm_http_request_free_common(out);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    if (has_auth) {
        /* Inject Bearer credential into a heap-allocated header scrubbed on free. */
        static const char bearer_prefix[] = "Authorization: Bearer ";
        out->headers[1] = cm_str_cat_n(a, bearer_prefix, sizeof(bearer_prefix) - 1,
                                       cred->raw_secret, cred->raw_secret_len);
        if (out->headers[1] == NULL) {
            cm_http_request_free_common(out);
            if (error != NULL) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }

    return CM_OK;
}

/**
 * @brief Release encoded HTTP request buffers and scrub sensitive headers.
 *
 * @param adapter_ctx Unused adapter context.
 * @param out         HTTP request populated by @c openai_encode_request().
 */
static void openai_free_http_request(void *adapter_ctx, cm_http_request_t *out) {
    (void)adapter_ctx;
    cm_http_request_free_common(out);
}

/**
 * @brief Parse an OpenAI HTTP error JSON body into @p error.
 *
 * Extracts @c error.message and @c error.code (falling back to @c error.type).
 *
 * @param adapter_ctx Unused adapter context.
 * @param http        HTTP error response.
 * @param error       Target error object to populate.
 * @return Mapped @c cm_status_t corresponding to @c http->http_status.
 */
/** @brief Refine mapped HTTP error status using OpenAI error.code / error.type. */
static cm_status_t map_openai_error_status(cm_status_t base,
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

static cm_status_t openai_decode_error(
    void *adapter_ctx,
    const cm_http_response_t *http,
    cm_error_t *error)
{
    (void)adapter_ctx;
    if (http == NULL || error == NULL) return CM_OK;
    cm_status_t status = cm_status_from_http(http->http_status);

    const cm_allocator_t *a = cm_error_allocator(error);
    yyjson_alc alc = cm_yyjson_alc_from(a);
    yyjson_doc *doc = (http->body != NULL && http->body_len > 0)
        ? yyjson_read_opts((char *)(uintptr_t)http->body, http->body_len, 0, &alc, NULL)
        : NULL;

    const char *msg = NULL;
    size_t msg_len = 0;
    cm_str_view_t pcode = {0};

    if (doc != NULL) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *err = yyjson_is_obj(root) ? yyjson_obj_get(root, "error") : NULL;
        if (err != NULL && yyjson_is_obj(err)) {
            yyjson_val *mv = yyjson_obj_get(err, "message");
            cm_str_view_t cv = yy_to_view(yyjson_obj_get(err, "code"));
            cm_str_view_t tv = yy_to_view(yyjson_obj_get(err, "type"));
            pcode = (cv.data != NULL && cv.len > 0) ? cv : tv;
            if (mv != NULL && yyjson_is_str(mv)) {
                msg = yyjson_get_str(mv);
                msg_len = yyjson_get_len(mv);
            }
            if ((cv.data && cv.len > 0) || (tv.data && tv.len > 0)) {
                status = map_openai_error_status(status, cv, tv);
            }
        }
    }
    cm_populate_error_common(error, http, status, pcode.data, pcode.len, msg, msg_len, NULL, 0);
    if (doc != NULL) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Map an OpenAI @c finish_reason string to @c cm_finish_reason_t.
 *
 * @param f Wire finish reason string (may be NULL).
 * @return Normalized @c cm_finish_reason_t (defaults to @c CM_FINISH_STOP).
 */
static void parse_openai_usage(yyjson_val *usage, cm_usage_t *u) {
    if (usage == NULL || !yyjson_is_obj(usage) || u == NULL) return;
    yyjson_val *pi = yyjson_obj_get(usage, "prompt_tokens");
    yyjson_val *co = yyjson_obj_get(usage, "completion_tokens");
    yyjson_val *tt = yyjson_obj_get(usage, "total_tokens");
    yyjson_val *cd = yyjson_obj_get(usage, "completion_tokens_details");
    yyjson_val *pd = yyjson_obj_get(usage, "prompt_tokens_details");
    u->input_tokens = pi ? yyjson_get_uint(pi) : 0;
    u->output_tokens = co ? yyjson_get_uint(co) : 0;
    u->total_tokens = tt ? yyjson_get_uint(tt)
                         : (u->input_tokens + u->output_tokens);
    if (cd != NULL && yyjson_is_obj(cd)) {
        yyjson_val *rr = yyjson_obj_get(cd, "reasoning_tokens");
        if (rr) u->reasoning_tokens = yyjson_get_uint(rr);
    }
    if (pd != NULL && yyjson_is_obj(pd)) {
        yyjson_val *cc = yyjson_obj_get(pd, "cached_tokens");
        yyjson_val *au = yyjson_obj_get(pd, "audio_tokens");
        yyjson_val *im = yyjson_obj_get(pd, "image_tokens");
        if (cc) u->cached_tokens = yyjson_get_uint(cc);
        if (au) u->audio_tokens = yyjson_get_uint(au);
        if (im) u->image_tokens = yyjson_get_uint(im);
    }
    u->available = true;
}

static cm_finish_reason_t map_openai_finish(const char *f) {
    if (f == NULL) return CM_FINISH_STOP;
    if (strcmp(f, "length") == 0) return CM_FINISH_LENGTH;
    if (strcmp(f, "tool_calls") == 0 || strcmp(f, "function_call") == 0) return CM_FINISH_TOOL_CALL;
    if (strcmp(f, "content_filter") == 0) return CM_FINISH_CONTENT_FILTER;
    return CM_FINISH_STOP;
}

/**
 * @brief Decode a non-streaming OpenAI Chat Completions or Embeddings response.
 *
 * Parses the response JSON using @c yyjson_alc bound to @c out->allocator,
 * detects embedded @c error objects even on HTTP 200 responses, populates
 * request ID / metadata / token usage, and dispatches either embedding vectors
 * (when @c data[] is present) or chat choice content, reasoning, refusal, and
 * tool calls.
 *
 * @param adapter_ctx Unused adapter context.
 * @param http        Raw HTTP response from transport.
 * @param out         Decoded result structure (owned by caller until @c cm_result_free()).
 * @param allocator   Client allocator for result buffers.
 * @param error       Optional error sink on protocol or provider error.
 * @return @c CM_OK on success or an error status code.
 */
static cm_status_t openai_decode_response(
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
    yyjson_doc *doc = (http->body != NULL && http->body_len > 0)
        ? yyjson_read_opts((char *)(uintptr_t)http->body, http->body_len, 0, &alc, NULL)
        : NULL;
    if (doc == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse provider response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "response root is not an object");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *err = yyjson_obj_get(root, "error");
    if (err != NULL && !yyjson_is_null(err)) {
        /* Some OpenAI-compatible gateways return HTTP 200 with a top-level error object. */
        yyjson_doc_free(doc);
        openai_decode_error(NULL, http, error);
        if (error != NULL && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    cm_str_view_t id = yy_to_view(yyjson_obj_get(root, "id"));
    if (id.data != NULL && id.len > 0) {
        size_t n = id.len < sizeof(out->request_id_buf) - 1 ? id.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, id.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }
    static const char *const meta_keys[] = { "model", "system_fingerprint", "service_tier", "created" };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    parse_openai_usage(yyjson_obj_get(root, "usage"), &out->usage);

    yyjson_val *data_arr = yyjson_obj_get(root, "data");
    if (yyjson_is_arr(data_arr)) {
        /* Embeddings response: place each vector at its reported index (or array position). */
        out->op_type = CM_OP_EMBEDDING;
        size_t n = yyjson_arr_size(data_arr);
        yyjson_val *e0 = (n > 0) ? yyjson_arr_get(data_arr, 0) : NULL;
        yyjson_val *v0 = e0 ? yyjson_obj_get(e0, "embedding") : NULL;
        size_t dim = yyjson_is_arr(v0) ? yyjson_arr_size(v0) : 0;
        out->embeddings = cm_alloc_embedding_matrix(out->allocator, n, dim, error);
        if (!out->embeddings) {
            yyjson_doc_free(doc);
            return (error && error->code != CM_OK) ? error->code : CM_ERR_PROTOCOL;
        }
        uint8_t *seen = out->allocator->malloc_fn(out->allocator->ctx, n);
        if (!seen) {
            out->allocator->free_fn(out->allocator->ctx, out->embeddings);
            out->embeddings = NULL;
            yyjson_doc_free(doc);
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
        memset(seen, 0, n);
        for (size_t i = 0; i < n; i++) {
            yyjson_val *item = yyjson_arr_get(data_arr, i);
            yyjson_val *idxv = item ? yyjson_obj_get(item, "index") : NULL;
            size_t idx = i;
            if (idxv != NULL && !yyjson_is_null(idxv)) {
                if (!yyjson_is_uint(idxv) || yyjson_get_uint(idxv) >= n) {
                    out->allocator->free_fn(out->allocator->ctx, seen);
                    out->allocator->free_fn(out->allocator->ctx, out->embeddings);
                    out->embeddings = NULL;
                    yyjson_doc_free(doc);
                    if (error) {
                        error->code = CM_ERR_PROTOCOL;
                        cm_error_set_message(error, "invalid embedding index");
                    }
                    return CM_ERR_PROTOCOL;
                }
                idx = (size_t)yyjson_get_uint(idxv);
            }
            yyjson_val *vec = item ? yyjson_obj_get(item, "embedding") : NULL;
            if (seen[idx] || !cm_yy_copy_f64_row(vec, out->embeddings + idx * dim, dim)) {
                out->allocator->free_fn(out->allocator->ctx, seen);
                out->allocator->free_fn(out->allocator->ctx, out->embeddings);
                out->embeddings = NULL;
                yyjson_doc_free(doc);
                if (error) {
                    error->code = CM_ERR_PROTOCOL;
                    cm_error_set_message(error, "malformed or duplicate embedding vector");
                }
                return CM_ERR_PROTOCOL;
            }
            seen[idx] = 1;
        }
        out->allocator->free_fn(out->allocator->ctx, seen);
        out->embedding_count = n;
        out->embedding_dimension = dim;
        yyjson_doc_free(doc);
        return CM_OK;
    }

    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        yyjson_val *fr = yyjson_obj_get(c0, "finish_reason");
        if (fr != NULL && yyjson_is_str(fr)) {
            out->finish_reason = map_openai_finish(yyjson_get_str(fr));
        }
        yyjson_val *message = yyjson_obj_get(c0, "message");
        if (message != NULL && yyjson_is_obj(message)) {
            yyjson_val *cv = yyjson_obj_get(message, "content");
            if (cv != NULL && yyjson_is_str(cv)) {
                cm_str_view_t content = yy_to_view(cv);
                if (content.data != NULL && content.len > 0) {
                    out->text_buf = cm_str_dup_n(out->allocator, content.data, content.len);
                    if (out->text_buf != NULL) {
                        out->message_text = (cm_str_view_t){
                            .data = out->text_buf, .len = content.len
                        };
                    }
                }
            } else if (cv != NULL && yyjson_is_arr(cv)) {
                /* Concatenate structured content array segments carrying "text" fields. */
                size_t tlen = 0;
                size_t cn = yyjson_arr_size(cv);
                for (size_t ci = 0; ci < cn; ci++) {
                    yyjson_val *el = yyjson_arr_get(cv, ci);
                    cm_str_view_t tv = (el && yyjson_is_obj(el))
                        ? yy_to_view(yyjson_obj_get(el, "text")) : (cm_str_view_t){0};
                    if (tv.data != NULL && tv.len > 0) {
                        cm_str_append_n(out->allocator, &out->text_buf, &tlen, tv.data, tv.len);
                    }
                }
                if (out->text_buf != NULL) {
                    out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = tlen };
                }
            }
            /* DeepSeek/Qwen-compatible reasoning_content maps to thinking_text. */
            cm_str_view_t rc = yy_to_view(yyjson_obj_get(message, "reasoning_content"));
            if (rc.data != NULL && rc.len > 0) {
                out->thinking_text = cm_result_store_str(out, rc.data, rc.len);
            }
            cm_str_view_t ref = yy_to_view(yyjson_obj_get(message, "refusal"));
            if (ref.data != NULL && ref.len > 0) {
                out->refusal_text = cm_result_store_str(out, ref.data, ref.len);
            }
            yyjson_val *tcs = yyjson_obj_get(message, "tool_calls");
            if (yyjson_is_arr(tcs)) {
                size_t n = yyjson_arr_size(tcs);
                if (n > 0) {
                    out->tool_calls = out->allocator->malloc_fn(
                        out->allocator->ctx, n * sizeof(cm_tool_call_t));
                    if (out->tool_calls != NULL) {
                        memset(out->tool_calls, 0, n * sizeof(cm_tool_call_t));
                        out->tool_call_count = n;
                        for (size_t i = 0; i < n; i++) {
                            yyjson_val *tc = yyjson_arr_get(tcs, i);
                            cm_tool_call_t *dst = &out->tool_calls[i];
                            cm_str_view_t idv = yy_to_view(yyjson_obj_get(tc, "id"));
                            dst->id = cm_result_store_str(out, idv.data, idv.len);
                            yyjson_val *fn = yyjson_obj_get(tc, "function");
                            if (fn != NULL) {
                                cm_str_view_t nm = yy_to_view(yyjson_obj_get(fn, "name"));
                                cm_str_view_t ar = yy_to_view(yyjson_obj_get(fn, "arguments"));
                                dst->name = cm_result_store_str(out, nm.data, nm.len);
                                dst->arguments_json = (ar.data != NULL && ar.len > 0)
                                    ? cm_result_store_str(out, ar.data, ar.len)
                                    : cm_result_store_str(out, "{}", 2);
                            }
                        }
                    }
                }
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Allocate and initialize per-stream state for OpenAI Chat SSE decoding.
 *
 * @param adapter_ctx      Unused adapter context.
 * @param allocator        Allocator for stream state and yyjson scratch memory.
 * @param out_stream_state Receives the newly allocated @c openai_stream_state_t.
 * @param error            Optional error sink on OOM.
 * @return @c CM_OK on success or @c CM_ERR_NO_MEMORY.
 */
static cm_status_t openai_stream_state_create(
    void *adapter_ctx,
    const cm_allocator_t *allocator,
    void **out_stream_state,
    cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    openai_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
    if (st == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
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
static void openai_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL) return;
    const cm_allocator_t *a = st->allocator;
    for (size_t i = 0; i < st->tool_count; i++) {
        a->free_fn(a->ctx, st->tools[i].id);
        a->free_fn(a->ctx, st->tools[i].name);
        a->free_fn(a->ctx, st->tools[i].args);
    }
    a->free_fn(a->ctx, st);
}

/**
 * @brief Return or initialize the parallel tool-call slot for @p index.
 *
 * @param st    Active stream state.
 * @param index Zero-based @c delta.tool_calls[].index from the SSE chunk.
 * @return Slot index in @c st->tools, or -1 if @p index exceeds @c CM_OPENAI_MAX_PARALLEL_TOOLS.
 */
static int tool_slot(openai_stream_state_t *st, uint64_t index) {
    if (index < st->tool_count) return (int)index;
    if (index >= CM_OPENAI_MAX_PARALLEL_TOOLS) return -1;
    while (st->tool_count <= index) {
        memset(&st->tools[st->tool_count], 0, sizeof(st->tools[0]));
        st->tool_count++;
    }
    return (int)index;
}

/**
 * @brief Emit @c CM_EVENT_TOOL_CALL_READY for completed tool slot @p idx.
 *
 * Defaults empty accumulated arguments to @c "{}" so callers always receive
 * valid JSON.
 *
 * @param st  Active stream state.
 * @param idx Slot index in @c st->tools.
 * @return Action returned by @c st->emit (@c CM_STREAM_CONTINUE or @c CM_STREAM_STOP).
 */
static cm_stream_action_t emit_tool_ready(openai_stream_state_t *st, int idx) {
    if (idx < 0 || idx >= (int)st->tool_count) return CM_STREAM_CONTINUE;
    cm_event_t ev = {0};
    ev.type = CM_EVENT_TOOL_CALL_READY;
    if (st->req_id_len > 0) {
        ev.request_id = (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len };
    }
    cm_tool_call_t tc = {0};
    if (st->tools[idx].id)
        tc.id = (cm_str_view_t){ .data = st->tools[idx].id, .len = strlen(st->tools[idx].id) };
    if (st->tools[idx].name)
        tc.name = (cm_str_view_t){ .data = st->tools[idx].name, .len = strlen(st->tools[idx].name) };
    if (st->tools[idx].args) {
        tc.arguments_json = (cm_str_view_t){ .data = st->tools[idx].args, .len = st->tools[idx].args_len };
    } else {
        tc.arguments_json = CM_STR_LIT("{}");
    }
    ev.as.tool_call = tc;
    return st->emit ? st->emit(&ev, st->emit_ctx) : CM_STREAM_CONTINUE;
}

static cm_status_t flush_pending_tools(openai_stream_state_t *st) {
    for (size_t i = 0; i < st->tool_count; i++) {
        if (!st->tools[i].ready_emitted && st->tools[i].name != NULL) {
            st->tools[i].ready_emitted = true;
            if (emit_tool_ready(st, (int)i) == CM_STREAM_STOP) {
                return CM_ERR_CANCELLED;
            }
        }
    }
    return CM_OK;
}

static cm_status_t emit_terminal_finish(openai_stream_state_t *st) {
    cm_status_t trc = flush_pending_tools(st);
    if (trc != CM_OK) return trc;
    if (st->saw_event && !st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t ev = {0};
        ev.type = CM_EVENT_FINISH;
        if (st->req_id_len > 0) {
            ev.request_id = (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len };
        }
        ev.as.finish_reason = st->has_pending_finish
            ? st->pending_finish_reason
            : (st->tool_count > 0 ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP);
        if (st->emit && st->emit(&ev, st->emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    return CM_OK;
}

/**
 * @brief Decode one SSE @c data frame from an OpenAI Chat Completions stream.
 *
 * Ignores the @c [DONE] sentinel, surfaces mid-stream @c error payloads,
 * deduplicates @c usage events, emits text/thinking/refusal deltas, tracks
 * parallel tool-call argument assembly across chunks, and emits @c CM_EVENT_FINISH.
 *
 * @param adapter_ctx  Unused adapter context.
 * @param stream_state Per-stream state created by @c openai_stream_state_create().
 * @param sse          Parsed SSE frame event.
 * @param emit         Callback receiving normalized stream events.
 * @param emit_ctx     Opaque context forwarded to @p emit.
 * @param error        Optional error sink on invalid JSON or mid-stream error.
 * @return @c CM_OK, @c CM_ERR_CANCELLED, @c CM_ERR_PROTOCOL, or @c CM_ERR_PROVIDER.
 */
static cm_status_t openai_decode_stream_event(
    void *adapter_ctx,
    void *stream_state,
    const cm_sse_event_t *sse,
    cm_event_emit_fn emit,
    void *emit_ctx,
    cm_error_t *error)
{
    (void)adapter_ctx;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL || sse == NULL || sse->data == NULL) return CM_OK;
    st->emit = emit;
    st->emit_ctx = emit_ctx;
    const cm_allocator_t *a = st->allocator;

    /* OpenAI terminates SSE streams with a literal "[DONE]" marker rather than JSON. */
    if (strcmp(sse->data, "[DONE]") == 0) {
        return emit_terminal_finish(st);
    }

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (doc == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse SSE chunk JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return CM_OK;
    }
    st->saw_event = true;

    yyjson_val *err_obj = yyjson_obj_get(root, "error");
    if (err_obj != NULL && !yyjson_is_null(err_obj)) {
        /* Handle mid-stream errors embedded in an SSE chunk instead of HTTP status. */
        cm_str_view_t msg = {0}, pcode = {0};
        if (yyjson_is_obj(err_obj)) {
            msg = yy_to_view(yyjson_obj_get(err_obj, "message"));
            pcode = yy_to_view(yyjson_obj_get(err_obj, "code"));
            if (!pcode.data || pcode.len == 0) {
                pcode = yy_to_view(yyjson_obj_get(err_obj, "type"));
            }
        }
        if (error != NULL) {
            error->code = CM_ERR_PROVIDER;
            if (pcode.data && pcode.len > 0) cm_error_set_provider_code_n(error, pcode.data, pcode.len);
            if (msg.data && msg.len > 0) cm_error_set_message_n(error, msg.data, msg.len);
        }
        yyjson_doc_free(doc);
        return CM_ERR_PROVIDER;
    }

    if (st->req_id_len == 0) {
        cm_str_view_t id = yy_to_view(yyjson_obj_get(root, "id"));
        if (id.data != NULL && id.len > 0) {
            size_t n = id.len < sizeof(st->req_id) - 1 ? id.len : sizeof(st->req_id) - 1;
            memcpy(st->req_id, id.data, n);
            st->req_id[n] = '\0';
            st->req_id_len = n;
        }
    }
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len }
        : (cm_str_view_t){0};

    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (usage != NULL && yyjson_is_obj(usage) && !st->usage_emitted) {
        if (flush_pending_tools(st) != CM_OK) {
            yyjson_doc_free(doc);
            return CM_ERR_CANCELLED;
        }
        cm_event_t ev = {0};
        ev.type = CM_EVENT_USAGE;
        ev.request_id = req_id_v;
        parse_openai_usage(usage, &ev.as.usage);
        if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
            yyjson_doc_free(doc);
            return CM_ERR_CANCELLED;
        }
        st->usage_emitted = true;
    }

    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        yyjson_val *delta = yyjson_obj_get(c0, "delta");
        if (delta != NULL && yyjson_is_obj(delta)) {
            cm_str_view_t content = yy_to_view(yyjson_obj_get(delta, "content"));
            if (content.data != NULL && content.len > 0) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_TEXT_DELTA;
                ev.request_id = req_id_v;
                ev.as.text = content;
                if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc);
                    return CM_ERR_CANCELLED;
                }
            }
            cm_str_view_t reasoning = yy_to_view(yyjson_obj_get(delta, "reasoning_content"));
            if (reasoning.data != NULL && reasoning.len > 0) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_THINKING_DELTA;
                ev.request_id = req_id_v;
                ev.as.text = reasoning;
                if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc);
                    return CM_ERR_CANCELLED;
                }
            }
            cm_str_view_t refusal = yy_to_view(yyjson_obj_get(delta, "refusal"));
            if (refusal.data != NULL && refusal.len > 0) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_TEXT_DELTA;
                ev.request_id = req_id_v;
                ev.as.text = refusal;
                if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc);
                    return CM_ERR_CANCELLED;
                }
            }
            /* Emit CM_EVENT_TOOL_CALL_START once per tool index when id or name first arrives. */
            yyjson_val *tcs = yyjson_obj_get(delta, "tool_calls");
            if (yyjson_is_arr(tcs)) {
                size_t n = yyjson_arr_size(tcs);
                for (size_t i = 0; i < n; i++) {
                    yyjson_val *tc = yyjson_arr_get(tcs, i);
                    yyjson_val *idxv = yyjson_obj_get(tc, "index");
                    uint64_t index = idxv ? yyjson_get_uint(idxv) : i;
                    int slot = tool_slot(st, index);
                    if (slot < 0) continue;

                    yyjson_val *idv = yyjson_obj_get(tc, "id");
                    if (idv != NULL && yyjson_is_str(idv)) {
                        a->free_fn(a->ctx, st->tools[slot].id);
                        st->tools[slot].id = cm_str_dup_n(a, yyjson_get_str(idv), yyjson_get_len(idv));
                        st->tools[slot].has_id = true;
                    }
                    cm_str_view_t delta_args = {0};
                    yyjson_val *fn = yyjson_obj_get(tc, "function");
                    if (fn != NULL && yyjson_is_obj(fn)) {
                        yyjson_val *nm = yyjson_obj_get(fn, "name");
                        if (nm != NULL && yyjson_is_str(nm)) {
                            a->free_fn(a->ctx, st->tools[slot].name);
                            st->tools[slot].name = cm_str_dup_n(a, yyjson_get_str(nm), yyjson_get_len(nm));
                        }
                        yyjson_val *ar = yyjson_obj_get(fn, "arguments");
                        if (ar != NULL && yyjson_is_str(ar) && yyjson_get_len(ar) > 0) {
                            delta_args = yy_to_view(ar);
                            cm_str_append_n(a, &st->tools[slot].args, &st->tools[slot].args_len,
                                            delta_args.data, delta_args.len);
                        }
                    }

                    if (!st->tools[slot].started_emitted &&
                        (st->tools[slot].id != NULL || st->tools[slot].name != NULL)) {
                        st->tools[slot].started_emitted = true;
                        cm_event_t sev = {0};
                        sev.type = CM_EVENT_TOOL_CALL_START;
                        sev.request_id = req_id_v;
                        if (st->tools[slot].id)
                            sev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].id);
                        if (st->tools[slot].name)
                            sev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
                        if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                            yyjson_doc_free(doc);
                            return CM_ERR_CANCELLED;
                        }
                    }

                    cm_event_t ev = {0};
                    ev.type = CM_EVENT_TOOL_CALL_DELTA;
                    ev.request_id = req_id_v;
                    if (st->tools[slot].id)
                        ev.as.tool_call.id = cm_str_from_cstr(st->tools[slot].id);
                    if (st->tools[slot].name)
                        ev.as.tool_call.name = cm_str_from_cstr(st->tools[slot].name);
                    ev.as.tool_call.arguments_json = delta_args;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc);
                        return CM_ERR_CANCELLED;
                    }
                }
            }
        }
        yyjson_val *fr = yyjson_obj_get(c0, "finish_reason");
        if (fr != NULL && yyjson_is_str(fr)) {
            if (flush_pending_tools(st) != CM_OK) {
                yyjson_doc_free(doc);
                return CM_ERR_CANCELLED;
            }
            st->has_pending_finish = true;
            st->pending_finish_reason = map_openai_finish(yyjson_get_str(fr));
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Flush @c CM_EVENT_TOOL_CALL_READY events for all accumulated tool slots.
 *
 * @param adapter_ctx  Unused adapter context.
 * @param stream_state Per-stream state.
 * @param emit         Callback receiving final tool-ready events.
 * @param emit_ctx     Opaque context forwarded to @p emit.
 * @param error        Unused error sink.
 * @return @c CM_OK or @c CM_ERR_CANCELLED if @p emit returns @c CM_STREAM_STOP.
 */
static cm_status_t openai_stream_state_finish(
    void *adapter_ctx,
    void *stream_state,
    cm_event_emit_fn emit,
    void *emit_ctx,
    cm_error_t *error)
{
    (void)adapter_ctx;
    (void)error;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL) return CM_OK;
    st->emit = emit;
    st->emit_ctx = emit_ctx;
    return emit_terminal_finish(st);
}

/**
 * @brief Teardown hook for stateless OpenAI Chat adapter instances (no-op).
 *
 * @param adapter_ctx Unused adapter context.
 */
static void openai_destroy(void *adapter_ctx) {
    (void)adapter_ctx;
}

static const cm_protocol_adapter_vtable_t g_openai_chat_vtable = {
    .abi_version = 3,
    .name = { .data = "openai-chat", .len = 11 },
    .protocol = CM_PROTOCOL_OPENAI_CHAT,
    .stream_framing = CM_STREAM_FRAMING_SSE,
    .encode_request = openai_encode_request,
    .decode_response = openai_decode_response,
    .decode_error = openai_decode_error,
    .free_http_request = openai_free_http_request,
    .stream_state_create = openai_stream_state_create,
    .decode_stream_event = openai_decode_stream_event,
    .stream_state_finish = openai_stream_state_finish,
    .stream_state_destroy = openai_stream_state_destroy,
    .destroy = openai_destroy,
};

/**
 * @brief Register the OpenAI Chat Completions vtable in the static adapter registry.
 */
void cm_openai_chat_adapter_register(void) {
    cm_adapter_register(&g_openai_chat_vtable);
}
