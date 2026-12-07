#include "cm_client.h"
#include "cm_allocator.h"
#include "cm_error.h"
#include <string.h>
#include <stdlib.h>

/* ========================================================================
 * 内部数据结构（不对外暴露）
 * ======================================================================== */

#define CM_MAX_ENDPOINTS 64
#define CM_MAX_MODELS 256

typedef struct {
    cm_endpoint_config_t config;
    bool occupied;
} cm_endpoint_entry_t;

typedef struct {
    cm_model_config_t config;
    bool occupied;
} cm_model_entry_t;

struct cm_client {
    cm_client_config_t config;
    const cm_allocator_t *allocator;

    /* 注册表（start 前可写，start 后只读） */
    cm_endpoint_entry_t endpoints[CM_MAX_ENDPOINTS];
    size_t endpoint_count;
    cm_model_entry_t models[CM_MAX_MODELS];
    size_t model_count;

    bool started;

    /* TODO: curl easy handle 池（Phase 1 细化） */
    void *curl_pool; /* opaque 指针，后续替换为真实池实现 */
};

/* ========================================================================
 * Client 生命周期
 * ======================================================================== */

cm_client_t *cm_client_create(
    const cm_client_config_t *config,
    cm_error_t *error)
{
    if (error != NULL) {
        cm_error_init(error, config ? config->allocator.ctx : NULL);
    }

    const cm_allocator_t *allocator =
        (config != NULL && config->allocator.malloc_fn != NULL)
            ? &config->allocator
            : cm_default_allocator();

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
    if (config != NULL) {
        client->config = *config;
    } else {
        cm_client_config_init(&client->config);
    }
    client->allocator = allocator;
    client->started = false;
    client->curl_pool = NULL;

    if (error != NULL) {
        error->code = CM_OK;
    }
    return client;
}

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

    if (client->started) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client already started; endpoints are frozen");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    /* 查找重复 ID */
    for (size_t i = 0; i < client->endpoint_count; i++) {
        if (client->endpoints[i].occupied &&
            cm_str_view_eq(client->endpoints[i].config.id, config->id)) {
            if (error != NULL) {
                error->code = CM_ERR_INVALID_ARGUMENT;
                cm_error_set_message(error, "endpoint ID already exists");
            }
            return CM_ERR_INVALID_ARGUMENT;
        }
    }

    if (client->endpoint_count >= CM_MAX_ENDPOINTS) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "endpoint table full");
        }
        return CM_ERR_NO_MEMORY;
    }

    cm_endpoint_entry_t *entry = &client->endpoints[client->endpoint_count++];
    entry->occupied = true;
    entry->config = *config; /* 浅拷贝，调用方需保证字符串视图在注册期间有效 */

    if (error != NULL) {
        error->code = CM_OK;
    }
    return CM_OK;
}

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

    if (client->started) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client already started; models are frozen");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    /* 校验 endpoint_id 是否已注册 */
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

    /* 查找重复模型 ID */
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

    if (client->model_count >= CM_MAX_MODELS) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "model table full");
        }
        return CM_ERR_NO_MEMORY;
    }

    cm_model_entry_t *entry = &client->models[client->model_count++];
    entry->occupied = true;
    entry->config = *config;

    if (error != NULL) {
        error->code = CM_OK;
    }
    return CM_OK;
}

cm_status_t cm_client_start(cm_client_t *client, cm_error_t *error) {
    if (client == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "client is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    if (client->started) {
        if (error != NULL) {
            error->code = CM_OK; /* 幂等 */
        }
        return CM_OK;
    }

    /* TODO: 初始化 curl easy handle 池 */
    client->curl_pool = NULL;

    client->started = true;

    if (error != NULL) {
        error->code = CM_OK;
    }
    return CM_OK;
}

void cm_client_destroy(cm_client_t *client) {
    if (client == NULL) return;

    const cm_allocator_t *allocator = client->allocator;

    /* TODO: 销毁 curl 池，销毁端点/模型配置中拥有的内存 */

    allocator->free_fn(allocator->ctx, client);
}

/* ========================================================================
 * 核心调用：同步 Chat（桩实现，Phase 1 细化）
 * ======================================================================== */

cm_status_t cm_chat(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_chat_response_t **response,
    cm_error_t *error)
{
    (void)client;
    (void)request;
    (void)cancel_token;
    (void)response;

    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "cm_chat not yet implemented");
    }
    return CM_ERR_UNSUPPORTED;
}

/* ========================================================================
 * 核心调用：流式 Chat（桩实现，Phase 1 细化）
 * ======================================================================== */

cm_status_t cm_chat_stream(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_event_callback_fn callback,
    void *userdata,
    cm_error_t *error)
{
    (void)client;
    (void)request;
    (void)cancel_token;
    (void)callback;
    (void)userdata;

    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "cm_chat_stream not yet implemented");
    }
    return CM_ERR_UNSUPPORTED;
}

/* ========================================================================
 * 异步 API（Phase 5，桩）
 * ======================================================================== */

cm_status_t cm_chat_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error)
{
    (void)client;
    (void)request;
    (void)callback;
    (void)userdata;
    (void)out_request;

    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "cm_chat_async not yet implemented (Phase 5)");
    }
    return CM_ERR_UNSUPPORTED;
}

cm_status_t cm_request_cancel(cm_request_t *request) {
    (void)request;
    return CM_ERR_UNSUPPORTED;
}
