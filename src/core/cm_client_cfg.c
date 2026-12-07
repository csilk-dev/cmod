#include "cm_client.h"
#include <string.h>

void cm_client_config_init(cm_client_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_client_config_t);
    config->max_idle_connections = 16;
    /* allocator 保持零初始化，表示使用默认分配器 */
    /* max_response_bytes 保持 0，表示使用默认上限 */
}

void cm_endpoint_config_init(cm_endpoint_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_endpoint_config_t);
    config->protocol = CM_PROTOCOL_OPENAI_CHAT;
    config->connect_timeout_ms = 5000;
    config->request_timeout_ms = 120000;
    config->stream_idle_timeout_ms = 45000;
    config->verify_tls = true;
    /* credential_provider 默认 NULL，表示未配置凭证回调 */
}

void cm_model_config_init(cm_model_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_model_config_t);
    config->capabilities.known = 0;
    config->capabilities.supported = 0;
    config->context_window = 0;
    config->max_output_tokens = 0;
}
