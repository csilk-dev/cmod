/**
 * @file cm_dashscope.c
 * @brief Alibaba DashScope Native protocol adapter implementation.
 *
 * Endpoints:
 * - Text generation: POST /api/v1/services/aigc/text-generation/generation
 * - Multimodal generation: POST /api/v1/services/aigc/multimodal-generation/generation
 * - Text embedding: POST /api/v1/services/embeddings/text-embedding/text-embedding
 * - Text rerank: POST /api/v1/services/rerank/text-rerank/text-rerank
 * Authentication: @c Authorization: Bearer `<secret>` (with @c X-DashScope-SSE: enable for streaming)
 */
#include "cm_dashscope.h"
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

/** @brief DashScope text-only chat generation endpoint path. */
#define CM_DASHSCOPE_CHAT_PATH "/api/v1/services/aigc/text-generation/generation"
/** @brief DashScope multimodal chat generation endpoint path (used when images are present). */
#define CM_DASHSCOPE_MM_PATH   "/api/v1/services/aigc/multimodal-generation/generation"
/** @brief Maximum number of parallel tool calls tracked in a DashScope SSE stream. */
#define CM_DS_MAX_PARALLEL_TOOLS 16

/**
 * @brief Per-stream decoder state for DashScope Native SSE responses.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator used for stream buffers and tool call slots. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @p allocator. */
    char req_id[256];                /**< Cached request_id captured from the first stream chunk. */
    size_t req_id_len;               /**< Byte length of @p req_id. */
    bool saw_event;                  /**< True once at least one SSE JSON chunk has been decoded. */
    bool usage_emitted;              /**< True once CM_EVENT_USAGE has been emitted. */
    bool finish_emitted;             /**< True once CM_EVENT_FINISH has been emitted. */
    cm_usage_t last_usage;           /**< Latest usage snapshot deferred until finish/EOF. */

    /** @brief Per-index accumulator for streamed parallel tool calls. */
    struct {
        char *id;                    /**< Tool call ID. */
        char *name;                  /**< Tool function name. */
        char *args;                  /**< Accumulated JSON arguments string. */
        size_t args_len;             /**< Byte length of @p args. */
        bool started_emitted;        /**< True once CM_EVENT_TOOL_CALL_START has been emitted. */
        bool ready_emitted;          /**< True once CM_EVENT_TOOL_CALL_READY has been emitted. */
    } tools[CM_DS_MAX_PARALLEL_TOOLS];
    size_t tool_count;               /**< High-water mark of initialized slots in @p tools. */
} ds_stream_state_t;

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Extracts a length-delimited string view from a yyjson string node.
 *
 * @param n JSON value node (may be NULL or non-string).
 * @return String view referencing @p n's internal buffer, or empty view if invalid.
 */
static cm_str_view_t ds_v(yyjson_val *n) {
    if (!n) return (cm_str_view_t){0};
    const char *s = yyjson_get_str(n);
    return s ? (cm_str_view_t){ .data = s, .len = yyjson_get_len(n) } : (cm_str_view_t){0};
}

/**
 * @brief Maps a DashScope finish_reason string to the unified cm_finish_reason_t enum.
 *
 * @param f DashScope finish_reason value (e.g., "stop", "length", "tool_calls", "content_filter").
 * @return Mapped finish reason, defaulting to CM_FINISH_STOP.
 */
static cm_finish_reason_t map_ds_finish(const char *f) {
    if (!f) return CM_FINISH_STOP;
    if (strcmp(f, "length") == 0) return CM_FINISH_LENGTH;
    if (strcmp(f, "tool_calls") == 0) return CM_FINISH_TOOL_CALL;
    if (strcmp(f, "content_filter") == 0) return CM_FINISH_CONTENT_FILTER;
    return CM_FINISH_STOP;
}

/**
 * @brief Checks whether any message in a chat request contains image content parts.
 *
 * @param req Chat request to inspect.
 * @return true if at least one CM_PART_IMAGE_URL or CM_PART_IMAGE_DATA part is present.
 */
static bool ds_req_is_multimodal(const cm_chat_request_t *req) {
    if (!req || !req->messages) return false;
    for (size_t i = 0; i < req->message_count; i++) {
        for (size_t j = 0; j < req->messages[i].part_count; j++) {
            cm_part_type_t tp = req->messages[i].parts[j].type;
            if (tp == CM_PART_IMAGE_URL || tp == CM_PART_IMAGE_DATA ||
                tp == CM_PART_AUDIO_URL || tp == CM_PART_AUDIO_DATA ||
                tp == CM_PART_VIDEO_URL) {
                return true;
            }
        }
    }
    return false;
}

static void parse_ds_usage(yyjson_val *usage, cm_usage_t *u) {
    if (!usage || !yyjson_is_obj(usage) || !u) return;
    yyjson_val *it = yyjson_obj_get(usage, "input_tokens");
    yyjson_val *ot = yyjson_obj_get(usage, "output_tokens");
    yyjson_val *tt = yyjson_obj_get(usage, "total_tokens");
    yyjson_val *im = yyjson_obj_get(usage, "image_tokens");
    yyjson_val *au = yyjson_obj_get(usage, "audio_tokens");
    yyjson_val *vi = yyjson_obj_get(usage, "video_tokens");
    yyjson_val *ptd = yyjson_obj_get(usage, "prompt_tokens_details");
    yyjson_val *otd = yyjson_obj_get(usage, "output_tokens_details");
    u->input_tokens = it ? yyjson_get_uint(it) : 0;
    u->output_tokens = ot ? yyjson_get_uint(ot) : 0;
    u->total_tokens = tt ? yyjson_get_uint(tt) : (u->input_tokens + u->output_tokens);
    u->image_tokens = im ? yyjson_get_uint(im) : 0;
    u->audio_tokens = au ? yyjson_get_uint(au) : 0;
    u->video_tokens = vi ? yyjson_get_uint(vi) : 0;
    if (ptd && yyjson_is_obj(ptd)) {
        yyjson_val *cc = yyjson_obj_get(ptd, "cached_tokens");
        if (cc) u->cached_tokens = yyjson_get_uint(cc);
    }
    if (otd && yyjson_is_obj(otd)) {
        yyjson_val *rt = yyjson_obj_get(otd, "reasoning_tokens");
        if (rt) u->reasoning_tokens = yyjson_get_uint(rt);
    }
    u->available = true;
}

/**
 * @brief Encodes a unified message into DashScope Native message JSON format.
 *
 * @param doc        Target mutable yyjson document.
 * @param arr        Target "messages" array to append to.
 * @param m          Source unified message.
 * @param a          Allocator for concatenated text and data URI construction.
 * @param multimodal When true, encodes non-tool message content as an array of text/image objects.
 * @return true on success, false on memory allocation failure.
 */
static bool encode_ds_message(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                              const cm_message_t *m, const cm_allocator_t *a,
                              bool multimodal) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj) return false;
    const char *role = cm_role_name(m->role);
    /* DashScope Native maps developer instructions to the standard "system" role. */
    if (m->role == CM_ROLE_DEVELOPER) role = "system";
    yyjson_mut_obj_add_strcpy(doc, obj, "role", role);

    if (m->role == CM_ROLE_TOOL || (m->tool_call_id.data && m->tool_call_id.len > 0)) {
        cm_yy_add_view(doc, obj, "tool_call_id", m->tool_call_id);
        if (m->name.data && m->name.len > 0) {
            cm_yy_add_view(doc, obj, "name", m->name);
        }
        size_t tlen = 0;
        char *tbuf = cm_msg_concat_text(a, m, &tlen);
        if (!tbuf) return false;
        yyjson_mut_obj_add_strncpy(doc, obj, "content", tbuf, tlen);
        a->free_fn(a->ctx, tbuf);
    } else if (multimodal && m->part_count > 0) {
        /* Multimodal endpoint expects content as an array of text/image/audio/video items. */
        yyjson_mut_val *carr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < m->part_count; i++) {
            const cm_content_part_t *p = &m->parts[i];
            if ((p->type == CM_PART_TEXT || p->type == CM_PART_JSON) && p->as.text.data) {
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, item, "text", p->as.text);
                yyjson_mut_arr_add_val(carr, item);
            } else if (p->type == CM_PART_IMAGE_URL && p->as.media_url.url.data) {
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, item, "image", p->as.media_url.url);
                yyjson_mut_arr_add_val(carr, item);
            } else if (p->type == CM_PART_IMAGE_DATA && p->as.media_data.bytes.data) {
                size_t uri_len = 0;
                char *uri = cm_build_image_data_uri(a, &p->as.media_data, &uri_len);
                if (!uri) return false;
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strncpy(doc, item, "image", uri, uri_len);
                a->free_fn(a->ctx, uri);
                yyjson_mut_arr_add_val(carr, item);
            } else if (p->type == CM_PART_AUDIO_URL && p->as.media_url.url.data) {
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, item, "audio", p->as.media_url.url);
                yyjson_mut_arr_add_val(carr, item);
            } else if (p->type == CM_PART_AUDIO_DATA && p->as.media_data.bytes.data) {
                size_t uri_len = 0;
                char *uri = cm_build_media_data_uri(a, &p->as.media_data,
                                                    CM_STR_LIT("audio/mpeg"), &uri_len);
                if (!uri) return false;
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strncpy(doc, item, "audio", uri, uri_len);
                a->free_fn(a->ctx, uri);
                yyjson_mut_arr_add_val(carr, item);
            } else if (p->type == CM_PART_VIDEO_URL && p->as.media_url.url.data) {
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, item, "video", p->as.media_url.url);
                yyjson_mut_arr_add_val(carr, item);
            }
        }
        yyjson_mut_obj_add_val(doc, obj, "content", carr);
    } else if (m->part_count > 0) {
        size_t total = 0;
        char *buf = cm_msg_concat_text(a, m, &total);
        if (!buf) return false;
        yyjson_mut_obj_add_strncpy(doc, obj, "content", buf, total);
        a->free_fn(a->ctx, buf);
    }

    if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
        yyjson_mut_val *tc_arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < m->tool_call_count; i++) {
            const cm_tool_call_t *tc = &m->tool_calls[i];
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

/* -------------------------------------------------------------------------- */
/* Request Encoding                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Encodes a unified chat, embedding, or rerank operation into a DashScope HTTP request.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param op          Operation descriptor (CM_OP_CHAT, CM_OP_EMBEDDING, or CM_OP_RERANK).
 * @param cred        Resolved credential providing the Bearer secret.
 * @param out         Output HTTP request populated on success.
 * @param error       Optional error object populated on failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t ds_encode_request(
    void *adapter_ctx, const cm_operation_t *op, const cm_credential_t *cred,
    cm_http_request_t *out, cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    if (!op) {
        if (error) error->code = CM_ERR_INVALID_ARGUMENT;
        return CM_ERR_INVALID_ARGUMENT;
    }

    const cm_allocator_t *a = cm_resolve_allocator(op->allocator);
    yyjson_alc alc = cm_yyjson_alc_from(a);

    /* Handle text embedding and text rerank operations on their dedicated DashScope paths. */
    if (op->op_type == CM_OP_EMBEDDING || op->op_type == CM_OP_RERANK) {
        const char *path = (op->op_type == CM_OP_EMBEDDING)
            ? "/api/v1/services/embeddings/text-embedding/text-embedding"
            : "/api/v1/services/rerank/text-rerank/text-rerank";
        out->url = cm_url_join(a, op->base_url, path);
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
        yyjson_mut_val *input = yyjson_mut_obj(doc);
        if (op->op_type == CM_OP_EMBEDDING) {
            if (!op->embedding_request || !op->embedding_request->inputs ||
                op->embedding_request->input_count == 0) {
                yyjson_mut_doc_free(doc); cm_http_request_free_common(out);
                if (error) error->code = CM_ERR_INVALID_ARGUMENT;
                return CM_ERR_INVALID_ARGUMENT;
            }
            yyjson_mut_val *texts = yyjson_mut_arr(doc);
            for (size_t i = 0; i < op->embedding_request->input_count; i++) {
                const char *s = op->embedding_request->inputs[i] ? op->embedding_request->inputs[i] : "";
                yyjson_mut_arr_add_strcpy(doc, texts, s);
            }
            yyjson_mut_obj_add_val(doc, input, "texts", texts);
            yyjson_mut_obj_add_val(doc, root, "input", input);
            if (op->model_provider_options_json.data && op->model_provider_options_json.len > 0) {
                yyjson_mut_val *params = yyjson_mut_obj(doc);
                cm_yy_merge_provider_options(doc, params, op->model_provider_options_json, "dashscope", &alc);
                if (yyjson_mut_obj_size(params) > 0) {
                    yyjson_mut_obj_add_val(doc, root, "parameters", params);
                }
            }
        } else {
            const cm_rerank_request_t *rr = op->rerank_request;
            if (!rr || !rr->documents || rr->document_count == 0) {
                yyjson_mut_doc_free(doc); cm_http_request_free_common(out);
                if (error) error->code = CM_ERR_INVALID_ARGUMENT;
                return CM_ERR_INVALID_ARGUMENT;
            }
            cm_yy_add_view(doc, input, "query", rr->query);
            yyjson_mut_val *docs = yyjson_mut_arr(doc);
            for (size_t i = 0; i < rr->document_count; i++) {
                const char *s = rr->documents[i] ? rr->documents[i] : "";
                yyjson_mut_arr_add_strcpy(doc, docs, s);
            }
            yyjson_mut_obj_add_val(doc, input, "documents", docs);
            yyjson_mut_obj_add_val(doc, root, "input", input);
            if (rr->top_n > 0 || (op->model_provider_options_json.data && op->model_provider_options_json.len > 0)) {
                yyjson_mut_val *params = yyjson_mut_obj(doc);
                if (rr->top_n > 0) yyjson_mut_obj_add_int(doc, params, "top_n", rr->top_n);
                cm_yy_merge_provider_options(doc, params, op->model_provider_options_json, "dashscope", &alc);
                if (yyjson_mut_obj_size(params) > 0) {
                    yyjson_mut_obj_add_val(doc, root, "parameters", params);
                }
            }
        }

        size_t blen = 0;
        out->body = yyjson_mut_write_opts(doc, 0, &alc, &blen, NULL);
        yyjson_mut_doc_free(doc);
        if (!out->body) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->body_len = blen;

        /* Inject Content-Type and optional Authorization: Bearer header for embedding/rerank. */
        bool has_auth = (cred && cred->raw_secret && cred->raw_secret_len > 0);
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

    if (op->op_type != CM_OP_CHAT || !op->chat_request) {
        if (error) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "operation not supported by dashscope");
        }
        return CM_ERR_UNSUPPORTED;
    }
    /* Select multimodal-generation endpoint when any message includes image/audio/video parts. */
    bool multimodal = ds_req_is_multimodal(op->chat_request);
    out->url = cm_url_join(a, op->base_url,
                           multimodal ? CM_DASHSCOPE_MM_PATH : CM_DASHSCOPE_CHAT_PATH);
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

    yyjson_mut_val *input = yyjson_mut_obj(doc);
    yyjson_mut_val *msgs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < req->message_count; i++) {
        if (!encode_ds_message(doc, msgs, &req->messages[i], a, multimodal)) {
            yyjson_mut_doc_free(doc);
            cm_http_request_free_common(out);
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    yyjson_mut_obj_add_val(doc, input, "messages", msgs);
    yyjson_mut_obj_add_val(doc, root, "input", input);

    /* DashScope requires result_format="message" for structured choices; incremental_output enables delta streaming. */
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "result_format", "message");
    if (op->stream) yyjson_mut_obj_add_bool(doc, params, "incremental_output", true);

    const cm_generation_options_t *o = &req->options;
    if (o->has_temperature) yyjson_mut_obj_add_real(doc, params, "temperature", o->temperature);
    if (o->has_top_p) yyjson_mut_obj_add_real(doc, params, "top_p", o->top_p);
    if (o->has_max_output_tokens || op->model_max_output_tokens > 0) {
        int64_t max_toks = o->has_max_output_tokens
            ? o->max_output_tokens : op->model_max_output_tokens;
        yyjson_mut_obj_add_int(doc, params, "max_tokens", max_toks);
    }
    if (o->has_seed) yyjson_mut_obj_add_uint(doc, params, "seed", o->seed);
    if (o->stop_sequence_count > 0 && o->stop_sequences) {
        yyjson_mut_val *stops = yyjson_mut_arr(doc);
        for (size_t i = 0; i < o->stop_sequence_count; i++) {
            cm_yy_arr_add_view(doc, stops, o->stop_sequences[i]);
        }
        yyjson_mut_obj_add_val(doc, params, "stop", stops);
    }
    if (req->tool_count > 0 && req->tools) {
        yyjson_mut_val *tarr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            yyjson_mut_val *fn = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, fn, "name", t->name);
            if (t->description.data && t->description.len > 0)
                cm_yy_add_view(doc, fn, "description", t->description);
            if (t->parameters_json_schema.data && t->parameters_json_schema.len > 0) {
                yyjson_doc *sdoc = cm_yy_read_view(t->parameters_json_schema, &alc);
                yyjson_mut_val *schema = sdoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(sdoc)) : NULL;
                if (sdoc) yyjson_doc_free(sdoc);
                if (schema) yyjson_mut_obj_add_val(doc, fn, "parameters", schema);
            }
            yyjson_mut_obj_add_val(doc, tobj, "function", fn);
            yyjson_mut_arr_add_val(tarr, tobj);
        }
        yyjson_mut_obj_add_val(doc, params, "tools", tarr);

        switch (req->tool_choice.type) {
            case CM_TOOL_CHOICE_NONE:
                yyjson_mut_obj_add_strcpy(doc, params, "tool_choice", "none");
                break;
            case CM_TOOL_CHOICE_REQUIRED:
                yyjson_mut_obj_add_strcpy(doc, params, "tool_choice", "required");
                break;
            case CM_TOOL_CHOICE_NAMED:
                if (req->tool_choice.function_name.data && req->tool_choice.function_name.len > 0) {
                    yyjson_mut_val *tc = yyjson_mut_obj(doc);
                    yyjson_mut_val *fn = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, tc, "type", "function");
                    cm_yy_add_view(doc, fn, "name", req->tool_choice.function_name);
                    yyjson_mut_obj_add_val(doc, tc, "function", fn);
                    yyjson_mut_obj_add_val(doc, params, "tool_choice", tc);
                }
                break;
            case CM_TOOL_CHOICE_AUTO:
            default:
                yyjson_mut_obj_add_strcpy(doc, params, "tool_choice", "auto");
                break;
        }
    }

    if (req->response_format_json.data && req->response_format_json.len > 0) {
        yyjson_doc *rfdoc = cm_yy_read_view(req->response_format_json, &alc);
        yyjson_mut_val *rf = rfdoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(rfdoc)) : NULL;
        if (rfdoc) yyjson_doc_free(rfdoc);
        if (rf) yyjson_mut_obj_add_val(doc, params, "response_format", rf);
    }

    cm_yy_merge_provider_options(doc, params, req->provider_options_json, "dashscope", &alc);
    cm_yy_merge_provider_options(doc, params, op->model_provider_options_json, "dashscope", &alc);
    yyjson_mut_obj_add_val(doc, root, "parameters", params);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (!out->body) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    /* Inject Content-Type, Authorization: Bearer, and X-DashScope-SSE: enable (for streaming). */
    bool has_auth = (cred && cred->raw_secret && cred->raw_secret_len > 0);
    size_t hcount = 1 + (has_auth ? 1 : 0) + (op->stream ? 1 : 0);
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcount);
    if (!out->headers) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hcount);
    out->header_count = hcount;
    size_t hi = 0;
    out->headers[hi++] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    if (has_auth) {
        static const char bp[] = "Authorization: Bearer ";
        out->headers[hi++] = cm_str_cat_n(a, bp, sizeof(bp) - 1,
                                          cred->raw_secret, cred->raw_secret_len);
    }
    if (op->stream) {
        out->headers[hi++] = cm_str_dup_n(a, "X-DashScope-SSE: enable", 23);
    }
    for (size_t i = 0; i < hcount; i++) {
        if (!out->headers[i]) {
            cm_http_request_free_common(out);
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    return CM_OK;
}

/**
 * @brief Releases an HTTP request previously encoded by ds_encode_request().
 *
 * @param adapter_ctx Adapter context (unused).
 * @param req         HTTP request to free and scrub.
 */
static void ds_free_http_request(void *adapter_ctx, cm_http_request_t *req) {
    (void)adapter_ctx;
    cm_http_request_free_common(req);
}

/* -------------------------------------------------------------------------- */
/* Error and Response Decoding                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Decodes a DashScope HTTP error payload into a unified cm_error_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response containing status code and optional JSON error body.
 * @param error       Output error struct to populate.
 * @return Mapped cm_status_t derived from the HTTP status code.
 */
/** @brief Refine HTTP error status using DashScope error code strings. */
static cm_status_t map_ds_error_status(cm_status_t base, cm_str_view_t pcode) {
    if (cm_str_view_eq(pcode, CM_STR_LIT("Arrearage")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("QuotaExceeded")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("AllocationQuota.FreeTierOnly"))) {
        return CM_ERR_QUOTA;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("Throttling")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("Throttling.RateQuota")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("Throttling.AllocationQuota"))) {
        return CM_ERR_RATE_LIMIT;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("InvalidApiKey")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("AccessDenied"))) {
        return CM_ERR_AUTH;
    }
    if (cm_str_view_eq(pcode, CM_STR_LIT("InvalidParameter")) ||
        cm_str_view_eq(pcode, CM_STR_LIT("DataInspectionFailed"))) {
        return CM_ERR_PROTOCOL;
    }
    return base != CM_OK ? base : CM_ERR_PROVIDER;
}

static cm_status_t ds_decode_error(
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

    cm_str_view_t msg = {0}, pcode = {0}, rid = {0};
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_obj(root)) {
            pcode = ds_v(yyjson_obj_get(root, "code"));
            msg = ds_v(yyjson_obj_get(root, "message"));
            rid = ds_v(yyjson_obj_get(root, "request_id"));
            if (pcode.data && pcode.len > 0) {
                status = map_ds_error_status(status, pcode);
            }
        }
    }
    cm_populate_error_common(error, http, status, pcode.data, pcode.len,
                             msg.data, msg.len, rid.data, rid.len);
    if (doc) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Decodes a non-streaming DashScope chat, embedding, or rerank JSON response into cm_result_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response returned by the transport layer.
 * @param out         Output unified result structure.
 * @param allocator   Allocator for result strings, embeddings, rerank results, and tool calls.
 * @param error       Optional error object populated on protocol or provider failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t ds_decode_response(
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
            cm_error_set_message(error, "failed to parse dashscope response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error) error->code = CM_ERR_PROTOCOL;
        return CM_ERR_PROTOCOL;
    }

    /* DashScope signals application errors with top-level "code" and no "output" object. */
    if (yyjson_obj_get(root, "code") != NULL && yyjson_obj_get(root, "output") == NULL) {
        yyjson_doc_free(doc);
        ds_decode_error(NULL, http, error);
        if (error && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    cm_str_view_t rid = ds_v(yyjson_obj_get(root, "request_id"));
    if (rid.data && rid.len > 0) {
        size_t n = rid.len < sizeof(out->request_id_buf) - 1 ? rid.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, rid.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }
    static const char *const meta_keys[] = { "model", "status_code", "request_id" };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    parse_ds_usage(yyjson_obj_get(root, "usage"), &out->usage);

    /* Decode text embedding vectors indexed by text_index to preserve input order. */
    yyjson_val *output = yyjson_obj_get(root, "output");
    yyjson_val *embs = output ? yyjson_obj_get(output, "embeddings") : NULL;
    if (embs && yyjson_is_arr(embs)) {
        out->op_type = CM_OP_EMBEDDING;
        size_t n = yyjson_arr_size(embs);
        yyjson_val *e0 = (n > 0) ? yyjson_arr_get(embs, 0) : NULL;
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
            yyjson_val *item = yyjson_arr_get(embs, i);
            yyjson_val *idxv = item ? yyjson_obj_get(item, "text_index") : NULL;
            size_t idx = i;
            if (idxv != NULL && !yyjson_is_null(idxv)) {
                if (!yyjson_is_uint(idxv) || yyjson_get_uint(idxv) >= n) {
                    out->allocator->free_fn(out->allocator->ctx, seen);
                    out->allocator->free_fn(out->allocator->ctx, out->embeddings);
                    out->embeddings = NULL;
                    yyjson_doc_free(doc);
                    if (error) {
                        error->code = CM_ERR_PROTOCOL;
                        cm_error_set_message(error, "invalid dashscope embedding index");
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
                    cm_error_set_message(error, "malformed or duplicate dashscope embedding vector");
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

    /* Decode text rerank results containing document index and relevance_score. */
    yyjson_val *rr_arr = output ? yyjson_obj_get(output, "results") : NULL;
    if (rr_arr && yyjson_is_arr(rr_arr)) {
        out->op_type = CM_OP_RERANK;
        size_t n = yyjson_arr_size(rr_arr);
        if (n > 0) {
            out->rerank_results = out->allocator->malloc_fn(out->allocator->ctx, sizeof(cm_rerank_result_t) * n);
            if (!out->rerank_results) { yyjson_doc_free(doc); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
            for (size_t i = 0; i < n; i++) {
                yyjson_val *item = yyjson_arr_get(rr_arr, i);
                out->rerank_results[i].struct_size = (uint32_t)sizeof(cm_rerank_result_t);
                yyjson_val *idxv = item ? yyjson_obj_get(item, "index") : NULL;
                yyjson_val *scv = item ? yyjson_obj_get(item, "relevance_score") : NULL;
                out->rerank_results[i].document_index = idxv ? (size_t)yyjson_get_uint(idxv) : i;
                out->rerank_results[i].relevance_score = scv ? yyjson_get_num(scv) : 0.0;
            }
            out->rerank_count = n;
        }
        yyjson_doc_free(doc);
        return CM_OK;
    }

    yyjson_val *choices = output ? yyjson_obj_get(output, "choices") : NULL;
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        out->finish_reason = map_ds_finish(yyjson_get_str(yyjson_obj_get(c0, "finish_reason")));
        yyjson_val *msg = yyjson_obj_get(c0, "message");
        if (msg && yyjson_is_obj(msg)) {
            /* Multimodal responses return content as an array of {"text": ...} blocks rather than a string. */
            yyjson_val *cv = yyjson_obj_get(msg, "content");
            if (cv && yyjson_is_str(cv)) {
                cm_str_view_t content = ds_v(cv);
                if (content.data && content.len > 0) {
                    out->text_buf = cm_str_dup_n(out->allocator, content.data, content.len);
                    if (out->text_buf) {
                        out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = content.len };
                    }
                }
            } else if (cv && yyjson_is_arr(cv)) {
                size_t tlen = 0;
                size_t cn = yyjson_arr_size(cv);
                for (size_t ci = 0; ci < cn; ci++) {
                    yyjson_val *el = yyjson_arr_get(cv, ci);
                    cm_str_view_t tv = el && yyjson_is_obj(el) ? ds_v(yyjson_obj_get(el, "text")) : (cm_str_view_t){0};
                    if (tv.data && tv.len > 0) {
                        cm_str_append_n(out->allocator, &out->text_buf, &tlen, tv.data, tv.len);
                    }
                }
                if (out->text_buf) {
                    out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = tlen };
                }
            }
            cm_str_view_t rc = ds_v(yyjson_obj_get(msg, "reasoning_content"));
            if (rc.data && rc.len > 0) {
                out->thinking_text = cm_result_store_str(out, rc.data, rc.len);
            }
            yyjson_val *tcs = yyjson_obj_get(msg, "tool_calls");
            if (yyjson_is_arr(tcs) && yyjson_arr_size(tcs) > 0) {
                size_t n = yyjson_arr_size(tcs);
                out->tool_calls = out->allocator->malloc_fn(out->allocator->ctx, sizeof(cm_tool_call_t) * n);
                if (out->tool_calls) {
                    memset(out->tool_calls, 0, sizeof(cm_tool_call_t) * n);
                    out->tool_call_count = n;
                    for (size_t i = 0; i < n; i++) {
                        yyjson_val *tc = yyjson_arr_get(tcs, i);
                        cm_str_view_t idv = ds_v(yyjson_obj_get(tc, "id"));
                        out->tool_calls[i].id = cm_result_store_str(out, idv.data, idv.len);
                        yyjson_val *fn = yyjson_obj_get(tc, "function");
                        if (fn) {
                            cm_str_view_t nm = ds_v(yyjson_obj_get(fn, "name"));
                            cm_str_view_t ar = ds_v(yyjson_obj_get(fn, "arguments"));
                            out->tool_calls[i].name = cm_result_store_str(out, nm.data, nm.len);
                            out->tool_calls[i].arguments_json = (ar.data && ar.len > 0)
                                ? cm_result_store_str(out, ar.data, ar.len)
                                : cm_result_store_str(out, "{}", 2);
                        }
                    }
                }
            }
        }
    } else if (output) {
        /* Fallback for legacy text-generation responses using output.text without choices[]. */
        cm_str_view_t otext = ds_v(yyjson_obj_get(output, "text"));
        if (otext.data && otext.len > 0) {
            out->text_buf = cm_str_dup_n(out->allocator, otext.data, otext.len);
            if (out->text_buf) {
                out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = otext.len };
            }
        }
        yyjson_val *ofr = yyjson_obj_get(output, "finish_reason");
        if (ofr && yyjson_is_str(ofr)) {
            out->finish_reason = map_ds_finish(yyjson_get_str(ofr));
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/* -------------------------------------------------------------------------- */
/* SSE Streaming State and Event Decoding                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief Allocates and initializes per-stream state for DashScope SSE decoding.
 *
 * @param adapter_ctx      Adapter context (unused).
 * @param allocator        Allocator for stream state and tool call buffers.
 * @param out_stream_state Output pointer receiving the allocated state handle.
 * @param error            Optional error object populated on allocation failure.
 * @return CM_OK on success, or CM_ERR_NO_MEMORY on allocation failure.
 */
static cm_status_t ds_stream_state_create(
    void *adapter_ctx, const cm_allocator_t *allocator,
    void **out_stream_state, cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    ds_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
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
 * @brief Frees accumulated tool call buffers and destroys a DashScope stream state handle.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle created by ds_stream_state_create().
 */
static void ds_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    ds_stream_state_t *st = (ds_stream_state_t *)stream_state;
    if (!st) return;
    const cm_allocator_t *a = st->allocator;
    for (size_t i = 0; i < st->tool_count; i++) {
        a->free_fn(a->ctx, st->tools[i].id);
        a->free_fn(a->ctx, st->tools[i].name);
        a->free_fn(a->ctx, st->tools[i].args);
    }
    a->free_fn(a->ctx, st);
}

/**
 * @brief Decodes a single DashScope SSE event frame and emits unified stream events.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by ds_stream_state_create().
 * @param sse          Parsed SSE frame containing optional event name and JSON payload.
 * @param emit         Callback invoked for each decoded unified stream event.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object populated on parse or mid-stream provider errors.
 * @return CM_OK on success, CM_ERR_CANCELLED if @p emit stops the stream, or an error code.
 */
static cm_status_t ds_flush_pending_tools(ds_stream_state_t *st, cm_str_view_t req_id_v,
                                          cm_event_emit_fn emit, void *emit_ctx) {
    for (size_t i = 0; i < st->tool_count; i++) {
        if (!st->tools[i].ready_emitted && st->tools[i].name) {
            st->tools[i].ready_emitted = true;
            cm_event_t ev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
            if (st->tools[i].id) ev.as.tool_call.id = cm_str_from_cstr(st->tools[i].id);
            ev.as.tool_call.name = cm_str_from_cstr(st->tools[i].name);
            if (st->tools[i].args) {
                ev.as.tool_call.arguments_json = (cm_str_view_t){
                    .data = st->tools[i].args, .len = st->tools[i].args_len
                };
            } else {
                ev.as.tool_call.arguments_json = CM_STR_LIT("{}");
            }
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) return CM_ERR_CANCELLED;
        }
    }
    return CM_OK;
}

static cm_status_t ds_decode_stream_event(
    void *adapter_ctx, void *stream_state, const cm_sse_event_t *sse,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx;
    ds_stream_state_t *st = (ds_stream_state_t *)stream_state;
    if (!st || !sse || !sse->data) return CM_OK;

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse dashscope SSE JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return CM_OK; }
    st->saw_event = true;

    /* Detect mid-stream errors sent either via SSE event:error or via code-without-output JSON. */
    if ((sse->event && strcmp(sse->event, "error") == 0) ||
        (yyjson_obj_get(root, "code") != NULL && yyjson_obj_get(root, "output") == NULL)) {
        cm_str_view_t pcode = ds_v(yyjson_obj_get(root, "code"));
        cm_str_view_t msg = ds_v(yyjson_obj_get(root, "message"));
        if (error) {
            error->code = CM_ERR_PROVIDER;
            cm_error_set_provider_code_n(error, pcode.data, pcode.len);
            cm_error_set_message_n(error, msg.data, msg.len);
        }
        yyjson_doc_free(doc);
        return CM_ERR_PROVIDER;
    }

    if (st->req_id_len == 0) {
        cm_str_view_t rid = ds_v(yyjson_obj_get(root, "request_id"));
        if (rid.data && rid.len > 0) {
            size_t n = rid.len < sizeof(st->req_id) - 1 ? rid.len : sizeof(st->req_id) - 1;
            memcpy(st->req_id, rid.data, n);
            st->req_id[n] = '\0';
            st->req_id_len = n;
        }
    }
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};

    parse_ds_usage(yyjson_obj_get(root, "usage"), &st->last_usage);

    yyjson_val *output = yyjson_obj_get(root, "output");
    yyjson_val *choices = output ? yyjson_obj_get(output, "choices") : NULL;
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        yyjson_val *msg = yyjson_obj_get(c0, "message");
        if (msg && yyjson_is_obj(msg)) {
            yyjson_val *cv = yyjson_obj_get(msg, "content");
            if (cv && yyjson_is_str(cv)) {
                cm_str_view_t content = ds_v(cv);
                if (content.data && content.len > 0) {
                    cm_event_t ev = { .type = CM_EVENT_TEXT_DELTA, .request_id = req_id_v };
                    ev.as.text = content;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            } else if (cv && yyjson_is_arr(cv)) {
                size_t cn = yyjson_arr_size(cv);
                for (size_t ci = 0; ci < cn; ci++) {
                    yyjson_val *el = yyjson_arr_get(cv, ci);
                    cm_str_view_t tv = el && yyjson_is_obj(el) ? ds_v(yyjson_obj_get(el, "text")) : (cm_str_view_t){0};
                    if (tv.data && tv.len > 0) {
                        cm_event_t ev = { .type = CM_EVENT_TEXT_DELTA, .request_id = req_id_v };
                        ev.as.text = tv;
                        if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                            yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                        }
                    }
                }
            }
            cm_str_view_t rc = ds_v(yyjson_obj_get(msg, "reasoning_content"));
            if (rc.data && rc.len > 0) {
                cm_event_t ev = { .type = CM_EVENT_THINKING_DELTA, .request_id = req_id_v };
                ev.as.text = rc;
                if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            }
            /* Accumulate streamed parallel tool call deltas keyed by tool call index. */
            yyjson_val *tcs = yyjson_obj_get(msg, "tool_calls");
            if (yyjson_is_arr(tcs)) {
                size_t n = yyjson_arr_size(tcs);
                for (size_t i = 0; i < n; i++) {
                    yyjson_val *tc = yyjson_arr_get(tcs, i);
                    yyjson_val *idxv = yyjson_obj_get(tc, "index");
                    uint64_t idx = idxv ? yyjson_get_uint(idxv) : i;
                    if (idx >= CM_DS_MAX_PARALLEL_TOOLS) continue;
                    while (st->tool_count <= idx) {
                        memset(&st->tools[st->tool_count], 0, sizeof(st->tools[0]));
                        st->tool_count++;
                    }
                    cm_str_view_t idv = ds_v(yyjson_obj_get(tc, "id"));
                    if (idv.data && idv.len > 0) {
                        st->allocator->free_fn(st->allocator->ctx, st->tools[idx].id);
                        st->tools[idx].id = cm_str_dup_n(st->allocator, idv.data, idv.len);
                    }
                    cm_str_view_t dargs = {0};
                    yyjson_val *fn = yyjson_obj_get(tc, "function");
                    if (fn) {
                        cm_str_view_t nm = ds_v(yyjson_obj_get(fn, "name"));
                        if (nm.data && nm.len > 0) {
                            st->allocator->free_fn(st->allocator->ctx, st->tools[idx].name);
                            st->tools[idx].name = cm_str_dup_n(st->allocator, nm.data, nm.len);
                        }
                        cm_str_view_t ar = ds_v(yyjson_obj_get(fn, "arguments"));
                        if (ar.data && ar.len > 0) {
                            dargs = ar;
                            cm_str_append_n(st->allocator, &st->tools[idx].args,
                                            &st->tools[idx].args_len, ar.data, ar.len);
                        }
                    }
                    if (!st->tools[idx].started_emitted &&
                        (st->tools[idx].id || st->tools[idx].name)) {
                        st->tools[idx].started_emitted = true;
                        cm_event_t sev = { .type = CM_EVENT_TOOL_CALL_START, .request_id = req_id_v };
                        if (st->tools[idx].id) sev.as.tool_call.id = cm_str_from_cstr(st->tools[idx].id);
                        if (st->tools[idx].name) sev.as.tool_call.name = cm_str_from_cstr(st->tools[idx].name);
                        if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                            yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                        }
                    }
                    cm_event_t dev = { .type = CM_EVENT_TOOL_CALL_DELTA, .request_id = req_id_v };
                    if (st->tools[idx].id) dev.as.tool_call.id = cm_str_from_cstr(st->tools[idx].id);
                    if (st->tools[idx].name) dev.as.tool_call.name = cm_str_from_cstr(st->tools[idx].name);
                    dev.as.tool_call.arguments_json = dargs;
                    if (emit && emit(&dev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            }
        }
        const char *fr = yyjson_get_str(yyjson_obj_get(c0, "finish_reason"));
        if (fr && strcmp(fr, "null") != 0 && fr[0] != '\0' && !st->finish_emitted) {
            if (ds_flush_pending_tools(st, req_id_v, emit, emit_ctx) != CM_OK) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
            if (st->last_usage.available && !st->usage_emitted) {
                cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
                uev.as.usage = st->last_usage;
                st->usage_emitted = true;
                if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
                    yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                }
            }
            st->finish_emitted = true;
            cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
            fev.as.finish_reason = map_ds_finish(fr);
            if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Flushes deferred usage metadata and emits READY events for all streamed tool calls at EOF.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by ds_stream_state_create().
 * @param emit         Event emission callback.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object (unused).
 * @return CM_OK on success, or CM_ERR_CANCELLED if @p emit stops the stream.
 */
static cm_status_t ds_stream_state_finish(
    void *adapter_ctx, void *stream_state,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx; (void)error;
    ds_stream_state_t *st = (ds_stream_state_t *)stream_state;
    if (!st) return CM_OK;
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};
    if (ds_flush_pending_tools(st, req_id_v, emit, emit_ctx) != CM_OK) {
        return CM_ERR_CANCELLED;
    }
    if (st->last_usage.available && !st->usage_emitted) {
        cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
        uev.as.usage = st->last_usage;
        st->usage_emitted = true;
        if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) return CM_ERR_CANCELLED;
    }
    if (st->saw_event && !st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
        fev.as.finish_reason = st->tool_count > 0 ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP;
        if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) return CM_ERR_CANCELLED;
    }
    return CM_OK;
}

/**
 * @brief Destroys adapter-level resources (no-op for stateless DashScope adapter).
 *
 * @param adapter_ctx Adapter context (unused).
 */
static void ds_destroy(void *adapter_ctx) { (void)adapter_ctx; }

/* -------------------------------------------------------------------------- */
/* Adapter VTable and Registration                                            */
/* -------------------------------------------------------------------------- */

/** @brief Protocol adapter virtual table for Alibaba DashScope Native. */
static const cm_protocol_adapter_vtable_t g_dashscope_vtable = {
    .abi_version = 3,
    .name = { .data = "dashscope", .len = 9 },
    .protocol = CM_PROTOCOL_DASHSCOPE,
    .stream_framing = CM_STREAM_FRAMING_SSE,
    .encode_request = ds_encode_request,
    .decode_response = ds_decode_response,
    .decode_error = ds_decode_error,
    .free_http_request = ds_free_http_request,
    .stream_state_create = ds_stream_state_create,
    .decode_stream_event = ds_decode_stream_event,
    .stream_state_finish = ds_stream_state_finish,
    .stream_state_destroy = ds_stream_state_destroy,
    .destroy = ds_destroy,
};

/**
 * @brief Registers the DashScope Native adapter with the global registry.
 */
void cm_dashscope_adapter_register(void) {
    cm_adapter_register(&g_dashscope_vtable);
}
