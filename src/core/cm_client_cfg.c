/**
 * @file cm_client_cfg.c
 * @brief Default initializers for client, endpoint, and model configuration structures.
 */

#include "cm_client.h"
#include <string.h>

/** @brief Initialize a @c cm_client_config_t with ABI size and library defaults. */
void cm_client_config_init(cm_client_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_client_config_t);
    config->max_idle_connections = 16;
    /* Keep allocator zero-initialized so cm_client_create() falls back to cm_default_allocator() */
    /* Keep max_response_bytes as 0 to select the transport layer's default cap */
}

/** @brief Initialize a @c cm_endpoint_config_t with default timeouts and TLS verification enabled. */
void cm_endpoint_config_init(cm_endpoint_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_endpoint_config_t);
    config->protocol = CM_PROTOCOL_OPENAI_CHAT;
    config->connect_timeout_ms = 5000;
    config->request_timeout_ms = 120000;
    config->stream_idle_timeout_ms = 45000;
    config->verify_tls = true;
    config->follow_redirects = false;
    /* credential_provider defaults to NULL (no authentication header injected) */
}

/** @brief Initialize a @c cm_model_config_t with zeroed capability bitmaps and limits. */
void cm_model_config_init(cm_model_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_model_config_t);
    config->capabilities.known = 0;
    config->capabilities.supported = 0;
    config->context_window = 0;
    config->max_output_tokens = 0;
}
