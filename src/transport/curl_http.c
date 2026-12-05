#include "cmod/cm_transport.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

struct cm_http_client {
    /* Future: may hold connection pool, easy handles, etc. */
    int dummy;
};

static size_t write_callback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    cm_http_response_t* resp = (cm_http_response_t*)userdata;
    size_t total = size * nmemb;
    char* tmp = realloc(resp->body, resp->body_len + total + 1);
    if (!tmp) return 0;
    resp->body = tmp;
    memcpy(resp->body + resp->body_len, ptr, total);
    resp->body_len += total;
    resp->body[resp->body_len] = '\0';
    return total;
}

cm_http_client_t* cm_http_client_create(void) {
    cm_http_client_t* cli = calloc(1, sizeof(*cli));
    return cli;
}

void cm_http_client_destroy(cm_http_client_t* client) {
    free(client);
}

int cm_http_post(
    cm_http_client_t* client,
    cm_str_view_t url,
    cm_str_view_t content_type,
    cm_str_view_t body,
    const char* const* headers,
    size_t header_count,
    cm_http_response_t* response,
    int timeout_ms
) {
    if (!client || !response || !url.data || !body.data)
        return CM_ERR_INVALID_ARG;

    CURL* h = curl_easy_init();
    if (!h) return CM_ERR_NETWORK;

    struct curl_slist* hdrs = NULL;
    char ct[128];
    snprintf(ct, sizeof(ct), "Content-Type: %.*s", (int)content_type.len, content_type.data);
    hdrs = curl_slist_append(hdrs, ct);

    if (headers) for (size_t i = 0; i < header_count && headers[i]; ++i) {
        hdrs = curl_slist_append(hdrs, headers[i]);
    }

    curl_easy_setopt(h, CURLOPT_URL, url.data);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, response);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 30000);

    CURLcode rc = curl_easy_perform(h);

    if (rc == CURLE_OK) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &response->status_code);
    }

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(h);
    return rc == CURLE_OK ? CM_OK : CM_ERR_NETWORK;
}

void cm_http_response_free(cm_http_response_t* resp) {
    if (!resp) return;
    free(resp->body);
    free(resp->headers);
    memset(resp, 0, sizeof(*resp));
}