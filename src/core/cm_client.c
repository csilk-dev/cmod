#include "cmod/cm_client.h"
#include "cmod/cm_provider.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_config.h"
#include <string.h>
#include <stdlib.h>

struct cm_client {
    cm_client_config_t config;
    cm_http_client_t* http;
    bool started;
};

void cm_client_config_init(cm_client_config_t* cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(cm_client_config_t);
    cfg->max_idle_connections = 16;
    cfg->timeout_ms = 30000;
    cfg->max_retries = 3;
}

cm_client_t* cm_client_create(const cm_client_config_t* cfg, cm_error_t* error) {
    if (!cfg || cfg->struct_size < sizeof(cm_client_config_t)) {
        if (error) { error->code = CM_ERR_INVALID_ARG; }
        return NULL;
    }

    cm_client_t* client = calloc(1, sizeof(*client));
    if (!client) {
        if (error) { error->code = CM_ERR_NOMEM; }
        return NULL;
    }

    client->config = *cfg;
    client->http = cm_http_client_create();
    if (!client->http) {
        free(client);
        if (error) { error->code = CM_ERR_NOMEM; }
        return NULL;
    }

    return client;
}

cm_status_t cm_client_start(cm_client_t* client, cm_error_t* error) {
    (void)error;
    if (!client) return CM_ERR_INVALID_ARG;
    client->started = true;
    return CM_OK;
}

void cm_client_destroy(cm_client_t* client) {
    if (!client) return;
    if (client->http) {
        cm_http_client_destroy(client->http);
    }
    free(client);
}

cm_status_t cm_chat(
    cm_client_t* client,
    const cm_chat_request_t* req,
    cm_cancel_token_t* cancel,
    cm_chat_response_t** response,
    cm_error_t* error
) {
    if (!client || !req || !response || !error) {
        if (error) error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    error->code = CM_OK;

    if (cancel && cm_cancel_token_is_cancelled(cancel)) {
        error->code = CM_ERR_CANCELLED;
        return CM_ERR_CANCELLED;
    }

    *response = NULL;

    /* Phase 1: route to OpenAI-compatible adapter with default endpoint */
    const char* base_url = "https://api.openai.com/v1";
    const char* api_key = ""; /* caller-provided key not yet plumbed in Phase 1 */

    int rc = openai_http_chat(
        client->http,
        base_url,
        api_key,
        req->model_id.data,
        req->messages,
        req->message_count,
        response,
        error
    );

    return rc;
}