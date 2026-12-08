/*
 * Embedding / Rerank 统一 API 实现（Phase 4）
 * 复用 cm_client_exec_sync 统一重试管线，向量采用连续矩阵布局。
 */
#include "cm_client.h"
#include "cm_client_internal.h"
#include "cm_embedding.h"
#include "cm_error.h"
#include <string.h>

struct cm_embedding_response {
    double *vectors;
    size_t count;
    size_t dimension;
    cm_usage_t usage;
    char *request_id_buf;
    cm_str_view_t request_id;
    const cm_allocator_t *allocator;
};

struct cm_rerank_response {
    cm_rerank_result_t *results;
    size_t count;
    cm_usage_t usage;
    char *request_id_buf;
    cm_str_view_t request_id;
    const cm_allocator_t *allocator;
};

static bool copy_request_id(const cm_allocator_t *a, cm_str_view_t src,
                            char **out_buf, cm_str_view_t *out_view) {
    if (!src.data || src.len == 0) return true;
    char *buf = a->malloc_fn(a->ctx, src.len + 1);
    if (!buf) return false;
    memcpy(buf, src.data, src.len);
    buf[src.len] = '\0';
    *out_buf = buf;
    *out_view = (cm_str_view_t){ .data = buf, .len = src.len };
    return true;
}

cm_embedding_response_t *cm_embedding_response_from_result(
    const cm_allocator_t *a, cm_result_t *result, cm_status_t *out_rc)
{
    struct cm_embedding_response *resp = a->malloc_fn(a->ctx, sizeof(*resp));
    if (resp == NULL) {
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(resp, 0, sizeof(*resp));
    resp->allocator = a;
    resp->count = result->embedding_count;
    resp->dimension = result->embedding_dimension;
    resp->usage = result->usage;
    resp->vectors = result->embeddings;
    result->embeddings = NULL;

    if (!copy_request_id(a, result->request_id, &resp->request_id_buf, &resp->request_id)) {
        cm_embedding_response_destroy(resp);
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    *out_rc = CM_OK;
    return resp;
}

void cm_embedding_request_init(cm_embedding_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_embedding_request_t);
}

cm_status_t cm_embeddings(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_embedding_response_t **response,
    cm_error_t *error)
{
    if (response != NULL) *response = NULL;
    if (request == NULL || request->inputs == NULL || request->input_count == 0) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "embedding request or inputs is NULL/empty");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_operation_t op = {
        .op_type = CM_OP_EMBEDDING,
        .embedding_request = request,
        .cancel_token = cancel_token,
        .stream = false,
    };
    cm_result_t result = {0};
    cm_status_t rc = cm_client_exec_sync(client, request->model_id, CM_CAP_EMBEDDING,
                                         &op, cancel_token, &result, error);
    if (rc != CM_OK) {
        cm_result_free(&result);
        return rc;
    }

    if (response != NULL) {
        cm_status_t build_rc = CM_OK;
        *response = cm_embedding_response_from_result(cm_client_allocator(client), &result, &build_rc);
        if (build_rc != CM_OK) {
            cm_result_free(&result);
            if (error) error->code = build_rc;
            return build_rc;
        }
    }

    cm_result_free(&result);
    return CM_OK;
}

size_t cm_embedding_response_get_count(const cm_embedding_response_t *response) {
    return response ? response->count : 0;
}

size_t cm_embedding_response_get_dimension(const cm_embedding_response_t *response) {
    return response ? response->dimension : 0;
}

const double *cm_embedding_response_get_vector(
    const cm_embedding_response_t *response, size_t index)
{
    if (!response || !response->vectors || index >= response->count || response->dimension == 0) {
        return NULL;
    }
    return response->vectors + (index * response->dimension);
}

const cm_usage_t *cm_embedding_response_get_usage(const cm_embedding_response_t *response) {
    return response ? &response->usage : NULL;
}

cm_str_view_t cm_embedding_response_get_request_id(const cm_embedding_response_t *response) {
    return response ? response->request_id : (cm_str_view_t){0};
}

void cm_embedding_response_destroy(cm_embedding_response_t *response) {
    if (response == NULL) return;
    const cm_allocator_t *a = response->allocator;
    if (response->vectors) a->free_fn(a->ctx, response->vectors);
    if (response->request_id_buf) a->free_fn(a->ctx, response->request_id_buf);
    a->free_fn(a->ctx, response);
}

void cm_rerank_request_init(cm_rerank_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_rerank_request_t);
}

cm_rerank_response_t *cm_rerank_response_from_result(
    const cm_allocator_t *a, cm_result_t *result, size_t document_count,
    cm_status_t *out_rc, cm_error_t *error)
{
    for (size_t i = 0; i < result->rerank_count; i++) {
        if (result->rerank_results[i].document_index >= document_count) {
            if (error != NULL) {
                error->code = CM_ERR_PROTOCOL;
                cm_error_set_message(error, "rerank result document_index out of range");
            }
            *out_rc = CM_ERR_PROTOCOL;
            return NULL;
        }
    }
    struct cm_rerank_response *resp = a->malloc_fn(a->ctx, sizeof(*resp));
    if (resp == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(resp, 0, sizeof(*resp));
    resp->allocator = a;
    resp->count = result->rerank_count;
    resp->usage = result->usage;
    resp->results = result->rerank_results;
    result->rerank_results = NULL;

    if (!copy_request_id(a, result->request_id, &resp->request_id_buf, &resp->request_id)) {
        cm_rerank_response_destroy(resp);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        *out_rc = CM_ERR_NO_MEMORY;
        return NULL;
    }
    *out_rc = CM_OK;
    return resp;
}

cm_status_t cm_rerank(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_rerank_response_t **response,
    cm_error_t *error)
{
    if (response != NULL) *response = NULL;
    if (request == NULL || request->documents == NULL || request->document_count == 0 ||
        request->query.data == NULL || request->query.len == 0 || request->top_n < 0) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "rerank request, query, documents, or top_n is invalid");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    cm_operation_t op = {
        .op_type = CM_OP_RERANK,
        .rerank_request = request,
        .cancel_token = cancel_token,
        .stream = false,
    };
    cm_result_t result = {0};
    cm_status_t rc = cm_client_exec_sync(client, request->model_id, CM_CAP_RERANK,
                                         &op, cancel_token, &result, error);
    if (rc != CM_OK) {
        cm_result_free(&result);
        return rc;
    }

    cm_status_t build_rc = CM_OK;
    cm_rerank_response_t *built = cm_rerank_response_from_result(
        cm_client_allocator(client), &result, request->document_count, &build_rc, error);
    cm_result_free(&result);
    if (build_rc != CM_OK) {
        return build_rc;
    }
    if (response != NULL) {
        *response = built;
    } else {
        cm_rerank_response_destroy(built);
    }
    return CM_OK;
}

size_t cm_rerank_response_get_count(const cm_rerank_response_t *response) {
    return response ? response->count : 0;
}

const cm_rerank_result_t *cm_rerank_response_get_result(
    const cm_rerank_response_t *response, size_t index)
{
    if (!response || !response->results || index >= response->count) return NULL;
    return &response->results[index];
}

const cm_usage_t *cm_rerank_response_get_usage(const cm_rerank_response_t *response) {
    return response ? &response->usage : NULL;
}

cm_str_view_t cm_rerank_response_get_request_id(const cm_rerank_response_t *response) {
    return response ? response->request_id : (cm_str_view_t){0};
}

void cm_rerank_response_destroy(cm_rerank_response_t *response) {
    if (response == NULL) return;
    const cm_allocator_t *a = response->allocator;
    if (response->results) a->free_fn(a->ctx, response->results);
    if (response->request_id_buf) a->free_fn(a->ctx, response->request_id_buf);
    a->free_fn(a->ctx, response);
}
