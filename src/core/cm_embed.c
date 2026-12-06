/**
 * @file cm_embed.c
 * @brief Client API for Embedding and Rerank (Phase 4).
 */

#include "cmod/cm_embed.h"
#include "cmod/cm_provider.h"
#include "cm_client_internal.h"
#include <stdlib.h>
#include <string.h>

void cm_embed_request_init(cm_embed_request_t* req)
{
    memset(req, 0, sizeof(*req));
    req->struct_size = sizeof(cm_embed_request_t);
}

void cm_rerank_request_init(cm_rerank_request_t* req)
{
    memset(req, 0, sizeof(*req));
    req->struct_size = sizeof(cm_rerank_request_t);
    req->top_n = 0;
}

void cm_embed_response_destroy(cm_embed_response_t* resp)
{
    if (!resp)
        return;
    free(resp->model);
    free(resp->embeddings);
    free(resp);
}

void cm_rerank_response_destroy(cm_rerank_response_t* resp)
{
    if (!resp)
        return;
    free(resp->results);
    free(resp);
}

cm_status_t cm_embed(struct cm_client* client,
                     const cm_embed_request_t* req,
                     cm_embed_response_t** response,
                     cm_error_t* error)
{
    if (!client || !req || !response || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    error->code = CM_OK;
    *response = NULL;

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

    /* Phase 4: embeddings via OpenAI-compatible protocol only */
    if (ep->protocol != CM_PROTOCOL_OPENAI_CHAT) {
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    int64_t start_ms = cm_now_ms();
    cm_status_t rc = (cm_status_t)openai_http_embed(client->http,
                                                    ep->base_url,
                                                    ep->api_key ? ep->api_key : "",
                                                    req,
                                                    model->remote_model,
                                                    response,
                                                    error);
    cm_client_emit_metrics(
        client, CM_OP_EMBED, req->model_id, ep, 1, start_ms, (int)error->http_status, rc);
    return rc;
}

cm_status_t cm_rerank(struct cm_client* client,
                      const cm_rerank_request_t* req,
                      cm_rerank_response_t** response,
                      cm_error_t* error)
{
    if (!client || !req || !response || !error) {
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }
    error->code = CM_OK;
    *response = NULL;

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

    int64_t start_ms = cm_now_ms();
    cm_status_t rc = (cm_status_t)openai_http_rerank(client->http,
                                                     ep->base_url,
                                                     ep->api_key ? ep->api_key : "",
                                                     req,
                                                     model->remote_model,
                                                     response,
                                                     error);
    cm_client_emit_metrics(
        client, CM_OP_RERANK, req->model_id, ep, 1, start_ms, (int)error->http_status, rc);
    return rc;
}
