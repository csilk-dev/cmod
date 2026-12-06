/**
 * @file openai_embed.c
 * @brief OpenAI Embeddings and Rerank adapters (Phase 4).
 *
 * Embeddings: POST {base}/embeddings
 *   Request:  {"model":"...","input":["text1","text2"]}
 *   Response: {"data":[{"embedding":[0.1,...]},{"embedding":[...]}],
 *              "usage":{"prompt_tokens":N,"total_tokens":N}}
 *
 * Rerank (Cohere-compatible): POST {base}/rerank
 *   Request:  {"model":"...","query":"...","documents":["d1","d2"],"top_n":N}
 *   Response: {"results":[{"index":0,"relevance_score":0.99},...],
 *              "usage":{"total_tokens":N}}
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "provider_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define EMBED_PATH "/embeddings"
#define RERANK_PATH "/rerank"

/* ==================== Embeddings ==================== */

static char* build_embed_body(const cm_embed_request_t* req, const char* remote_model)
{
    size_t cap = 65536;
    char* buf = (char*)malloc(cap);
    if (!buf)
        return NULL;
    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"model\":\"%s\",\"input\":[", remote_model);
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    for (size_t i = 0; i < req->input_count; ++i) {
        if (i > 0) {
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = ',';
        }
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = '"';
        char esc[8192];
        size_t el = cm_json_escape(req->inputs[i].data, req->inputs[i].len, esc, sizeof(esc));
        if (el + pos >= cap)
            goto fail;
        memcpy(buf + pos, esc, el);
        pos += el;
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = '"';
    }

    if (pos + 2 >= cap)
        goto fail;
    buf[pos++] = ']';
    buf[pos++] = '}';
    buf[pos] = '\0';
    return buf;

fail:
    free(buf);
    return NULL;
}

/* Count floats in an embedding array: parse "[0.1,0.2,...]" */
static size_t count_floats(const char* arr_start)
{
    size_t count = 0;
    const char* p = arr_start;
    while (*p && *p != ']') {
        if (*p == ',')
            count++;
        p++;
    }
    return count + 1; /* commas + 1 */
}

/* Parse a float array "[a,b,c]" into out. Returns number parsed. */
static size_t parse_float_array(const char* arr_start, float* out, size_t max)
{
    size_t n = 0;
    const char* p = arr_start;
    if (*p == '[')
        p++;
    while (*p && *p != ']' && n < max) {
        while (*p == ' ' || *p == ',')
            p++;
        if (*p == ']' || !*p)
            break;
        out[n++] = strtof(p, (char**)&p);
    }
    return n;
}

int openai_http_embed(cm_http_client_t* http,
                      const char* base_url,
                      const char* api_key,
                      const cm_embed_request_t* req,
                      const char* remote_model,
                      cm_embed_response_t** resp,
                      cm_error_t* error)
{
    char* json = build_embed_body(req, remote_model);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);
    const char* hdrs[] = {auth, "Content-Type: application/json", NULL};

    char url[512];
    snprintf(url, sizeof(url), "%s%s", base_url, EMBED_PATH);

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(http,
                          cm_str_from_cstr(url),
                          CM_STR_LIT("application/json"),
                          cm_str_from_cstr(json),
                          hdrs,
                          2,
                          &http_resp,
                          30000);
    explicit_bzero(auth, sizeof(auth));
    free(json);

    if (rc != CM_OK) {
        if (error)
            error->code = rc;
        return rc;
    }
    if (http_resp.status_code != 200) {
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = http_resp.status_code;
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    const char* body = http_resp.body;
    cm_embed_response_t* r = (cm_embed_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char tmp[256];
    if (cm_extract_json_str(body, "\"model\"", tmp, sizeof(tmp)) > 0)
        r->model = strdup(tmp);

    /* Parse data[] array of {"embedding":[...]} */
    const char* data = strstr(body, "\"data\"");
    if (data) {
        data = strchr(data, '[');
        if (data) {
            /* Count embedding objects */
            size_t count = 0;
            const char* p = data;
            while (*p) {
                if (*p == '{' && strstr(p, "\"embedding\""))
                    count++;
                if (*p == ']')
                    break;
                p++;
            }
            r->count = count;

            /* Find first embedding to get dimension */
            const char* emb = strstr(data, "\"embedding\"");
            if (emb) {
                emb = strchr(emb, '[');
                if (emb) {
                    r->dimension = count_floats(emb);
                    if (r->count > 0) {
                        r->embeddings = (float*)calloc(r->count * r->dimension, sizeof(float));
                        if (r->embeddings) {
                            /* Parse each embedding array */
                            const char* q = emb;
                            for (size_t i = 0; i < r->count; ++i) {
                                size_t parsed = parse_float_array(
                                    q, r->embeddings + i * r->dimension, r->dimension);
                                (void)parsed;
                                /* Advance to next "embedding" */
                                q = strstr(q + 1, "\"embedding\"");
                                if (q)
                                    q = strchr(q, '[');
                                if (!q)
                                    break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* usage */
    const char* usage = strstr(body, "\"usage\"");
    if (usage) {
        long long pt = 0, tt = 0;
        cm_extract_json_num(usage, "\"prompt_tokens\"", &pt);
        cm_extract_json_num(usage, "\"total_tokens\"", &tt);
        r->usage.prompt_tokens = (uint64_t)pt;
        r->usage.total_tokens = (uint64_t)tt;
        r->usage.available = (pt || tt);
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}

/* ==================== Rerank ==================== */

static char* build_rerank_body(const cm_rerank_request_t* req, const char* remote_model)
{
    size_t cap = 65536;
    char* buf = (char*)malloc(cap);
    if (!buf)
        return NULL;
    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"model\":\"%s\",\"query\":\"", remote_model);
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;
    {
        char esc[4096];
        size_t el = cm_json_escape(req->query.data, req->query.len, esc, sizeof(esc));
        if (el + pos >= cap)
            goto fail;
        memcpy(buf + pos, esc, el);
        pos += el;
    }

    n = snprintf(buf + pos, cap - pos, "\",\"documents\":[");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    for (size_t i = 0; i < req->document_count; ++i) {
        if (i > 0) {
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = ',';
        }
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = '"';
        char esc[8192];
        size_t el = cm_json_escape(req->documents[i].data, req->documents[i].len, esc, sizeof(esc));
        if (el + pos >= cap)
            goto fail;
        memcpy(buf + pos, esc, el);
        pos += el;
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = '"';
    }

    n = snprintf(buf + pos, cap - pos, "]");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    if (req->top_n > 0) {
        n = snprintf(buf + pos, cap - pos, ",\"top_n\":%d", req->top_n);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    if (pos + 1 >= cap)
        goto fail;
    buf[pos++] = '}';
    buf[pos] = '\0';
    return buf;

fail:
    free(buf);
    return NULL;
}

int openai_http_rerank(cm_http_client_t* http,
                       const char* base_url,
                       const char* api_key,
                       const cm_rerank_request_t* req,
                       const char* remote_model,
                       cm_rerank_response_t** resp,
                       cm_error_t* error)
{
    char* json = build_rerank_body(req, remote_model);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);
    const char* hdrs[] = {auth, "Content-Type: application/json", NULL};

    char url[512];
    snprintf(url, sizeof(url), "%s%s", base_url, RERANK_PATH);

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(http,
                          cm_str_from_cstr(url),
                          CM_STR_LIT("application/json"),
                          cm_str_from_cstr(json),
                          hdrs,
                          2,
                          &http_resp,
                          30000);
    explicit_bzero(auth, sizeof(auth));
    free(json);

    if (rc != CM_OK) {
        if (error)
            error->code = rc;
        return rc;
    }
    if (http_resp.status_code != 200) {
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = http_resp.status_code;
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    const char* body = http_resp.body;
    cm_rerank_response_t* r = (cm_rerank_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* Parse results[]: [{"index":0,"relevance_score":0.99},...] */
    const char* results = strstr(body, "\"results\"");
    if (results) {
        results = strchr(results, '[');
        if (results) {
            size_t count = 0;
            const char* p = results;
            while (*p) {
                if (*p == '{')
                    count++;
                if (*p == ']')
                    break;
                p++;
            }
            r->result_count = count;
            r->results = (cm_rerank_result_t*)calloc(count, sizeof(cm_rerank_result_t));
            if (r->results) {
                p = results;
                size_t i = 0;
                while (*p && i < count) {
                    if (*p == '{') {
                        long long idx = 0;
                        /* find index and score within this object */
                        const char* obj_end = strchr(p, '}');
                        if (!obj_end)
                            break;
                        char* obj = strndup(p, (size_t)(obj_end - p) + 1);
                        if (obj) {
                            cm_extract_json_num(obj, "\"index\"", &idx);
                            long long score_int = 0;
                            /* score may be float; use strtof via manual parse */
                            const char* sp = strstr(obj, "\"relevance_score\"");
                            float score = 0.0f;
                            if (sp) {
                                sp = strchr(sp, ':');
                                if (sp)
                                    score = strtof(sp + 1, NULL);
                            }
                            (void)score_int;
                            r->results[i].index = (int)idx;
                            r->results[i].score = score;
                            free(obj);
                        }
                        i++;
                        p = obj_end + 1;
                    } else {
                        p++;
                    }
                }
            }
        }
    }

    /* usage */
    const char* usage = strstr(body, "\"usage\"");
    if (usage) {
        long long tt = 0;
        cm_extract_json_num(usage, "\"total_tokens\"", &tt);
        r->usage.total_tokens = (uint64_t)tt;
        r->usage.available = (tt > 0);
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}
