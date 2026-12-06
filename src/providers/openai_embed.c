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

/* Test hooks */
char* cm_test_build_embed_body(const cm_embed_request_t* req, const char* remote_model)
{
    return build_embed_body(req, remote_model);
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
            const char* ep = cm_find_json_str(http_resp.body, "\"message\"");
            if (ep) {
                static _Thread_local char err_buf[512];
                if (cm_copy_json_str(ep, err_buf, sizeof(err_buf)) >= 0) {
                    error->message.data = err_buf;
                    error->message.len = strlen(err_buf);
                }
            }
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

    /* Parse data[] array of {"object":"embedding","index":N,"embedding":[...]}
     * Official spec: each entry has an "index" field giving input position. */
    const char* data = strstr(body, "\"data\"");
    if (data) {
        data = strchr(data, '[');
        if (data) {
            /* count entries */
            size_t count = 0;
            int depth = 0, in_str = 0, esc = 0;
            const char* p;
            for (p = data; *p; ++p) {
                if (esc) {
                    esc = 0;
                    continue;
                }
                if (in_str) {
                    if (*p == '\\')
                        esc = 1;
                    else if (*p == '"')
                        in_str = 0;
                    continue;
                }
                if (*p == '"') {
                    in_str = 1;
                    continue;
                }
                if (*p == '{') {
                    if (depth == 1)
                        count++;
                    depth++;
                    continue;
                }
                if (*p == '}')
                    depth--;
                if (*p == '[')
                    depth++;
                if (*p == ']') {
                    depth--;
                    if (depth == 0)
                        break;
                }
            }
            r->count = count;

            if (count > 0) {
                /* find dimension from first embedding array */
                const char* emb = strstr(data, "\"embedding\"");
                if (emb) {
                    emb = strchr(emb, '[');
                    if (emb) {
                        r->dimension = count_floats(emb);
                        r->embeddings = (float*)calloc(count * r->dimension, sizeof(float));
                    }
                }
                if (r->embeddings) {
                    /* walk entries, read index, place at that slot */
                    depth = 0;
                    in_str = 0;
                    esc = 0;
                    const char* entry_start = NULL;
                    size_t slot = 0;
                    for (p = data; *p && slot < count; ++p) {
                        if (esc) {
                            esc = 0;
                            continue;
                        }
                        if (in_str) {
                            if (*p == '\\')
                                esc = 1;
                            else if (*p == '"')
                                in_str = 0;
                            continue;
                        }
                        if (*p == '"') {
                            in_str = 1;
                            continue;
                        }
                        if (*p == '{') {
                            depth++;
                            if (depth == 2)
                                entry_start = p;
                            continue;
                        }
                        if (*p == '}') {
                            if (depth == 2 && entry_start) {
                                size_t elen = (size_t)(p - entry_start + 1);
                                char* entry = (char*)malloc(elen + 1);
                                if (entry) {
                                    memcpy(entry, entry_start, elen);
                                    entry[elen] = '\0';
                                    long long idx = (long long)slot;
                                    cm_extract_json_num(entry, "\"index\"", &idx);
                                    const char* ea = strstr(entry, "\"embedding\"");
                                    if (ea && idx >= 0 && (size_t)idx < count) {
                                        ea = strchr(ea, '[');
                                        if (ea)
                                            parse_float_array(ea,
                                                              r->embeddings +
                                                                  (size_t)idx * r->dimension,
                                                              r->dimension);
                                    }
                                    free(entry);
                                }
                                entry_start = NULL;
                                slot++;
                            }
                            depth--;
                            continue;
                        }
                        if (*p == '[')
                            depth++;
                        if (*p == ']') {
                            depth--;
                            if (depth == 0)
                                break;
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
            /* Cohere error body: {"message":"..."} */
            const char* ep = cm_find_json_str(http_resp.body, "\"message\"");
            if (ep) {
                static _Thread_local char err_buf[512];
                if (cm_copy_json_str(ep, err_buf, sizeof(err_buf)) >= 0) {
                    error->message.data = err_buf;
                    error->message.len = strlen(err_buf);
                }
            }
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

    /* Parse Cohere results[]: [{"index":0,"relevance_score":0.99},...]
     * Official schema (docs.cohere.com/reference/rerank-1). Depth-aware scan
     * so nested "document" objects don't break entry counting. */
    const char* results = strstr(body, "\"results\"");
    if (results) {
        results = strchr(results, '[');
        if (results) {
            size_t count = 0;
            int depth = 0, in_str = 0, esc = 0;
            const char* p;
            for (p = results; *p; ++p) {
                if (esc) {
                    esc = 0;
                    continue;
                }
                if (in_str) {
                    if (*p == '\\')
                        esc = 1;
                    else if (*p == '"')
                        in_str = 0;
                    continue;
                }
                if (*p == '"') {
                    in_str = 1;
                    continue;
                }
                if (*p == '{') {
                    if (depth == 1)
                        count++;
                    depth++;
                    continue;
                }
                if (*p == '}')
                    depth--;
                if (*p == '[')
                    depth++;
                if (*p == ']') {
                    depth--;
                    if (depth == 0)
                        break;
                }
            }
            r->result_count = count;
            r->results = (cm_rerank_result_t*)calloc(count ? count : 1, sizeof(cm_rerank_result_t));
            if (r->results && count > 0) {
                depth = 0;
                in_str = 0;
                esc = 0;
                const char* entry_start = NULL;
                size_t i = 0;
                for (p = results; *p && i < count; ++p) {
                    if (esc) {
                        esc = 0;
                        continue;
                    }
                    if (in_str) {
                        if (*p == '\\')
                            esc = 1;
                        else if (*p == '"')
                            in_str = 0;
                        continue;
                    }
                    if (*p == '"') {
                        in_str = 1;
                        continue;
                    }
                    if (*p == '{') {
                        depth++;
                        if (depth == 2)
                            entry_start = p;
                        continue;
                    }
                    if (*p == '}') {
                        if (depth == 2 && entry_start) {
                            size_t elen = (size_t)(p - entry_start + 1);
                            char* entry = (char*)malloc(elen + 1);
                            if (entry) {
                                memcpy(entry, entry_start, elen);
                                entry[elen] = '\0';
                                long long idx = 0;
                                cm_extract_json_num(entry, "\"index\"", &idx);
                                r->results[i].index = (int)idx;
                                const char* sp = strstr(entry, "\"relevance_score\"");
                                if (sp) {
                                    sp = strchr(sp, ':');
                                    if (sp)
                                        r->results[i].score = strtof(sp + 1, NULL);
                                }
                                free(entry);
                            }
                            entry_start = NULL;
                            i++;
                        }
                        depth--;
                        continue;
                    }
                    if (*p == '[')
                        depth++;
                    if (*p == ']') {
                        depth--;
                        if (depth == 0)
                            break;
                    }
                }
            }
        }
    }

    /* usage: Cohere puts billed units in meta.billed_units; also accept
     * top-level usage for OpenAI-compatible rerank endpoints */
    {
        const char* usage = strstr(body, "\"usage\"");
        if (!usage)
            usage = strstr(body, "\"billed_units\"");
        if (usage) {
            long long tt = 0;
            cm_extract_json_num(usage, "\"total_tokens\"", &tt);
            if (!tt)
                cm_extract_json_num(usage, "\"search_units\"", &tt);
            r->usage.total_tokens = (uint64_t)tt;
            r->usage.available = (tt > 0);
        }
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}
