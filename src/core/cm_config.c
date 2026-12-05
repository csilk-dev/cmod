#include "cmod/cm_config.h"
#include <string.h>

void cm_endpoint_config_init(cm_endpoint_config_t* cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(cm_endpoint_config_t);
    cfg->protocol = CM_PROTOCOL_OPENAI_CHAT;
    cfg->timeout_ms = 30000;
    cfg->connect_timeout_ms = 5000;
    cfg->verify_tls = true;
}

void cm_model_config_init(cm_model_config_t* cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(cm_model_config_t);
    cfg->context_window = 0; /* Unknown */
    cfg->max_output_tokens = 0;
}