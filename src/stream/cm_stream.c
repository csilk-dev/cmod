#define _GNU_SOURCE
#include "cmod/cm_stream.h"
#include "cmod/cm_request.h"
#include "cmod/cm_provider.h"
#include "cm_client_internal.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>

/* Wrapper that tracks whether any event was delivered: once the stream has
 * produced output, a retry/failover would duplicate content, so it must not
 * be retried. Only failures before the first event are safe to retry. */
typedef struct {
    cm_event_callback_fn cb;
    void* userdata;
    int got_event;
} stream_guard_t;

static cm_stream_action_t guard_cb(const cm_event_t* ev, void* ud)
{
    stream_guard_t* g = (stream_guard_t*)ud;
    g->got_event = 1;
    return g->cb(ev, g->userdata);
}

static int stream_route(const cm_client_t* client,
                        const cm_endpoint_entry_t* ep,
                        const cm_model_entry_t* model,
                        const cm_chat_request_t* req,
                        cm_event_callback_fn cb,
                        void* userdata,
                        cm_error_t* error)
{
    switch (ep->protocol) {
    case CM_PROTOCOL_OPENAI_CHAT:
        return openai_http_chat_stream(client->http,
                                       ep->base_url,
                                       ep->api_key ? ep->api_key : "",
                                       req,
                                       model->remote_model,
                                       cb,
                                       userdata,
                                       error);
    case CM_PROTOCOL_ANTHROPIC_MESSAGES:
        return anthropic_http_chat_stream(client->http,
                                          ep->base_url,
                                          ep->api_key ? ep->api_key : "",
                                          ep->api_version ? ep->api_version : "2023-06-01",
                                          req,
                                          model->remote_model,
                                          cb,
                                          userdata,
                                          error);
    case CM_PROTOCOL_GEMINI_GENERATE:
        return gemini_http_chat_stream(client->http,
                                       ep->base_url,
                                       ep->api_key ? ep->api_key : "",
                                       req,
                                       model->remote_model,
                                       cb,
                                       userdata,
                                       error);
    default:
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
}

cm_status_t cm_chat_stream(struct cm_client* client,
                           const cm_chat_request_t* req,
                           cm_cancel_token_t* cancel,
                           cm_event_callback_fn cb,
                           void* userdata,
                           cm_error_t* error)
{
    if (!client || !req || !cb || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    error->code = CM_OK;

    if (cancel && cm_cancel_token_is_cancelled(cancel)) {
        error->code = CM_ERR_CANCELLED;
        return CM_ERR_CANCELLED;
    }

    /* Look up model in registry */
    const cm_model_entry_t* model = cm_client_find_model(client, req->model_id);
    if (!model) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Candidate endpoints: model's own first, then same-protocol failovers */
    const cm_endpoint_entry_t* candidates[64];
    size_t ncand = collect_endpoints(client, model, candidates);
    if (ncand == 0) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    int64_t start_ms = cm_now_ms();
    int max_retries = client->config.max_retries > 0 ? client->config.max_retries : 3;
    cm_status_t rc = CM_ERR_UNKNOWN;
    int total_attempts = 0;

    for (size_t ei = 0; ei < ncand; ++ei) {
        const cm_endpoint_entry_t* ep = candidates[ei];
        for (int attempt = 0; attempt <= max_retries; ++attempt) {
            if (cancel && cm_cancel_token_is_cancelled(cancel)) {
                error->code = CM_ERR_CANCELLED;
                cm_client_emit_metrics(client,
                                       CM_OP_CHAT_STREAM,
                                       req->model_id,
                                       ep,
                                       total_attempts + 1,
                                       start_ms,
                                       (int)error->http_status,
                                       CM_ERR_CANCELLED);
                return CM_ERR_CANCELLED;
            }

            /* Guard tracks whether any event reached the user callback.
             * Only pre-first-event failures may be retried. */
            stream_guard_t guard = {cb, userdata, 0};
            rc = (cm_status_t)stream_route(client, ep, model, req, guard_cb, &guard, error);
            total_attempts++;

            if (rc == CM_OK)
                break; /* stream completed (or user stopped it) */
            if (guard.got_event)
                break; /* partial stream already delivered: never retry */
            if (rc != CM_ERR_HTTP && rc != CM_ERR_NETWORK && rc != CM_ERR_TIMEOUT)
                break; /* non-retryable */
            if (error->http_status > 0 && (error->http_status != 408 && error->http_status != 429 &&
                                           error->http_status != 500 && error->http_status != 502 &&
                                           error->http_status != 503 && error->http_status != 504))
                break; /* non-retryable HTTP status */
            if (attempt == max_retries)
                break;

            cm_client_log(client,
                          CM_LOG_WARN,
                          "cm_chat_stream model=%.*s ep=%s attempt=%d failed before first "
                          "event (code=%d http=%ld), retrying",
                          (int)req->model_id.len,
                          req->model_id.data,
                          ep->id,
                          attempt + 1,
                          rc,
                          error->http_status);

            /* Backoff: honor Retry-After, else exponential, cap 30s */
            int64_t delay = 100 * (1LL << attempt);
            if (error->retry_after_ms > 0)
                delay = error->retry_after_ms;
            if (delay > 300000)
                delay = 300000;
            if (delay > 30000 && error->retry_after_ms <= 0)
                delay = 30000;
            struct timespec ts = {delay / 1000, (long)(delay % 1000) * 1000000L};
            nanosleep(&ts, NULL);
        }
        if (rc == CM_OK || (error->code != CM_ERR_HTTP && error->code != CM_ERR_NETWORK &&
                            error->code != CM_ERR_TIMEOUT))
            break; /* success or non-retryable: stop */
        /* stream failed on this endpoint before any event: fail over */
        if (ei + 1 < ncand)
            cm_client_log(client,
                          CM_LOG_WARN,
                          "cm_chat_stream model=%.*s ep=%s failed (code=%d http=%ld), "
                          "failing over to %s",
                          (int)req->model_id.len,
                          req->model_id.data,
                          ep->id,
                          rc,
                          error->http_status,
                          candidates[ei + 1]->id);
    }

    if (rc != CM_OK)
        cm_client_log(client,
                      CM_LOG_ERROR,
                      "cm_chat_stream model=%.*s failed on all %zu endpoint(s) (code=%d)",
                      (int)req->model_id.len,
                      req->model_id.data,
                      ncand,
                      rc);
    cm_client_emit_metrics(client,
                           CM_OP_CHAT_STREAM,
                           req->model_id,
                           candidates[ncand - 1],
                           total_attempts,
                           start_ms,
                           (int)error->http_status,
                           rc);
    return rc;
}
