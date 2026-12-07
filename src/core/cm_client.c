#define _POSIX_C_SOURCE 199309L
#include "cm_client.h"
#include "cm_allocator.h"
#include "cm_error.h"
#include "cm_response_internal.h"
#include "cm_orchestration_internal.h"
#include "cm_adapter.h"
#include "cm_transport.h"
#include "cm_curl_pool.h"
#include "cm_credential.h"
#include "cm_sse_parser.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

/* ========================================================================
 * 内部数据结构（不对外暴露）
 * ======================================================================== */

#define CM_MAX_ENDPOINTS 64
#define CM_MAX_MODELS 256
#define CM_SECRET_BUF_CAP 1024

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

    cm_endpoint_entry_t endpoints[CM_MAX_ENDPOINTS];
    size_t endpoint_count;
    cm_model_entry_t models[CM_MAX_MODELS];
    size_t model_count;

    bool started;
    cm_curl_pool_t *pool;
};

/* ========================================================================
 * 查找辅助
 * ======================================================================== */

static const cm_model_entry_t *find_model(cm_client_t *c, cm_str_view_t id) {
    for (size_t i = 0; i < c->model_count; i++) {
        if (c->models[i].occupied && cm_str_view_eq(c->models[i].config.id, id))
            return &c->models[i];
    }
    return NULL;
}

static const cm_endpoint_entry_t *find_endpoint(cm_client_t *c, cm_str_view_t id) {
    for (size_t i = 0; i < c->endpoint_count; i++) {
        if (c->endpoints[i].occupied && cm_str_view_eq(c->endpoints[i].config.id, id))
            return &c->endpoints[i];
    }
    return NULL;
}

static void msleep(int64_t ms) {
    struct timespec ts = { .tv_sec = ms / 1000,
                           .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ========================================================================
 * Client 生命周期
 * ======================================================================== */

cm_client_t *cm_client_create(
    const cm_client_config_t *config,
    cm_error_t *error)
{
    const cm_allocator_t *allocator =
        (config != NULL && config->allocator.malloc_fn != NULL)
            ? &config->allocator
            : cm_default_allocator();

    if (error != NULL) {
        cm_error_init(error, NULL);
    }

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
    client->pool = NULL;

    if (error != NULL) error->code = CM_OK;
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
    entry->config = *config;
    if (error != NULL) error->code = CM_OK;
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
    if (error != NULL) error->code = CM_OK;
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

void cm_client_destroy(cm_client_t *client) {
    if (client == NULL) return;
    const cm_allocator_t *allocator = client->allocator;
    if (client->pool != NULL) cm_curl_pool_destroy(client->pool);
    allocator->free_fn(allocator->ctx, client);
}

/* ========================================================================
 * 公共执行路径：模型/端点/适配器解析 + 凭证获取与擦除
 * ======================================================================== */

typedef struct {
    const cm_model_entry_t *model;
    const cm_endpoint_entry_t *endpoint;
    const cm_protocol_adapter_vtable_t *adapter;
} cm_resolved_t;

static cm_status_t resolve_request(
    cm_client_t *client,
    const cm_chat_request_t *request,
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
    if (request == NULL || request->model_id.data == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "request or model_id is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    out->model = find_model(client, request->model_id);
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

/* 获取凭证到临时缓冲；返回后由调用方 memset_explicit 擦除 */
static cm_status_t fetch_credential(
    const cm_endpoint_entry_t *endpoint,
    char *buf, size_t cap, size_t *out_len,
    cm_error_t *error)
{
    if (endpoint->config.credential_provider == NULL) {
        /* 允许无凭证的本地服务（如 Ollama） */
        *out_len = 0;
        return CM_OK;
    }
    return cm_credential_fetch(&endpoint->config, buf, cap, out_len, error);
}

/* ========================================================================
 * 同步 Chat（带保守重试）
 * ======================================================================== */

cm_status_t cm_chat(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_chat_response_t **response,
    cm_error_t *error)
{
    if (response != NULL) *response = NULL;

    cm_resolved_t r;
    cm_status_t rc = resolve_request(client, request, CM_CAP_CHAT, &r, error);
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
        cm_operation_t op = {
            .chat_request = request,
            .cancel_token = cancel_token,
            .base_url = r.endpoint->config.base_url,
            .remote_model = r.model->config.remote_model,
            .stream = false,
        };

        const int max_attempts = 3;
        for (int attempt = 0; attempt < max_attempts; attempt++) {
            cm_http_request_t http_req;
            rc = r.adapter->encode_request(NULL, &op, &cred, &http_req, error);
            if (rc != CM_OK) goto cleanup_secret;

            cm_transport_result_t tres;
            rc = cm_transport_perform(client->pool, &http_req,
                                      &r.endpoint->config, cancel_token,
                                      client->config.max_response_bytes,
                                      &tres, error);

            /* 凭证已注入 Header，立即擦除临时密钥缓冲 */
            memset_explicit(secret, sizeof(secret), sizeof(secret));
            /* 释放编码产物（url/body/headers） */
            extern void cm_openai_http_request_free(cm_http_request_t *);
            cm_openai_http_request_free(&http_req);

            bool retryable = cm_should_retry(rc, tres.http_status,
                                             tres.request_sent, false);
            if (rc == CM_OK || !retryable || attempt == max_attempts - 1) {
                if (rc == CM_OK) {
                    cm_result_t result;
                    rc = r.adapter->decode_response(NULL, &tres.resp, &result, error);
                    if (rc == CM_OK && response != NULL) {
                        cm_chat_response_t *resp =
                            cm_chat_response_create(client->allocator);
                        if (resp != NULL) {
                            if (result.request_id.data)
                                cm_chat_response_set_request_id(resp,
                                    result.request_id.data, result.request_id.len);
                            cm_chat_response_set_finish_reason(resp, result.finish_reason);
                            cm_chat_response_set_usage(resp, &result.usage);
                            if (result.message_text.data)
                                cm_chat_response_set_content(resp,
                                    result.message_text.data, result.message_text.len);
                            if (result.tool_call_count > 0)
                                cm_chat_response_set_tool_calls(resp,
                                    result.tool_calls, result.tool_call_count);
                            *response = resp;
                        } else {
                            rc = CM_ERR_NO_MEMORY;
                        }
                    }
                    cm_result_free(&result);
                }
                cm_transport_result_free(&tres);
                return rc;
            }

            /* 可重试：退避后继续 */
            int64_t delay = cm_retry_compute_delay_ms(
                attempt, error ? error->retry_after_ms : 0, NULL);
            cm_transport_result_free(&tres);
            if (cancel_token && cm_cancel_token_is_cancelled(cancel_token)) {
                if (error != NULL) {
                    error->code = CM_ERR_CANCELLED;
                    cm_error_set_message(error, "cancelled during retry backoff");
                }
                return CM_ERR_CANCELLED;
            }
            msleep(delay);
        }
    }

cleanup_secret:
    memset_explicit(secret, sizeof(secret), sizeof(secret));
    return rc;
}

/* ========================================================================
 * 流式 Chat（SSE）
 * ======================================================================== */

typedef struct {
    cm_event_callback_fn user_cb;
    void *user_data;
    bool stop;
} stream_emit_wrap_t;

static cm_stream_action_t emit_trampoline(const cm_event_t *ev, void *ctx) {
    stream_emit_wrap_t *w = (stream_emit_wrap_t *)ctx;
    if (w->stop) return CM_STREAM_STOP;
    cm_stream_action_t a = w->user_cb ? w->user_cb(ev, w->user_data)
                                      : CM_STREAM_CONTINUE;
    if (a == CM_STREAM_STOP) w->stop = true;
    return a;
}

/* SSE parser 回调 -> adapter decode_stream_event */
typedef struct {
    const cm_protocol_adapter_vtable_t *adapter;
    void *stream_state;
    stream_emit_wrap_t *wrap;
    cm_error_t *error;
    cm_status_t rc;
} sse_to_adapter_ctx_t;

static cm_status_t sse_to_adapter_cb(const cm_sse_event_t *sse, void *ud) {
    sse_to_adapter_ctx_t *c = (sse_to_adapter_ctx_t *)ud;
    if (c->wrap->stop) return CM_ERR_CANCELLED;
    cm_status_t rc = c->adapter->decode_stream_event(
        NULL, c->stream_state, sse, emit_trampoline, c->wrap, c->error);
    if (rc != CM_OK) c->rc = rc;
    return rc;
}

cm_status_t cm_chat_stream(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_event_callback_fn callback,
    void *userdata,
    cm_error_t *error)
{
    cm_resolved_t r;
    cm_status_t rc = resolve_request(client, request,
                                     CM_CAP_CHAT | CM_CAP_STREAM, &r, error);
    if (rc != CM_OK) return rc;

    if (callback == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "callback is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    char secret[CM_SECRET_BUF_CAP];
    size_t secret_len = 0;
    rc = fetch_credential(r.endpoint, secret, sizeof(secret), &secret_len, error);
    if (rc != CM_OK) goto cleanup_secret;

    {
        cm_credential_t cred = { .raw_secret = secret, .raw_secret_len = secret_len };
        cm_operation_t op = {
            .chat_request = request,
            .cancel_token = cancel_token,
            .base_url = r.endpoint->config.base_url,
            .remote_model = r.model->config.remote_model,
            .stream = true,
        };

        cm_http_request_t http_req;
        rc = r.adapter->encode_request(NULL, &op, &cred, &http_req, error);
        memset_explicit(secret, sizeof(secret), sizeof(secret));
        if (rc != CM_OK) {
            extern void cm_openai_http_request_free(cm_http_request_t *);
            cm_openai_http_request_free(&http_req);
            return rc;
        }

        /* 发射 START 事件（在传输前，便于上层初始化） */
        {
            stream_emit_wrap_t wrap0 = { .user_cb = callback, .user_data = userdata, .stop = false };
            cm_event_t ev = {0};
            ev.type = CM_EVENT_START;
            if (emit_trampoline(&ev, &wrap0) == CM_STREAM_STOP) {
                extern void cm_openai_http_request_free(cm_http_request_t *);
                cm_openai_http_request_free(&http_req);
                if (error != NULL) {
                    error->code = CM_ERR_CANCELLED;
                    cm_error_set_message(error, "stopped at START event");
                }
                return CM_ERR_CANCELLED;
            }
        }

        cm_sse_parser_config_t pc;
        cm_sse_parser_config_init(&pc);
        pc.allocator = client->allocator;
        cm_sse_parser_t *parser = cm_sse_parser_create(&pc, error);
        if (parser == NULL) {
            extern void cm_openai_http_request_free(cm_http_request_t *);
            cm_openai_http_request_free(&http_req);
            return error ? error->code : CM_ERR_NO_MEMORY;
        }

        void *stream_state = NULL;
        rc = r.adapter->stream_state_create(NULL, client->allocator,
                                            &stream_state, error);
        if (rc != CM_OK) {
            cm_sse_parser_destroy(parser);
            extern void cm_openai_http_request_free(cm_http_request_t *);
            cm_openai_http_request_free(&http_req);
            return rc;
        }

        stream_emit_wrap_t wrap = { .user_cb = callback, .user_data = userdata, .stop = false };
        sse_to_adapter_ctx_t actx = {
            .adapter = r.adapter, .stream_state = stream_state,
            .wrap = &wrap, .error = error, .rc = CM_OK,
        };

        long http_status = 0;
        bool sent = false;
        rc = cm_transport_perform_stream(client->pool, &http_req,
                                         &r.endpoint->config, cancel_token,
                                         0, parser, sse_to_adapter_cb, &actx,
                                         &http_status, &sent, error);

        if (rc == CM_OK && !wrap.stop) {
            /* 流 EOF 冲刷 */
            rc = r.adapter->stream_state_finish(NULL, stream_state,
                                                emit_trampoline, &wrap, error);
        }

        r.adapter->stream_state_destroy(NULL, stream_state);
        cm_sse_parser_destroy(parser);
        extern void cm_openai_http_request_free(cm_http_request_t *);
        cm_openai_http_request_free(&http_req);

        if (rc == CM_OK && wrap.stop) rc = CM_ERR_CANCELLED;
        return rc;
    }

cleanup_secret:
    memset_explicit(secret, sizeof(secret), sizeof(secret));
    return rc;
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
    (void)client; (void)request; (void)callback; (void)userdata; (void)out_request;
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
