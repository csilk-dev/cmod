/**
 * @file cm_async.c
 * @brief Asynchronous API using curl-multi.
 *
 * cm_chat_async() / cm_embed_async() / cm_rerank_async() queue requests on
 * the client's CURLM handle; cm_client_poll() drives the event loop and
 * invokes completion callbacks. Response decoding reuses the exact provider
 * decoders (cm_openai_decode_*_body), so async and sync parse identically.
 */

#define _GNU_SOURCE
#include "cm_client_internal.h"
#include "cmod/cm_provider.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* write callback for async response accumulation (size-capped at 64MB) */
#define CM_ASYNC_MAX_RESP (64ULL * 1024 * 1024)

static size_t async_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    cm_async_req_t* ar = (cm_async_req_t*)userdata;
    size_t total = size * nmemb;
    if (ar->resp_len + total > CM_ASYNC_MAX_RESP)
        return 0; /* abort transfer: response too large */
    char* tmp = (char*)realloc(ar->resp_buf, ar->resp_len + total + 1);
    if (!tmp)
        return 0;
    ar->resp_buf = tmp;
    memcpy(ar->resp_buf + ar->resp_len, ptr, total);
    ar->resp_len += total;
    ar->resp_buf[ar->resp_len] = '\0';
    return total;
}

/* Extras attached to the easy handle via CURLOPT_PRIVATE */
typedef struct {
    struct curl_slist* hdrs;
    char* url;
    cm_async_req_t* ar;
} easy_extras_t;

/* Shared submission: builds URL/body/headers, queues on the multi handle. */
static cm_status_t async_submit(struct cm_client* client,
                                const char* path,
                                const char* api_key,
                                char* body, /* ownership transferred */
                                int timeout_ms,
                                int kind,
                                void (*cb)(void),
                                void* userdata,
                                cm_error_t* error)
{
    const cm_endpoint_entry_t* ep = NULL; /* resolved by caller for logging only */
    (void)ep;

    char url[512];
    int n = snprintf(url, sizeof(url), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        free(body);
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key ? api_key : "");

    CURL* easy = curl_easy_init();
    if (!easy) {
        explicit_bzero(auth, sizeof(auth));
        free(body);
        error->code = CM_ERR_NETWORK;
        return CM_ERR_NETWORK;
    }

    struct curl_slist* hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, auth);
    explicit_bzero(auth, sizeof(auth));

    char* url_copy = strdup(url);
    if (!url_copy) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(easy);
        free(body);
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    curl_easy_setopt(easy, CURLOPT_URL, url_copy);
    curl_easy_setopt(easy, CURLOPT_POST, 1L);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, async_write_cb);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 30000);

    cm_async_req_t* ar = (cm_async_req_t*)calloc(1, sizeof(*ar));
    easy_extras_t* extras = (easy_extras_t*)malloc(sizeof(easy_extras_t));
    if (!ar || !extras) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(easy);
        free(url_copy);
        free(body);
        free(ar);
        free(extras);
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }
    ar->easy = easy;
    ar->multi = client->multi;
    ar->body = body;
    ar->kind = kind;
    ar->cb = cb;
    ar->userdata = userdata;
    cm_error_init(&ar->error, NULL);

    extras->hdrs = hdrs;
    extras->url = url_copy;
    extras->ar = ar;
    curl_easy_setopt(easy, CURLOPT_PRIVATE, extras);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, ar);

    CURLMcode mc = curl_multi_add_handle((CURLM*)client->multi, easy);
    if (mc != CURLM_OK) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(easy);
        free(url_copy);
        free(body);
        free(extras);
        free(ar);
        error->code = CM_ERR_NETWORK;
        return CM_ERR_NETWORK;
    }

    ar->next = client->pending;
    client->pending = ar;
    client->pending_count++;
    return CM_OK;
}

/* Resolve model->endpoint, return false (and set error) if invalid. */
static const cm_endpoint_entry_t* resolve_ep(struct cm_client* client,
                                             cm_str_view_t model_id,
                                             const cm_model_entry_t** out_model,
                                             cm_error_t* error)
{
    const cm_model_entry_t* model = cm_client_find_model(client, model_id);
    if (!model) {
        error->code = CM_ERR_INVALID_ARG;
        return NULL;
    }
    const cm_endpoint_entry_t* ep =
        cm_client_find_endpoint(client, cm_str_from_cstr(model->endpoint_id));
    if (!ep) {
        error->code = CM_ERR_INVALID_ARG;
        return NULL;
    }
    *out_model = model;
    return ep;
}

cm_status_t cm_chat_async(struct cm_client* client,
                          const cm_chat_request_t* req,
                          cm_async_chat_cb cb,
                          void* userdata,
                          cm_error_t* error)
{
    if (!client || !req || !cb || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    error->code = CM_OK;

    const cm_model_entry_t* model = NULL;
    const cm_endpoint_entry_t* ep = resolve_ep(client, req->model_id, &model, error);
    if (!ep)
        return CM_ERR_INVALID_ARG;
    if (ep->protocol != CM_PROTOCOL_OPENAI_CHAT) {
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    cm_chat_request_t local = *req;
    local.model_id = cm_str_from_cstr(model->remote_model);
    local.stream = 0;
    char* body = cm_test_build_openai_body(&local);
    if (!body) {
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/chat/completions", ep->base_url);
    return async_submit(client,
                        url,
                        ep->api_key,
                        body,
                        ep->timeout_ms,
                        CM_ASYNC_KIND_CHAT,
                        (void (*)(void))cb,
                        userdata,
                        error);
}

cm_status_t cm_embed_async(struct cm_client* client,
                           const cm_embed_request_t* req,
                           cm_async_embed_cb cb,
                           void* userdata,
                           cm_error_t* error)
{
    if (!client || !req || !cb || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    error->code = CM_OK;

    const cm_model_entry_t* model = NULL;
    const cm_endpoint_entry_t* ep = resolve_ep(client, req->model_id, &model, error);
    if (!ep)
        return CM_ERR_INVALID_ARG;
    if (ep->protocol != CM_PROTOCOL_OPENAI_CHAT) {
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    char* body = cm_test_build_embed_body(req, model->remote_model);
    if (!body) {
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/embeddings", ep->base_url);
    return async_submit(client,
                        url,
                        ep->api_key,
                        body,
                        ep->timeout_ms,
                        CM_ASYNC_KIND_EMBED,
                        (void (*)(void))cb,
                        userdata,
                        error);
}

cm_status_t cm_rerank_async(struct cm_client* client,
                            const cm_rerank_request_t* req,
                            cm_async_rerank_cb cb,
                            void* userdata,
                            cm_error_t* error)
{
    if (!client || !req || !cb || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    error->code = CM_OK;

    const cm_model_entry_t* model = NULL;
    const cm_endpoint_entry_t* ep = resolve_ep(client, req->model_id, &model, error);
    if (!ep)
        return CM_ERR_INVALID_ARG;
    if (ep->protocol != CM_PROTOCOL_OPENAI_CHAT) {
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    char* body = cm_test_build_rerank_body(req, model->remote_model);
    if (!body) {
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/rerank", ep->base_url);
    return async_submit(client,
                        url,
                        ep->api_key,
                        body,
                        ep->timeout_ms,
                        CM_ASYNC_KIND_RERANK,
                        (void (*)(void))cb,
                        userdata,
                        error);
}

int cm_client_poll(struct cm_client* client, int timeout_ms)
{
    if (!client || !client->multi)
        return -1;

    CURLM* multi = (CURLM*)client->multi;
    int still_running = 0;
    curl_multi_perform(multi, &still_running);

    if (timeout_ms > 0 && still_running > 0) {
        curl_multi_wait(multi, NULL, 0, timeout_ms, NULL);
        curl_multi_perform(multi, &still_running);
    }

    int completed = 0;
    int msgs_left = 0;
    CURLMsg* msg;
    while ((msg = curl_multi_info_read(multi, &msgs_left))) {
        if (msg->msg != CURLMSG_DONE)
            continue;

        CURL* easy = msg->easy_handle;
        easy_extras_t* extras = NULL;
        curl_easy_getinfo(easy, CURLINFO_PRIVATE, &extras);
        if (!extras || !extras->ar)
            continue;
        cm_async_req_t* ar = extras->ar;

        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &ar->status_code);

        cm_status_t status;
        void* resp = NULL;

        if (msg->data.result != CURLE_OK) {
            status =
                (msg->data.result == CURLE_OPERATION_TIMEDOUT) ? CM_ERR_TIMEOUT : CM_ERR_NETWORK;
            ar->error.code = status;
        } else if (ar->status_code != 200) {
            status = CM_ERR_HTTP;
            ar->error.code = status;
            ar->error.http_status = ar->status_code;
            ar->error.message = cm_str_from_cstr(ar->resp_buf ? ar->resp_buf : "");
        } else {
            const char* buf = ar->resp_buf ? ar->resp_buf : "{}";
            switch (ar->kind) {
            case CM_ASYNC_KIND_EMBED:
                resp = cm_openai_decode_embed_body(buf, ar->resp_len);
                break;
            case CM_ASYNC_KIND_RERANK:
                resp = cm_openai_decode_rerank_body(buf, ar->resp_len);
                break;
            default:
                resp = cm_openai_decode_chat_body(buf, ar->resp_len);
                break;
            }
            status = resp ? CM_OK : CM_ERR_PROVIDER;
            ar->error.code = status;
        }

        /* Remove from multi and pending list */
        curl_multi_remove_handle(multi, easy);
        cm_async_req_t** pp = &client->pending;
        while (*pp) {
            if (*pp == ar) {
                *pp = ar->next;
                break;
            }
            pp = &(*pp)->next;
        }
        client->pending_count--;

        if (extras) {
            curl_slist_free_all(extras->hdrs);
            free(extras->url);
            free(extras);
        }
        curl_easy_cleanup(easy);
        free(ar->body);
        free(ar->resp_buf);

        cm_error_t err_copy = ar->error;
        int kind = ar->kind;
        void (*cb)(void) = ar->cb;
        void* ud = ar->userdata;
        free(ar);

        /* Dispatch with the correctly-typed callback */
        switch (kind) {
        /* Ownership of resp passes to the callback (caller destroys it),
         * matching the documented cm_async_chat_cb contract. */
        case CM_ASYNC_KIND_EMBED:
            ((cm_async_embed_cb)cb)(status, (cm_embed_response_t*)resp, &err_copy, ud);
            break;
        case CM_ASYNC_KIND_RERANK:
            ((cm_async_rerank_cb)cb)(status, (cm_rerank_response_t*)resp, &err_copy, ud);
            break;
        default:
            ((cm_async_chat_cb)cb)(status, (cm_chat_response_t*)resp, &err_copy, ud);
            break;
        }
        completed++;
    }

    return completed;
}

size_t cm_client_pending_count(struct cm_client* client)
{
    return client ? client->pending_count : 0;
}
