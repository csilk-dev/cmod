#define _POSIX_C_SOURCE 199309L
#define _GNU_SOURCE
#include "cm_client_internal.h"
#include "cmod/cm_provider.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_config.h"
#include <curl/curl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <time.h>

/* ---- helpers ---- */
static char* dup_str_view(cm_str_view_t sv)
{
    if (!sv.data || sv.len == 0)
        return NULL;
    char* s = (char*)malloc(sv.len + 1);
    if (!s)
        return NULL;
    memcpy(s, sv.data, sv.len);
    s[sv.len] = '\0';
    return s;
}

const cm_endpoint_entry_t* cm_client_find_endpoint(const cm_client_t* c, cm_str_view_t id)
{
    for (size_t i = 0; i < c->endpoint_count; ++i) {
        if (strlen(c->endpoints[i].id ? c->endpoints[i].id : "") == id.len &&
            memcmp(c->endpoints[i].id, id.data, id.len) == 0) {
            return &c->endpoints[i];
        }
    }
    return NULL;
}

const cm_model_entry_t* cm_client_find_model(const cm_client_t* c, cm_str_view_t id)
{
    for (size_t i = 0; i < c->model_count; ++i) {
        if (strlen(c->models[i].id ? c->models[i].id : "") == id.len &&
            memcmp(c->models[i].id, id.data, id.len) == 0) {
            return &c->models[i];
        }
    }
    return NULL;
}

/* ---- lifecycle ---- */
void cm_client_config_init(cm_client_config_t* cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(cm_client_config_t);
    cfg->max_idle_connections = 16;
    cfg->timeout_ms = 30000;
    cfg->max_retries = 3;
    cfg->failover = true;
}

/* ---- observability ---- */

int64_t cm_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void cm_client_log(const cm_client_t* c, cm_log_level_t level, const char* fmt, ...)
{
    if (!c || !c->config.log_fn)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    c->config.log_fn(level, cm_str_from_cstr(buf), c->config.log_userdata);
}

void cm_client_emit_metrics(const cm_client_t* c,
                            cm_op_t op,
                            cm_str_view_t model_id,
                            const cm_endpoint_entry_t* ep,
                            int attempts,
                            int64_t start_ms,
                            int http_status,
                            cm_status_t status)
{
    if (!c || !c->config.metrics_fn)
        return;
    cm_request_metrics_t m;
    memset(&m, 0, sizeof(m));
    m.struct_size = sizeof(m);
    m.op = op;
    m.model_id = model_id;
    m.endpoint_id = ep ? cm_str_from_cstr(ep->id) : cm_str_from_cstr("");
    m.protocol = ep ? ep->protocol : CM_PROTOCOL_OPENAI_CHAT;
    m.attempts = attempts;
    m.duration_ms = cm_now_ms() - start_ms;
    m.http_status = http_status;
    m.status = status;
    c->config.metrics_fn(&m, c->config.metrics_userdata);
}

cm_client_t* cm_client_create(const cm_client_config_t* cfg, cm_error_t* error)
{
    if (!cfg || cfg->struct_size < sizeof(cm_client_config_t)) {
        if (error) {
            error->code = CM_ERR_INVALID_ARG;
        }
        return NULL;
    }

    cm_client_t* client = (cm_client_t*)calloc(1, sizeof(*client));
    if (!client) {
        if (error) {
            error->code = CM_ERR_NOMEM;
        }
        return NULL;
    }

    client->config = *cfg;
    client->http = cm_http_client_create();
    if (!client->http) {
        free(client);
        if (error) {
            error->code = CM_ERR_NOMEM;
        }
        return NULL;
    }
    client->multi = curl_multi_init();
    if (!client->multi) {
        cm_http_client_destroy(client->http);
        free(client);
        if (error) {
            error->code = CM_ERR_NOMEM;
        }
        return NULL;
    }

    return client;
}

cm_status_t
cm_client_add_endpoint(cm_client_t* client, const cm_endpoint_config_t* cfg, cm_error_t* error)
{
    if (!client || !cfg || cfg->struct_size < sizeof(cm_endpoint_config_t)) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    if (client->started) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Grow array */
    if (client->endpoint_count >= client->endpoint_cap) {
        size_t old_cap = client->endpoint_cap;
        size_t new_cap = old_cap ? old_cap * 2 : 4;
        cm_endpoint_entry_t* arr =
            (cm_endpoint_entry_t*)realloc(client->endpoints, new_cap * sizeof(cm_endpoint_entry_t));
        if (!arr) {
            if (error)
                error->code = CM_ERR_NOMEM;
            return CM_ERR_NOMEM;
        }
        /* Zero the newly expanded region (realloc does not zero it) */
        memset(arr + old_cap, 0, (new_cap - old_cap) * sizeof(cm_endpoint_entry_t));
        client->endpoints = arr;
        client->endpoint_cap = new_cap;
    }

    cm_endpoint_entry_t* e = &client->endpoints[client->endpoint_count];
    memset(e, 0, sizeof(*e));
    e->id = dup_str_view(cfg->id);
    e->base_url = dup_str_view(cfg->base_url);
    e->protocol = cfg->protocol;
    e->api_key = dup_str_view(cfg->api_key);
    e->api_version = dup_str_view(cfg->api_version);
    e->timeout_ms = cfg->timeout_ms;
    e->connect_timeout_ms = cfg->connect_timeout_ms;
    e->verify_tls = cfg->verify_tls;

    if (!e->id || !e->base_url) {
        free(e->id);
        free(e->base_url);
        if (e->api_key) {
            explicit_bzero(e->api_key, strlen(e->api_key));
            free(e->api_key);
        }
        free(e->api_version);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    client->endpoint_count++;
    return CM_OK;
}

cm_status_t
cm_client_add_model(cm_client_t* client, const cm_model_config_t* cfg, cm_error_t* error)
{
    if (!client || !cfg || cfg->struct_size < sizeof(cm_model_config_t)) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    if (client->started) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Validate that the referenced endpoint exists */
    if (!cm_client_find_endpoint(client, cfg->endpoint_id)) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    if (client->model_count >= client->model_cap) {
        size_t old_cap = client->model_cap;
        size_t new_cap = old_cap ? old_cap * 2 : 4;
        cm_model_entry_t* arr =
            (cm_model_entry_t*)realloc(client->models, new_cap * sizeof(cm_model_entry_t));
        if (!arr) {
            if (error)
                error->code = CM_ERR_NOMEM;
            return CM_ERR_NOMEM;
        }
        memset(arr + old_cap, 0, (new_cap - old_cap) * sizeof(cm_model_entry_t));
        client->models = arr;
        client->model_cap = new_cap;
    }

    cm_model_entry_t* m = &client->models[client->model_count];
    memset(m, 0, sizeof(*m));
    m->id = dup_str_view(cfg->id);
    m->endpoint_id = dup_str_view(cfg->endpoint_id);
    m->remote_model = dup_str_view(cfg->remote_model);
    m->capabilities = cfg->capabilities;
    m->context_window = cfg->context_window;
    m->max_output_tokens = cfg->max_output_tokens;

    if (!m->id || !m->endpoint_id || !m->remote_model) {
        free(m->id);
        free(m->endpoint_id);
        free(m->remote_model);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    client->model_count++;
    return CM_OK;
}

cm_status_t cm_client_start(cm_client_t* client, cm_error_t* error)
{
    (void)error;
    if (!client)
        return CM_ERR_INVALID_ARG;
    client->started = true;
    return CM_OK;
}

void cm_client_destroy(cm_client_t* client)
{
    if (!client)
        return;
    /* Clean up pending async requests */
    cm_async_req_t* ar = client->pending;
    while (ar) {
        cm_async_req_t* next = ar->next;
        if (ar->easy && client->multi)
            curl_multi_remove_handle((CURLM*)client->multi, (CURL*)ar->easy);
        if (ar->easy)
            curl_easy_cleanup((CURL*)ar->easy);
        free(ar->body);
        free(ar->resp_buf);
        free(ar);
        ar = next;
    }
    if (client->multi)
        curl_multi_cleanup((CURLM*)client->multi);
    if (client->http) {
        cm_http_client_destroy(client->http);
    }
    for (size_t i = 0; i < client->endpoint_count; ++i) {
        free(client->endpoints[i].id);
        free(client->endpoints[i].base_url);
        if (client->endpoints[i].api_key) {
            explicit_bzero(client->endpoints[i].api_key, strlen(client->endpoints[i].api_key));
            free(client->endpoints[i].api_key);
        }
        free(client->endpoints[i].api_version);
    }
    free(client->endpoints);
    for (size_t i = 0; i < client->model_count; ++i) {
        free(client->models[i].id);
        free(client->models[i].endpoint_id);
        free(client->models[i].remote_model);
    }
    free(client->models);
    free(client);
}

/* ---- retry helper ---- */
static cm_status_t is_retryable_http(int http_status)
{
    return (http_status == 408 || http_status == 429 || http_status == 500 || http_status == 502 ||
            http_status == 503 || http_status == 504)
               ? CM_OK
               : CM_ERR_HTTP;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Build the candidate endpoint list for a model: the model's own endpoint
 * first, then (if failover is enabled) every other registered endpoint with
 * the same protocol, in registration order. Returns count; fills `out`. */
size_t collect_endpoints(const cm_client_t* client,
                         const cm_model_entry_t* model,
                         const cm_endpoint_entry_t** out)
{
    size_t n = 0;
    const cm_endpoint_entry_t* primary =
        cm_client_find_endpoint(client, cm_str_from_cstr(model->endpoint_id));
    if (primary)
        out[n++] = primary;
    if (client->config.failover && primary) {
        for (size_t i = 0; i < client->endpoint_count; ++i) {
            const cm_endpoint_entry_t* e = &client->endpoints[i];
            if (e == primary || e->protocol != primary->protocol)
                continue;
            bool dup = false;
            for (size_t j = 0; j < n; ++j)
                if (out[j] == e) {
                    dup = true;
                    break;
                }
            if (!dup)
                out[n++] = e;
        }
    }
    return n;
}

/* ---- chat ---- */
cm_status_t cm_chat(cm_client_t* client,
                    const cm_chat_request_t* req,
                    cm_cancel_token_t* cancel,
                    cm_chat_response_t** response,
                    cm_error_t* error)
{
    if (!client || !req || !response || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    error->code = CM_OK;

    if (cancel && cm_cancel_token_is_cancelled(cancel)) {
        error->code = CM_ERR_CANCELLED;
        return CM_ERR_CANCELLED;
    }

    *response = NULL;

    /* Look up model in registry */
    const cm_model_entry_t* model = cm_client_find_model(client, req->model_id);
    if (!model) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Candidate endpoints: model's own first, then same-protocol failovers */
    const cm_endpoint_entry_t* candidates[64];
    size_t ncand = collect_endpoints(client, model, candidates);
    if (ncand == 0) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    int max_retries = client->config.max_retries > 0 ? client->config.max_retries : 3;
    int64_t start_ms = cm_now_ms();
    cm_status_t rc = CM_ERR_UNKNOWN;

    for (size_t ei = 0; ei < ncand; ++ei) {
        const cm_endpoint_entry_t* ep = candidates[ei];
        int attempt;
        for (attempt = 0; attempt <= max_retries; ++attempt) {
            if (cancel && cm_cancel_token_is_cancelled(cancel)) {
                error->code = CM_ERR_CANCELLED;
                return CM_ERR_CANCELLED;
            }

            /* Route by protocol */
            switch (ep->protocol) {
            case CM_PROTOCOL_OPENAI_CHAT:
                rc = (cm_status_t)openai_http_chat(client->http,
                                                   ep->base_url,
                                                   ep->api_key ? ep->api_key : "",
                                                   req,
                                                   model->remote_model,
                                                   response,
                                                   error);
                break;
            case CM_PROTOCOL_ANTHROPIC_MESSAGES:
                rc = (cm_status_t)anthropic_http_chat(client->http,
                                                      ep->base_url,
                                                      ep->api_key ? ep->api_key : "",
                                                      ep->api_version ? ep->api_version
                                                                      : "2023-06-01",
                                                      req,
                                                      model->remote_model,
                                                      response,
                                                      error);
                break;
            case CM_PROTOCOL_GEMINI_GENERATE:
                rc = (cm_status_t)gemini_http_chat(client->http,
                                                   ep->base_url,
                                                   ep->api_key ? ep->api_key : "",
                                                   req,
                                                   model->remote_model,
                                                   response,
                                                   error);
                break;
            default:
                error->code = CM_ERR_INVALID_ARG;
                return CM_ERR_INVALID_ARG;
            }

            if (rc == CM_OK) {
                cm_client_emit_metrics(client,
                                       CM_OP_CHAT,
                                       req->model_id,
                                       ep,
                                       attempt + 1,
                                       start_ms,
                                       (int)error->http_status,
                                       CM_OK);
                return CM_OK;
            }

            /* Non-retryable errors or exhausted retries: break to fail over to
             * the next candidate endpoint (metrics are emitted once, at the end) */
            if (rc != CM_ERR_HTTP && rc != CM_ERR_NETWORK && rc != CM_ERR_TIMEOUT)
                break;
            if (error->http_status > 0 && is_retryable_http((int)error->http_status) != CM_OK)
                break;
            if (attempt == max_retries)
                break;
            cm_client_log(client,
                          CM_LOG_WARN,
                          "cm_chat model=%.*s ep=%s attempt=%d failed (code=%d http=%ld), retrying",
                          (int)req->model_id.len,
                          req->model_id.data,
                          ep->id,
                          attempt + 1,
                          rc,
                          error->http_status);

            /* Backoff before next attempt: honor server Retry-After (RFC 9110)
             * when present, else exponential backoff 100ms * 2^attempt, max 30s */
            if (attempt < max_retries) {
                int64_t delay;
                if (error->retry_after_ms > 0) {
                    delay = error->retry_after_ms;
                    if (delay > 300000)
                        delay = 300000; /* cap 5 min */
                } else {
                    delay = 100 * (1LL << attempt);
                    if (delay > 30000)
                        delay = 30000;
                }
                sleep_ms((int)delay);
            }
        } /* end for(attempt) */
        if (ei + 1 < ncand)
            cm_client_log(client,
                          CM_LOG_WARN,
                          "cm_chat model=%.*s ep=%s failed (code=%d http=%ld), failing over to %s",
                          (int)req->model_id.len,
                          req->model_id.data,
                          ep->id,
                          rc,
                          error->http_status,
                          candidates[ei + 1]->id);
    }

    cm_client_log(client,
                  CM_LOG_ERROR,
                  "cm_chat model=%.*s failed on all %zu endpoint(s) (code=%d http=%ld)",
                  (int)req->model_id.len,
                  req->model_id.data,
                  ncand,
                  rc,
                  error->http_status);
    cm_client_emit_metrics(client,
                           CM_OP_CHAT,
                           req->model_id,
                           candidates[ncand - 1],
                           max_retries + 1,
                           start_ms,
                           (int)error->http_status,
                           rc);
    return rc;
}
