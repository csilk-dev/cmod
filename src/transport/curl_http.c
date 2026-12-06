#define _GNU_SOURCE
#include "cmod/cm_transport.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#define CMOD_DEFAULT_MAX_RESPONSE (64ULL * 1024 * 1024) /* 64 MB */

struct cm_http_client {
    cm_http_client_config_t cfg;
    char* ca_path; /* owned copies */
    char* proxy;
    char* user_agent;
    CURL* easy; /* reusable easy handle (connection keep-alive) */
};

/* ---- response body accumulation with size cap ---- */
typedef struct {
    cm_http_response_t* resp;
    size_t max_bytes;
    int overflow; /* set when cap exceeded */
} body_acc_t;

static size_t write_callback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    body_acc_t* acc = (body_acc_t*)userdata;
    cm_http_response_t* resp = acc->resp;
    size_t total = size * nmemb;
    if (acc->overflow)
        return 0; /* abort */
    if (acc->max_bytes > 0 && resp->body_len + total > acc->max_bytes) {
        acc->overflow = 1;
        return 0; /* abort transfer */
    }
    char* tmp = realloc(resp->body, resp->body_len + total + 1);
    if (!tmp)
        return 0;
    resp->body = tmp;
    memcpy(resp->body + resp->body_len, ptr, total);
    resp->body_len += total;
    resp->body[resp->body_len] = '\0';
    return total;
}

/* ---- header capture ---- */
static size_t header_callback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    cm_http_response_t* resp = (cm_http_response_t*)userdata;
    size_t total = size * nmemb;
    char* tmp =
        realloc(resp->headers, resp->headers ? strlen(resp->headers) + total + 1 : total + 1);
    if (!tmp)
        return 0;
    resp->headers = tmp;
    size_t off = resp->headers[0] ? strlen(resp->headers) : 0;
    memcpy(resp->headers + off, ptr, total);
    resp->headers[off + total] = '\0';
    return total;
}

const char* cm_http_response_header(const cm_http_response_t* resp, const char* name)
{
    if (!resp || !resp->headers || !name)
        return NULL;
    size_t nlen = strlen(name);
    const char* p = resp->headers;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        /* strip trailing \r */
        if (line_len > 0 && p[line_len - 1] == '\r')
            line_len--;
        if (line_len > nlen + 1 && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char* v = p + nlen + 1;
            while (v < p + line_len && (*v == ' ' || *v == '\t'))
                v++;
            return v; /* ends at line end (\r or \n) */
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return NULL;
}

void cm_http_client_config_init(cm_http_client_config_t* cfg)
{
    if (!cfg)
        return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(cm_http_client_config_t);
    cfg->verify_peer = true;
    cfg->verify_host = true;
    cfg->follow_location = false;
    cfg->max_redirects = 5;
    cfg->connect_timeout_ms = 0;
    cfg->max_response_bytes = CMOD_DEFAULT_MAX_RESPONSE;
}

static char* dup_view(cm_str_view_t v)
{
    if (!v.data || v.len == 0)
        return NULL;
    char* s = (char*)malloc(v.len + 1);
    if (!s)
        return NULL;
    memcpy(s, v.data, v.len);
    s[v.len] = '\0';
    return s;
}

static cm_http_client_t* client_create(const cm_http_client_config_t* cfg)
{
    cm_http_client_t* cli = calloc(1, sizeof(*cli));
    if (!cli)
        return NULL;
    if (cfg)
        cli->cfg = *cfg;
    else
        cm_http_client_config_init(&cli->cfg);
    cli->ca_path = dup_view(cli->cfg.ca_path);
    cli->proxy = dup_view(cli->cfg.proxy);
    cli->user_agent = dup_view(cli->cfg.user_agent);
    if ((cli->cfg.ca_path.len && !cli->ca_path) || (cli->cfg.proxy.len && !cli->proxy) ||
        (cli->cfg.user_agent.len && !cli->user_agent)) {
        free(cli->ca_path);
        free(cli->proxy);
        free(cli->user_agent);
        free(cli);
        return NULL;
    }
    /* Reusable easy handle: enables HTTP keep-alive across requests */
    cli->easy = curl_easy_init();
    if (!cli->easy) {
        free(cli->ca_path);
        free(cli->proxy);
        free(cli->user_agent);
        free(cli);
        return NULL;
    }
    return cli;
}

cm_http_client_t* cm_http_client_create(void)
{
    return client_create(NULL);
}

cm_http_client_t* cm_http_client_create_ex(const cm_http_client_config_t* cfg)
{
    if (!cfg || cfg->struct_size != sizeof(cm_http_client_config_t))
        return NULL;
    return client_create(cfg);
}

void cm_http_client_destroy(cm_http_client_t* client)
{
    if (!client)
        return;
    if (client->easy)
        curl_easy_cleanup(client->easy);
    if (client->ca_path) {
        explicit_bzero(client->ca_path, strlen(client->ca_path));
        free(client->ca_path);
    }
    if (client->proxy)
        free(client->proxy);
    free(client->user_agent);
    memset(client, 0, sizeof(*client));
    free(client);
}

/* Apply client config + common options to an easy handle.
 * Returns 0 on success. */
static int apply_opts(cm_http_client_t* client, CURL* h, int timeout_ms)
{
    const cm_http_client_config_t* cfg = &client->cfg;
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L); /* thread-safe timeouts (no signals) */
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, cfg->verify_peer ? 1L : 0L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, cfg->verify_host ? 2L : 0L);
    if (client->ca_path)
        curl_easy_setopt(h, CURLOPT_CAINFO, client->ca_path);
    if (client->proxy)
        curl_easy_setopt(h, CURLOPT_PROXY, client->proxy);
    if (cfg->follow_location) {
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(h, CURLOPT_MAXREDIRS, (long)cfg->max_redirects);
    }
    if (client->user_agent)
        curl_easy_setopt(h, CURLOPT_USERAGENT, client->user_agent);
    if (cfg->connect_timeout_ms > 0)
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, (long)cfg->connect_timeout_ms);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? (long)timeout_ms : 30000L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, ""); /* enable gzip/deflate */
    return 0;
}

/* Build the header slist. Returns NULL on OOM (after freeing partial). */
static struct curl_slist*
build_headers(cm_str_view_t content_type, const char* const* headers, size_t header_count)
{
    struct curl_slist* hdrs = NULL;
    char ct[128];
    snprintf(ct, sizeof(ct), "Content-Type: %.*s", (int)content_type.len, content_type.data);
    hdrs = curl_slist_append(hdrs, ct);
    if (!hdrs)
        return NULL;
    if (headers)
        for (size_t i = 0; i < header_count && headers[i]; ++i) {
            struct curl_slist* nh = curl_slist_append(hdrs, headers[i]);
            if (!nh) {
                curl_slist_free_all(hdrs);
                return NULL;
            }
            hdrs = nh;
        }
    return hdrs;
}

int cm_http_post(cm_http_client_t* client,
                 cm_str_view_t url,
                 cm_str_view_t content_type,
                 cm_str_view_t body,
                 const char* const* headers,
                 size_t header_count,
                 cm_http_response_t* response,
                 int timeout_ms)
{
    if (!client || !response || !url.data || !body.data)
        return CM_ERR_INVALID_ARG;

    CURL* h = client->easy ? client->easy : curl_easy_init();
    if (!h)
        return CM_ERR_NETWORK;
    int owned = (h != client->easy);

    struct curl_slist* hdrs = build_headers(content_type, headers, header_count);
    if (!hdrs) {
        if (owned)
            curl_easy_cleanup(h);
        return CM_ERR_NOMEM;
    }

    /* cm_str_view_t is not guaranteed NUL-terminated: make a copy for URL */
    char* url_copy = strndup(url.data, url.len);
    if (!url_copy) {
        curl_slist_free_all(hdrs);
        if (owned)
            curl_easy_cleanup(h);
        return CM_ERR_NOMEM;
    }

    apply_opts(client, h, timeout_ms);
    curl_easy_setopt(h, CURLOPT_URL, url_copy);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)body.len);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);

    body_acc_t acc = {response, client->cfg.max_response_bytes, 0};
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &acc);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, response);

    /* reset per-request state */
    response->status_code = 0;

    CURLcode rc = curl_easy_perform(h);

    if (rc == CURLE_OK) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &response->status_code);
    }

    free(url_copy);
    curl_slist_free_all(hdrs);
    /* reset for next reuse */
    curl_easy_reset(h);
    if (owned)
        curl_easy_cleanup(h);

    if (acc.overflow)
        return CM_ERR_TOO_LARGE;
    if (rc == CURLE_OPERATION_TIMEDOUT)
        return CM_ERR_TIMEOUT;
    if (rc == CURLE_SSL_CACERT || rc == CURLE_SSL_CERTPROBLEM ||
        rc == CURLE_PEER_FAILED_VERIFICATION)
        return CM_ERR_TLS;
    return rc == CURLE_OK ? CM_OK : CM_ERR_NETWORK;
}

void cm_http_response_free(cm_http_response_t* resp)
{
    if (!resp)
        return;
    free(resp->body);
    free(resp->headers);
    memset(resp, 0, sizeof(*resp));
}

/* ---- Streaming support ---- */

typedef struct {
    cm_http_chunk_callback_fn cb;
    void* userdata;
} stream_ctx_t;

static size_t stream_write_callback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    stream_ctx_t* ctx = (stream_ctx_t*)userdata;
    size_t total = size * nmemb;
    if (ctx->cb) {
        int ret = ctx->cb((const char*)ptr, total, ctx->userdata);
        if (ret != 0)
            return 0; /* abort */
    }
    return total;
}

int cm_http_post_stream(cm_http_client_t* client,
                        cm_str_view_t url,
                        cm_str_view_t content_type,
                        cm_str_view_t body,
                        const char* const* headers,
                        size_t header_count,
                        cm_http_chunk_callback_fn chunk_cb,
                        void* chunk_userdata,
                        int* status_out,
                        int timeout_ms)
{
    if (!client || !url.data || !body.data || !chunk_cb || !status_out)
        return CM_ERR_INVALID_ARG;

    CURL* h = client->easy ? client->easy : curl_easy_init();
    if (!h)
        return CM_ERR_NETWORK;
    int owned = (h != client->easy);

    struct curl_slist* hdrs = build_headers(content_type, headers, header_count);
    if (!hdrs) {
        if (owned)
            curl_easy_cleanup(h);
        return CM_ERR_NOMEM;
    }

    char* url_copy = strndup(url.data, url.len);
    if (!url_copy) {
        curl_slist_free_all(hdrs);
        if (owned)
            curl_easy_cleanup(h);
        return CM_ERR_NOMEM;
    }

    apply_opts(client, h, timeout_ms);
    curl_easy_setopt(h, CURLOPT_URL, url_copy);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)body.len);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);

    stream_ctx_t sctx = {chunk_cb, chunk_userdata};
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, stream_write_callback);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &sctx);

    *status_out = 0;
    CURLcode rc = curl_easy_perform(h);
    if (rc == CURLE_OK)
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, status_out);

    free(url_copy);
    curl_slist_free_all(hdrs);
    curl_easy_reset(h);
    if (owned)
        curl_easy_cleanup(h);

    if (rc == CURLE_OPERATION_TIMEDOUT)
        return CM_ERR_TIMEOUT;
    if (rc == CURLE_SSL_CACERT || rc == CURLE_SSL_CERTPROBLEM ||
        rc == CURLE_PEER_FAILED_VERIFICATION)
        return CM_ERR_TLS;
    return rc == CURLE_OK ? CM_OK : CM_ERR_NETWORK;
}
