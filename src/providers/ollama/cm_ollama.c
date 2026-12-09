/**
 * @file cm_ollama.c
 * @brief Ollama Native protocol adapter implementation.
 *
 * Endpoints:
 * - Chat: POST /api/chat (NDJSON streaming when stream=true)
 * - Embedding: POST /api/embed
 * Authentication: Optional @c Authorization: Bearer `<secret>` (local deployments may omit credentials)
 */
#include "cm_ollama.h"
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

/** @brief Ollama Native chat endpoint path. */
#define CM_OLLAMA_CHAT_PATH "/api/chat"

/**
 * @brief Per-stream decoder state for Ollama NDJSON responses.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator used for yyjson parsing and temporary buffers. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @p allocator. */
    size_t synth_call_seq;           /**< Monotonic counter for synthetic tool call IDs when omitted. */
    bool saw_event;                  /**< True once at least one NDJSON chunk was decoded. */
    bool emitted_tool;               /**< True if at least one tool call was emitted in the stream. */
    bool finish_emitted;             /**< True once CM_EVENT_FINISH has been emitted. */
} ollama_stream_state_t;

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Extracts a length-delimited string view from a yyjson string node.
 *
 * @param n JSON value node (may be NULL or non-string).
 * @return String view referencing @p n's internal buffer, or empty view if invalid.
 */
static cm_str_view_t ol_v(yyjson_val *n) {
    if (!n) return (cm_str_view_t){0};
    const char *s = yyjson_get_str(n);
    return s ? (cm_str_view_t){ .data = s, .len = yyjson_get_len(n) } : (cm_str_view_t){0};
}

/**
 * @brief Maps an Ollama done_reason string and tool-call state to cm_finish_reason_t.
 *
 * @param s         Ollama done_reason value (e.g., "stop", "length").
 * @param has_tools Whether any tool calls were emitted in the response.
 * @return Mapped finish reason.
 */
static char *ollama_build_url(const cm_allocator_t *a, cm_str_view_t base,
                              const char *subpath) {
    size_t blen = base.data ? base.len : 0;
    while (blen > 0 && base.data[blen - 1] == '/') blen--;
    bool has_api = (blen >= 4 && memcmp(base.data + blen - 4, "/api", 4) == 0);
    cm_str_view_t trimmed = { .data = base.data, .len = blen };
    if (has_api) {
        return cm_url_join(a, trimmed, subpath);
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "/api%s", subpath);
    return cm_url_join(a, trimmed, buf);
}

static cm_finish_reason_t map_ollama_done(const char *s, bool has_tools) {
    if (s && strcmp(s, "length") == 0) return CM_FINISH_LENGTH;
    /* Ollama reports done_reason="stop" even when returning tool_calls; prioritize tool presence. */
    if (has_tools) return CM_FINISH_TOOL_CALL;
    return CM_FINISH_STOP;
}

/* -------------------------------------------------------------------------- */
/* Request Encoding                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Encodes a unified chat or embedding operation into an Ollama Native HTTP request.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param op          Operation descriptor (CM_OP_CHAT or CM_OP_EMBEDDING).
 * @param cred        Optional resolved credential providing a Bearer secret for remote Ollama hosts.
 * @param out         Output HTTP request populated on success.
 * @param error       Optional error object populated on failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t ol_encode_request(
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

    /* Handle embedding requests via POST /api/embed with batch input array. */
    if (op->op_type == CM_OP_EMBEDDING) {
        if (!op->embedding_request || !op->embedding_request->inputs ||
            op->embedding_request->input_count == 0) {
            if (error) error->code = CM_ERR_INVALID_ARGUMENT;
            return CM_ERR_INVALID_ARGUMENT;
        }
        out->url = ollama_build_url(a, op->base_url, "/embed");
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
        cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "ollama", &alc);

        size_t blen = 0;
        out->body = yyjson_mut_write_opts(doc, 0, &alc, &blen, NULL);
        yyjson_mut_doc_free(doc);
        if (!out->body) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->body_len = blen;

        /* Inject Content-Type and optional Authorization: Bearer header for /api/embed. */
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
            cm_error_set_message(error, "operation not supported by ollama");
        }
        return CM_ERR_UNSUPPORTED;
    }
    out->url = ollama_build_url(a, op->base_url, "/chat");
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
    /* Ollama defaults to streaming if "stream" is omitted, so always set it explicitly. */
    yyjson_mut_obj_add_bool(doc, root, "stream", op->stream);

    yyjson_mut_val *msgs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < req->message_count; i++) {
        const cm_message_t *m = &req->messages[i];
        yyjson_mut_val *mobj = yyjson_mut_obj(doc);
        const char *role = cm_role_name(m->role);
        /* Ollama uses "system" role for developer instructions. */
        if (m->role == CM_ROLE_DEVELOPER) role = "system";
        yyjson_mut_obj_add_strcpy(doc, mobj, "role", role);

        /* Ollama expects raw base64 strings in a separate message.images[] array alongside text content. */
        size_t text_total = 0;
        size_t think_total = 0;
        char *think_buf = NULL;
        yyjson_mut_val *imgs = NULL;
        for (size_t j = 0; j < m->part_count; j++) {
            const cm_content_part_t *p = &m->parts[j];
            if (p->type == CM_PART_IMAGE_DATA && p->as.media_data.bytes.data) {
                if (!imgs) imgs = yyjson_mut_arr(doc);
                size_t b64_len = 0;
                char *b64 = cm_base64_encode(a, p->as.media_data.bytes.data,
                                             p->as.media_data.bytes.len, &b64_len);
                if (b64) {
                    yyjson_mut_arr_add_strncpy(doc, imgs, b64, b64_len);
                    a->free_fn(a->ctx, b64);
                }
            } else if (p->type == CM_PART_IMAGE_URL && p->as.media_url.url.data) {
                cm_str_view_t data_b64 = {0};
                if (cm_parse_base64_data_uri(p->as.media_url.url, NULL, &data_b64)) {
                    if (!imgs) imgs = yyjson_mut_arr(doc);
                    cm_yy_arr_add_view(doc, imgs, data_b64);
                }
            } else if (m->role == CM_ROLE_ASSISTANT && p->type == CM_PART_THINKING &&
                       p->as.thinking.text.data && p->as.thinking.text.len > 0) {
                cm_str_append_n(a, &think_buf, &think_total,
                                p->as.thinking.text.data, p->as.thinking.text.len);
            }
        }
        char *tbuf = cm_msg_concat_text(a, m, &text_total);
        if (!tbuf) {
            if (think_buf) a->free_fn(a->ctx, think_buf);
            yyjson_mut_doc_free(doc);
            cm_http_request_free_common(out);
            if (error) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
        yyjson_mut_obj_add_strncpy(doc, mobj, "content", tbuf, text_total);
        a->free_fn(a->ctx, tbuf);
        if (think_buf) {
            yyjson_mut_obj_add_strncpy(doc, mobj, "thinking", think_buf, think_total);
            a->free_fn(a->ctx, think_buf);
        }
        if (imgs) yyjson_mut_obj_add_val(doc, mobj, "images", imgs);

        /* Ollama tool response messages identify the tool via "tool_name" rather than tool_call_id. */
        if (m->role == CM_ROLE_TOOL) {
            cm_str_view_t tname = (m->name.data && m->name.len > 0)
                ? m->name
                : cm_resolve_tool_name(req, i, m->tool_call_id);
            if (tname.data && tname.len > 0) {
                cm_yy_add_view(doc, mobj, "tool_name", tname);
            }
        }
        if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
            yyjson_mut_val *tcs = yyjson_mut_arr(doc);
            for (size_t j = 0; j < m->tool_call_count; j++) {
                const cm_tool_call_t *tc = &m->tool_calls[j];
                yyjson_mut_val *tobj = yyjson_mut_obj(doc);
                /* Omit adapter-synthesized ollama_call_* IDs when replaying history to Ollama. */
                if (tc->id.data && tc->id.len > 0 &&
                    !(tc->id.len >= 12 && memcmp(tc->id.data, "ollama_call_", 12) == 0)) {
                    cm_yy_add_view(doc, tobj, "id", tc->id);
                }
                yyjson_mut_val *fn = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, fn, "name", tc->name);
                /* Ollama expects function.arguments as a parsed JSON object rather than a string. */
                yyjson_doc *adoc = cm_yy_read_view(tc->arguments_json, &alc);
                yyjson_mut_val *args = adoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(adoc)) : NULL;
                if (adoc) yyjson_doc_free(adoc);
                if (!args) args = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_val(doc, fn, "arguments", args);
                yyjson_mut_obj_add_val(doc, tobj, "function", fn);
                yyjson_mut_arr_add_val(tcs, tobj);
            }
            yyjson_mut_obj_add_val(doc, mobj, "tool_calls", tcs);
        }
        yyjson_mut_arr_add_val(msgs, mobj);
    }
    yyjson_mut_obj_add_val(doc, root, "messages", msgs);

    /* Ollama places sampling parameters under "options" (with num_predict for max tokens). */
    const cm_generation_options_t *o = &req->options;
    bool has_num_predict = o->has_max_output_tokens || op->model_max_output_tokens > 0;
    bool has_opts = o->has_temperature || o->has_top_p || has_num_predict ||
                    o->has_seed || o->has_frequency_penalty || o->has_presence_penalty ||
                    (o->stop_sequence_count > 0);
    if (has_opts) {
        yyjson_mut_val *opts = yyjson_mut_obj(doc);
        if (o->has_temperature) yyjson_mut_obj_add_real(doc, opts, "temperature", o->temperature);
        if (o->has_top_p) yyjson_mut_obj_add_real(doc, opts, "top_p", o->top_p);
        if (has_num_predict) {
            int64_t np = o->has_max_output_tokens
                ? o->max_output_tokens : op->model_max_output_tokens;
            yyjson_mut_obj_add_int(doc, opts, "num_predict", np);
        }
        if (o->has_seed) yyjson_mut_obj_add_uint(doc, opts, "seed", o->seed);
        if (o->has_frequency_penalty) yyjson_mut_obj_add_real(doc, opts, "frequency_penalty", o->frequency_penalty);
        if (o->has_presence_penalty) yyjson_mut_obj_add_real(doc, opts, "presence_penalty", o->presence_penalty);
        if (o->stop_sequence_count > 0 && o->stop_sequences) {
            yyjson_mut_val *stops = yyjson_mut_arr(doc);
            for (size_t i = 0; i < o->stop_sequence_count; i++) {
                cm_yy_arr_add_view(doc, stops, o->stop_sequences[i]);
            }
            yyjson_mut_obj_add_val(doc, opts, "stop", stops);
        }
        yyjson_mut_obj_add_val(doc, root, "options", opts);
    }

    /* Structured output sets "format" to either a JSON Schema object or the literal "json". */
    if (req->response_format_json.data && req->response_format_json.len > 0) {
        bool is_json_mode = false;
        yyjson_mut_val *schema = cm_extract_json_schema(req->response_format_json, doc, &alc, &is_json_mode);
        if (schema != NULL) {
            yyjson_mut_obj_add_val(doc, root, "format", schema);
        } else if (is_json_mode) {
            yyjson_mut_obj_add_strcpy(doc, root, "format", "json");
        }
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
        yyjson_mut_obj_add_val(doc, root, "tools", tarr);
    }

    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "ollama", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "ollama", &alc);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (!out->body) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    /* Inject Content-Type and optional Authorization: Bearer header (omitted for local unauthenticated calls). */
    bool has_auth = (cred && cred->raw_secret && cred->raw_secret_len > 0);
    size_t hcount = has_auth ? 2 : 1;
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcount);
    if (!out->headers) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hcount);
    out->header_count = hcount;
    out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    if (has_auth) {
        static const char bp[] = "Authorization: Bearer ";
        out->headers[1] = cm_str_cat_n(a, bp, sizeof(bp) - 1,
                                       cred->raw_secret, cred->raw_secret_len);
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
 * @brief Releases an HTTP request previously encoded by ol_encode_request().
 *
 * @param adapter_ctx Adapter context (unused).
 * @param req         HTTP request to free and scrub.
 */
static void ol_free_http_request(void *adapter_ctx, cm_http_request_t *req) {
    (void)adapter_ctx;
    cm_http_request_free_common(req);
}

/* -------------------------------------------------------------------------- */
/* Error and Response Decoding                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Decodes an Ollama HTTP error payload into a unified cm_error_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response containing status code and optional JSON error body.
 * @param error       Output error struct to populate.
 * @return Mapped cm_status_t derived from the HTTP status code.
 */
static cm_status_t ol_decode_error(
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

    cm_str_view_t msg = {0};
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_obj(root)) msg = ol_v(yyjson_obj_get(root, "error"));
    }
    cm_populate_error_common(error, http, status, NULL, 0, msg.data, msg.len, NULL, 0);
    if (doc) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Decodes a non-streaming Ollama chat or embedding JSON response into cm_result_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response returned by the transport layer.
 * @param out         Output unified result structure.
 * @param allocator   Allocator for result buffers, embeddings, and tool calls.
 * @param error       Optional error object populated on protocol or provider failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t ol_decode_response(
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
            cm_error_set_message(error, "failed to parse ollama response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error) error->code = CM_ERR_PROTOCOL;
        return CM_ERR_PROTOCOL;
    }

    /* Check for an application-level "error" field even on HTTP 200 responses. */
    if (yyjson_obj_get(root, "error") != NULL) {
        yyjson_doc_free(doc);
        ol_decode_error(NULL, http, error);
        if (error && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    yyjson_val *pe = yyjson_obj_get(root, "prompt_eval_count");
    yyjson_val *ec = yyjson_obj_get(root, "eval_count");
    if (pe || ec) {
        out->usage.input_tokens = pe ? yyjson_get_uint(pe) : 0;
        out->usage.output_tokens = ec ? yyjson_get_uint(ec) : 0;
        out->usage.total_tokens = out->usage.input_tokens + out->usage.output_tokens;
        out->usage.available = true;
    }
    static const char *const meta_keys[] = {
        "model", "created_at", "done_reason",
        "total_duration", "load_duration", "prompt_eval_duration", "eval_duration"
    };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    /* Decode /api/embed response containing a 2D "embeddings" float array. */
    yyjson_val *embs = yyjson_obj_get(root, "embeddings");
    if (embs && yyjson_is_arr(embs)) {
        out->op_type = CM_OP_EMBEDDING;
        size_t n = yyjson_arr_size(embs);
        yyjson_val *v0 = (n > 0) ? yyjson_arr_get(embs, 0) : NULL;
        size_t dim = yyjson_is_arr(v0) ? yyjson_arr_size(v0) : 0;
        out->embeddings = cm_alloc_embedding_matrix(out->allocator, n, dim, error);
        if (!out->embeddings) {
            yyjson_doc_free(doc);
            return (error && error->code != CM_OK) ? error->code : CM_ERR_PROTOCOL;
        }
        for (size_t i = 0; i < n; i++) {
            if (!cm_yy_copy_f64_row(yyjson_arr_get(embs, i), out->embeddings + i * dim, dim)) {
                out->allocator->free_fn(out->allocator->ctx, out->embeddings);
                out->embeddings = NULL;
                yyjson_doc_free(doc);
                if (error) {
                    error->code = CM_ERR_PROTOCOL;
                    cm_error_set_message(error, "malformed ollama embedding vector");
                }
                return CM_ERR_PROTOCOL;
            }
        }
        out->embedding_count = n;
        out->embedding_dimension = dim;
        yyjson_doc_free(doc);
        return CM_OK;
    }

    yyjson_val *msg = yyjson_obj_get(root, "message");
    if (msg && yyjson_is_obj(msg)) {
        cm_str_view_t content = ol_v(yyjson_obj_get(msg, "content"));
        if (content.data && content.len > 0) {
            out->text_buf = cm_str_dup_n(out->allocator, content.data, content.len);
            if (out->text_buf) {
                out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = content.len };
            }
        }
        /* Extract assistant thinking trace (for reasoning models such as qwen3/deepseek-r1). */
        cm_str_view_t think = ol_v(yyjson_obj_get(msg, "thinking"));
        if (think.data && think.len > 0) {
            out->thinking_text = cm_result_store_str(out, think.data, think.len);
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
                    cm_str_view_t cid = ol_v(yyjson_obj_get(tc, "id"));
                    if (cid.data && cid.len > 0) {
                        out->tool_calls[i].id = cm_result_store_str(out, cid.data, cid.len);
                    } else {
                        /* Synthesize an ID when Ollama omits tool_call.id. */
                        char synth[32];
                        int sl = snprintf(synth, sizeof(synth), "ollama_call_%zu", i);
                        out->tool_calls[i].id = cm_result_store_str(out, synth, (size_t)sl);
                    }
                    yyjson_val *fn = yyjson_obj_get(tc, "function");
                    if (fn) {
                        cm_str_view_t nm = ol_v(yyjson_obj_get(fn, "name"));
                        out->tool_calls[i].name = cm_result_store_str(out, nm.data, nm.len);
                        /* Accept either pre-serialized JSON string or native JSON object for arguments. */
                        yyjson_val *args = yyjson_obj_get(fn, "arguments");
                        if (args && yyjson_is_str(args)) {
                            cm_str_view_t av = ol_v(args);
                            out->tool_calls[i].arguments_json = (av.data && av.len > 0)
                                ? cm_result_store_str(out, av.data, av.len)
                                : cm_result_store_str(out, "{}", 2);
                        } else if (args) {
                            size_t jlen = 0;
                            char *j = yyjson_val_write_opts(args, 0, &alc, &jlen, NULL);
                            if (j) {
                                out->tool_calls[i].arguments_json = cm_result_store_str(out, j, jlen);
                                out->allocator->free_fn(out->allocator->ctx, j);
                            } else {
                                out->tool_calls[i].arguments_json = cm_result_store_str(out, "{}", 2);
                            }
                        } else {
                            out->tool_calls[i].arguments_json = cm_result_store_str(out, "{}", 2);
                        }
                    }
                }
            }
        }
    }
    out->finish_reason = map_ollama_done(
        yyjson_get_str(yyjson_obj_get(root, "done_reason")),
        out->tool_call_count > 0);

    yyjson_doc_free(doc);
    return CM_OK;
}

/* -------------------------------------------------------------------------- */
/* NDJSON Streaming State and Event Decoding                                  */
/* -------------------------------------------------------------------------- */

/**
 * @brief Allocates and initializes per-stream state for Ollama NDJSON decoding.
 *
 * @param adapter_ctx      Adapter context (unused).
 * @param allocator        Allocator for stream state and yyjson parsing.
 * @param out_stream_state Output pointer receiving the allocated state handle.
 * @param error            Optional error object populated on allocation failure.
 * @return CM_OK on success, or CM_ERR_NO_MEMORY on allocation failure.
 */
static cm_status_t ol_stream_state_create(
    void *adapter_ctx, const cm_allocator_t *allocator,
    void **out_stream_state, cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    ollama_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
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
 * @brief Destroys an Ollama stream state handle.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle created by ol_stream_state_create().
 */
static void ol_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    ollama_stream_state_t *st = (ollama_stream_state_t *)stream_state;
    if (!st) return;
    st->allocator->free_fn(st->allocator->ctx, st);
}

/**
 * @brief Decodes a single Ollama NDJSON line chunk and emits unified stream events.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by ol_stream_state_create().
 * @param sse          Stream frame whose @p data holds one NDJSON object line.
 * @param emit         Callback invoked for each decoded unified stream event.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object populated on parse or mid-stream provider errors.
 * @return CM_OK on success, CM_ERR_CANCELLED if @p emit stops the stream, or an error code.
 */
static cm_status_t ol_decode_stream_event(
    void *adapter_ctx, void *stream_state, const cm_sse_event_t *sse,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx;
    ollama_stream_state_t *st = (ollama_stream_state_t *)stream_state;
    if (!st || !sse || !sse->data) return CM_OK;

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse ollama NDJSON chunk");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return CM_OK; }
    st->saw_event = true;

    /* Detect mid-stream errors signaled by a string "error" field in an NDJSON chunk. */
    yyjson_val *errv = yyjson_obj_get(root, "error");
    if (errv && yyjson_is_str(errv)) {
        if (error) {
            error->code = CM_ERR_PROVIDER;
            cm_error_set_message_n(error, yyjson_get_str(errv), yyjson_get_len(errv));
        }
        yyjson_doc_free(doc);
        return CM_ERR_PROVIDER;
    }

    yyjson_val *msg = yyjson_obj_get(root, "message");
    if (msg && yyjson_is_obj(msg)) {
        cm_str_view_t think = ol_v(yyjson_obj_get(msg, "thinking"));
        if (think.data && think.len > 0) {
            cm_event_t ev = { .type = CM_EVENT_THINKING_DELTA };
            ev.as.text = think;
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
        cm_str_view_t content = ol_v(yyjson_obj_get(msg, "content"));
        if (content.data && content.len > 0) {
            cm_event_t ev = { .type = CM_EVENT_TEXT_DELTA };
            ev.as.text = content;
            if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
        yyjson_val *tcs = yyjson_obj_get(msg, "tool_calls");
        if (yyjson_is_arr(tcs)) {
            size_t n = yyjson_arr_size(tcs);
            for (size_t i = 0; i < n; i++) {
                st->emitted_tool = true;
                yyjson_val *tc = yyjson_arr_get(tcs, i);
                cm_str_view_t cid = ol_v(yyjson_obj_get(tc, "id"));
                char synth[32];
                if (!cid.data || cid.len == 0) {
                    int sl = snprintf(synth, sizeof(synth), "ollama_call_%zu", st->synth_call_seq++);
                    cid = (cm_str_view_t){ .data = synth, .len = (size_t)sl };
                }
                yyjson_val *fn = yyjson_obj_get(tc, "function");
                cm_str_view_t nm = fn ? ol_v(yyjson_obj_get(fn, "name")) : (cm_str_view_t){0};
                yyjson_val *args = fn ? yyjson_obj_get(fn, "arguments") : NULL;
                char *j = NULL;
                size_t jlen = 0;
                cm_str_view_t av = CM_STR_LIT("{}");
                if (args && yyjson_is_str(args)) {
                    av = ol_v(args);
                } else if (args) {
                    j = yyjson_val_write_opts(args, 0, &st->alc, &jlen, NULL);
                    if (j) av = (cm_str_view_t){ .data = j, .len = jlen };
                }

                /* Ollama emits full tool call arguments in one chunk; send START then READY immediately. */
                cm_event_t sev = { .type = CM_EVENT_TOOL_CALL_START };
                sev.as.tool_call.id = cid;
                sev.as.tool_call.name = nm;
                if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                    if (j) st->allocator->free_fn(st->allocator->ctx, j);
                    yyjson_doc_free(doc);
                    return CM_ERR_CANCELLED;
                }
                cm_event_t rev = { .type = CM_EVENT_TOOL_CALL_READY };
                rev.as.tool_call.id = cid;
                rev.as.tool_call.name = nm;
                rev.as.tool_call.arguments_json = av;
                cm_stream_action_t act = emit ? emit(&rev, emit_ctx) : CM_STREAM_CONTINUE;
                if (j) st->allocator->free_fn(st->allocator->ctx, j);
                if (act == CM_STREAM_STOP) {
                    yyjson_doc_free(doc);
                    return CM_ERR_CANCELLED;
                }
            }
        }
    }

    /* Final NDJSON chunk with done=true carries token counts and done_reason. */
    if (yyjson_get_bool(yyjson_obj_get(root, "done"))) {
        yyjson_val *pe = yyjson_obj_get(root, "prompt_eval_count");
        yyjson_val *ec = yyjson_obj_get(root, "eval_count");
        if (pe || ec) {
            cm_event_t uev = { .type = CM_EVENT_USAGE };
            uev.as.usage.input_tokens = pe ? yyjson_get_uint(pe) : 0;
            uev.as.usage.output_tokens = ec ? yyjson_get_uint(ec) : 0;
            uev.as.usage.total_tokens = uev.as.usage.input_tokens + uev.as.usage.output_tokens;
            uev.as.usage.available = true;
            if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
        if (!st->finish_emitted) {
            st->finish_emitted = true;
            cm_event_t fev = { .type = CM_EVENT_FINISH };
            fev.as.finish_reason = map_ollama_done(
                yyjson_get_str(yyjson_obj_get(root, "done_reason")),
                st->emitted_tool);
            if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Finalizes an Ollama NDJSON stream when the transport reaches EOF.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle (unused).
 * @param emit         Event emission callback (unused).
 * @param emit_ctx     Caller context (unused).
 * @param error        Optional error object (unused).
 * @return CM_OK.
 */
static cm_status_t ol_stream_state_finish(
    void *adapter_ctx, void *stream_state,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx; (void)error;
    ollama_stream_state_t *st = (ollama_stream_state_t *)stream_state;
    if (st && st->saw_event && !st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t fev = { .type = CM_EVENT_FINISH };
        fev.as.finish_reason = st->emitted_tool ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP;
        if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    return CM_OK;
}

/**
 * @brief Destroys adapter-level resources (no-op for stateless Ollama adapter).
 *
 * @param adapter_ctx Adapter context (unused).
 */
static void ol_destroy(void *adapter_ctx) { (void)adapter_ctx; }

/* -------------------------------------------------------------------------- */
/* Adapter VTable and Registration                                            */
/* -------------------------------------------------------------------------- */

/** @brief Protocol adapter virtual table for Ollama Native. */
static const cm_protocol_adapter_vtable_t g_ollama_vtable = {
    .abi_version = 3,
    .name = { .data = "ollama", .len = 6 },
    .protocol = CM_PROTOCOL_OLLAMA,
    .stream_framing = CM_STREAM_FRAMING_NDJSON,
    .encode_request = ol_encode_request,
    .decode_response = ol_decode_response,
    .decode_error = ol_decode_error,
    .free_http_request = ol_free_http_request,
    .stream_state_create = ol_stream_state_create,
    .decode_stream_event = ol_decode_stream_event,
    .stream_state_finish = ol_stream_state_finish,
    .stream_state_destroy = ol_stream_state_destroy,
    .destroy = ol_destroy,
};

/**
 * @brief Registers the Ollama Native adapter with the global registry.
 */
void cm_ollama_adapter_register(void) {
    cm_adapter_register(&g_ollama_vtable);
}
