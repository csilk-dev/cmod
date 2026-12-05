/**
 * @file cm_client_internal.h
 * @brief Internal client structure shared between core modules.
 */

#ifndef CMOD_CM_CLIENT_INTERNAL_H
#define CMOD_CM_CLIENT_INTERNAL_H

#include "cmod/cm_client.h"
#include "cmod/cm_config.h"
#include "cmod/cm_transport.h"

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
};

/* Lookup helpers (implemented in cm_client.c) */
const cm_endpoint_entry_t* cm_client_find_endpoint(const cm_client_t* c, cm_str_view_t id);
const cm_model_entry_t* cm_client_find_model(const cm_client_t* c, cm_str_view_t id);

#endif /* CMOD_CM_CLIENT_INTERNAL_H */
