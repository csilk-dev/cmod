/**
 * @file cm_config.h
 * @brief Endpoint and model configuration for cmod SDK.
 *
 * Provides structures to define endpoints (service URLs, auth)
 * and model mappings (remote model names, capabilities).
 */

#ifndef CMOD_CM_CONFIG_H
#define CMOD_CM_CONFIG_H

#include "cm_error.h"
#include "cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Capability bits for models.
 */
typedef uint64_t cm_capability_bits_t;

enum {
    CM_CAP_CHAT = 1ULL << 0,
    CM_CAP_STREAM = 1ULL << 1,
    CM_CAP_TOOL_CALL = 1ULL << 2,
    CM_CAP_JSON_MODE = 1ULL << 4,
    CM_CAP_EMBEDDING = 1ULL << 12,
};

/**
 * @brief Capability bitmask for a model.
 */
typedef struct {
    cm_capability_bits_t known;     /**< This capability is known */
    cm_capability_bits_t supported; /**< Subset: supported */
} cm_capabilities_t;

/**
 * @brief Provider protocol type.
 */
typedef enum {
    CM_PROTOCOL_OPENAI_CHAT = 0,        /**< OpenAI Chat Completions API */
    CM_PROTOCOL_ANTHROPIC_MESSAGES = 1, /**< Anthropic Messages API */
    CM_PROTOCOL_GEMINI_GENERATE = 2,    /**< Google Gemini generateContent API */
} cm_protocol_t;

/**
 * @brief Endpoint configuration.
 */
typedef struct {
    uint32_t struct_size;      /**< Must equal sizeof of this struct */
    cm_str_view_t id;          /**< Unique endpoint ID */
    cm_str_view_t base_url;    /**< e.g. "https://api.openai.com/v1" */
    cm_protocol_t protocol;    /**< Provider protocol */
    cm_str_view_t api_key;     /**< API key (may be empty for local) */
    cm_str_view_t api_version; /**< Anthropic: "2023-06-01"; Gemini: "v1beta" */
    int timeout_ms;            /**< Request timeout */
    int connect_timeout_ms;    /**< Connection timeout */
    bool verify_tls;           /**< Verify TLS certificate */
} cm_endpoint_config_t;

/**
 * @brief Model configuration.
 */
typedef struct {
    uint32_t struct_size;       /**< Must equal sizeof of this struct */
    cm_str_view_t id;           /**< SDK-internal model ID */
    cm_str_view_t endpoint_id;  /**< References an endpoint */
    cm_str_view_t remote_model; /**< Actual model name at provider */
    cm_capabilities_t capabilities;
    int64_t context_window;
    int64_t max_output_tokens;
} cm_model_config_t;

/* Initializers */
void cm_endpoint_config_init(cm_endpoint_config_t* cfg);
void cm_model_config_init(cm_model_config_t* cfg);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_CONFIG_H */