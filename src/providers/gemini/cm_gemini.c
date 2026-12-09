/**
 * @file cm_gemini.c
 * @brief Google Gemini GenerateContent protocol adapter implementation.
 *
 * Endpoints:
 * - Chat: POST /v1beta/models/{model}:generateContent (streaming :streamGenerateContent?alt=sse)
 * - Embedding: POST /v1beta/models/{model}:embedContent or :batchEmbedContents
 * Authentication: @c x-goog-api-key: `<secret>`
 */
#include "cm_gemini.h"
#include "cm_adapter.h"
#include "cm_provider_common.h"
#include "cm_error_internal.h"
#include "cm_transport.h"
#include <yyjson.h>
#include <string.h>
#include <stdio.h>

/* -------------------------------------------------------------------------- */
/* Stream State                                                               */
/* -------------------------------------------------------------------------- */

/**
 * @brief Per-stream decoder state for Google Gemini SSE responses.
 */
typedef struct {
    const cm_allocator_t *allocator; /**< Allocator used for yyjson parsing and temporary buffers. */
    yyjson_alc alc;                  /**< yyjson allocator bridged from @p allocator. */
    char req_id[256];                /**< Cached responseId captured from the first stream chunk. */
    size_t req_id_len;               /**< Byte length of @p req_id. */
    size_t synth_call_seq;           /**< Monotonic counter for synthetic tool call IDs when omitted. */
    bool saw_event;                  /**< True once at least one JSON chunk has been decoded. */
    bool emitted_tool;               /**< True if at least one functionCall was emitted in the stream. */
    bool usage_emitted;              /**< True once CM_EVENT_USAGE has been emitted. */
    bool finish_emitted;             /**< True once CM_EVENT_FINISH has been emitted. */
    cm_usage_t last_usage;           /**< Latest usageMetadata snapshot deferred until finish/EOF. */
} gemini_stream_state_t;

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Extracts a length-delimited string view from a yyjson string node.
 *
 * @param n JSON value node (may be NULL or non-string).
 * @return String view referencing @p n's internal buffer, or empty view if invalid.
 */
static cm_str_view_t gy_v(yyjson_val *n) {
    if (!n) return (cm_str_view_t){0};
    const char *s = yyjson_get_str(n);
    return s ? (cm_str_view_t){ .data = s, .len = yyjson_get_len(n) } : (cm_str_view_t){0};
}

/**
 * @brief Strips a leading "models/" resource prefix from a Gemini model name if present.
 *
 * @param model Model identifier view.
 * @return Subview without the leading "models/" prefix.
 */
static cm_str_view_t strip_models_prefix(cm_str_view_t model) {
    if (model.data != NULL && model.len > 7 && memcmp(model.data, "models/", 7) == 0) {
        return (cm_str_view_t){ .data = model.data + 7, .len = model.len - 7 };
    }
    return model;
}

/**
 * @brief Constructs a Gemini REST endpoint URL for a model and action suffix.
 *
 * @param a      Allocator for the resulting URL string.
 * @param base   Base URL configured for the provider.
 * @param model  Remote model identifier (with or without "models/" prefix).
 * @param action Gemini action suffix (e.g., ":generateContent", ":embedContent").
 * @return Newly allocated URL string, or NULL on allocation failure.
 */
static char *gemini_build_url(const cm_allocator_t *a, cm_str_view_t base,
                              cm_str_view_t model, const char *action) {
    model = strip_models_prefix(model);
    size_t blen = base.data ? base.len : 0;
    while (blen > 0 && base.data[blen - 1] == '/') blen--;
    /* Avoid duplicating version prefixes if the caller already included /v1beta, /v1alpha, or /v1. */
    bool has_ver = (blen >= 7 && memcmp(base.data + blen - 7, "/v1beta", 7) == 0) ||
                   (blen >= 8 && memcmp(base.data + blen - 8, "/v1alpha", 8) == 0) ||
                   (blen >= 3 && memcmp(base.data + blen - 3, "/v1", 3) == 0);
    const char *prefix = has_ver ? "/models/" : "/v1beta/models/";
    size_t plen = strlen(prefix);
    size_t mlen = model.data ? model.len : 0;
    size_t alen = strlen(action);
    size_t total = blen + plen + mlen + alen;
    char *url = a->malloc_fn(a->ctx, total + 1);
    if (!url) return NULL;
    size_t off = 0;
    if (blen) { memcpy(url + off, base.data, blen); off += blen; }
    memcpy(url + off, prefix, plen); off += plen;
    if (mlen) { memcpy(url + off, model.data, mlen); off += mlen; }
    memcpy(url + off, action, alen); off += alen;
    url[off] = '\0';
    return url;
}

/**
 * @brief Infers a MIME type for Gemini fileData parts from detail metadata or URL extension.
 *
 * @param type   Unified media URL part type.
 * @param url    Media or file URI.
 * @param detail Optional detail string (treated as an explicit MIME type if it contains '/').
 * @return Inferred MIME type string view.
 */
static cm_str_view_t infer_gemini_mime(cm_part_type_t type,
                                       cm_str_view_t url, cm_str_view_t detail) {
    if (detail.data && detail.len > 0 && memchr(detail.data, '/', detail.len) != NULL) {
        return detail;
    }
    if (url.data && url.len > 0) {
        size_t len = url.len;
        /* Ignore query parameters when matching file extension. */
        const char *q = memchr(url.data, '?', len);
        if (q) len = (size_t)(q - url.data);
        if (len >= 4 && memcmp(url.data + len - 4, ".png", 4) == 0) return CM_STR_LIT("image/png");
        if (len >= 5 && memcmp(url.data + len - 5, ".webp", 5) == 0) return CM_STR_LIT("image/webp");
        if (len >= 4 && memcmp(url.data + len - 4, ".gif", 4) == 0) return CM_STR_LIT("image/gif");
        if (len >= 4 && memcmp(url.data + len - 4, ".pdf", 4) == 0) return CM_STR_LIT("application/pdf");
        if (len >= 4 && memcmp(url.data + len - 4, ".mp3", 4) == 0) return CM_STR_LIT("audio/mpeg");
        if (len >= 4 && memcmp(url.data + len - 4, ".wav", 4) == 0) return CM_STR_LIT("audio/wav");
        if (len >= 4 && memcmp(url.data + len - 4, ".mp4", 4) == 0) return CM_STR_LIT("video/mp4");
    }
    if (type == CM_PART_FILE_URL) return CM_STR_LIT("application/pdf");
    if (type == CM_PART_AUDIO_URL) return CM_STR_LIT("audio/mpeg");
    if (type == CM_PART_VIDEO_URL) return CM_STR_LIT("video/mp4");
    return CM_STR_LIT("image/jpeg");
}

/**
 * @brief Checks whether a tool call ID was synthetically generated by this adapter.
 *
 * @param id Tool call identifier view.
 * @return true if @p id starts with "gemini_call_", false otherwise.
 */
static bool is_synth_gemini_id(cm_str_view_t id) {
    return id.data && id.len >= 12 && memcmp(id.data, "gemini_call_", 12) == 0;
}

/**
 * @brief Maps a Gemini finishReason string and tool-call state to cm_finish_reason_t.
 *
 * @param s         Gemini finishReason string (e.g., "STOP", "MAX_TOKENS", "SAFETY").
 * @param has_tools Whether any functionCall parts were produced in the response.
 * @return Mapped finish reason.
 */
static cm_finish_reason_t map_gem_finish(const char *s, bool has_tools) {
    if (s) {
        if (strcmp(s, "MAX_TOKENS") == 0) return CM_FINISH_LENGTH;
        if (strcmp(s, "SAFETY") == 0 || strcmp(s, "RECITATION") == 0 ||
            strcmp(s, "BLOCKLIST") == 0 || strcmp(s, "PROHIBITED_CONTENT") == 0 ||
            strcmp(s, "SPII") == 0 || strcmp(s, "IMAGE_SAFETY") == 0)
            return CM_FINISH_CONTENT_FILTER;
        if (strcmp(s, "MALFORMED_FUNCTION_CALL") == 0) return CM_FINISH_ERROR;
    }
    /* Gemini reports finishReason="STOP" even for tool calls; prioritize tool call signal. */
    if (has_tools) return CM_FINISH_TOOL_CALL;
    return CM_FINISH_STOP;
}

static void parse_gem_usage(yyjson_val *um, cm_usage_t *u) {
    if (!um || !yyjson_is_obj(um) || !u) return;
    yyjson_val *pt = yyjson_obj_get(um, "promptTokenCount");
    yyjson_val *ct = yyjson_obj_get(um, "candidatesTokenCount");
    yyjson_val *tt = yyjson_obj_get(um, "totalTokenCount");
    yyjson_val *rt = yyjson_obj_get(um, "thoughtsTokenCount");
    yyjson_val *cc = yyjson_obj_get(um, "cachedContentTokenCount");
    u->input_tokens = pt ? yyjson_get_uint(pt) : 0;
    u->output_tokens = ct ? yyjson_get_uint(ct) : 0;
    u->total_tokens = tt ? yyjson_get_uint(tt) : (u->input_tokens + u->output_tokens);
    u->reasoning_tokens = rt ? yyjson_get_uint(rt) : 0;
    u->cached_tokens = cc ? yyjson_get_uint(cc) : 0;
    u->image_tokens = 0;
    u->audio_tokens = 0;
    u->video_tokens = 0;

    yyjson_val *ptd = yyjson_obj_get(um, "promptTokensDetails");
    if (ptd && yyjson_is_arr(ptd)) {
        size_t dn = yyjson_arr_size(ptd);
        for (size_t i = 0; i < dn; i++) {
            yyjson_val *item = yyjson_arr_get(ptd, i);
            if (!item || !yyjson_is_obj(item)) continue;
            const char *mod = yyjson_get_str(yyjson_obj_get(item, "modality"));
            uint64_t cnt = yyjson_get_uint(yyjson_obj_get(item, "tokenCount"));
            if (!mod) continue;
            if (strcmp(mod, "IMAGE") == 0) u->image_tokens += cnt;
            else if (strcmp(mod, "AUDIO") == 0) u->audio_tokens += cnt;
            else if (strcmp(mod, "VIDEO") == 0) u->video_tokens += cnt;
        }
    }
    u->available = true;
}

/* -------------------------------------------------------------------------- */
/* Request Encoding                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Encodes a unified chat or embedding operation into a Gemini HTTP request.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param op          Operation descriptor (CM_OP_CHAT or CM_OP_EMBEDDING).
 * @param cred        Resolved credential providing the API key for x-goog-api-key header.
 * @param out         Output HTTP request populated on success.
 * @param error       Optional error object populated on failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t gem_encode_request(
    void *adapter_ctx,
    const cm_operation_t *op,
    const cm_credential_t *cred,
    cm_http_request_t *out,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    if (op == NULL) {
        if (error) error->code = CM_ERR_INVALID_ARGUMENT;
        return CM_ERR_INVALID_ARGUMENT;
    }

    const cm_allocator_t *a = cm_resolve_allocator(op->allocator);
    yyjson_alc alc = cm_yyjson_alc_from(a);

    /* Handle embedding requests via :embedContent (single) or :batchEmbedContents (multi-input). */
    if (op->op_type == CM_OP_EMBEDDING) {
        if (!op->embedding_request || !op->embedding_request->inputs ||
            op->embedding_request->input_count == 0) {
            if (error) error->code = CM_ERR_INVALID_ARGUMENT;
            return CM_ERR_INVALID_ARGUMENT;
        }
        bool batch = op->embedding_request->input_count > 1;
        out->url = gemini_build_url(a, op->base_url, op->remote_model,
                                    batch ? ":batchEmbedContents" : ":embedContent");
        if (!out->url) { if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->method = (char *)"POST";
        out->allocator = a;

        yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
        if (!doc) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);

        if (!batch) {
            const char *txt = op->embedding_request->inputs[0] ? op->embedding_request->inputs[0] : "";
            yyjson_mut_val *content = yyjson_mut_obj(doc);
            yyjson_mut_val *parts = yyjson_mut_arr(doc);
            yyjson_mut_val *p = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, p, "text", txt);
            yyjson_mut_arr_add_val(parts, p);
            yyjson_mut_obj_add_val(doc, content, "parts", parts);
            yyjson_mut_obj_add_val(doc, root, "content", content);
            cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "gemini", &alc);
        } else {
            /* Batch embedding requires each request item to carry an explicit "models/<id>" field. */
            cm_str_view_t clean_model = strip_models_prefix(op->remote_model);
            char *model_path = cm_str_cat_n(a, "models/", 7,
                                            clean_model.data ? clean_model.data : "",
                                            clean_model.len);
            yyjson_mut_val *reqs = yyjson_mut_arr(doc);
            for (size_t i = 0; i < op->embedding_request->input_count; i++) {
                const char *txt = op->embedding_request->inputs[i] ? op->embedding_request->inputs[i] : "";
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                if (model_path) yyjson_mut_obj_add_strcpy(doc, r, "model", model_path);
                yyjson_mut_val *content = yyjson_mut_obj(doc);
                yyjson_mut_val *parts = yyjson_mut_arr(doc);
                yyjson_mut_val *p = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, p, "text", txt);
                yyjson_mut_arr_add_val(parts, p);
                yyjson_mut_obj_add_val(doc, content, "parts", parts);
                yyjson_mut_obj_add_val(doc, r, "content", content);
                cm_yy_merge_provider_options(doc, r, op->model_provider_options_json, "gemini", &alc);
                yyjson_mut_arr_add_val(reqs, r);
            }
            if (model_path) a->free_fn(a->ctx, model_path);
            yyjson_mut_obj_add_val(doc, root, "requests", reqs);
        }

        size_t blen = 0;
        out->body = yyjson_mut_write_opts(doc, 0, &alc, &blen, NULL);
        yyjson_mut_doc_free(doc);
        if (!out->body) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        out->body_len = blen;

        /* Inject Content-Type and optional x-goog-api-key header for embedding requests. */
        bool has_key = (cred && cred->raw_secret && cred->raw_secret_len > 0);
        size_t hcnt = has_key ? 2 : 1;
        out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcnt);
        if (!out->headers) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        memset(out->headers, 0, sizeof(char *) * hcnt);
        out->header_count = hcnt;
        out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
        if (has_key) {
            out->headers[1] = cm_str_cat_n(a, "x-goog-api-key: ", 16, cred->raw_secret, cred->raw_secret_len);
        }
        for (size_t i = 0; i < hcnt; i++) {
            if (!out->headers[i]) { cm_http_request_free_common(out); if (error) error->code = CM_ERR_NO_MEMORY; return CM_ERR_NO_MEMORY; }
        }
        return CM_OK;
    }

    if (op->op_type != CM_OP_CHAT || op->chat_request == NULL) {
        if (error) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "operation not supported by gemini");
        }
        return CM_ERR_UNSUPPORTED;
    }
    out->url = gemini_build_url(a, op->base_url, op->remote_model,
                                op->stream ? ":streamGenerateContent?alt=sse"
                                           : ":generateContent");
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
    yyjson_mut_val *sys_parts = yyjson_mut_arr(doc);
    yyjson_mut_val *contents = yyjson_mut_arr(doc);
    const char *last_role = NULL;
    yyjson_mut_val *last_parts = NULL;

    for (size_t i = 0; i < req->message_count; i++) {
        const cm_message_t *m = &req->messages[i];
        /* Extract system/developer messages into Gemini's top-level systemInstruction. */
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER) {
            for (size_t j = 0; j < m->part_count; j++) {
                if ((m->parts[j].type == CM_PART_TEXT || m->parts[j].type == CM_PART_JSON) &&
                    m->parts[j].as.text.data) {
                    yyjson_mut_val *p = yyjson_mut_obj(doc);
                    cm_yy_add_view(doc, p, "text", m->parts[j].as.text);
                    yyjson_mut_arr_add_val(sys_parts, p);
                }
            }
            continue;
        }

        if (m->role == CM_ROLE_TOOL) {
            /* Merge adjacent user/tool parts so Gemini never sees consecutive same-role turns. */
            yyjson_mut_val *parts = NULL;
            if (last_role != NULL && strcmp(last_role, "user") == 0 && last_parts != NULL) {
                parts = last_parts;
            } else {
                yyjson_mut_val *c = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, c, "role", "user");
                parts = yyjson_mut_arr(doc);
                yyjson_mut_obj_add_val(doc, c, "parts", parts);
                yyjson_mut_arr_add_val(contents, c);
                last_role = "user";
                last_parts = parts;
            }
            while (i < req->message_count && req->messages[i].role == CM_ROLE_TOOL) {
                const cm_message_t *tm = &req->messages[i];
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_val *fr = yyjson_mut_obj(doc);
                cm_str_view_t resolved_name = (tm->name.data && tm->name.len > 0)
                    ? tm->name
                    : cm_resolve_tool_name(req, i, tm->tool_call_id);
                cm_str_view_t fn_name = (resolved_name.data && resolved_name.len > 0)
                    ? resolved_name : tm->tool_call_id;
                cm_yy_add_view(doc, fr, "name", fn_name);
                /* Only forward non-synthetic tool call IDs so Gemini doesn't reject adapter-generated IDs. */
                if (resolved_name.data && resolved_name.len > 0 &&
                    tm->tool_call_id.data && tm->tool_call_id.len > 0 &&
                    !is_synth_gemini_id(tm->tool_call_id)) {
                    cm_yy_add_view(doc, fr, "id", tm->tool_call_id);
                }

                /* Parse JSON object tool output directly into "response"; wrap scalars/text in {"result": ...}. */
                size_t tlen = 0;
                char *tbuf = cm_msg_concat_text(a, tm, &tlen);
                yyjson_mut_val *resp_obj = NULL;
                if (tbuf != NULL && tlen > 0) {
                    yyjson_doc *rdoc = cm_yy_read_view((cm_str_view_t){ .data = tbuf, .len = tlen }, &alc);
                    if (rdoc && yyjson_is_obj(yyjson_doc_get_root(rdoc))) {
                        resp_obj = yyjson_val_mut_copy(doc, yyjson_doc_get_root(rdoc));
                    }
                    if (rdoc) yyjson_doc_free(rdoc);
                }
                if (resp_obj == NULL) {
                    resp_obj = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strncpy(doc, resp_obj, "result", tbuf ? tbuf : "", tbuf ? tlen : 0);
                }
                if (tbuf) a->free_fn(a->ctx, tbuf);
                yyjson_mut_obj_add_val(doc, fr, "response", resp_obj);
                yyjson_mut_obj_add_val(doc, po, "functionResponse", fr);
                yyjson_mut_arr_add_val(parts, po);
                i++;
            }
            i--; /* Outer loop advances past the last merged tool message. */
            continue;
        }

        const char *wire_role = (m->role == CM_ROLE_ASSISTANT) ? "model" : "user";
        yyjson_mut_val *parts = yyjson_mut_arr(doc);
        cm_str_view_t fc_sig = {0};

        for (size_t j = 0; j < m->part_count; j++) {
            const cm_content_part_t *p = &m->parts[j];
            if ((p->type == CM_PART_TEXT || p->type == CM_PART_JSON) && p->as.text.data) {
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, po, "text", p->as.text);
                yyjson_mut_arr_add_val(parts, po);
            } else if (p->type == CM_PART_THINKING) {
                /*
                 * For Gemini 2.5+ thinking models with tool calls, thoughtSignature must be
                 * attached to the first functionCall part rather than an empty thought part.
                 */
                bool attach_to_fc = (p->as.thinking.signature.data &&
                                     p->as.thinking.signature.len > 0 &&
                                     m->role == CM_ROLE_ASSISTANT &&
                                     m->tool_call_count > 0);
                if (attach_to_fc) {
                    fc_sig = p->as.thinking.signature;
                    if (p->as.thinking.text.len == 0) {
                        continue;
                    }
                }
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_bool(doc, po, "thought", true);
                cm_yy_add_view(doc, po, "text", p->as.thinking.text);
                if (!attach_to_fc && p->as.thinking.signature.data &&
                    p->as.thinking.signature.len > 0) {
                    cm_yy_add_view(doc, po, "thoughtSignature", p->as.thinking.signature);
                }
                yyjson_mut_arr_add_val(parts, po);
            } else if ((p->type == CM_PART_IMAGE_DATA || p->type == CM_PART_AUDIO_DATA ||
                        p->type == CM_PART_FILE_DATA) && p->as.media_data.bytes.data) {
                /* Inline binary media is base64-encoded inside a Gemini inlineData part. */
                size_t b64_len = 0;
                char *b64 = cm_base64_encode(a, p->as.media_data.bytes.data,
                                             p->as.media_data.bytes.len, &b64_len);
                if (!b64) {
                    yyjson_mut_doc_free(doc);
                    cm_http_request_free_common(out);
                    if (error) error->code = CM_ERR_NO_MEMORY;
                    return CM_ERR_NO_MEMORY;
                }
                cm_str_view_t def_mime = (p->type == CM_PART_FILE_DATA)
                    ? CM_STR_LIT("application/pdf")
                    : (p->type == CM_PART_AUDIO_DATA ? CM_STR_LIT("audio/mpeg") : CM_STR_LIT("image/png"));
                cm_str_view_t mime = (p->as.media_data.mime_type.data && p->as.media_data.mime_type.len > 0)
                    ? p->as.media_data.mime_type : def_mime;
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_val *inl = yyjson_mut_obj(doc);
                cm_yy_add_view(doc, inl, "mimeType", mime);
                yyjson_mut_obj_add_strncpy(doc, inl, "data", b64, b64_len);
                a->free_fn(a->ctx, b64);
                yyjson_mut_obj_add_val(doc, po, "inlineData", inl);
                yyjson_mut_arr_add_val(parts, po);
            } else if ((p->type == CM_PART_IMAGE_URL || p->type == CM_PART_AUDIO_URL ||
                        p->type == CM_PART_VIDEO_URL || p->type == CM_PART_FILE_URL) &&
                       p->as.media_url.url.data) {
                /* Data URIs map to Gemini inlineData; remote URIs map to fileData. */
                cm_str_view_t data_mime = {0}, data_b64 = {0};
                if (cm_parse_base64_data_uri(p->as.media_url.url, &data_mime, &data_b64)) {
                    cm_str_view_t def_mime = infer_gemini_mime(p->type, p->as.media_url.url, p->as.media_url.detail);
                    cm_str_view_t mime = (data_mime.data && data_mime.len > 0) ? data_mime : def_mime;
                    yyjson_mut_val *po = yyjson_mut_obj(doc);
                    yyjson_mut_val *inl = yyjson_mut_obj(doc);
                    cm_yy_add_view(doc, inl, "mimeType", mime);
                    cm_yy_add_view(doc, inl, "data", data_b64);
                    yyjson_mut_obj_add_val(doc, po, "inlineData", inl);
                    yyjson_mut_arr_add_val(parts, po);
                } else {
                    cm_str_view_t mime = infer_gemini_mime(p->type, p->as.media_url.url, p->as.media_url.detail);
                    yyjson_mut_val *po = yyjson_mut_obj(doc);
                    yyjson_mut_val *fd = yyjson_mut_obj(doc);
                    cm_yy_add_view(doc, fd, "mimeType", mime);
                    cm_yy_add_view(doc, fd, "fileUri", p->as.media_url.url);
                    yyjson_mut_obj_add_val(doc, po, "fileData", fd);
                    yyjson_mut_arr_add_val(parts, po);
                }
            }
        }
        if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
            for (size_t j = 0; j < m->tool_call_count; j++) {
                const cm_tool_call_t *tc = &m->tool_calls[j];
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_val *fc = yyjson_mut_obj(doc);
                if (tc->id.data && tc->id.len > 0 && !is_synth_gemini_id(tc->id)) {
                    cm_yy_add_view(doc, fc, "id", tc->id);
                }
                cm_yy_add_view(doc, fc, "name", tc->name);
                yyjson_doc *adoc = cm_yy_read_view(tc->arguments_json, &alc);
                yyjson_mut_val *args = adoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(adoc)) : NULL;
                if (adoc) yyjson_doc_free(adoc);
                if (!args) args = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_val(doc, fc, "args", args);
                yyjson_mut_obj_add_val(doc, po, "functionCall", fc);
                /* Attach deferred thoughtSignature to the first functionCall part of the model turn. */
                if (j == 0 && fc_sig.data && fc_sig.len > 0) {
                    cm_yy_add_view(doc, po, "thoughtSignature", fc_sig);
                }
                yyjson_mut_arr_add_val(parts, po);
            }
        }
        if (yyjson_mut_arr_size(parts) == 0) {
            continue;
        }
        if (last_role != NULL && strcmp(last_role, wire_role) == 0 && last_parts != NULL) {
            size_t add_n = yyjson_mut_arr_size(parts);
            for (size_t k = 0; k < add_n; k++) {
                yyjson_mut_val *part = yyjson_mut_arr_remove_first(parts);
                if (part != NULL) yyjson_mut_arr_add_val(last_parts, part);
            }
        } else {
            yyjson_mut_val *c = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, c, "role", wire_role);
            yyjson_mut_obj_add_val(doc, c, "parts", parts);
            yyjson_mut_arr_add_val(contents, c);
            last_role = wire_role;
            last_parts = parts;
        }
    }

    if (yyjson_mut_arr_size(sys_parts) > 0) {
        yyjson_mut_val *si = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_val(doc, si, "parts", sys_parts);
        yyjson_mut_obj_add_val(doc, root, "systemInstruction", si);
    }
    yyjson_mut_obj_add_val(doc, root, "contents", contents);

    const cm_generation_options_t *o = &req->options;
    bool has_max_out = o->has_max_output_tokens || op->model_max_output_tokens > 0;
    bool need_gcfg = o->has_temperature || o->has_top_p || has_max_out ||
                     o->has_seed || (o->stop_sequence_count > 0) ||
                     (req->response_format_json.data && req->response_format_json.len > 0);
    if (need_gcfg) {
        yyjson_mut_val *gc = yyjson_mut_obj(doc);
        if (o->has_temperature) yyjson_mut_obj_add_real(doc, gc, "temperature", o->temperature);
        if (o->has_top_p) yyjson_mut_obj_add_real(doc, gc, "topP", o->top_p);
        if (has_max_out) {
            int64_t max_toks = o->has_max_output_tokens
                ? o->max_output_tokens : op->model_max_output_tokens;
            yyjson_mut_obj_add_int(doc, gc, "maxOutputTokens", max_toks);
        }
        if (o->has_seed) yyjson_mut_obj_add_uint(doc, gc, "seed", o->seed);
        if (o->stop_sequence_count > 0 && o->stop_sequences) {
            yyjson_mut_val *stops = yyjson_mut_arr(doc);
            for (size_t i = 0; i < o->stop_sequence_count; i++) {
                cm_yy_arr_add_view(doc, stops, o->stop_sequences[i]);
            }
            yyjson_mut_obj_add_val(doc, gc, "stopSequences", stops);
        }
        if (req->response_format_json.data && req->response_format_json.len > 0) {
            bool is_json_mode = false;
            yyjson_mut_val *schema = cm_extract_json_schema(req->response_format_json, doc, &alc, &is_json_mode);
            if (schema != NULL || is_json_mode) {
                yyjson_mut_obj_add_strcpy(doc, gc, "responseMimeType", "application/json");
                if (schema != NULL) {
                    yyjson_mut_obj_add_val(doc, gc, "responseSchema", schema);
                }
            }
        }
        yyjson_mut_obj_add_val(doc, root, "generationConfig", gc);
    }

    if (req->tool_count > 0 && req->tools) {
        yyjson_mut_val *tools_arr = yyjson_mut_arr(doc);
        yyjson_mut_val *tool_obj = yyjson_mut_obj(doc);
        yyjson_mut_val *fdecls = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *fd = yyjson_mut_obj(doc);
            cm_yy_add_view(doc, fd, "name", t->name);
            if (t->description.data && t->description.len > 0) {
                cm_yy_add_view(doc, fd, "description", t->description);
            }
            if (t->parameters_json_schema.data && t->parameters_json_schema.len > 0) {
                yyjson_doc *sdoc = cm_yy_read_view(t->parameters_json_schema, &alc);
                yyjson_mut_val *schema = sdoc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(sdoc)) : NULL;
                if (sdoc) yyjson_doc_free(sdoc);
                if (schema) yyjson_mut_obj_add_val(doc, fd, "parameters", schema);
            }
            yyjson_mut_arr_add_val(fdecls, fd);
        }
        yyjson_mut_obj_add_val(doc, tool_obj, "functionDeclarations", fdecls);
        yyjson_mut_arr_add_val(tools_arr, tool_obj);
        yyjson_mut_obj_add_val(doc, root, "tools", tools_arr);

        yyjson_mut_val *tcfg = yyjson_mut_obj(doc);
        yyjson_mut_val *fcc = yyjson_mut_obj(doc);
        switch (req->tool_choice.type) {
            case CM_TOOL_CHOICE_NONE:
                yyjson_mut_obj_add_strcpy(doc, fcc, "mode", "NONE");
                break;
            case CM_TOOL_CHOICE_REQUIRED:
                yyjson_mut_obj_add_strcpy(doc, fcc, "mode", "ANY");
                break;
            case CM_TOOL_CHOICE_NAMED:
                yyjson_mut_obj_add_strcpy(doc, fcc, "mode", "ANY");
                if (req->tool_choice.function_name.data && req->tool_choice.function_name.len > 0) {
                    yyjson_mut_val *allowed = yyjson_mut_arr(doc);
                    cm_yy_arr_add_view(doc, allowed, req->tool_choice.function_name);
                    yyjson_mut_obj_add_val(doc, fcc, "allowedFunctionNames", allowed);
                }
                break;
            case CM_TOOL_CHOICE_AUTO:
            default:
                yyjson_mut_obj_add_strcpy(doc, fcc, "mode", "AUTO");
                break;
        }
        yyjson_mut_obj_add_val(doc, tcfg, "functionCallingConfig", fcc);
        yyjson_mut_obj_add_val(doc, root, "toolConfig", tcfg);
    }

    cm_yy_merge_provider_options(doc, root, req->provider_options_json, "gemini", &alc);
    cm_yy_merge_provider_options(doc, root, op->model_provider_options_json, "gemini", &alc);

    size_t body_len = 0;
    out->body = yyjson_mut_write_opts(doc, 0, &alc, &body_len, NULL);
    yyjson_mut_doc_free(doc);
    if (!out->body) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = body_len;

    /* Inject Content-Type and optional x-goog-api-key authentication header. */
    bool has_key = (cred && cred->raw_secret && cred->raw_secret_len > 0);
    size_t hcount = has_key ? 2 : 1;
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * hcount);
    if (!out->headers) {
        cm_http_request_free_common(out);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(out->headers, 0, sizeof(char *) * hcount);
    out->header_count = hcount;
    out->headers[0] = cm_str_dup_n(a, "Content-Type: application/json", 30);
    if (has_key) {
        out->headers[1] = cm_str_cat_n(a, "x-goog-api-key: ", 16,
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
 * @brief Releases an HTTP request previously encoded by gem_encode_request().
 *
 * @param adapter_ctx Adapter context (unused).
 * @param req         HTTP request to free and scrub.
 */
static void gem_free_http_request(void *adapter_ctx, cm_http_request_t *req) {
    (void)adapter_ctx;
    cm_http_request_free_common(req);
}

/* -------------------------------------------------------------------------- */
/* Error and Response Decoding                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Decodes a Gemini HTTP error payload into a unified cm_error_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response containing status code and optional JSON error body.
 * @param error       Output error struct to populate.
 * @return Mapped cm_status_t derived from the HTTP status code.
 */
/** @brief Refine Gemini error status from RPC status string and details[].reason. */
static cm_status_t map_gem_error_status(cm_status_t base, yyjson_val *err) {
    if (!err || !yyjson_is_obj(err)) return base != CM_OK ? base : CM_ERR_PROVIDER;
    cm_str_view_t st = gy_v(yyjson_obj_get(err, "status"));
    cm_status_t res = base != CM_OK ? base : CM_ERR_PROVIDER;
    if (cm_str_view_eq(st, CM_STR_LIT("UNAUTHENTICATED")) ||
        cm_str_view_eq(st, CM_STR_LIT("PERMISSION_DENIED"))) {
        res = CM_ERR_AUTH;
    } else if (cm_str_view_eq(st, CM_STR_LIT("RESOURCE_EXHAUSTED"))) {
        res = CM_ERR_RATE_LIMIT;
    } else if (cm_str_view_eq(st, CM_STR_LIT("INVALID_ARGUMENT"))) {
        res = CM_ERR_PROTOCOL;
    } else if (cm_str_view_eq(st, CM_STR_LIT("DEADLINE_EXCEEDED"))) {
        res = CM_ERR_TIMEOUT;
    } else if (cm_str_view_eq(st, CM_STR_LIT("UNAVAILABLE")) ||
               cm_str_view_eq(st, CM_STR_LIT("INTERNAL"))) {
        res = CM_ERR_PROVIDER;
    }
    yyjson_val *details = yyjson_obj_get(err, "details");
    if (yyjson_is_arr(details)) {
        size_t n = yyjson_arr_size(details);
        for (size_t i = 0; i < n; i++) {
            yyjson_val *d = yyjson_arr_get(details, i);
            if (!d || !yyjson_is_obj(d)) continue;
            cm_str_view_t reason = gy_v(yyjson_obj_get(d, "reason"));
            if (cm_str_view_eq(reason, CM_STR_LIT("API_KEY_INVALID"))) {
                return CM_ERR_AUTH;
            }
            if (cm_str_view_eq(reason, CM_STR_LIT("QUOTA_EXCEEDED")) ||
                cm_str_view_eq(reason, CM_STR_LIT("BILLING_DISABLED"))) {
                return CM_ERR_QUOTA;
            }
        }
    }
    return res;
}

static cm_status_t gem_decode_error(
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

    const char *msg = NULL, *pcode = NULL;
    size_t msg_len = 0, pcode_len = 0;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_arr(root) && yyjson_arr_size(root) > 0) {
            root = yyjson_arr_get(root, 0);
        }
        yyjson_val *err = yyjson_is_obj(root) ? yyjson_obj_get(root, "error") : NULL;
        if (err && yyjson_is_obj(err)) {
            cm_str_view_t st = gy_v(yyjson_obj_get(err, "status"));
            cm_str_view_t mv = gy_v(yyjson_obj_get(err, "message"));
            pcode = st.data; pcode_len = st.len;
            msg = mv.data; msg_len = mv.len;
            status = map_gem_error_status(status, err);
        }
    }
    cm_populate_error_common(error, http, status, pcode, pcode_len, msg, msg_len, NULL, 0);
    if (doc) yyjson_doc_free(doc);
    return status;
}

/**
 * @brief Decodes a non-streaming Gemini chat or embedding JSON response into cm_result_t.
 *
 * @param adapter_ctx Adapter context (unused).
 * @param http        HTTP response returned by the transport layer.
 * @param out         Output unified result structure.
 * @param allocator   Allocator for result buffers, embeddings, and tool calls.
 * @param error       Optional error object populated on protocol or provider failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t gem_decode_response(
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
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse gemini response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (error) error->code = CM_ERR_PROTOCOL;
        return CM_ERR_PROTOCOL;
    }

    /* Dispatch to error decoder if Gemini returned an error object inside the JSON payload. */
    if (yyjson_obj_get(root, "error") != NULL) {
        yyjson_doc_free(doc);
        gem_decode_error(NULL, http, error);
        if (error && error->code == CM_OK) error->code = CM_ERR_PROVIDER;
        return error ? error->code : CM_ERR_PROVIDER;
    }

    cm_str_view_t rid = gy_v(yyjson_obj_get(root, "responseId"));
    if (rid.data && rid.len > 0) {
        size_t n = rid.len < sizeof(out->request_id_buf) - 1 ? rid.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, rid.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }
    static const char *const meta_keys[] = { "modelVersion", "promptFeedback" };
    out->provider_metadata_json = cm_result_build_metadata_json(
        out, root, meta_keys, sizeof(meta_keys) / sizeof(meta_keys[0]), &alc);

    parse_gem_usage(yyjson_obj_get(root, "usageMetadata"), &out->usage);

    /* Decode single (:embedContent) or batch (:batchEmbedContents) embedding payloads. */
    yyjson_val *single_emb = yyjson_obj_get(root, "embedding");
    yyjson_val *batch_emb = yyjson_obj_get(root, "embeddings");
    if (single_emb && yyjson_is_obj(single_emb)) {
        out->op_type = CM_OP_EMBEDDING;
        yyjson_val *vals = yyjson_obj_get(single_emb, "values");
        size_t dim = yyjson_is_arr(vals) ? yyjson_arr_size(vals) : 0;
        out->embeddings = cm_alloc_embedding_matrix(out->allocator, 1, dim, error);
        if (!out->embeddings) {
            yyjson_doc_free(doc);
            return (error && error->code != CM_OK) ? error->code : CM_ERR_PROTOCOL;
        }
        if (!cm_yy_copy_f64_row(vals, out->embeddings, dim)) {
            out->allocator->free_fn(out->allocator->ctx, out->embeddings);
            out->embeddings = NULL;
            yyjson_doc_free(doc);
            if (error) {
                error->code = CM_ERR_PROTOCOL;
                cm_error_set_message(error, "malformed gemini embedding vector");
            }
            return CM_ERR_PROTOCOL;
        }
        out->embedding_count = 1;
        out->embedding_dimension = dim;
        yyjson_doc_free(doc);
        return CM_OK;
    }
    if (batch_emb && yyjson_is_arr(batch_emb)) {
        out->op_type = CM_OP_EMBEDDING;
        size_t n = yyjson_arr_size(batch_emb);
        yyjson_val *e0 = (n > 0) ? yyjson_arr_get(batch_emb, 0) : NULL;
        yyjson_val *v0 = e0 ? yyjson_obj_get(e0, "values") : NULL;
        size_t dim = yyjson_is_arr(v0) ? yyjson_arr_size(v0) : 0;
        out->embeddings = cm_alloc_embedding_matrix(out->allocator, n, dim, error);
        if (!out->embeddings) {
            yyjson_doc_free(doc);
            return (error && error->code != CM_OK) ? error->code : CM_ERR_PROTOCOL;
        }
        for (size_t i = 0; i < n; i++) {
            yyjson_val *item = yyjson_arr_get(batch_emb, i);
            yyjson_val *vals = item ? yyjson_obj_get(item, "values") : NULL;
            if (!cm_yy_copy_f64_row(vals, out->embeddings + i * dim, dim)) {
                out->allocator->free_fn(out->allocator->ctx, out->embeddings);
                out->embeddings = NULL;
                yyjson_doc_free(doc);
                if (error) {
                    error->code = CM_ERR_PROTOCOL;
                    cm_error_set_message(error, "malformed gemini batch embedding vector");
                }
                return CM_ERR_PROTOCOL;
            }
        }
        out->embedding_count = n;
        out->embedding_dimension = dim;
        yyjson_doc_free(doc);
        return CM_OK;
    }

    yyjson_val *cands = yyjson_obj_get(root, "candidates");
    if (yyjson_is_arr(cands) && yyjson_arr_size(cands) > 0) {
        yyjson_val *c0 = yyjson_arr_get(cands, 0);
        const char *fr = yyjson_get_str(yyjson_obj_get(c0, "finishReason"));
        yyjson_val *content = yyjson_obj_get(c0, "content");
        yyjson_val *parts = content ? yyjson_obj_get(content, "parts") : NULL;
        size_t tc_count = 0;

        if (yyjson_is_arr(parts)) {
            size_t n = yyjson_arr_size(parts);
            size_t text_len = 0, think_len = 0;
            char *think_buf = NULL;

            for (size_t i = 0; i < n; i++) {
                yyjson_val *p = yyjson_arr_get(parts, i);
                cm_str_view_t sig = gy_v(yyjson_obj_get(p, "thoughtSignature"));
                if (sig.data && sig.len > 0) {
                    out->thinking_signature = cm_result_store_str(out, sig.data, sig.len);
                }
                yyjson_val *fc = yyjson_obj_get(p, "functionCall");
                if (fc && yyjson_is_obj(fc)) {
                    tc_count++;
                    continue;
                }
                bool is_thought = yyjson_get_bool(yyjson_obj_get(p, "thought"));
                cm_str_view_t tv = gy_v(yyjson_obj_get(p, "text"));
                if (is_thought) {
                    cm_str_append_n(out->allocator, &think_buf, &think_len, tv.data, tv.len);
                } else if (tv.data && tv.len > 0) {
                    cm_str_append_n(out->allocator, &out->text_buf, &text_len, tv.data, tv.len);
                }
            }
            if (out->text_buf) {
                out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = text_len };
            }
            if (think_buf) {
                out->thinking_text = cm_result_store_str(out, think_buf, think_len);
                out->allocator->free_fn(out->allocator->ctx, think_buf);
            }
            /* Synthesize a local tool call ID when Gemini omits functionCall.id. */
            if (tc_count > 0) {
                out->tool_calls = out->allocator->malloc_fn(
                    out->allocator->ctx, sizeof(cm_tool_call_t) * tc_count);
                if (out->tool_calls) {
                    memset(out->tool_calls, 0, sizeof(cm_tool_call_t) * tc_count);
                    size_t idx = 0;
                    for (size_t i = 0; i < n; i++) {
                        yyjson_val *p = yyjson_arr_get(parts, i);
                        yyjson_val *fc = yyjson_obj_get(p, "functionCall");
                        if (!fc || !yyjson_is_obj(fc)) continue;
                        cm_str_view_t cid = gy_v(yyjson_obj_get(fc, "id"));
                        char synth[32];
                        if (!cid.data || cid.len == 0) {
                            int sl = snprintf(synth, sizeof(synth), "gemini_call_%zu", idx);
                            out->tool_calls[idx].id = cm_result_store_str(out, synth, (size_t)sl);
                        } else {
                            out->tool_calls[idx].id = cm_result_store_str(out, cid.data, cid.len);
                        }
                        cm_str_view_t nm = gy_v(yyjson_obj_get(fc, "name"));
                        out->tool_calls[idx].name = cm_result_store_str(out, nm.data, nm.len);
                        yyjson_val *args = yyjson_obj_get(fc, "args");
                        if (args) {
                            size_t jlen = 0;
                            char *j = yyjson_val_write_opts(args, 0, &alc, &jlen, NULL);
                            if (j) {
                                out->tool_calls[idx].arguments_json = cm_result_store_str(out, j, jlen);
                                out->allocator->free_fn(out->allocator->ctx, j);
                            } else {
                                out->tool_calls[idx].arguments_json = cm_result_store_str(out, "{}", 2);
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
        out->finish_reason = map_gem_finish(fr, out->tool_call_count > 0);
    } else {
        /* Map prompt-level safety blocks (no candidates) to CM_FINISH_CONTENT_FILTER. */
        yyjson_val *pf = yyjson_obj_get(root, "promptFeedback");
        if (pf && yyjson_is_obj(pf) && yyjson_obj_get(pf, "blockReason") != NULL) {
            out->finish_reason = CM_FINISH_CONTENT_FILTER;
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/* -------------------------------------------------------------------------- */
/* SSE Streaming State and Event Decoding                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief Allocates and initializes per-stream state for Gemini SSE decoding.
 *
 * @param adapter_ctx      Adapter context (unused).
 * @param allocator        Allocator for stream state and yyjson parsing.
 * @param out_stream_state Output pointer receiving the allocated state handle.
 * @param error            Optional error object populated on allocation failure.
 * @return CM_OK on success, or CM_ERR_NO_MEMORY on allocation failure.
 */
static cm_status_t gem_stream_state_create(
    void *adapter_ctx, const cm_allocator_t *allocator,
    void **out_stream_state, cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a = cm_resolve_allocator(allocator);
    gemini_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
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
 * @brief Destroys a Gemini stream state handle.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state handle created by gem_stream_state_create().
 */
static void gem_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    gemini_stream_state_t *st = (gemini_stream_state_t *)stream_state;
    if (!st) return;
    st->allocator->free_fn(st->allocator->ctx, st);
}

/**
 * @brief Decodes a single Gemini SSE JSON chunk and emits unified stream events.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by gem_stream_state_create().
 * @param sse          Parsed SSE frame carrying a GenerateContentResponse JSON chunk.
 * @param emit         Callback invoked for each decoded unified stream event.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object populated on parse or mid-stream provider errors.
 * @return CM_OK on success, CM_ERR_CANCELLED if @p emit stops the stream, or an error code.
 */
static cm_status_t gem_decode_stream_event(
    void *adapter_ctx, void *stream_state, const cm_sse_event_t *sse,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx;
    gemini_stream_state_t *st = (gemini_stream_state_t *)stream_state;
    if (!st || !sse || !sse->data) return CM_OK;

    yyjson_doc *doc = yyjson_read_opts(sse->data, strlen(sse->data), 0, &st->alc, NULL);
    if (!doc) {
        if (error) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse gemini SSE JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return CM_OK; }
    st->saw_event = true;

    /* Detect mid-stream error payloads emitted inside SSE data frames. */
    yyjson_val *err_obj = yyjson_obj_get(root, "error");
    if (err_obj != NULL && !yyjson_is_null(err_obj)) {
        cm_str_view_t msg = {0}, pcode = {0};
        if (yyjson_is_obj(err_obj)) {
            pcode = gy_v(yyjson_obj_get(err_obj, "status"));
            msg = gy_v(yyjson_obj_get(err_obj, "message"));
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
        cm_str_view_t rid = gy_v(yyjson_obj_get(root, "responseId"));
        if (rid.data && rid.len > 0) {
            size_t n = rid.len < sizeof(st->req_id) - 1 ? rid.len : sizeof(st->req_id) - 1;
            memcpy(st->req_id, rid.data, n);
            st->req_id[n] = '\0';
            st->req_id_len = n;
        }
    }
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};

    /* Cache the latest usageMetadata; emitted once finishReason arrives or at stream EOF. */
    parse_gem_usage(yyjson_obj_get(root, "usageMetadata"), &st->last_usage);

    yyjson_val *cands = yyjson_obj_get(root, "candidates");
    if (yyjson_is_arr(cands) && yyjson_arr_size(cands) > 0) {
        yyjson_val *c0 = yyjson_arr_get(cands, 0);
        yyjson_val *content = yyjson_obj_get(c0, "content");
        yyjson_val *parts = content ? yyjson_obj_get(content, "parts") : NULL;
        if (yyjson_is_arr(parts)) {
            size_t n = yyjson_arr_size(parts);
            for (size_t i = 0; i < n; i++) {
                yyjson_val *p = yyjson_arr_get(parts, i);
                cm_str_view_t sig = gy_v(yyjson_obj_get(p, "thoughtSignature"));
                if (sig.data && sig.len > 0) {
                    cm_event_t sev = { .type = CM_EVENT_THINKING_SIGNATURE, .request_id = req_id_v };
                    sev.as.text = sig;
                    if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
                yyjson_val *fc = yyjson_obj_get(p, "functionCall");
                if (fc && yyjson_is_obj(fc)) {
                    st->emitted_tool = true;
                    cm_str_view_t cid = gy_v(yyjson_obj_get(fc, "id"));
                    char synth[32];
                    if (!cid.data || cid.len == 0) {
                        int sl = snprintf(synth, sizeof(synth), "gemini_call_%zu", st->synth_call_seq++);
                        cid = (cm_str_view_t){ .data = synth, .len = (size_t)sl };
                    }
                    cm_str_view_t nm = gy_v(yyjson_obj_get(fc, "name"));
                    yyjson_val *args = yyjson_obj_get(fc, "args");
                    size_t jlen = 0;
                    char *j = args ? yyjson_val_write_opts(args, 0, &st->alc, &jlen, NULL) : NULL;

                    /* Gemini delivers complete functionCall args per part; emit START then READY immediately. */
                    cm_event_t sev = { .type = CM_EVENT_TOOL_CALL_START, .request_id = req_id_v };
                    sev.as.tool_call.id = cid;
                    sev.as.tool_call.name = nm;
                    if (emit && emit(&sev, emit_ctx) == CM_STREAM_STOP) {
                        if (j) st->allocator->free_fn(st->allocator->ctx, j);
                        yyjson_doc_free(doc);
                        return CM_ERR_CANCELLED;
                    }

                    cm_event_t rev = { .type = CM_EVENT_TOOL_CALL_READY, .request_id = req_id_v };
                    rev.as.tool_call.id = cid;
                    rev.as.tool_call.name = nm;
                    rev.as.tool_call.arguments_json = j
                        ? (cm_str_view_t){ .data = j, .len = jlen } : CM_STR_LIT("{}");
                    cm_stream_action_t act = emit ? emit(&rev, emit_ctx) : CM_STREAM_CONTINUE;
                    if (j) st->allocator->free_fn(st->allocator->ctx, j);
                    if (act == CM_STREAM_STOP) {
                        yyjson_doc_free(doc);
                        return CM_ERR_CANCELLED;
                    }
                    continue;
                }
                bool is_thought = yyjson_get_bool(yyjson_obj_get(p, "thought"));
                cm_str_view_t tv = gy_v(yyjson_obj_get(p, "text"));
                if (tv.data && tv.len > 0) {
                    cm_event_t ev = {
                        .type = is_thought ? CM_EVENT_THINKING_DELTA : CM_EVENT_TEXT_DELTA,
                        .request_id = req_id_v
                    };
                    ev.as.text = tv;
                    if (emit && emit(&ev, emit_ctx) == CM_STREAM_STOP) {
                        yyjson_doc_free(doc); return CM_ERR_CANCELLED;
                    }
                }
            }
        }
        const char *fr = yyjson_get_str(yyjson_obj_get(c0, "finishReason"));
        if (fr && fr[0] != '\0' && !st->finish_emitted) {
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
            fev.as.finish_reason = map_gem_finish(fr, st->emitted_tool);
            if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    } else if (!st->finish_emitted) {
        yyjson_val *pf = yyjson_obj_get(root, "promptFeedback");
        if (pf && yyjson_is_obj(pf) && yyjson_obj_get(pf, "blockReason") != NULL) {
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
            fev.as.finish_reason = CM_FINISH_CONTENT_FILTER;
            if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
                yyjson_doc_free(doc); return CM_ERR_CANCELLED;
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/**
 * @brief Flushes deferred usage metadata if the Gemini SSE stream ends without a finishReason chunk.
 *
 * @param adapter_ctx  Adapter context (unused).
 * @param stream_state Stream state created by gem_stream_state_create().
 * @param emit         Event emission callback.
 * @param emit_ctx     Caller context forwarded to @p emit.
 * @param error        Optional error object (unused).
 * @return CM_OK on success, or CM_ERR_CANCELLED if @p emit stops the stream.
 */
static cm_status_t gem_stream_state_finish(
    void *adapter_ctx, void *stream_state,
    cm_event_emit_fn emit, void *emit_ctx, cm_error_t *error)
{
    (void)adapter_ctx; (void)error;
    gemini_stream_state_t *st = (gemini_stream_state_t *)stream_state;
    if (!st) return CM_OK;
    cm_str_view_t req_id_v = st->req_id_len > 0
        ? (cm_str_view_t){ .data = st->req_id, .len = st->req_id_len } : (cm_str_view_t){0};
    if (st->last_usage.available && !st->usage_emitted) {
        cm_event_t uev = { .type = CM_EVENT_USAGE, .request_id = req_id_v };
        uev.as.usage = st->last_usage;
        st->usage_emitted = true;
        if (emit && emit(&uev, emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    if (st->saw_event && !st->finish_emitted) {
        st->finish_emitted = true;
        cm_event_t fev = { .type = CM_EVENT_FINISH, .request_id = req_id_v };
        fev.as.finish_reason = st->emitted_tool ? CM_FINISH_TOOL_CALL : CM_FINISH_STOP;
        if (emit && emit(&fev, emit_ctx) == CM_STREAM_STOP) {
            return CM_ERR_CANCELLED;
        }
    }
    return CM_OK;
}

/**
 * @brief Destroys adapter-level resources (no-op for stateless Gemini adapter).
 *
 * @param adapter_ctx Adapter context (unused).
 */
static void gem_destroy(void *adapter_ctx) { (void)adapter_ctx; }

/* -------------------------------------------------------------------------- */
/* Adapter VTable and Registration                                            */
/* -------------------------------------------------------------------------- */

/** @brief Protocol adapter virtual table for Google Gemini GenerateContent. */
static const cm_protocol_adapter_vtable_t g_gemini_vtable = {
    .abi_version = 3,
    .name = { .data = "gemini", .len = 6 },
    .protocol = CM_PROTOCOL_GEMINI,
    .stream_framing = CM_STREAM_FRAMING_SSE,
    .encode_request = gem_encode_request,
    .decode_response = gem_decode_response,
    .decode_error = gem_decode_error,
    .free_http_request = gem_free_http_request,
    .stream_state_create = gem_stream_state_create,
    .decode_stream_event = gem_decode_stream_event,
    .stream_state_finish = gem_stream_state_finish,
    .stream_state_destroy = gem_stream_state_destroy,
    .destroy = gem_destroy,
};

/**
 * @brief Registers the Google Gemini adapter with the global registry.
 */
void cm_gemini_adapter_register(void) {
    cm_adapter_register(&g_gemini_vtable);
}
