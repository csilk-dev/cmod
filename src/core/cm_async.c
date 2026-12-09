/**
 * @file cm_async.c
 * @brief Asynchronous request lifecycle, deep-copy isolation, and non-blocking retry orchestration.
 */

#define _POSIX_C_SOURCE 200809L
/*
 * Core Async Request Lifecycle & Non-Blocking Retry Orchestration
 *
 * Thread-safety contract:
 *   - Submission APIs (cm_chat_async, cm_chat_stream_async, cm_embeddings_async,
 *     cm_rerank_async) must be called on the attached event-loop thread (or the thread
 *     driving cm_client_poll()).
 *   - cm_request_cancel() and cm_request_destroy() are safe from any thread via
 *     request->lock + atomic ref_count.
 *   - Requests are deep-copied into request-owned arenas so caller stack frames need not
 *     outlive submission; credentials are fetched per attempt and scrubbed immediately
 *     with cm_secure_zero() after HTTP request encoding.
 */
#include "cm_client.h"
#include "cm_client_internal.h"
#include "cm_orchestration_internal.h"
#include "cm_multi_engine.h"
#include "cm_stream_framer.h"
#include "cm_error_internal.h"
#include "cm_credential.h"
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

#define CM_ASYNC_SECRET_CAP 1024

/**
 * @brief Intrusive arena node holding a deep-copied string or byte payload for an async request.
 */
typedef struct cm_async_str_node {
    struct cm_async_str_node *next; /**< Next owned buffer node freed on request teardown. */
    char data[];                    /**< Copied payload bytes (NUL-terminated for string views). */
} cm_async_str_node_t;

/**
 * @brief Internal state machine and reference-counted handle for an in-flight async request.
 */
struct cm_request {
    const cm_allocator_t *allocator; /**< Client allocator propagated to framer, adapters, and responses. */
    cm_client_t *client;             /**< Borrowed parent client (must outlive in-flight requests). */
    cm_multi_engine_t *engine;       /**< Active multi-engine (external loop or built-in poll engine). */
    cm_multi_xfer_t *xfer;           /**< Active curl_multi transfer handle; cleared under @c lock on finish. */
    cm_resolved_target_t target;     /**< Resolved model, endpoint, and protocol adapter vtable. */

    cm_op_type_t op_type;                /**< Operation discriminator (chat, embedding, or rerank). */
    cm_chat_request_t req_copy;          /**< Deep-copied chat request header/options. */
    cm_embedding_request_t emb_copy;     /**< Deep-copied embedding request metadata. */
    cm_rerank_request_t rerank_copy;     /**< Deep-copied rerank request metadata. */
    cm_async_str_node_t *owned_strs;     /**< Linked list of copied strings and binary media payloads. */
    cm_message_t *msgs_copy;             /**< Deep-copied chat messages array. */
    cm_tool_t *tools_copy;               /**< Deep-copied tool definitions array. */
    cm_str_view_t *stops_copy;           /**< Deep-copied stop-sequence view array. */
    const char **cstr_arr_copy;          /**< Deep-copied C-string pointer array for embedding/rerank. */

    bool stream;                         /**< True for streaming SSE/NDJSON chat requests. */
    cm_stream_framer_t *framer;          /**< Incremental SSE/NDJSON frame parser (owned). */
    void *stream_state;                  /**< Adapter-specific streaming decoder state (owned). */
    cm_event_callback_fn stream_cb;      /**< User event callback for streaming chunks. */
    bool stream_stopped;                 /**< True once @c stream_cb returns @c CM_STREAM_STOP. */
    bool emitted_payload;                /**< True after any non-START event is delivered; disables retry. */
    cm_error_t stream_err;               /**< Deferred protocol/decode error captured during framing. */
    bool has_stream_err;                 /**< True if @c async_framer_cb recorded a decode error. */

    cm_async_callback_fn done_cb;                /**< Completion callback for chat operations. */
    cm_embedding_async_callback_fn emb_done_cb;  /**< Completion callback for embedding operations. */
    cm_rerank_async_callback_fn rerank_done_cb;  /**< Completion callback for rerank operations. */
    void *userdata;                              /**< Opaque user pointer passed to callbacks. */
    int attempt;                                 /**< Zero-based current attempt index. */
    int max_attempts;                            /**< Maximum total attempts from retry policy. */
    cm_retry_policy_t retry_policy;              /**< Snapshot of client retry policy at submit time. */
    int64_t start_ms;                            /**< Monotonic submission timestamp for budget tracking. */

    pthread_mutex_t lock;            /**< Guards @c completed, @c xfer, and @c engine against cancel/finish races. */
    bool completed;                  /**< True once completion handling starts; makes cancel a no-op. */
    _Atomic int ref_count;           /**< Reference count: 1 (engine) + 1 (caller handle if @c out_request != NULL). */
};

/**
 * @brief Deep-copy a @c cm_str_view_t into @p req->owned_strs as a NUL-terminated buffer.
 *
 * @param req Target async request owning the arena list.
 * @param dst Output view pointing into the copied node (empty/NULL preserved).
 * @param src Source string view from caller memory.
 * @return true on success, or false on allocation failure.
 */
static bool async_dup_view(cm_request_t *req, cm_str_view_t *dst, cm_str_view_t src) {
    if (src.data == NULL || src.len == 0) {
        *dst = (cm_str_view_t){ .data = src.data ? "" : NULL, .len = 0 };
        return true;
    }
    cm_async_str_node_t *n = req->allocator->malloc_fn(
        req->allocator->ctx, sizeof(cm_async_str_node_t) + src.len + 1);
    if (!n) return false;
    memcpy(n->data, src.data, src.len);
    n->data[src.len] = '\0';
    n->next = req->owned_strs;
    req->owned_strs = n;
    *dst = (cm_str_view_t){ .data = n->data, .len = src.len };
    return true;
}

/**
 * @brief Deep-copy an opaque binary @c cm_bytes_view_t into @p req->owned_strs.
 *
 * @param req Target async request owning the arena list.
 * @param dst Output byte view pointing into the copied node.
 * @param src Source binary view from caller memory.
 * @return true on success, or false on allocation failure.
 */
static bool async_dup_bytes(cm_request_t *req, cm_bytes_view_t *dst, cm_bytes_view_t src) {
    if (src.data == NULL || src.len == 0) {
        *dst = (cm_bytes_view_t){0};
        return true;
    }
    cm_async_str_node_t *n = req->allocator->malloc_fn(
        req->allocator->ctx, sizeof(cm_async_str_node_t) + src.len);
    if (!n) return false;
    memcpy(n->data, src.data, src.len);
    n->next = req->owned_strs;
    req->owned_strs = n;
    *dst = (cm_bytes_view_t){ .data = n->data, .len = src.len };
    return true;
}

/**
 * @brief Free all deep-copied request storage, stream state, and the @c cm_request_t itself.
 *
 * Only invoked when @c ref_count drops to zero or on failed submission rollback.
 *
 * @param req Request instance to destroy.
 */
static void request_free_storage(cm_request_t *req) {
    const cm_allocator_t *a = req->allocator;
    if (req->xfer && req->engine) {
        cm_multi_xfer_free(req->engine, req->xfer);
        req->xfer = NULL;
    }
    if (req->stream_state && req->target.adapter && req->target.adapter->stream_state_destroy) {
        req->target.adapter->stream_state_destroy(NULL, req->stream_state);
        req->stream_state = NULL;
    }
    if (req->framer) {
        cm_stream_framer_destroy(req->framer);
        req->framer = NULL;
    }
    cm_error_cleanup(&req->stream_err);
    if (req->msgs_copy) {
        for (size_t i = 0; i < req->req_copy.message_count; i++) {
            if (req->msgs_copy[i].parts) a->free_fn(a->ctx, (void *)req->msgs_copy[i].parts);
            if (req->msgs_copy[i].tool_calls) a->free_fn(a->ctx, (void *)req->msgs_copy[i].tool_calls);
        }
        a->free_fn(a->ctx, req->msgs_copy);
    }
    if (req->tools_copy) a->free_fn(a->ctx, req->tools_copy);
    if (req->stops_copy) a->free_fn(a->ctx, req->stops_copy);
    if (req->cstr_arr_copy) a->free_fn(a->ctx, (void *)req->cstr_arr_copy);
    cm_async_str_node_t *s = req->owned_strs;
    while (s) {
        cm_async_str_node_t *next = s->next;
        a->free_fn(a->ctx, s);
        s = next;
    }
    pthread_mutex_destroy(&req->lock);
    a->free_fn(a->ctx, req);
}

/**
 * @brief Atomically decrement @p req->ref_count and destroy storage when the last reference drops.
 *
 * @param req Request handle (no-op if NULL).
 */
static void request_release(cm_request_t *req) {
    if (!req) return;
    if (atomic_fetch_sub(&req->ref_count, 1) == 1) {
        request_free_storage(req);
    }
}

/**
 * @brief Deep-copy an entire @c cm_chat_request_t (messages, parts, tools, stop sequences) into @p dst.
 *
 * Ensures asynchronous execution and delayed retries never dereference caller stack memory.
 *
 * @param dst Destination request object holding the copied buffers.
 * @param src Borrowed caller chat request.
 * @return true on success, or false on allocation failure (caller cleans up partial copies via @c request_free_storage()).
 */
static bool clone_chat_request(cm_request_t *dst, const cm_chat_request_t *src) {
    const cm_allocator_t *a = dst->allocator;
    dst->req_copy = *src;
    dst->req_copy.messages = NULL;
    dst->req_copy.tools = NULL;
    dst->req_copy.options.stop_sequences = NULL;

    if (!async_dup_view(dst, &dst->req_copy.model_id, src->model_id) ||
        !async_dup_view(dst, &dst->req_copy.response_format_json, src->response_format_json) ||
        !async_dup_view(dst, &dst->req_copy.provider_options_json, src->provider_options_json) ||
        !async_dup_view(dst, &dst->req_copy.tool_choice.function_name, src->tool_choice.function_name)) {
        return false;
    }

    if (src->options.stop_sequence_count > 0 && src->options.stop_sequences) {
        dst->stops_copy = a->malloc_fn(a->ctx, sizeof(cm_str_view_t) * src->options.stop_sequence_count);
        if (!dst->stops_copy) return false;
        for (size_t i = 0; i < src->options.stop_sequence_count; i++) {
            if (!async_dup_view(dst, &dst->stops_copy[i], src->options.stop_sequences[i])) return false;
        }
        dst->req_copy.options.stop_sequences = dst->stops_copy;
    }

    if (src->tool_count > 0 && src->tools) {
        dst->tools_copy = a->malloc_fn(a->ctx, sizeof(cm_tool_t) * src->tool_count);
        if (!dst->tools_copy) return false;
        memset(dst->tools_copy, 0, sizeof(cm_tool_t) * src->tool_count);
        for (size_t i = 0; i < src->tool_count; i++) {
            dst->tools_copy[i] = src->tools[i];
            if (!async_dup_view(dst, &dst->tools_copy[i].name, src->tools[i].name) ||
                !async_dup_view(dst, &dst->tools_copy[i].description, src->tools[i].description) ||
                !async_dup_view(dst, &dst->tools_copy[i].parameters_json_schema,
                                src->tools[i].parameters_json_schema)) {
                return false;
            }
        }
        dst->req_copy.tools = dst->tools_copy;
    }

    if (src->message_count > 0 && src->messages) {
        dst->msgs_copy = a->malloc_fn(a->ctx, sizeof(cm_message_t) * src->message_count);
        if (!dst->msgs_copy) return false;
        memset(dst->msgs_copy, 0, sizeof(cm_message_t) * src->message_count);
        for (size_t i = 0; i < src->message_count; i++) {
            const cm_message_t *ms = &src->messages[i];
            cm_message_t *md = &dst->msgs_copy[i];
            *md = *ms;
            md->parts = NULL;
            md->tool_calls = NULL;
            if (!async_dup_view(dst, &md->name, ms->name) ||
                !async_dup_view(dst, &md->tool_call_id, ms->tool_call_id) ||
                !async_dup_view(dst, &md->provider_metadata_json, ms->provider_metadata_json)) {
                return false;
            }
            if (ms->part_count > 0 && ms->parts) {
                cm_content_part_t *ps = a->malloc_fn(a->ctx, sizeof(cm_content_part_t) * ms->part_count);
                if (!ps) return false;
                for (size_t j = 0; j < ms->part_count; j++) {
                    ps[j] = ms->parts[j];
                    switch (ps[j].type) {
                        case CM_PART_TEXT:
                        case CM_PART_REFUSAL:
                        case CM_PART_JSON:
                            if (!async_dup_view(dst, &ps[j].as.text, ms->parts[j].as.text)) {
                                a->free_fn(a->ctx, ps); return false;
                            }
                            break;
                        case CM_PART_THINKING:
                            if (!async_dup_view(dst, &ps[j].as.thinking.text, ms->parts[j].as.thinking.text) ||
                                !async_dup_view(dst, &ps[j].as.thinking.signature, ms->parts[j].as.thinking.signature)) {
                                a->free_fn(a->ctx, ps); return false;
                            }
                            break;
                        case CM_PART_IMAGE_URL:
                        case CM_PART_AUDIO_URL:
                        case CM_PART_VIDEO_URL:
                        case CM_PART_FILE_URL:
                            if (!async_dup_view(dst, &ps[j].as.media_url.url, ms->parts[j].as.media_url.url) ||
                                !async_dup_view(dst, &ps[j].as.media_url.detail, ms->parts[j].as.media_url.detail)) {
                                a->free_fn(a->ctx, ps); return false;
                            }
                            break;
                        case CM_PART_IMAGE_DATA:
                        case CM_PART_AUDIO_DATA:
                        case CM_PART_VIDEO_FRAME:
                        case CM_PART_FILE_DATA:
                            if (!async_dup_view(dst, &ps[j].as.media_data.mime_type, ms->parts[j].as.media_data.mime_type) ||
                                !async_dup_bytes(dst, &ps[j].as.media_data.bytes, ms->parts[j].as.media_data.bytes)) {
                                a->free_fn(a->ctx, ps); return false;
                            }
                            break;
                        default:
                            break;
                    }
                }
                md->parts = ps;
            }
            if (ms->tool_call_count > 0 && ms->tool_calls) {
                cm_tool_call_t *tcs = a->malloc_fn(a->ctx, sizeof(cm_tool_call_t) * ms->tool_call_count);
                if (!tcs) return false;
                for (size_t j = 0; j < ms->tool_call_count; j++) {
                    tcs[j] = ms->tool_calls[j];
                    if (!async_dup_view(dst, &tcs[j].id, ms->tool_calls[j].id) ||
                        !async_dup_view(dst, &tcs[j].name, ms->tool_calls[j].name) ||
                        !async_dup_view(dst, &tcs[j].arguments_json, ms->tool_calls[j].arguments_json)) {
                        a->free_fn(a->ctx, tcs); return false;
                    }
                }
                md->tool_calls = tcs;
            }
        }
        dst->req_copy.messages = dst->msgs_copy;
    }
    return true;
}

/**
 * @brief Fetch endpoint credentials on demand, encode the HTTP request, and scrub the secret buffer.
 *
 * Invoked both on initial submission and on each retry so secrets never linger in heap state.
 *
 * @param req      Async request with deep-copied payload and resolved target.
 * @param http_req Output encoded HTTP request (caller frees via @c adapter->free_http_request).
 * @param err      Error output populated on credential or encoding failure.
 * @return CM_OK on success, or an error status code.
 */
static cm_status_t async_encode_current(cm_request_t *req, cm_http_request_t *http_req,
                                        cm_error_t *err) {
    char secret[CM_ASYNC_SECRET_CAP];
    size_t secret_len = 0;
    cm_status_t rc = cm_client_fetch_credential(req->target.endpoint, secret,
                                                sizeof(secret), &secret_len, err);
    if (rc != CM_OK) {
        /* Scrub secret stack buffer even if credential_provider partially wrote to it */
        cm_secure_zero(secret, sizeof(secret));
        return rc;
    }
    cm_credential_t cred = { .raw_secret = secret, .raw_secret_len = secret_len };
    cm_operation_t op = {
        .op_type = req->op_type,
        .chat_request = (req->op_type == CM_OP_CHAT) ? &req->req_copy : NULL,
        .embedding_request = (req->op_type == CM_OP_EMBEDDING) ? &req->emb_copy : NULL,
        .rerank_request = (req->op_type == CM_OP_RERANK) ? &req->rerank_copy : NULL,
        .base_url = req->target.endpoint->base_url,
        .remote_model = req->target.model->remote_model,
        .model_max_output_tokens = req->target.model->max_output_tokens,
        .model_provider_options_json = req->target.model->provider_options_json,
        .stream = req->stream,
        .allocator = req->allocator,
    };
    rc = req->target.adapter->encode_request(NULL, &op, &cred, http_req, err);
    /* Immediately erase raw credential bytes after encoding headers/URL */
    cm_secure_zero(secret, sizeof(secret));
    return rc;
}

/**
 * @brief Intercept emitted stream events to track payload emission and user-requested stops.
 *
 * @param ev  Normalized stream event produced by the adapter (or synthetic @c CM_EVENT_START).
 * @param ctx Pointer to @c cm_request_t.
 * @return @c CM_STREAM_CONTINUE or @c CM_STREAM_STOP.
 */
static cm_stream_action_t async_emit_trampoline(const cm_event_t *ev, void *ctx) {
    cm_request_t *req = (cm_request_t *)ctx;
    if (req->stream_stopped) return CM_STREAM_STOP;
    /* Any event beyond START means caller observed output; pre-emit retry is no longer safe */
    if (ev != NULL && ev->type != CM_EVENT_START) {
        req->emitted_payload = true;
    }
    cm_stream_action_t a = req->stream_cb ? req->stream_cb(ev, req->userdata) : CM_STREAM_CONTINUE;
    if (a == CM_STREAM_STOP) req->stream_stopped = true;
    return a;
}

/**
 * @brief Forward a framed SSE/NDJSON event from @c cm_stream_framer_t to the protocol adapter.
 *
 * @param sse Framed SSE/NDJSON event.
 * @param ud  Pointer to @c cm_request_t.
 * @return CM_OK, CM_ERR_CANCELLED if stopped by callback, or an adapter decode error.
 */
static cm_status_t async_framer_cb(const cm_sse_event_t *sse, void *ud) {
    cm_request_t *req = (cm_request_t *)ud;
    if (req->stream_stopped) return CM_ERR_CANCELLED;
    cm_error_reset(&req->stream_err);
    cm_status_t rc = req->target.adapter->decode_stream_event(
        NULL, req->stream_state, sse, async_emit_trampoline, req, &req->stream_err);
    if (rc != CM_OK) {
        req->has_stream_err = true;
    }
    return rc;
}

/**
 * @brief Finalize an async request under lock, invoke the completion callback, and drop engine ref.
 *
 * @param req         Async request handle.
 * @param status      Final operation status code.
 * @param chat_resp   Decoded chat response (non-NULL only on CM_OK for chat).
 * @param emb_resp    Decoded embedding response (non-NULL only on CM_OK for embedding).
 * @param rerank_resp Decoded rerank response (non-NULL only on CM_OK for rerank).
 * @param err         Error details (NULL when @p status is CM_OK).
 */
static void finish_and_notify(cm_request_t *req, cm_status_t status,
                              const cm_chat_response_t *chat_resp,
                              const cm_embedding_response_t *emb_resp,
                              const cm_rerank_response_t *rerank_resp,
                              const cm_error_t *err) {
    /* Mark completed and detach xfer under lock so concurrent cm_request_cancel() cannot use a freed xfer */
    pthread_mutex_lock(&req->lock);
    req->completed = true;
    cm_multi_xfer_t *x = req->xfer;
    req->xfer = NULL;
    cm_multi_engine_t *eng = req->engine;
    req->engine = NULL;
    pthread_mutex_unlock(&req->lock);

    if (x && eng) cm_multi_xfer_free(eng, x);

    /* Hold an extra reference during callback execution so that if the callback
     * calls cm_request_destroy() (dropping the caller's ref), req is not freed
     * before we return from finish_and_notify and call request_release() below. */
    atomic_fetch_add(&req->ref_count, 1);

    if (req->op_type == CM_OP_EMBEDDING) {
        if (req->emb_done_cb) req->emb_done_cb(req, status, emb_resp, err, req->userdata);
    } else if (req->op_type == CM_OP_RERANK) {
        if (req->rerank_done_cb) req->rerank_done_cb(req, status, rerank_resp, err, req->userdata);
    } else if (req->done_cb) {
        req->done_cb(req, status, chat_resp, err, req->userdata);
    }
    /* Drop the callback-held reference, then the engine's reference. */
    request_release(req);
    /* Release the engine's reference; caller's cm_request_destroy() holds the remaining ref if out_request != NULL */
    request_release(req);
}

/**
 * @brief Timer callback invoked by @c cm_multi_engine when a scheduled retry delay expires.
 *
 * Re-fetches credentials, re-encodes the request, and resubmits on the existing @p xfer slot.
 *
 * @param xfer     Multi-transfer slot being retried.
 * @param userdata Pointer to @c cm_request_t.
 */
static void on_multi_retry(cm_multi_xfer_t *xfer, void *userdata) {
    cm_request_t *req = (cm_request_t *)userdata;
    cm_error_t err;
    cm_error_init(&err, req->allocator);

    if (req->stream) {
        if (req->stream_state && req->target.adapter &&
            req->target.adapter->stream_state_destroy) {
            req->target.adapter->stream_state_destroy(NULL, req->stream_state);
            req->stream_state = NULL;
        }
        if (req->framer) {
            cm_stream_framer_destroy(req->framer);
            req->framer = NULL;
        }
        cm_multi_xfer_set_framer(xfer, NULL);

        cm_stream_framer_config_t fc;
        cm_stream_framer_config_init(&fc);
        fc.framing = req->target.adapter->stream_framing;
        fc.allocator = req->allocator;
        req->framer = cm_stream_framer_create(&fc, &err);
        if (!req->framer) {
            if (err.code == CM_OK) err.code = CM_ERR_NO_MEMORY;
            finish_and_notify(req, err.code, NULL, NULL, NULL, &err);
            cm_error_cleanup(&err);
            return;
        }
        cm_status_t src = req->target.adapter->stream_state_create(
            NULL, req->allocator, &req->stream_state, &err);
        if (src != CM_OK) {
            cm_stream_framer_destroy(req->framer);
            req->framer = NULL;
            if (err.code == CM_OK) err.code = src;
            finish_and_notify(req, src, NULL, NULL, NULL, &err);
            cm_error_cleanup(&err);
            return;
        }
        cm_multi_xfer_set_framer(xfer, req->framer);
        req->has_stream_err = false;
        cm_error_reset(&req->stream_err);
    }

    cm_http_request_t http_req;
    cm_status_t rc = async_encode_current(req, &http_req, &err);
    if (rc != CM_OK) {
        finish_and_notify(req, rc, NULL, NULL, NULL, &err);
        cm_error_cleanup(&err);
        return;
    }

    rc = cm_multi_xfer_resubmit(req->engine, xfer, &http_req, req->target.endpoint, &err);
    req->target.adapter->free_http_request(NULL, &http_req);
    if (rc != CM_OK) {
        if (rc == CM_ERR_CANCELLED) {
            err.code = CM_ERR_CANCELLED;
            if (err.message.data == NULL) {
                cm_error_set_message(&err, "cancelled");
            }
        }
        finish_and_notify(req, rc, NULL, NULL, NULL, &err);
    }
    cm_error_cleanup(&err);
}

/**
 * @brief Completion callback invoked by @c cm_multi_engine when an HTTP attempt finishes.
 *
 * Evaluates retry eligibility (respecting @c max_attempts, @c total_budget_ms,
 * @c Retry-After, and pre-emit streaming safety), schedules a non-blocking retry timer
 * when permitted, or decodes the final response/error and notifies the caller.
 *
 * @param xfer         Multi-transfer handle.
 * @param status       Transport/cancellation status of this attempt.
 * @param http_resp    Buffered HTTP response (NULL for streaming or pre-response failure).
 * @param retry_after_ms Server Retry-After hint in milliseconds (<= 0 if absent).
 * @param request_sent True if request bytes were transmitted to the peer.
 * @param curl_err_msg Optional libcurl error string.
 * @param userdata     Pointer to @c cm_request_t.
 */
static void on_multi_done(cm_multi_xfer_t *xfer,
                          cm_status_t status,
                          const cm_http_response_t *http_resp,
                          int64_t retry_after_ms,
                          bool request_sent,
                          const char *curl_err_msg,
                          void *userdata)
{
    cm_request_t *req = (cm_request_t *)userdata;
    long http_status = http_resp ? http_resp->http_status : 0;

    cm_error_t err;
    cm_error_init(&err, req->allocator);

    bool decoded_err = false;
    if (status != CM_OK && !req->stream_stopped && http_status >= 300 &&
        !(req->stream && req->has_stream_err && status != CM_ERR_CANCELLED) &&
        req->target.adapter->decode_error != NULL) {
        cm_status_t dec_rc = req->target.adapter->decode_error(NULL, http_resp, &err);
        if (dec_rc != CM_OK) {
            status = dec_rc;
        }
        if (err.code == CM_OK) err.code = status;
        decoded_err = true;
    }

    /* For streaming requests, retry is allowed only before any non-START payload event is emitted */
    bool retryable = cm_should_retry(status, http_status, request_sent,
                                     req->stream && req->emitted_payload);
    if (status != CM_OK && !req->stream_stopped && retryable &&
        req->attempt + 1 < req->max_attempts) {
        int64_t delay = cm_retry_compute_delay_ms(req->attempt, retry_after_ms, &req->retry_policy);
        int64_t elapsed = cm_monotonic_ms() - req->start_ms;
        /* Enforce total_budget_ms so queued backoff never exceeds the wall-clock retry cap */
        if (elapsed + delay <= req->retry_policy.total_budget_ms) {
            req->attempt++;
            if (cm_multi_xfer_schedule_retry(req->engine, xfer, delay) == CM_OK) {
                cm_error_cleanup(&err);
                return;
            }
        }
    }

    cm_chat_response_t *chat_resp = NULL;
    cm_embedding_response_t *emb_resp = NULL;
    cm_rerank_response_t *rerank_resp = NULL;

    if (status == CM_OK) {
        if (req->stream) {
            if (!req->stream_stopped && req->target.adapter->stream_state_finish) {
                status = req->target.adapter->stream_state_finish(
                    NULL, req->stream_state, async_emit_trampoline, req, &err);
            }
            if (req->stream_stopped && (status == CM_OK || status == CM_ERR_CANCELLED)) {
                status = CM_ERR_CANCELLED;
                err.code = CM_ERR_CANCELLED;
                if (err.message.data == NULL) {
                    cm_error_set_message(&err, "stream stopped by callback");
                }
            }
        } else {
            cm_result_t res = {0};
            status = req->target.adapter->decode_response(
                NULL, http_resp, &res, req->allocator, &err);
            if (status == CM_OK) {
                if (req->op_type == CM_OP_EMBEDDING) {
                    emb_resp = cm_embedding_response_from_result(req->allocator, &res, &status);
                } else if (req->op_type == CM_OP_RERANK) {
                    rerank_resp = cm_rerank_response_from_result(
                        req->allocator, &res, req->rerank_copy.document_count, &status, &err);
                } else {
                    chat_resp = cm_chat_response_from_result(req->allocator, &res, &status);
                }
                if (status != CM_OK && err.code == CM_OK) err.code = status;
            }
            cm_result_free(&res);
        }
    /* Propagate stream decode error recorded inside async_framer_cb before generic transport errors */
    } else if (req->stream && req->has_stream_err && !req->stream_stopped &&
               status != CM_ERR_CANCELLED) {
        cm_status_t fin_status = (req->stream_err.code != CM_OK) ? req->stream_err.code : status;
        if (req->stream_err.code == CM_OK) req->stream_err.code = fin_status;
        finish_and_notify(req, fin_status, NULL, NULL, NULL, &req->stream_err);
        cm_error_cleanup(&err);
        return;
    } else {
        err.code = status;
        err.http_status = http_status;
        err.retry_after_ms = retry_after_ms;
        err.retryable = retryable;
        if (!decoded_err) {
            if (status == CM_ERR_CANCELLED && req->stream_stopped) {
                cm_error_set_message(&err, "stream stopped by callback");
            } else if (curl_err_msg) {
                cm_error_set_message(&err, curl_err_msg);
            } else if (http_status >= 300) {
                char msg[128];
                snprintf(msg, sizeof(msg), "HTTP %ld", http_status);
                cm_error_set_message(&err, msg);
            }
            if (http_status >= 300 && req->target.adapter->decode_error) {
                req->target.adapter->decode_error(NULL, http_resp, &err);
                if (err.code != CM_OK) status = err.code;
            }
        } else if (err.message.data == NULL && http_status >= 300) {
            char msg[128];
            snprintf(msg, sizeof(msg), "HTTP %ld", http_status);
            cm_error_set_message(&err, msg);
        }
    }

    /* Deliver final callback while response objects remain valid, then release all temporary objects */
    finish_and_notify(req, status, chat_resp, emb_resp, rerank_resp,
                      status == CM_OK ? NULL : &err);
    if (chat_resp) cm_chat_response_destroy(chat_resp);
    if (emb_resp) cm_embedding_response_destroy(emb_resp);
    if (rerank_resp) cm_rerank_response_destroy(rerank_resp);
    cm_error_cleanup(&err);
}

/**
 * @brief Deep-copy a caller-owned array of NUL-terminated C strings into @p dst.
 *
 * @param dst     Destination async request owning the copied pointer array and string nodes.
 * @param src     Borrowed array of @p count C-string pointers (elements may be NULL).
 * @param count   Number of elements in @p src.
 * @param out_arr Output pointer assigned to the cloned @c const char * array.
 * @return true on success, or false on allocation failure.
 */
static bool clone_cstr_array(cm_request_t *dst, const char *const *src, size_t count,
                             const char *const **out_arr) {
    const cm_allocator_t *a = dst->allocator;
    const char **arr = a->malloc_fn(a->ctx, sizeof(const char *) * count);
    if (!arr) return false;
    dst->cstr_arr_copy = arr;
    for (size_t i = 0; i < count; i++) {
        if (src[i] == NULL) {
            arr[i] = NULL;
            continue;
        }
        cm_str_view_t dup = {0};
        if (!async_dup_view(dst, &dup, cm_str_from_cstr(src[i]))) return false;
        arr[i] = dup.data;
    }
    *out_arr = arr;
    return true;
}

/**
 * @brief Common submission path for async chat, streaming chat, embedding, and rerank requests.
 *
 * Validates client state and capabilities, obtains the active multi-engine (either an
 * external loop bridge or the lazily created built-in @c curl_multi_poll engine), deep-copies
 * the request, initializes optional streaming state, encodes credentials transiently, and
 * submits the transfer to the multi-engine.
 *
 * @param client        Started client instance.
 * @param op_type       Operation type discriminator.
 * @param model_id      SDK model identifier.
 * @param caps          Required model capability bits.
 * @param chat_req      Chat request (when @p op_type is @c CM_OP_CHAT).
 * @param emb_req       Embedding request (when @p op_type is @c CM_OP_EMBEDDING).
 * @param rerank_req    Rerank request (when @p op_type is @c CM_OP_RERANK).
 * @param stream        True to enable streaming framing and @p stream_cb dispatch.
 * @param stream_cb     Streaming event callback (required when @p stream is true).
 * @param chat_done_cb  Completion callback for chat requests.
 * @param emb_done_cb   Completion callback for embedding requests.
 * @param rerank_done_cb Completion callback for rerank requests.
 * @param userdata      Caller context passed to stream and completion callbacks.
 * @param out_request   Optional output request handle; when non-NULL, ref_count starts at 2
 *                      and caller must eventually call @c cm_request_destroy().
 * @param error         Optional error output populated on validation or submission failure.
 * @return CM_OK on successful submission, or an error status code.
 */
static cm_status_t submit_req_common(
    cm_client_t *client,
    cm_op_type_t op_type,
    cm_str_view_t model_id,
    cm_capability_bits_t caps,
    const cm_chat_request_t *chat_req,
    const cm_embedding_request_t *emb_req,
    const cm_rerank_request_t *rerank_req,
    bool stream,
    cm_event_callback_fn stream_cb,
    cm_async_callback_fn chat_done_cb,
    cm_embedding_async_callback_fn emb_done_cb,
    cm_rerank_async_callback_fn rerank_done_cb,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    if (out_request) *out_request = NULL;
    if (!cm_client_is_started(client)) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client not started");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (stream && !stream_cb) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "stream_callback is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_resolved_target_t target;
    cm_status_t rc = cm_client_resolve_target(client, model_id, caps, &target, error);
    if (rc != CM_OK) return rc;
    if (op_type == CM_OP_CHAT) {
        rc = cm_client_validate_chat_caps(&target.model->capabilities, chat_req, error);
        if (rc != CM_OK) return rc;
    }

    /* Dispatch onto attached external loop engine, or lazily initialize the built-in poll engine */
    cm_multi_engine_t *eng = cm_client_get_or_create_poll_engine(client, error);
    if (!eng) {
        return error && error->code != CM_OK ? error->code : CM_ERR_NO_MEMORY;
    }

    const cm_allocator_t *a = cm_client_allocator(client);
    cm_request_t *req = a->malloc_fn(a->ctx, sizeof(*req));
    if (!req) {
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(req, 0, sizeof(*req));
    req->op_type = op_type;
    req->allocator = a;
    req->client = client;
    req->engine = eng;
    req->target = target;
    req->stream = stream;
    req->stream_cb = stream_cb;
    req->done_cb = chat_done_cb;
    req->emb_done_cb = emb_done_cb;
    req->rerank_done_cb = rerank_done_cb;
    req->userdata = userdata;
    req->attempt = 0;
    req->retry_policy = cm_client_retry_policy(client);
    req->max_attempts = req->retry_policy.max_attempts;
    req->start_ms = cm_monotonic_ms();
    pthread_mutex_init(&req->lock, NULL);
    /* Start at ref_count=2 when returning a handle to caller (1 engine ref + 1 caller ref), else 1 */
    atomic_init(&req->ref_count, out_request ? 2 : 1);
    if (stream) cm_error_init(&req->stream_err, a);

    bool cloned = false;
    if (op_type == CM_OP_CHAT) {
        cloned = clone_chat_request(req, chat_req);
    } else if (op_type == CM_OP_EMBEDDING) {
        req->emb_copy = *emb_req;
        req->emb_copy.inputs = NULL;
        cloned = async_dup_view(req, &req->emb_copy.model_id, emb_req->model_id) &&
                 clone_cstr_array(req, emb_req->inputs, emb_req->input_count, &req->emb_copy.inputs);
    } else if (op_type == CM_OP_RERANK) {
        req->rerank_copy = *rerank_req;
        req->rerank_copy.documents = NULL;
        cloned = async_dup_view(req, &req->rerank_copy.model_id, rerank_req->model_id) &&
                 async_dup_view(req, &req->rerank_copy.query, rerank_req->query) &&
                 clone_cstr_array(req, rerank_req->documents, rerank_req->document_count,
                                  &req->rerank_copy.documents);
    }
    if (!cloned) {
        request_free_storage(req);
        if (error) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }

    if (stream) {
        cm_stream_framer_config_t fc;
        cm_stream_framer_config_init(&fc);
        fc.framing = target.adapter->stream_framing;
        fc.allocator = a;
        req->framer = cm_stream_framer_create(&fc, error);
        if (!req->framer) {
            request_free_storage(req);
            return error ? error->code : CM_ERR_NO_MEMORY;
        }
        rc = target.adapter->stream_state_create(NULL, a, &req->stream_state, error);
        if (rc != CM_OK) {
            request_free_storage(req);
            return rc;
        }
        cm_event_t start_ev = {0};
        start_ev.type = CM_EVENT_START;
        if (async_emit_trampoline(&start_ev, req) == CM_STREAM_STOP) {
            request_free_storage(req);
            if (error) {
                error->code = CM_ERR_CANCELLED;
                cm_error_set_message(error, "stopped at START event");
            }
            return CM_ERR_CANCELLED;
        }
    }

    cm_http_request_t http_req;
    rc = async_encode_current(req, &http_req, error);
    if (rc != CM_OK) {
        request_free_storage(req);
        return rc;
    }

    cm_multi_submit_t sub = {
        .http_req = &http_req,
        .endpoint = target.endpoint,
        .max_bytes = stream ? 0 : cm_client_max_response_bytes(client),
        .stream = stream,
        .framer = req->framer,
        .sse_cb = stream ? async_framer_cb : NULL,
        .sse_userdata = req,
        .on_done = on_multi_done,
        .on_retry = on_multi_retry,
        .userdata = req,
    };
    req->xfer = cm_multi_engine_submit(eng, &sub, error);
    target.adapter->free_http_request(NULL, &http_req);
    if (!req->xfer) {
        request_free_storage(req);
        return error && error->code != CM_OK ? error->code : CM_ERR_INTERNAL;
    }

    if (out_request) *out_request = req;
    if (error) error->code = CM_OK;
    return CM_OK;
}

/** @brief Submit an asynchronous non-streaming chat completion request. */
cm_status_t cm_chat_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    if (request == NULL) {
        if (out_request) *out_request = NULL;
        if (error) { error->code = CM_ERR_INVALID_ARGUMENT; cm_error_set_message(error, "request is NULL"); }
        return CM_ERR_INVALID_ARGUMENT;
    }
    return submit_req_common(client, CM_OP_CHAT, request->model_id, CM_CAP_CHAT,
                             request, NULL, NULL, false, NULL,
                             callback, NULL, NULL, userdata, out_request, error);
}

/** @brief Submit an asynchronous streaming chat completion request. */
cm_status_t cm_chat_stream_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_event_callback_fn stream_callback,
    cm_async_callback_fn done_callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    if (request == NULL) {
        if (out_request) *out_request = NULL;
        if (error) { error->code = CM_ERR_INVALID_ARGUMENT; cm_error_set_message(error, "request is NULL"); }
        return CM_ERR_INVALID_ARGUMENT;
    }
    return submit_req_common(client, CM_OP_CHAT, request->model_id, CM_CAP_CHAT | CM_CAP_STREAM,
                             request, NULL, NULL, true, stream_callback,
                             done_callback, NULL, NULL, userdata, out_request, error);
}

/** @brief Submit an asynchronous embedding request. */
cm_status_t cm_embeddings_async(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_embedding_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    if (request == NULL || request->inputs == NULL || request->input_count == 0) {
        if (out_request) *out_request = NULL;
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "embedding request or inputs is NULL/empty");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    return submit_req_common(client, CM_OP_EMBEDDING, request->model_id, CM_CAP_EMBEDDING,
                             NULL, request, NULL, false, NULL,
                             NULL, callback, NULL, userdata, out_request, error);
}

/** @brief Submit an asynchronous rerank request. */
cm_status_t cm_rerank_async(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_rerank_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    if (request == NULL || request->documents == NULL || request->document_count == 0 ||
        request->query.data == NULL || request->query.len == 0 || request->top_n < 0) {
        if (out_request) *out_request = NULL;
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "rerank request, query, documents, or top_n is invalid");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    return submit_req_common(client, CM_OP_RERANK, request->model_id, CM_CAP_RERANK,
                             NULL, NULL, request, false, NULL,
                             NULL, NULL, callback, userdata, out_request, error);
}

/**
 * @brief Cancel an in-flight asynchronous request from any thread (idempotent).
 *
 * Acquires @c request->lock to coordinate with @c finish_and_notify() so @c xfer is
 * never accessed after completion frees it, then wakes the underlying event loop.
 */
cm_status_t cm_request_cancel(cm_request_t *request) {
    if (!request) return CM_ERR_INVALID_ARGUMENT;
    pthread_mutex_lock(&request->lock);
    if (request->completed || !request->engine || !request->xfer) {
        pthread_mutex_unlock(&request->lock);
        return CM_OK; /* Already completed; return idempotently */
    }
    cm_multi_engine_t *eng = request->engine;
    cm_multi_xfer_t *xfer = request->xfer;
    cm_multi_xfer_cancel(eng, xfer);
    pthread_mutex_unlock(&request->lock);
    return CM_OK;
}

/**
 * @brief Release the caller's reference to an async request handle (thread-safe).
 *
 * Storage is freed immediately only if the engine has already finished and dropped its reference.
 */
void cm_request_destroy(cm_request_t *request) {
    request_release(request);
}
