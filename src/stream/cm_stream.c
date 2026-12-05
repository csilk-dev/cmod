#include "cmod/cm_stream.h"
#include "cmod/cm_request.h"
#include "cmod/cm_provider.h"
#include "cm_client_internal.h"
#include <string.h>
#include <stdlib.h>

struct cm_cancel_token {
    volatile int cancelled;
};

cm_cancel_token_t* cm_cancel_token_create(void) {
    cm_cancel_token_t* token = (cm_cancel_token_t*)calloc(1, sizeof(*token));
    return token;
}

void cm_cancel_token_cancel(cm_cancel_token_t* token) {
    if (token) token->cancelled = 1;
}

bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token) {
    return token ? token->cancelled != 0 : false;
}

void cm_cancel_token_destroy(cm_cancel_token_t* token) {
    free(token);
}

cm_status_t cm_chat_stream(
    struct cm_client* client,
    const cm_chat_request_t* req,
    cm_cancel_token_t* cancel,
    cm_event_callback_fn cb,
    void* userdata,
    cm_error_t* error
) {
    if (!client || !req || !cb || !error) {
        if (error) error->code = CM_ERR_INVALID_ARG;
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
    const cm_endpoint_entry_t* ep = cm_client_find_endpoint(client,
        cm_str_from_cstr(model->endpoint_id));
    if (!ep) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Route to OpenAI streaming adapter */
    int rc = openai_http_chat_stream(
        client->http,
        ep->base_url,
        ep->api_key ? ep->api_key : "",
        model->remote_model,
        req->messages,
        req->message_count,
        cb,
        userdata,
        error
    );

    return (cm_status_t)rc;
}
