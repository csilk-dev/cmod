#include "cmod/cm_stream.h"
#include "cmod/cm_request.h"
#include "cmod/cm_provider.h"
#include "cm_client_internal.h"
#include <string.h>
#include <stdlib.h>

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

    /* Look up endpoint */
    const cm_endpoint_entry_t* ep =
        cm_client_find_endpoint(client, cm_str_from_cstr(model->endpoint_id));
    if (!ep) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    int64_t start_ms = cm_now_ms();

    /* Route by protocol */
    int rc;
    switch (ep->protocol) {
    case CM_PROTOCOL_OPENAI_CHAT:
        rc = openai_http_chat_stream(client->http,
                                     ep->base_url,
                                     ep->api_key ? ep->api_key : "",
                                     req,
                                     model->remote_model,
                                     cb,
                                     userdata,
                                     error);
        break;
    case CM_PROTOCOL_ANTHROPIC_MESSAGES:
        rc = anthropic_http_chat_stream(client->http,
                                        ep->base_url,
                                        ep->api_key ? ep->api_key : "",
                                        ep->api_version ? ep->api_version : "2023-06-01",
                                        req,
                                        model->remote_model,
                                        cb,
                                        userdata,
                                        error);
        break;
    case CM_PROTOCOL_GEMINI_GENERATE:
        rc = gemini_http_chat_stream(client->http,
                                     ep->base_url,
                                     ep->api_key ? ep->api_key : "",
                                     req,
                                     model->remote_model,
                                     cb,
                                     userdata,
                                     error);
        break;
    default:
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    cm_client_emit_metrics(client,
                           CM_OP_CHAT_STREAM,
                           req->model_id,
                           ep,
                           1,
                           start_ms,
                           (int)error->http_status,
                           (cm_status_t)rc);
    return (cm_status_t)rc;
}
