#include "cmod/cm_client.h"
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