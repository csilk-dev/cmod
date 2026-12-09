/**
 * @file cm_client.c
 * @brief Client lifecycle, dynamic endpoint/model registries, sync chat, and streaming execution.
 */

#define _POSIX_C_SOURCE 199309L
#include "cm_client.h"
#include "cm_client_internal.h"
#include "cm_allocator.h"
#include "cm_error.h"
#include "cm_response_internal.h"
#include "cm_orchestration_internal.h"
#include "cm_adapter.h"
#include "cm_transport.h"
#include "cm_curl_pool.h"
#include "cm_credential.h"
#include "cm_stream_framer.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#define CM_SECRET_BUF_CAP 1024

/**
 * @brief Intrusive arena node holding a deep-copied, NUL-terminated configuration string.
 *
 * Nodes are never relocated once linked so @c cm_str_view_t fields in endpoint and model
 * configs remain valid for the entire lifetime of @c cm_client_t.
 */
typedef struct cm_client_str_node {
    struct cm_client_str_node *next; /**< Next string node freed in @c cm_client_destroy(). */
    char data[];                    /**< NUL-terminated copied string bytes. */
} cm_client_str_node_t;

/**
 * @brief Slot in the client's dynamically grown endpoint registry table.
 */
typedef struct {
    cm_endpoint_config_t config; /**< Deep-copied endpoint configuration. */
    bool occupied;               /**< True when this table slot holds a valid endpoint. */
} cm_endpoint_entry_t;

/**
 * @brief Slot in the client's dynamically grown model registry table.
 */
typedef struct {
    cm_model_config_t config; /**< Deep-copied model configuration. */
    bool occupied;            /**< True when this table slot holds a valid model. */
} cm_model_entry_t;

/**
 * @brief Internal representation of an opaque @c cm_client_t instance.
 */
struct cm_client {
    cm_client_config_t config;       /**< Normalized client configuration snapshot. */
    const cm_allocator_t *allocator; /**< Resolved allocator propagated to pools, adapters, and responses. */

    cm_endpoint_entry_t *endpoints;  /**< Dynamically grown endpoint table (frozen after @c started). */
    size_t endpoint_count;           /**< Number of populated slots in @c endpoints. */
    size_t endpoint_cap;             /**< Allocated capacity of @c endpoints. */
    cm_model_entry_t *models;        /**< Dynamically grown model table (frozen after @c started). */
    size_t model_count;              /**< Number of populated slots in @c models. */
    size_t model_cap;                /**< Allocated capacity of @c models. */

    cm_client_str_node_t *owned_strs; /**< Linked list of deep-copied endpoint/model strings. */

    bool started;                    /**< Registry freeze flag; true after @c cm_client_start(). */
    cm_curl_pool_t *pool;            /**< Synchronous libcurl easy-handle pool (owned). */
    cm_multi_engine_t *multi_engine; /**< Active async multi-engine (built-in poll or external bridge). */
    void *loop_ctx;                  /**< Opaque context owned by an attached external event-loop bridge. */
    void (*loop_cleanup_fn)(cm_client_t *); /**< Teardown hook invoked before freeing @c pool and @c client. */
};

/**
 * @brief Validate a custom allocator vtable or fall back to @c cm_default_allocator().
 *
 * @param a Candidate allocator pointer (may be NULL or zero-initialized).
 * @return Complete allocator vtable safe for all internal allocations.
 */
static const cm_allocator_t *client_resolve_alloc(const cm_allocator_t *a) {
    return (a != NULL && a->malloc_fn != NULL &&
            a->realloc_fn != NULL && a->free_fn != NULL)
        ? a : cm_default_allocator();
}

/**
 * @brief Ensure a dynamic registry table has room for at least one more element.
 *
 * Grows capacity geometrically (starting at 8) via @p alloc with overflow protection.
 *
 * @param alloc     Client allocator used for initial allocation or growth.
 * @param ptr       In/out pointer to the heap-allocated table buffer.
 * @param cap       In/out current element capacity of @p *ptr.
 * @param count     Current number of occupied elements.
 * @param elem_size Size of each table entry in bytes.
 * @return true if capacity suffices or grew successfully; false on overflow or OOM.
 */
static bool ensure_table_cap(const cm_allocator_t *alloc,
                             void **ptr, size_t *cap,
                             size_t count, size_t elem_size) {
    if (count < *cap) return true;
    if (*cap > SIZE_MAX / 2 / elem_size) return false;
    size_t new_cap = (*cap == 0) ? 8 : (*cap * 2);
    void *np = (*ptr == NULL)
        ? alloc->malloc_fn(alloc->ctx, new_cap * elem_size)
        : alloc->realloc_fn(alloc->ctx, *ptr, new_cap * elem_size);
    if (np == NULL) return false;
    *ptr = np;
    *cap = new_cap;
    return true;
}

/**
 * @brief Deep-copy a @c cm_str_view_t into @p c->owned_strs as a NUL-terminated string.
 *
 * @param c   Client owning the string arena.
 * @param dst Output view pointing into the stable arena node.
 * @param src Source view from caller configuration.
 * @return true on success, or false on allocation failure.
 */
static bool client_dup_view(cm_client_t *c, cm_str_view_t *dst, cm_str_view_t src) {
    if (src.data == NULL || src.len == 0) {
        *dst = (cm_str_view_t){ .data = src.data ? "" : NULL, .len = 0 };
        return true;
    }
    cm_client_str_node_t *node = c->allocator->malloc_fn(
        c->allocator->ctx, sizeof(cm_client_str_node_t) + src.len + 1);
    if (node == NULL) return false;
    memcpy(node->data, src.data, src.len);
    node->data[src.len] = '\0';
    node->next = c->owned_strs;
    c->owned_strs = node;
    *dst = (cm_str_view_t){ .data = node->data, .len = src.len };
    return true;
}

/**
 * @brief Linearly look up a registered model entry by its SDK identifier.
 *
 * @param c  Client instance (registry must be frozen if called concurrently).
 * @param id SDK model identifier to match.
 * @return Borrowed pointer to the matching entry, or NULL if not registered.
 */
static const cm_model_entry_t *find_model(cm_client_t *c, cm_str_view_t id) {
    for (size_t i = 0; i < c->model_count; i++) {
        if (c->models[i].occupied && cm_str_view_eq(c->models[i].config.id, id))
            return &c->models[i];
    }
    return NULL;
}

/**
 * @brief Linearly look up a registered endpoint entry by its identifier.
 *
 * @param c  Client instance (registry must be frozen if called concurrently).
 * @param id Endpoint identifier to match.
 * @return Borrowed pointer to the matching entry, or NULL if not registered.
 */
static const cm_endpoint_entry_t *find_endpoint(cm_client_t *c, cm_str_view_t id) {
    for (size_t i = 0; i < c->endpoint_count; i++) {
        if (c->endpoints[i].occupied && cm_str_view_eq(c->endpoints[i].config.id, id))
            return &c->endpoints[i];
    }
    return NULL;
}

/**
 * @brief Sleep for up to @p ms milliseconds while polling @p cancel_token.
 *
 * @param ms           Sleep duration in milliseconds (no-op if <= 0).
 * @param cancel_token Optional cancellation token checked every <= 50 ms.
 * @return true if the full delay elapsed, or false if cancelled.
 */
static bool msleep_cancellable(int64_t ms, cm_cancel_token_t *cancel_token) {
    if (ms <= 0) {
        return !(cancel_token && cm_cancel_token_is_cancelled(cancel_token));
    }
    int64_t end_ms = cm_monotonic_ms() + ms;
    for (;;) {
        if (cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
            return false;
        }
        int64_t rem = end_ms - cm_monotonic_ms();
        if (rem <= 0) return true;
        int64_t chunk = (cancel_token != NULL && rem > 50) ? 50 : rem;
        struct timespec ts = { .tv_sec = chunk / 1000,
                               .tv_nsec = (long)(chunk % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
}

/* ========================================================================
 * Client Lifecycle
 * ======================================================================== */

/** @brief Allocate a new @c cm_client_t instance with ABI-safe config copy and custom allocator. */
cm_client_t *cm_client_create(
    const cm_client_config_t *config,
    cm_error_t *error)
{
    const cm_allocator_t *allocator =
        client_resolve_alloc(config != NULL ? &config->allocator : NULL);

    cm_client_t *client = allocator->malloc_fn(
        allocator->ctx, sizeof(cm_client_t));
    if (client == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to allocate cm_client_t");
        }
        return NULL;
    }

    memset(client, 0, sizeof(*client));
    cm_client_config_init(&client->config);
    if (config != NULL) {
        size_t copy_sz = (config->struct_size > 0 && config->struct_size < sizeof(*config))
            ? (size_t)config->struct_size : sizeof(*config);
        memcpy(&client->config, config, copy_sz);
        client->config.struct_size = (uint32_t)sizeof(cm_client_config_t);
    }
    client->allocator = allocator;
    client->started = false;
    client->pool = NULL;

    if (error != NULL) error->code = CM_OK;
    return client;
}

/**
 * @brief Register an endpoint into the dynamic endpoint table prior to @c cm_client_start().
 *
 * Deep-copies all string views so caller config memory need not outlive registration.
 */
cm_status_t cm_client_add_endpoint(
    cm_client_t *client,
    const cm_endpoint_config_t *config,
    cm_error_t *error)
{
    if (client == NULL || config == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client or config is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    /* Reject mutations once started so runtime endpoint lookups remain lock-free */
    if (client->started) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client already started; endpoints are frozen");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    cm_endpoint_config_t copy;
    cm_endpoint_config_init(&copy);
    size_t copy_sz = (config->struct_size > 0 && config->struct_size < sizeof(*config))
        ? (size_t)config->struct_size : sizeof(*config);
    memcpy(&copy, config, copy_sz);
    copy.struct_size = (uint32_t)sizeof(cm_endpoint_config_t);

    if (copy.id.data == NULL || copy.id.len == 0 ||
        copy.base_url.data == NULL || copy.base_url.len == 0 ||
        copy.protocol == CM_PROTOCOL_UNKNOWN) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "endpoint id, base_url, or protocol is invalid");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < client->endpoint_count; i++) {
        if (client->endpoints[i].occupied &&
            cm_str_view_eq(client->endpoints[i].config.id, copy.id)) {
            if (error != NULL) {
                error->code = CM_ERR_INVALID_ARGUMENT;
                cm_error_set_message(error, "endpoint ID already exists");
            }
            return CM_ERR_INVALID_ARGUMENT;
        }
    }
    if (!ensure_table_cap(client->allocator,
                          (void **)&client->endpoints,
                          &client->endpoint_cap,
                          client->endpoint_count,
                          sizeof(cm_endpoint_entry_t))) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to grow endpoint table");
        }
        return CM_ERR_NO_MEMORY;
    }
    if (!client_dup_view(client, &copy.id, copy.id) ||
        !client_dup_view(client, &copy.base_url, copy.base_url) ||
        !client_dup_view(client, &copy.ca_bundle_path, copy.ca_bundle_path) ||
        !client_dup_view(client, &copy.proxy_url, copy.proxy_url) ||
        !client_dup_view(client, &copy.extra_headers_json, copy.extra_headers_json)) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to copy endpoint config strings");
        }
        return CM_ERR_NO_MEMORY;
    }

    cm_endpoint_entry_t *entry = &client->endpoints[client->endpoint_count++];
    entry->occupied = true;
    entry->config = copy;
    if (error != NULL) error->code = CM_OK;
    return CM_OK;
}

/**
 * @brief Register a model bound to an existing endpoint prior to @c cm_client_start().
 *
 * Enforces capability subset consistency (@c supported <= @c known), endpoint existence,
 * and unique model IDs, growing the dynamic model table as needed.
 */
cm_status_t cm_client_add_model(
    cm_client_t *client,
    const cm_model_config_t *config,
    cm_error_t *error)
{
    if (client == NULL || config == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client or config is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    /* Reject mutations once started so runtime model lookups remain lock-free */
    if (client->started) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client already started; models are frozen");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (config->id.data == NULL || config->id.len == 0 ||
        (config->capabilities.supported & ~config->capabilities.known) != 0) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "model id is empty or capabilities.supported is not a subset of known");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    bool endpoint_found = false;
    for (size_t i = 0; i < client->endpoint_count; i++) {
        if (client->endpoints[i].occupied &&
            cm_str_view_eq(client->endpoints[i].config.id, config->endpoint_id)) {
            endpoint_found = true;
            break;
        }
    }
    if (!endpoint_found) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "referenced endpoint_id not found");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < client->model_count; i++) {
        if (client->models[i].occupied &&
            cm_str_view_eq(client->models[i].config.id, config->id)) {
            if (error != NULL) {
                error->code = CM_ERR_INVALID_ARGUMENT;
                cm_error_set_message(error, "model ID already exists");
            }
            return CM_ERR_INVALID_ARGUMENT;
        }
    }
    if (!ensure_table_cap(client->allocator,
                          (void **)&client->models,
                          &client->model_cap,
                          client->model_count,
                          sizeof(cm_model_entry_t))) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to grow model table");
        }
        return CM_ERR_NO_MEMORY;
    }
    cm_model_config_t copy = *config;
    if (!client_dup_view(client, &copy.id, config->id) ||
        !client_dup_view(client, &copy.endpoint_id, config->endpoint_id) ||
        !client_dup_view(client, &copy.remote_model, config->remote_model) ||
        !client_dup_view(client, &copy.provider_options_json, config->provider_options_json)) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to copy model config strings");
        }
        return CM_ERR_NO_MEMORY;
    }

    cm_model_entry_t *entry = &client->models[client->model_count++];
    entry->occupied = true;
    entry->config = copy;
    if (error != NULL) error->code = CM_OK;
    return CM_OK;
}

/**
 * @brief Freeze endpoint/model registries, create the curl pool, and initialize built-in adapters.
 *
 * Idempotent once started. After returning CM_OK, endpoint and model tables are immutable
 * for the remainder of the client's lifetime, enabling lock-free concurrent reads.
 */
cm_status_t cm_client_start(cm_client_t *client, cm_error_t *error) {
    if (client == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (client->started) {
        if (error != NULL) error->code = CM_OK;
        return CM_OK;
    }
    client->pool = cm_curl_pool_create(client->allocator,
                                        client->config.max_idle_connections,
                                        error);
    if (client->pool == NULL) {
        return error ? error->code : CM_ERR_NO_MEMORY;
    }
    client->started = true;
    cm_adapter_init_builtin();
    if (error != NULL) error->code = CM_OK;
    return CM_OK;
}

/**
 * @brief Tear down loop bridges, curl pool, dynamic tables, and owned configuration strings.
 */
void cm_client_destroy(cm_client_t *client) {
    if (client == NULL) return;
    /* Run loop/engine cleanup first while pool and client metadata are still alive */
    if (client->loop_cleanup_fn != NULL) {
        client->loop_cleanup_fn(client);
    }
    const cm_allocator_t *allocator = client->allocator;
    if (client->pool != NULL) cm_curl_pool_destroy(client->pool);
    if (client->endpoints != NULL) allocator->free_fn(allocator->ctx, client->endpoints);
    if (client->models != NULL) allocator->free_fn(allocator->ctx, client->models);
    cm_client_str_node_t *s = client->owned_strs;
    while (s != NULL) {
        cm_client_str_node_t *next = s->next;
        allocator->free_fn(allocator->ctx, s);
        s = next;
    }
    allocator->free_fn(allocator->ctx, client);
}

/* ========================================================================
 * Common Execution Helpers: Model/Endpoint/Adapter Resolution & Credentials
 * ======================================================================== */

/**
 * @brief Internal resolution result pointing to client-owned registry slots and adapter vtable.
 */
typedef struct {
    const cm_model_entry_t *model;               /**< Resolved model table entry. */
    const cm_endpoint_entry_t *endpoint;         /**< Resolved endpoint table entry. */
    const cm_protocol_adapter_vtable_t *adapter; /**< Protocol adapter vtable for the endpoint. */
} cm_resolved_t;

/**
 * @brief Resolve @p model_id to its model entry, endpoint entry, and adapter, validating caps.
 *
 * @param client        Started client instance.
 * @param model_id      SDK model identifier.
 * @param required_caps Capabilities required by the caller's operation.
 * @param out           Output resolved pointers (valid for @p client's lifetime).
 * @param error         Optional error output populated on failure.
 * @return CM_OK on success, or CM_ERR_INVALID_ARGUMENT / CM_ERR_UNSUPPORTED / CM_ERR_INTERNAL.
 */
static cm_status_t resolve_by_model_id(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_resolved_t *out,
    cm_error_t *error)
{
    if (client == NULL || !client->started) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is NULL or not started");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (model_id.data == NULL || model_id.len == 0) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "model_id is NULL or empty");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    out->model = find_model(client, model_id);
    if (out->model == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "unknown model_id");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (!cm_capabilities_supported(&out->model->config.capabilities, required_caps)) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "model does not support required capability");
        }
        return CM_ERR_UNSUPPORTED;
    }

    out->endpoint = find_endpoint(client, out->model->config.endpoint_id);
    if (out->endpoint == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INTERNAL;
            cm_error_set_message(error, "model references missing endpoint");
        }
        return CM_ERR_INTERNAL;
    }

    out->adapter = cm_adapter_lookup(out->endpoint->config.protocol);
    if (out->adapter == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "no adapter for endpoint protocol");
        }
        return CM_ERR_UNSUPPORTED;
    }
    return CM_OK;
}

/**
 * @brief Fetch the raw credential secret for @p endpoint into @p buf, or return length 0 if unconfigured.
 *
 * @param endpoint Resolved endpoint entry.
 * @param buf      Caller stack buffer to hold the transient secret.
 * @param cap      Byte capacity of @p buf.
 * @param out_len  Output secret length in bytes.
 * @param error    Optional error output on provider failure.
 * @return CM_OK on success, or an error status from @c cm_credential_fetch().
 */
static cm_status_t fetch_credential(
    const cm_endpoint_entry_t *endpoint,
    char *buf, size_t cap, size_t *out_len,
    cm_error_t *error)
{
    if (endpoint->config.credential_provider == NULL) {
        *out_len = 0;
        return CM_OK;
    }
    return cm_credential_fetch(&endpoint->config, buf, cap, out_len, error);
}

/**
 * @brief Materialize a public @c cm_chat_response_t from a decoded internal @c cm_result_t.
 *
 * @param alloc  Allocator propagated to response object and stable string buffers.
 * @param result Decoded adapter result.
 * @param out_rc Output status code (CM_OK or CM_ERR_NO_MEMORY).
 * @return Newly allocated response owned by caller, or NULL on OOM.
 */
static cm_chat_response_t *build_chat_response(
    const cm_allocator_t *alloc,
    const cm_result_t *result,
    cm_status_t *out_rc)
{
    cm_chat_response_t *resp = cm_chat_response_create(alloc);
    if (resp == NULL) {
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    bool ok = true;
    if (result->request_id.data)
        ok = ok && cm_chat_response_set_request_id(resp,
            result->request_id.data, result->request_id.len);
    if (result->provider_metadata_json.data)
        ok = ok && cm_chat_response_set_provider_metadata(resp,
            result->provider_metadata_json.data, result->provider_metadata_json.len);
    cm_chat_response_set_finish_reason(resp, result->finish_reason);
    cm_chat_response_set_usage(resp, &result->usage);

    if (result->thinking_text.data || result->thinking_signature.data)
        ok = ok && cm_chat_response_add_thinking(resp,
            result->thinking_text.data, result->thinking_text.len,
            result->thinking_signature.data, result->thinking_signature.len);
    if (result->message_text.data)
        ok = ok && cm_chat_response_set_content(resp,
            result->message_text.data, result->message_text.len);
    if (result->refusal_text.data)
        ok = ok && cm_chat_response_add_refusal(resp,
            result->refusal_text.data, result->refusal_text.len);
    if (result->tool_call_count > 0)
        ok = ok && cm_chat_response_set_tool_calls(resp,
            result->tool_calls, result->tool_call_count);

    if (!ok) {
        cm_chat_response_destroy(resp);
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    *out_rc = CM_OK;
    return resp;
}

/* ========================================================================
 * Capability Validation & Internal Client Accessors
 * ======================================================================== */

/** @brief Validate chat request features (tools, structured JSON, media parts) against known caps. */
cm_status_t cm_client_validate_chat_caps(
    const cm_capabilities_t *caps,
    const cm_chat_request_t *request,
    cm_error_t *error)
{
    if (caps == NULL || request == NULL) return CM_OK;
    if (request->tool_count > 0 && request->tools != NULL &&
        (caps->known & CM_CAP_TOOL_CALL) != 0 &&
        (caps->supported & CM_CAP_TOOL_CALL) == 0) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "model does not support tool calling");
        }
        return CM_ERR_UNSUPPORTED;
    }
    if (request->response_format_json.data != NULL &&
        request->response_format_json.len > 0 &&
        (caps->known & (CM_CAP_JSON_MODE | CM_CAP_JSON_SCHEMA)) != 0 &&
        (caps->supported & (CM_CAP_JSON_MODE | CM_CAP_JSON_SCHEMA)) == 0) {
        if (error != NULL) {
            error->code = CM_ERR_UNSUPPORTED;
            cm_error_set_message(error, "model does not support structured JSON output");
        }
        return CM_ERR_UNSUPPORTED;
    }
    if (request->messages != NULL) {
        cm_capability_bits_t need_media = 0;
        for (size_t i = 0; i < request->message_count; i++) {
            const cm_message_t *m = &request->messages[i];
            for (size_t j = 0; j < m->part_count; j++) {
                switch (m->parts[j].type) {
                    case CM_PART_IMAGE_URL:
                    case CM_PART_IMAGE_DATA:
                        need_media |= CM_CAP_VISION;
                        break;
                    case CM_PART_AUDIO_URL:
                    case CM_PART_AUDIO_DATA:
                        need_media |= CM_CAP_AUDIO_INPUT;
                        break;
                    case CM_PART_VIDEO_URL:
                    case CM_PART_VIDEO_FRAME:
                        need_media |= CM_CAP_VIDEO_INPUT;
                        break;
                    case CM_PART_FILE_URL:
                    case CM_PART_FILE_DATA:
                        need_media |= CM_CAP_FILE_INPUT;
                        break;
                    default:
                        break;
                }
            }
        }
        static const struct {
            cm_capability_bits_t bit;
            const char *msg;
        } media_checks[] = {
            { CM_CAP_VISION, "model does not support vision input" },
            { CM_CAP_AUDIO_INPUT, "model does not support audio input" },
            { CM_CAP_VIDEO_INPUT, "model does not support video input" },
            { CM_CAP_FILE_INPUT, "model does not support file input" },
        };
        for (size_t k = 0; k < sizeof(media_checks) / sizeof(media_checks[0]); k++) {
            cm_capability_bits_t bit = media_checks[k].bit;
            if ((need_media & bit) != 0 &&
                (caps->known & bit) != 0 &&
                (caps->supported & bit) == 0) {
                if (error != NULL) {
                    error->code = CM_ERR_UNSUPPORTED;
                    cm_error_set_message(error, media_checks[k].msg);
                }
                return CM_ERR_UNSUPPORTED;
            }
        }
    }
    return CM_OK;
}

/** @brief Internal bridge resolving @p model_id into public config pointers for async/embedding callers. */
cm_status_t cm_client_resolve_target(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_resolved_target_t *out,
    cm_error_t *error)
{
    cm_resolved_t r;
    cm_status_t rc = resolve_by_model_id(client, model_id, required_caps, &r, error);
    if (rc != CM_OK) return rc;
    out->model = &r.model->config;
    out->endpoint = &r.endpoint->config;
    out->adapter = r.adapter;
    return CM_OK;
}

/** @brief Return true if @p client is non-NULL and started. */
bool cm_client_is_started(const cm_client_t *client) {
    return client != NULL && client->started;
}

/** @brief Return the client's allocator, or @c cm_default_allocator() when @p client is NULL. */
const cm_allocator_t *cm_client_allocator(const cm_client_t *client) {
    return client ? client->allocator : cm_default_allocator();
}

/** @brief Return the synchronous curl easy-handle pool owned by @p client. */
cm_curl_pool_t *cm_client_pool(const cm_client_t *client) {
    return client ? client->pool : NULL;
}

/** @brief Return the configured max non-streaming HTTP response size in bytes (0 = default). */
size_t cm_client_max_response_bytes(const cm_client_t *client) {
    return client ? client->config.max_response_bytes : 0;
}

/** @brief Construct the effective retry policy for @p client, applying defaults to zero fields. */
cm_retry_policy_t cm_client_retry_policy(const cm_client_t *client) {
    cm_retry_policy_t p = {
        .base_delay_ms = 500,
        .max_delay_ms = 30000,
        .max_attempts = 3,
        .total_budget_ms = 60000,
    };
    if (client == NULL) return p;
    if (client->config.retry_max_attempts > 0) p.max_attempts = client->config.retry_max_attempts;
    if (client->config.retry_base_delay_ms > 0) p.base_delay_ms = client->config.retry_base_delay_ms;
    if (client->config.retry_max_delay_ms > 0) p.max_delay_ms = client->config.retry_max_delay_ms;
    if (client->config.retry_total_budget_ms > 0) p.total_budget_ms = client->config.retry_total_budget_ms;
    return p;
}

/** @brief Public/internal wrapper fetching an endpoint's raw credential into @p buf. */
cm_status_t cm_client_fetch_credential(
    const cm_endpoint_config_t *endpoint,
    char *buf, size_t cap, size_t *out_len,
    cm_error_t *error)
{
    if (endpoint == NULL || endpoint->credential_provider == NULL) {
        *out_len = 0;
        return CM_OK;
    }
    return cm_credential_fetch(endpoint, buf, cap, out_len, error);
}

/**
 * @brief Loop teardown callback used when @c cm_client_t owns the built-in poll engine.
 *
 * @param client Client instance being destroyed.
 */
static void builtin_poll_cleanup(cm_client_t *client) {
    if (client && client->multi_engine) {
        cm_multi_engine_destroy(client->multi_engine);
        client->multi_engine = NULL;
    }
}

/** @brief Return the attached loop engine, or lazily create the built-in @c curl_multi_poll engine. */
cm_multi_engine_t *cm_client_get_or_create_poll_engine(cm_client_t *client, cm_error_t *error) {
    if (!client || !client->started) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is NULL or not started");
        }
        return NULL;
    }
    /* Return an already-attached external loop bridge (e.g. libuv) or cached poll engine */
    if (client->multi_engine != NULL) {
        return client->multi_engine;
    }
    cm_multi_engine_t *eng = cm_multi_engine_create_builtin(client->pool, client->allocator, error);
    if (!eng) return NULL;
    client->multi_engine = eng;
    client->loop_cleanup_fn = builtin_poll_cleanup;
    return eng;
}

/** @brief Drive the built-in non-libuv async engine via @c curl_multi_poll; rejects external loops. */
cm_status_t cm_client_poll(
    cm_client_t *client,
    int timeout_ms,
    int *out_active,
    cm_error_t *error)
{
    if (out_active) *out_active = 0;
    cm_multi_engine_t *eng = cm_client_get_or_create_poll_engine(client, error);
    if (!eng) {
        return error && error->code != CM_OK ? error->code : CM_ERR_INVALID_ARGUMENT;
    }
    /* Prevent mixing manual polling with an attached external event-loop driver (e.g. libuv) */
    if (!cm_multi_engine_is_builtin(eng)) {
        if (error) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "cannot call cm_client_poll while external event loop is attached");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    return cm_multi_engine_poll(eng, timeout_ms, out_active, error);
}

/** @brief Return the currently attached multi-engine without creating one. */
cm_multi_engine_t *cm_client_get_multi_engine(const cm_client_t *client) {
    return client ? client->multi_engine : NULL;
}

/** @brief Return the opaque loop-bridge context attached to @p client. */
void *cm_client_get_loop_ctx(const cm_client_t *client) {
    return client ? client->loop_ctx : NULL;
}

/** @brief Bind an external event-loop engine, loop context, and destroy hook to @p client. */
void cm_client_set_loop_bridge(
    cm_client_t *client,
    cm_multi_engine_t *engine,
    void *loop_ctx,
    void (*cleanup_fn)(cm_client_t *))
{
    if (!client) return;
    client->multi_engine = engine;
    client->loop_ctx = loop_ctx;
    client->loop_cleanup_fn = cleanup_fn;
}

/** @brief Build a caller-owned @c cm_chat_response_t from a decoded @c cm_result_t. */
cm_chat_response_t *cm_chat_response_from_result(
    const cm_allocator_t *alloc,
    const cm_result_t *result,
    cm_status_t *out_rc)
{
    return build_chat_response(alloc, result, out_rc);
}

/* ========================================================================
 * Synchronous Execution & Retry Pipeline
 * ======================================================================== */

/** @brief Execute a synchronous non-streaming operation with retries, budget cap, and secret scrubbing. */
cm_status_t cm_client_exec_sync(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_operation_t *op,
    cm_cancel_token_t *cancel_token,
    cm_result_t *out_result,
    cm_error_t *error)
{
    if (op == NULL || out_result == NULL) {
        if (error) error->code = CM_ERR_INVALID_ARGUMENT;
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_resolved_t r;
    cm_status_t rc = resolve_by_model_id(client, model_id, required_caps, &r, error);
    if (rc != CM_OK) return rc;

    if (cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        if (error != NULL) {
            error->code = CM_ERR_CANCELLED;
            cm_error_set_message(error, "cancelled before send");
        }
        return CM_ERR_CANCELLED;
    }

    char secret[CM_SECRET_BUF_CAP];
    size_t secret_len = 0;
    rc = fetch_credential(r.endpoint, secret, sizeof(secret), &secret_len, error);
    if (rc != CM_OK) goto cleanup_secret;

    {
        cm_credential_t cred = { .raw_secret = secret, .raw_secret_len = secret_len };
        op->cancel_token = cancel_token;
        op->base_url = r.endpoint->config.base_url;
        op->remote_model = r.model->config.remote_model;
        op->model_max_output_tokens = r.model->config.max_output_tokens;
        op->model_provider_options_json = r.model->config.provider_options_json;
        /* Propagate client allocator so adapter JSON encoding/decoding (yyjson_alc) uses it */
        op->allocator = client->allocator;

        const cm_retry_policy_t policy = cm_client_retry_policy(client);
        const int64_t start_ms = cm_monotonic_ms();
        for (int attempt = 0; attempt < policy.max_attempts; attempt++) {
            cm_http_request_t http_req;
            rc = r.adapter->encode_request(NULL, op, &cred, &http_req, error);
            if (rc != CM_OK) {
                r.adapter->free_http_request(NULL, &http_req);
                goto cleanup_secret;
            }

            cm_transport_result_t tres;
            rc = cm_transport_perform(client->pool, &http_req,
                                      &r.endpoint->config, cancel_token,
                                      client->config.max_response_bytes,
                                      &tres, error);
            r.adapter->free_http_request(NULL, &http_req);

            bool decoded_err = false;
            if (rc != CM_OK && tres.http_status >= 300 && r.adapter->decode_error != NULL) {
                cm_error_t tmp_err;
                cm_error_t *target_err = error;
                if (target_err == NULL) {
                    cm_error_init(&tmp_err, client->allocator);
                    target_err = &tmp_err;
                }
                cm_status_t dec_rc = r.adapter->decode_error(NULL, &tres.resp, target_err);
                if (dec_rc != CM_OK) rc = dec_rc;
                if (error == NULL) {
                    cm_error_cleanup(&tmp_err);
                }
                decoded_err = true;
            }

            bool retryable = cm_should_retry(rc, tres.http_status,
                                             tres.request_sent, false);
            int64_t delay = 0;
            bool within_budget = false;
            if (rc != CM_OK && retryable && attempt + 1 < policy.max_attempts) {
                delay = cm_retry_compute_delay_ms(attempt, tres.retry_after_ms, &policy);
                int64_t elapsed = cm_monotonic_ms() - start_ms;
                /* Stop retrying if sleeping for delay would exceed retry_total_budget_ms */
                within_budget = (elapsed + delay <= policy.total_budget_ms);
            }
            if (rc == CM_OK || !retryable || attempt + 1 >= policy.max_attempts || !within_budget) {
                /* Scrub credential buffer immediately once no further encode attempts will run */
                cm_secure_zero(secret, sizeof(secret));

                if (rc == CM_OK) {
                    memset(out_result, 0, sizeof(*out_result));
                    rc = r.adapter->decode_response(NULL, &tres.resp, out_result,
                                                    client->allocator, error);
                } else if (!decoded_err && tres.http_status >= 300 && r.adapter->decode_error != NULL) {
                    r.adapter->decode_error(NULL, &tres.resp, error);
                }
                if (error != NULL && tres.retry_after_ms > 0) {
                    error->retry_after_ms = tres.retry_after_ms;
                }
                if (error != NULL) error->retryable = retryable;
                cm_transport_result_free(&tres);
                return rc;
            }

            cm_transport_result_free(&tres);
            if (error != NULL) cm_error_reset(error);
            if (!msleep_cancellable(delay, cancel_token)) {
                if (error != NULL) {
                    error->code = CM_ERR_CANCELLED;
                    cm_error_set_message(error, "cancelled during retry backoff");
                }
                rc = CM_ERR_CANCELLED;
                goto cleanup_secret;
            }
        }
    }

cleanup_secret:
    cm_secure_zero(secret, sizeof(secret));
    return rc;
}

/** @brief Execute a synchronous non-streaming chat completion request. */
cm_status_t cm_chat(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_chat_response_t **response,
    cm_error_t *error)
{
    if (response != NULL) *response = NULL;
    if (request == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "request is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_resolved_t r_chk;
    cm_status_t cap_rc = resolve_by_model_id(client, request->model_id, CM_CAP_CHAT, &r_chk, error);
    if (cap_rc != CM_OK) return cap_rc;
    cap_rc = cm_client_validate_chat_caps(&r_chk.model->config.capabilities, request, error);
    if (cap_rc != CM_OK) return cap_rc;

    cm_operation_t op = {
        .op_type = CM_OP_CHAT,
        .chat_request = request,
        .stream = false,
    };
    cm_result_t result = {0};
    cm_status_t rc = cm_client_exec_sync(client, request->model_id, CM_CAP_CHAT,
                                         &op, cancel_token, &result, error);
    if (rc == CM_OK && response != NULL) {
        *response = build_chat_response(client->allocator, &result, &rc);
        if (rc != CM_OK && error != NULL) {
            error->code = rc;
            cm_error_set_message(error, "failed to allocate chat response");
        }
    }
    cm_result_free(&result);
    return rc;
}

/* ========================================================================
 * Synchronous Streaming Chat (SSE / NDJSON)
 * ======================================================================== */

/**
 * @brief Wrapper tracking stream user callback stop requests and payload emission.
 */
typedef struct {
    cm_event_callback_fn user_cb; /**< Caller-supplied stream event callback. */
    void *user_data;              /**< Caller context forwarded to @c user_cb. */
    bool stop;                    /**< Sticky flag set when @c user_cb returns @c CM_STREAM_STOP. */
    bool emitted_payload;         /**< True once any non-START event is emitted; locks out retries. */
} stream_emit_wrap_t;

/**
 * @brief Trampoline between adapter stream decoding and the user callback.
 *
 * Records @c emitted_payload for pre-emit retry safety and latches @c CM_STREAM_STOP.
 *
 * @param ev  Normalized stream event (or synthetic @c CM_EVENT_START).
 * @param ctx Pointer to @c stream_emit_wrap_t.
 * @return @c CM_STREAM_CONTINUE or @c CM_STREAM_STOP.
 */
static cm_stream_action_t emit_trampoline(const cm_event_t *ev, void *ctx) {
    stream_emit_wrap_t *w = (stream_emit_wrap_t *)ctx;
    if (w->stop) return CM_STREAM_STOP;
    if (ev != NULL && ev->type != CM_EVENT_START) {
        w->emitted_payload = true;
    }
    cm_stream_action_t a = w->user_cb ? w->user_cb(ev, w->user_data)
                                      : CM_STREAM_CONTINUE;
    if (a == CM_STREAM_STOP) w->stop = true;
    return a;
}

/**
 * @brief Bridge context linking @c cm_stream_framer_t output to an adapter's stream decoder.
 */
typedef struct {
    const cm_protocol_adapter_vtable_t *adapter; /**< Protocol adapter decoding SSE/NDJSON frames. */
    void *stream_state;                          /**< Per-attempt adapter stream decoder state. */
    stream_emit_wrap_t *wrap;                    /**< Callback wrapper tracking stop/emit state. */
    cm_error_t *error;                           /**< Caller error output pointer. */
    cm_status_t rc;                              /**< First non-OK decode status observed during framing. */
} framer_to_adapter_ctx_t;

/**
 * @brief Framer callback passing each parsed SSE/NDJSON frame to @c adapter->decode_stream_event.
 *
 * @param ev Parsed SSE/NDJSON frame.
 * @param ud Pointer to @c framer_to_adapter_ctx_t.
 * @return CM_OK, CM_ERR_CANCELLED if stopped by callback, or an adapter decode status.
 */
static cm_status_t framer_to_adapter_cb(const cm_sse_event_t *ev, void *ud) {
    framer_to_adapter_ctx_t *c = (framer_to_adapter_ctx_t *)ud;
    if (c->wrap->stop) return CM_ERR_CANCELLED;
    cm_status_t rc = c->adapter->decode_stream_event(
        NULL, c->stream_state, ev, emit_trampoline, c->wrap, c->error);
    if (rc != CM_OK) c->rc = rc;
    return rc;
}

/**
 * @brief Execute a synchronous streaming chat request with pre-emit retry support.
 */
cm_status_t cm_chat_stream(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_event_callback_fn callback,
    void *userdata,
    cm_error_t *error)
{
    if (request == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "request is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_resolved_t r;
    cm_status_t rc = resolve_by_model_id(client, request->model_id,
                                         CM_CAP_CHAT | CM_CAP_STREAM, &r, error);
    if (rc != CM_OK) return rc;
    rc = cm_client_validate_chat_caps(&r.model->config.capabilities, request, error);
    if (rc != CM_OK) return rc;

    if (callback == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "callback is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    if (cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
        if (error != NULL) {
            error->code = CM_ERR_CANCELLED;
            cm_error_set_message(error, "cancelled before stream start");
        }
        return CM_ERR_CANCELLED;
    }

    char secret[CM_SECRET_BUF_CAP];
    size_t secret_len = 0;
    rc = fetch_credential(r.endpoint, secret, sizeof(secret), &secret_len, error);
    if (rc != CM_OK) goto cleanup_secret;

    {
        cm_credential_t cred = { .raw_secret = secret, .raw_secret_len = secret_len };
        cm_operation_t op = {
            .op_type = CM_OP_CHAT,
            .chat_request = request,
            .cancel_token = cancel_token,
            .base_url = r.endpoint->config.base_url,
            .remote_model = r.model->config.remote_model,
            .model_max_output_tokens = r.model->config.max_output_tokens,
            .model_provider_options_json = r.model->config.provider_options_json,
            .stream = true,
            .allocator = client->allocator,
        };

        /* Emit synthetic START event once before the first attempt */
        {
            stream_emit_wrap_t wrap0 = { .user_cb = callback, .user_data = userdata, .stop = false };
            cm_event_t ev = {0};
            ev.type = CM_EVENT_START;
            if (emit_trampoline(&ev, &wrap0) == CM_STREAM_STOP) {
                cm_secure_zero(secret, sizeof(secret));
                if (error != NULL) {
                    error->code = CM_ERR_CANCELLED;
                    cm_error_set_message(error, "stopped at START event");
                }
                return CM_ERR_CANCELLED;
            }
        }

        const cm_retry_policy_t policy = cm_client_retry_policy(client);
        const int64_t start_ms = cm_monotonic_ms();

        for (int attempt = 0; attempt < policy.max_attempts; attempt++) {
            cm_http_request_t http_req;
            rc = r.adapter->encode_request(NULL, &op, &cred, &http_req, error);
            if (rc != CM_OK) {
                r.adapter->free_http_request(NULL, &http_req);
                cm_secure_zero(secret, sizeof(secret));
                return rc;
            }

            cm_stream_framer_config_t fc;
            cm_stream_framer_config_init(&fc);
            fc.framing = r.adapter->stream_framing;
            fc.allocator = client->allocator;
            cm_stream_framer_t *framer = cm_stream_framer_create(&fc, error);
            if (framer == NULL) {
                r.adapter->free_http_request(NULL, &http_req);
                cm_secure_zero(secret, sizeof(secret));
                return error ? error->code : CM_ERR_NO_MEMORY;
            }

            void *stream_state = NULL;
            rc = r.adapter->stream_state_create(NULL, client->allocator,
                                                &stream_state, error);
            if (rc != CM_OK) {
                cm_stream_framer_destroy(framer);
                r.adapter->free_http_request(NULL, &http_req);
                cm_secure_zero(secret, sizeof(secret));
                return rc;
            }

            stream_emit_wrap_t wrap = {
                .user_cb = callback, .user_data = userdata,
                .stop = false, .emitted_payload = false
            };
            framer_to_adapter_ctx_t actx = {
                .adapter = r.adapter, .stream_state = stream_state,
                .wrap = &wrap, .error = error, .rc = CM_OK,
            };

            long http_status = 0;
            bool sent = false;
            cm_transport_result_t err_resp = {0};
            rc = cm_transport_perform_stream(client->pool, &http_req,
                                             &r.endpoint->config, cancel_token,
                                             0, framer, framer_to_adapter_cb, &actx,
                                             &http_status, &sent, &err_resp, error);

            bool decoded_err = false;
            if (rc != CM_OK && !wrap.emitted_payload && !wrap.stop &&
                http_status >= 300 && r.adapter->decode_error != NULL) {
                cm_error_t tmp_err;
                cm_error_t *target_err = error;
                if (target_err == NULL) {
                    cm_error_init(&tmp_err, client->allocator);
                    target_err = &tmp_err;
                }
                cm_status_t dec_rc = r.adapter->decode_error(NULL, &err_resp.resp, target_err);
                if (dec_rc != CM_OK) rc = dec_rc;
                if (error == NULL) {
                    cm_error_cleanup(&tmp_err);
                }
                decoded_err = true;
            }

            bool retryable = cm_should_retry(rc, http_status, sent, wrap.emitted_payload);
            int64_t delay = 0;
            bool within_budget = false;
            if (rc != CM_OK && !wrap.emitted_payload && !wrap.stop &&
                retryable && attempt + 1 < policy.max_attempts) {
                delay = cm_retry_compute_delay_ms(attempt, err_resp.retry_after_ms, &policy);
                int64_t elapsed = cm_monotonic_ms() - start_ms;
                within_budget = (elapsed + delay <= policy.total_budget_ms);
            }

            /* Pre-emit stream retry: safe only if no payload event was emitted and budget remains */
            if (rc != CM_OK && !wrap.emitted_payload && !wrap.stop &&
                retryable && attempt + 1 < policy.max_attempts && within_budget) {
                cm_transport_result_free(&err_resp);
                r.adapter->stream_state_destroy(NULL, stream_state);
                cm_stream_framer_destroy(framer);
                r.adapter->free_http_request(NULL, &http_req);
                if (error != NULL) cm_error_reset(error);
                if (!msleep_cancellable(delay, cancel_token)) {
                    cm_secure_zero(secret, sizeof(secret));
                    if (error != NULL) {
                        error->code = CM_ERR_CANCELLED;
                        cm_error_set_message(error, "cancelled during stream retry backoff");
                    }
                    return CM_ERR_CANCELLED;
                }
                continue;
            }

            /* Final attempt reached or streaming output began: scrub credential stack buffer */
            cm_secure_zero(secret, sizeof(secret));

            if (rc == CM_OK && !wrap.stop) {
                rc = r.adapter->stream_state_finish(NULL, stream_state,
                                                    emit_trampoline, &wrap, error);
            } else if (!decoded_err && http_status >= 300 && r.adapter->decode_error != NULL) {
                r.adapter->decode_error(NULL, &err_resp.resp, error);
            }
            if (http_status >= 300 && error != NULL && err_resp.retry_after_ms > 0) {
                error->retry_after_ms = err_resp.retry_after_ms;
            }
            if (error != NULL) error->retryable = retryable;
            cm_transport_result_free(&err_resp);

            r.adapter->stream_state_destroy(NULL, stream_state);
            cm_stream_framer_destroy(framer);
            r.adapter->free_http_request(NULL, &http_req);

            if (rc == CM_OK && wrap.stop) {
                rc = CM_ERR_CANCELLED;
            } else if (actx.rc != CM_OK && !wrap.stop &&
                       !(cancel_token && cm_cancel_token_is_cancelled(cancel_token))) {
                rc = actx.rc;
            } else if (wrap.stop && rc != CM_ERR_CANCELLED &&
                       !(cancel_token && cm_cancel_token_is_cancelled(cancel_token))) {
                rc = CM_ERR_CANCELLED;
            }
            if (rc == CM_ERR_CANCELLED && error != NULL && error->code == CM_OK) {
                error->code = CM_ERR_CANCELLED;
                cm_error_set_message(error, wrap.stop ? "stream stopped by callback" : "cancelled");
            }
            return rc;
        }
        cm_secure_zero(secret, sizeof(secret));
        return rc;
    }

cleanup_secret:
    cm_secure_zero(secret, sizeof(secret));
    return rc;
}

/* Async APIs (cm_chat_async / cm_chat_stream_async / cm_embeddings_async /
 * cm_rerank_async / cm_request_cancel / cm_request_destroy) are implemented
 * in src/core/cm_async.c */
