/**
 * @file cm_client_internal.h
 * @brief Internal client structure shared between core modules.
 */

#ifndef CMOD_CM_CLIENT_INTERNAL_H
#define CMOD_CM_CLIENT_INTERNAL_H

#include "cmod/cm_client.h"
#include "cmod/cm_config.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_async.h"

/* Internal registry entry (deep-copied strings) */
typedef struct {
    char* id;
    char* base_url;
    cm_protocol_t protocol;
    char* api_key;
    char* api_version;
    int timeout_ms;
    int connect_timeout_ms;
    bool verify_tls;
} cm_endpoint_entry_t;

typedef struct {
    char* id;
    char* endpoint_id;
    char* remote_model;
    cm_capabilities_t capabilities;
    int64_t context_window;
    int64_t max_output_tokens;
} cm_model_entry_t;

/* Async request tracking (Phase 5 + async embed/rerank) */
enum { CM_ASYNC_KIND_CHAT = 0, CM_ASYNC_KIND_EMBED = 1, CM_ASYNC_KIND_RERANK = 2 };

typedef struct cm_async_req {
    void* easy;     /* CURL* */
    void* multi;    /* CURLM* */
    char* body;     /* request JSON */
    char* resp_buf; /* accumulated response */
    size_t resp_len;
    long status_code;
    int kind;         /* CM_ASYNC_KIND_* */
    void (*cb)(void); /* cm_async_chat_cb / cm_async_embed_cb / cm_async_rerank_cb */
    void* userdata;
    cm_error_t error;
    struct cm_async_req* next;
} cm_async_req_t;

struct cm_client {
    cm_client_config_t config;
    cm_http_client_t* http;
    bool started;

    cm_endpoint_entry_t* endpoints;
    size_t endpoint_count;
    size_t endpoint_cap;

    cm_model_entry_t* models;
    size_t model_count;
    size_t model_cap;

    void* multi;             /* CURLM* for async */
    cm_async_req_t* pending; /* linked list of in-flight async requests */
    size_t pending_count;
};

/* Lookup helpers (implemented in cm_client.c) */
const cm_endpoint_entry_t* cm_client_find_endpoint(const cm_client_t* c, cm_str_view_t id);
const cm_model_entry_t* cm_client_find_model(const cm_client_t* c, cm_str_view_t id);

/* Endpoint candidate list (failover): model's endpoint first, then other
 * same-protocol endpoints when failover is enabled (cm_client.c). */
size_t collect_endpoints(const cm_client_t* client,
                         const cm_model_entry_t* model,
                         const cm_endpoint_entry_t** out);

/* Observability helpers (implemented in cm_client.c) */
void cm_client_log(const cm_client_t* c, cm_log_level_t level, const char* fmt, ...);
void cm_client_emit_metrics(const cm_client_t* c,
                            cm_op_t op,
                            cm_str_view_t model_id,
                            const cm_endpoint_entry_t* ep,
                            int attempts,
                            int64_t start_ms,
                            int http_status,
                            cm_status_t status);
int64_t cm_now_ms(void);

#endif /* CMOD_CM_CLIENT_INTERNAL_H */
