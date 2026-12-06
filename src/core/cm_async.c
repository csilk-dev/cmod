/**
 * @file cm_async.c
 * @brief Asynchronous chat API using curl-multi (Phase 5).
 *
 * cm_chat_async() queues a request on the client's CURLM handle.
 * cm_client_poll() drives the event loop and invokes completion callbacks.
 */

#define _GNU_SOURCE
#include "cm_client_internal.h"
#include "cmod/cm_provider.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* write callback for async response accumulation */
static size_t async_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    cm_async_req_t* ar = (cm_async_req_t*)userdata;
    size_t total = size * nmemb;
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

    /* Look up model/endpoint */
    const cm_model_entry_t* model = cm_client_find_model(client, req->model_id);
    if (!model) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    const cm_endpoint_entry_t* ep =
        cm_client_find_endpoint(client, cm_str_from_cstr(model->endpoint_id));
    if (!ep) {
        error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    if (ep->protocol != CM_PROTOCOL_OPENAI_CHAT) {
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    /* Build request body (reuse OpenAI body builder) */
    cm_chat_request_t local = *req;
    local.model_id = cm_str_from_cstr(model->remote_model);
    local.stream = 0;
    char* body = cm_test_build_openai_body(&local);
    if (!body) {
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* Build URL */
    char url[512];
    snprintf(url, sizeof(url), "%s/chat/completions", ep->base_url);

    /* Build headers */
    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", ep->api_key ? ep->api_key : "");

    CURL* easy = curl_easy_init();
    explicit_bzero(auth, sizeof(auth));
    if (!easy) {
        free(body);
        error->code = CM_ERR_NETWORK;
        return CM_ERR_NETWORK;
    }

    struct curl_slist* hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, auth);

    char* url_copy = strdup(url);
    curl_easy_setopt(easy, CURLOPT_URL, url_copy);
    curl_easy_setopt(easy, CURLOPT_POST, 1L);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, async_write_cb);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, ep->timeout_ms > 0 ? ep->timeout_ms : 30000);

    /* Allocate async request context */
    cm_async_req_t* ar = (cm_async_req_t*)calloc(1, sizeof(*ar));
    if (!ar) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(easy);
        free(url_copy);
        explicit_bzero(auth, sizeof(auth));
        free(body);
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }
    ar->easy = easy;
    ar->multi = client->multi;
    ar->body = body;
    ar->cb = cb;
    ar->userdata = userdata;
    cm_error_init(&ar->error, NULL);

    /* Attach extras (hdrs, url, ar back-pointer) via CURLOPT_PRIVATE */
    easy_extras_t* extras = (easy_extras_t*)malloc(sizeof(easy_extras_t));
    if (!extras) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(easy);
        free(url_copy);
        explicit_bzero(auth, sizeof(auth));
        free(body);
        free(ar);
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }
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
        explicit_bzero(auth, sizeof(auth));
        free(body);
        free(extras);
        free(ar);
        error->code = CM_ERR_NETWORK;
        return CM_ERR_NETWORK;
    }

    /* Link into pending list */
    ar->next = client->pending;
    client->pending = ar;
    client->pending_count++;

    explicit_bzero(auth, sizeof(auth));
    return CM_OK;
}

/* Decode a completed response body into cm_chat_response_t.
   Reuses the same manual parsing as openai_http_chat. */
static cm_chat_response_t* decode_chat_body(const char* body)
{
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r)
        return NULL;

    /* id */
    const char* p = strstr(body, "\"id\"");
    if (p) {
        p = strchr(p, '"');
        p = strchr(p + 1, '"');
        if (p) {
            p++;
            const char* e = strchr(p, '"');
            if (e) {
                size_t l = (size_t)(e - p);
                r->id = (char*)malloc(l + 1);
                memcpy(r->id, p, l);
                r->id[l] = '\0';
            }
        }
    }

    /* choices[0].message.content */
    const char* content = strstr(body, "\"content\"");
    if (content) {
        content = strchr(content, '"');
        content = strchr(content + 1, '"');
        if (content) {
            content++;
            char* txt = (char*)malloc(strlen(content) + 1);
            cm_content_part_t* part = NULL;
            if (txt) {
                size_t pos = 0;
                const char* q = content;
                while (*q && !(*q == '"' && *(q - 1) != '\\')) {
                    if (*q == '\\' && *(q + 1)) {
                        q++;
                        txt[pos++] = *q;
                    } else
                        txt[pos++] = *q;
                    q++;
                }
                txt[pos] = '\0';
                r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
                part = (cm_content_part_t*)calloc(1, sizeof(cm_content_part_t));
                if (r->choices && part) {
                    r->choices_count = 1;
                    r->choices[0].struct_size = sizeof(cm_message_t);
                    r->choices[0].role = CM_ROLE_ASSISTANT;
                    part->struct_size = sizeof(cm_content_part_t);
                    part->type = CM_PART_TEXT;
                    part->as.text.data = txt;
                    part->as.text.len = strlen(txt);
                    r->choices[0].parts = part;
                    r->choices[0].part_count = 1;
                } else {
                    free(txt);
                    txt = NULL;
                    free(part);
                    free(r->choices);
                    r->choices = NULL;
                }
            }
        }
    }

    /* usage */
    const char* usage = strstr(body, "\"usage\"");
    if (usage) {
        const char* pt = strstr(usage, "\"prompt_tokens\"");
        if (pt)
            r->usage.prompt_tokens = (uint64_t)strtoll(strchr(pt, ':') + 1, NULL, 10);
        const char* tt = strstr(usage, "\"total_tokens\"");
        if (tt)
            r->usage.total_tokens = (uint64_t)strtoll(strchr(tt, ':') + 1, NULL, 10);
        r->usage.available = true;
    }

    return r;
}

int cm_client_poll(struct cm_client* client, int timeout_ms)
{
    if (!client || !client->multi)
        return -1;

    CURLM* multi = (CURLM*)client->multi;
    int still_running = 0;
    curl_multi_perform(multi, &still_running);

    /* Wait for activity if requested */
    if (timeout_ms > 0 && still_running > 0) {
        curl_multi_wait(multi, NULL, 0, timeout_ms, NULL);
        curl_multi_perform(multi, &still_running);
    }

    /* Process completed transfers */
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
        cm_chat_response_t* resp = NULL;

        if (msg->data.result != CURLE_OK) {
            status =
                (msg->data.result == CURLE_OPERATION_TIMEDOUT) ? CM_ERR_TIMEOUT : CM_ERR_NETWORK;
            ar->error.code = status;
        } else if (ar->status_code != 200) {
            status = CM_ERR_HTTP;
            ar->error.code = status;
            ar->error.http_status = ar->status_code;
        } else {
            resp = decode_chat_body(ar->resp_buf ? ar->resp_buf : "{}");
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

        /* Cleanup */
        if (extras) {
            curl_slist_free_all(extras->hdrs);
            free(extras->url);
            free(extras);
        }
        curl_easy_cleanup(easy);
        free(ar->body);
        free(ar->resp_buf);

        /* Invoke callback before freeing ar */
        cm_error_t err_copy = ar->error;
        cm_async_chat_cb cb = ar->cb;
        void* ud = ar->userdata;
        free(ar);

        cb(status, resp, &err_copy, ud);
        completed++;
    }

    return completed;
}

size_t cm_client_pending_count(struct cm_client* client)
{
    return client ? client->pending_count : 0;
}
