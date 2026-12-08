/**
 * @file cm_embedding.c
 * @brief Synchronous embedding and rerank APIs backed by unified core retry execution.
 *
 * Reuses @c cm_client_exec_sync() for target resolution, credential handling, and retries.
 * Embedding vectors are stored as a single contiguous row-major matrix owned by the response.
 */

#include "cm_client.h"
#include "cm_client_internal.h"
#include "cm_embedding.h"
#include "cm_error.h"
#include <string.h>

/**
 * @brief Internal representation of an opaque embedding response.
 */
struct cm_embedding_response {
    double *vectors;                 /**< Contiguous row-major matrix of size @c count * dimension. */
    size_t count;                    /**< Number of embedding vectors returned. */
    size_t dimension;                /**< Dimensionality of each embedding vector. */
    cm_usage_t usage;                /**< Token usage statistics reported by the provider. */
    char *request_id_buf;            /**< Owned NUL-terminated buffer backing @c request_id. */
    cm_str_view_t request_id;        /**< View of the provider request ID. */
    const cm_allocator_t *allocator; /**< Allocator used for @c vectors, @c request_id_buf, and self. */
};

/**
 * @brief Internal representation of an opaque rerank response.
 */
struct cm_rerank_response {
    cm_rerank_result_t *results;     /**< Owned array of scored document indices. */
    size_t count;                    /**< Number of entries in @c results. */
    cm_usage_t usage;                /**< Token usage statistics reported by the provider. */
    char *request_id_buf;            /**< Owned NUL-terminated buffer backing @c request_id. */
    cm_str_view_t request_id;        /**< View of the provider request ID. */
    const cm_allocator_t *allocator; /**< Allocator used for @c results, @c request_id_buf, and self. */
};

/**
 * @brief Duplicate a @c cm_str_view_t into a standalone NUL-terminated buffer via @p a.
 *
 * @param a        Allocator to use for the new string buffer.
 * @param src      Source string view (no-op returning true if empty/NULL).
 * @param out_buf  Output owned buffer pointer.
 * @param out_view Output view pointing into @p *out_buf.
 * @return true on success, or false on allocation failure.
 */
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

/** @brief Build an embedding response from a decoded @c cm_result_t, transferring vector ownership. */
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
    /* Move ownership of the contiguous vector buffer so cm_result_free() will not free it */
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

/** @brief Zero-initialize a @c cm_embedding_request_t and stamp its ABI @c struct_size. */
void cm_embedding_request_init(cm_embedding_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_embedding_request_t);
}

/** @brief Execute a synchronous embedding request via the unified retry pipeline. */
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

/** @brief Return the number of embedding vectors in @p response. */
size_t cm_embedding_response_get_count(const cm_embedding_response_t *response) {
    return response ? response->count : 0;
}

/** @brief Return the vector dimensionality in @p response. */
size_t cm_embedding_response_get_dimension(const cm_embedding_response_t *response) {
    return response ? response->dimension : 0;
}

/** @brief Return a borrowed pointer to vector row @p index in the contiguous matrix. */
const double *cm_embedding_response_get_vector(
    const cm_embedding_response_t *response, size_t index)
{
    if (!response || !response->vectors || index >= response->count || response->dimension == 0) {
        return NULL;
    }
    return response->vectors + (index * response->dimension);
}

/** @brief Return a borrowed pointer to @p response token usage counters. */
const cm_usage_t *cm_embedding_response_get_usage(const cm_embedding_response_t *response) {
    return response ? &response->usage : NULL;
}

/** @brief Return the provider request ID view owned by @p response. */
cm_str_view_t cm_embedding_response_get_request_id(const cm_embedding_response_t *response) {
    return response ? response->request_id : (cm_str_view_t){0};
}

/** @brief Destroy an embedding response and free its vector matrix via @c response->allocator. */
void cm_embedding_response_destroy(cm_embedding_response_t *response) {
    if (response == NULL) return;
    const cm_allocator_t *a = response->allocator;
    if (response->vectors) a->free_fn(a->ctx, response->vectors);
    if (response->request_id_buf) a->free_fn(a->ctx, response->request_id_buf);
    a->free_fn(a->ctx, response);
}

/** @brief Zero-initialize a @c cm_rerank_request_t and stamp its ABI @c struct_size. */
void cm_rerank_request_init(cm_rerank_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_rerank_request_t);
}

/** @brief Build a rerank response from a decoded @c cm_result_t after validating indices. */
cm_rerank_response_t *cm_rerank_response_from_result(
    const cm_allocator_t *a, cm_result_t *result, size_t document_count,
    cm_status_t *out_rc, cm_error_t *error)
{
    /* Reject untrusted provider indices that exceed the caller's input document slice */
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
    /* Move ownership of the rerank results array so cm_result_free() will not free it */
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

/** @brief Execute a synchronous rerank request via the unified retry pipeline. */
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

    /* Build and validate the public response before freeing result (frees remaining fields) */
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

/** @brief Return the number of rerank results in @p response. */
size_t cm_rerank_response_get_count(const cm_rerank_response_t *response) {
    return response ? response->count : 0;
}

/** @brief Return a borrowed pointer to rerank result @p index, or NULL if out of bounds. */
const cm_rerank_result_t *cm_rerank_response_get_result(
    const cm_rerank_response_t *response, size_t index)
{
    if (!response || !response->results || index >= response->count) return NULL;
    return &response->results[index];
}

/** @brief Return a borrowed pointer to @p response token usage counters. */
const cm_usage_t *cm_rerank_response_get_usage(const cm_rerank_response_t *response) {
    return response ? &response->usage : NULL;
}

/** @brief Return the provider request ID view owned by @p response. */
cm_str_view_t cm_rerank_response_get_request_id(const cm_rerank_response_t *response) {
    return response ? response->request_id : (cm_str_view_t){0};
}

/** @brief Destroy a rerank response and free its results array via @c response->allocator. */
void cm_rerank_response_destroy(cm_rerank_response_t *response) {
    if (response == NULL) return;
    const cm_allocator_t *a = response->allocator;
    if (response->results) a->free_fn(a->ctx, response->results);
    if (response->request_id_buf) a->free_fn(a->ctx, response->request_id_buf);
    a->free_fn(a->ctx, response);
}
