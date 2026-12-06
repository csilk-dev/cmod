/**
 * @file openai_embed.c
 * @brief OpenAI Embeddings and Rerank adapters (Phase 4).
 *
 * Embeddings: POST {base}/embeddings  (platform.openai.com/docs/api-reference/embeddings)
 *   Request:  {"model":"...","input":"text"|["t1","t2"],"dimensions":N,
 *              "encoding_format":"float|base64"}
 *   Response: {"object":"list","data":[{"object":"embedding","index":0,"embedding":[...]}],
 *              "model":"...","usage":{"prompt_tokens":N,"total_tokens":N}}
 *
 * Rerank (Cohere official): POST {base}/rerank  (docs.cohere.com/reference/rerank-1)
 *   Request:  {"model":"rerank-v3.5","query":"...","documents":["d1","d2"],
 *              "top_n":N,"return_documents":true}
 *   Response: {"id":"...","results":[{"index":0,"relevance_score":0.99},...],
 *              "meta":{"billed_units":{"search_units":1}}}
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_embed.h"
#include "provider_util.h"
#include "json_writer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define EMBED_PATH "/embeddings"
#define RERANK_PATH "/rerank"

/* ==================== Embeddings ==================== */

/* Build OpenAI Embeddings request body.
 * Reference: POST https://api.openai.com/v1/embeddings
 *   {"model":"...","input":["t1","t2"],"dimensions":N,"encoding_format":"float|base64"}
 * Single input is sent as a plain string per the official spec. */
static char* build_embed_body(const cm_embed_request_t* req, const char* remote_model)
{
    jw_t w;
    if (jw_init(&w) < 0)
        return NULL;
    if (jw_obj_open(&w) < 0)
        goto fail;
    if (jw_key(&w, "model") < 0 || jw_val_cstr(&w, remote_model) < 0)
        goto fail;

    if (jw_key(&w, "input") < 0)
        goto fail;
    if (req->input_count == 1) {
        /* official spec allows a bare string for single input */
        if (jw_val_str(&w, req->inputs[0].data, req->inputs[0].len) < 0)
            goto fail;
    } else {
        if (jw_arr_open(&w) < 0)
            goto fail;
        for (size_t i = 0; i < req->input_count; ++i) {
            if (jw_val_str(&w, req->inputs[i].data, req->inputs[i].len) < 0)
                goto fail;
        }
        if (jw_arr_close(&w) < 0)
            goto fail;
    }

    if (req->dimensions > 0) {
        if (jw_key(&w, "dimensions") < 0 || jw_val_int(&w, req->dimensions) < 0)
            goto fail;
    }
    if (req->encoding_format.len > 0) {
        if (jw_key(&w, "encoding_format") < 0 ||
            jw_val_str(&w, req->encoding_format.data, req->encoding_format.len) < 0)
            goto fail;
    }

    if (jw_obj_close(&w) < 0)
        goto fail;
    return jw_detach(&w);
fail:
    jw_free(&w);
    return NULL;
}

/* Count floats in an embedding array: parse "[0.1,0.2,...]" */

/* Parse a float array "[a,b,c]" into out. Returns number parsed. */

/* Test hooks */
char* cm_test_build_embed_body(const cm_embed_request_t* req, const char* remote_model)
{
    return build_embed_body(req, remote_model);
}

/* Decode body into cm_embed_response_t; exposed (non-static) for the async path. */
cm_embed_response_t* cm_openai_decode_embed_body(const char* body, size_t len)
{
    cm_embed_response_t* r = (cm_embed_response_t*)calloc(1, sizeof(*r));
    if (!r)
        return NULL;

    yyjson_doc* doc = cm_json_parse(body, len);
    if (doc) {
        yyjson_val* root = yyjson_doc_get_root(doc);
        r->model = cm_jdup_str(cm_jget(root, "model"));

        /* data[]: [{"object":"embedding","index":N,"embedding":[f,...]}...]
         * Official spec: "index" gives the input position. */
        yyjson_val* data = cm_jget(root, "data");
        if (cm_jis_arr(data) && yyjson_arr_size(data) > 0) {
            size_t count = yyjson_arr_size(data);
            r->count = count;
            yyjson_val* emb0 = cm_jget(cm_jat(data, 0), "embedding");
            if (cm_jis_arr(emb0)) {
                r->dimension = yyjson_arr_size(emb0);
                r->embeddings = (float*)calloc(count * r->dimension, sizeof(float));
            }
            if (r->embeddings) {
                size_t idx, max;
                yyjson_val* entry;
                yyjson_arr_foreach(data, idx, max, entry)
                {
                    long long pos = cm_jint(cm_jget(entry, "index"));
                    if (pos < 0 || (size_t)pos >= count)
                        pos = (long long)idx;
                    yyjson_val* emb = cm_jget(entry, "embedding");
                    if (!cm_jis_arr(emb))
                        continue;
                    size_t ei, emax, n = 0;
                    yyjson_val* f;
                    yyjson_arr_foreach(emb, ei, emax, f)
                    {
                        if (n < r->dimension)
                            r->embeddings[(size_t)pos * r->dimension + n] = (float)cm_jreal(f);
                        n++;
                    }
                }
            }
        }

        /* usage */
        yyjson_val* usage = cm_jget(root, "usage");
        if (cm_jis_obj(usage)) {
            r->usage.prompt_tokens = (uint64_t)cm_juint(cm_jget(usage, "prompt_tokens"));
            r->usage.total_tokens = (uint64_t)cm_juint(cm_jget(usage, "total_tokens"));
            r->usage.available = (r->usage.prompt_tokens || r->usage.total_tokens);
        }
        yyjson_doc_free(doc);
    }
    return r;
}

/* Decode body into cm_rerank_response_t; exposed (non-static) for the async path. */
cm_rerank_response_t* cm_openai_decode_rerank_body(const char* body, size_t len)
{
    cm_rerank_response_t* r = (cm_rerank_response_t*)calloc(1, sizeof(*r));
    if (!r)
        return NULL;

    yyjson_doc* doc = cm_json_parse(body, len);
    if (doc) {
        yyjson_val* root = yyjson_doc_get_root(doc);
        yyjson_val* results = cm_jget(root, "results");
        if (cm_jis_arr(results) && yyjson_arr_size(results) > 0) {
            size_t count = yyjson_arr_size(results);
            r->result_count = count;
            r->results = (cm_rerank_result_t*)calloc(count, sizeof(cm_rerank_result_t));
            if (r->results) {
                size_t idx, max;
                yyjson_val* entry;
                yyjson_arr_foreach(results, idx, max, entry)
                {
                    r->results[idx].index = (int)cm_jint(cm_jget(entry, "index"));
                    r->results[idx].score = (float)cm_jreal(cm_jget(entry, "relevance_score"));
                }
            }
        }
        yyjson_doc_free(doc);
    }

    /* usage: Cohere puts billed units in meta.billed_units; also accept
     * top-level usage for OpenAI-compatible rerank endpoints */
    {
        yyjson_doc* udoc = cm_json_parse(body, len);
        if (udoc) {
            yyjson_val* uroot = yyjson_doc_get_root(udoc);
            yyjson_val* usage = cm_jget(uroot, "usage");
            if (!cm_jis_obj(usage)) {
                yyjson_val* meta = cm_jget(uroot, "meta");
                usage = cm_jget(meta, "billed_units");
            }
            if (cm_jis_obj(usage)) {
                uint64_t tt = (uint64_t)cm_juint(cm_jget(usage, "total_tokens"));
                if (!tt)
                    tt = (uint64_t)cm_juint(cm_jget(usage, "search_units"));
                r->usage.total_tokens = tt;
                r->usage.available = (tt > 0);
            }
            yyjson_doc_free(udoc);
        }
    }
    return r;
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
            error->retry_after_ms = cm_parse_retry_after_ms(&http_resp);
            yyjson_doc* edoc = cm_json_parse(http_resp.body, strlen(http_resp.body));
            if (edoc) {
                yyjson_val* eroot = yyjson_doc_get_root(edoc);
                const char* ms = cm_jstr(cm_jget(eroot, "message"));
                if (!ms)
                    ms = cm_jstr(cm_jget(cm_jget(eroot, "error"), "message"));
                if (ms) {
                    static _Thread_local char err_buf[512];
                    size_t n = strlen(ms);
                    if (n >= sizeof(err_buf))
                        n = sizeof(err_buf) - 1;
                    memcpy(err_buf, ms, n);
                    err_buf[n] = '\0';
                    error->message.data = err_buf;
                    error->message.len = n;
                }
                yyjson_doc_free(edoc);
            }
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    cm_embed_response_t* r = cm_openai_decode_embed_body(http_resp.body, strlen(http_resp.body));
    cm_http_response_free(&http_resp);
    if (!r) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}

/* ==================== Rerank ==================== */

/* Build Cohere Rerank request body.
 * Reference: POST https://api.cohere.ai/v1/rerank  (docs.cohere.com/reference/rerank-1)
 *   {"model":"rerank-v3.5","query":"...","documents":["d1","d2"],
 *    "top_n":N,"return_documents":true} */
static char* build_rerank_body(const cm_rerank_request_t* req, const char* remote_model)
{
    jw_t w;
    if (jw_init(&w) < 0)
        return NULL;
    if (jw_obj_open(&w) < 0)
        goto fail;
    if (jw_key(&w, "model") < 0 || jw_val_cstr(&w, remote_model) < 0)
        goto fail;
    if (jw_key(&w, "query") < 0 || jw_val_str(&w, req->query.data, req->query.len) < 0)
        goto fail;
    if (jw_key(&w, "documents") < 0 || jw_arr_open(&w) < 0)
        goto fail;
    for (size_t i = 0; i < req->document_count; ++i) {
        if (jw_val_str(&w, req->documents[i].data, req->documents[i].len) < 0)
            goto fail;
    }
    if (jw_arr_close(&w) < 0)
        goto fail;
    if (req->top_n > 0) {
        if (jw_key(&w, "top_n") < 0 || jw_val_int(&w, req->top_n) < 0)
            goto fail;
    }
    if (jw_key(&w, "return_documents") < 0 || jw_val_bool(&w, true) < 0)
        goto fail;
    if (jw_obj_close(&w) < 0)
        goto fail;
    return jw_detach(&w);
fail:
    jw_free(&w);
    return NULL;
}

char* cm_test_build_rerank_body(const cm_rerank_request_t* req, const char* remote_model)
{
    return build_rerank_body(req, remote_model);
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
            error->retry_after_ms = cm_parse_retry_after_ms(&http_resp);
            /* Cohere error body: {"message":"..."} */
            yyjson_doc* edoc = cm_json_parse(http_resp.body, strlen(http_resp.body));
            if (edoc) {
                yyjson_val* eroot = yyjson_doc_get_root(edoc);
                const char* ms = cm_jstr(cm_jget(eroot, "message"));
                if (!ms)
                    ms = cm_jstr(cm_jget(cm_jget(eroot, "error"), "message"));
                if (ms) {
                    static _Thread_local char err_buf[512];
                    size_t n = strlen(ms);
                    if (n >= sizeof(err_buf))
                        n = sizeof(err_buf) - 1;
                    memcpy(err_buf, ms, n);
                    err_buf[n] = '\0';
                    error->message.data = err_buf;
                    error->message.len = n;
                }
                yyjson_doc_free(edoc);
            }
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    cm_rerank_response_t* r = cm_openai_decode_rerank_body(http_resp.body, strlen(http_resp.body));
    cm_http_response_free(&http_resp);
    if (!r) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}
