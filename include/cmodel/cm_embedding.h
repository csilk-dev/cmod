#ifndef CM_EMBEDDING_H
#define CM_EMBEDDING_H

#include "cm_types.h"
#include "cm_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Embedding 请求/响应（Phase 4）
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    const char *const *inputs;   /* UTF-8 文本数组 */
    size_t input_count;
} cm_embedding_request_t;

CM_API void cm_embedding_request_init(cm_embedding_request_t *req);

typedef struct {
    uint32_t struct_size;
    const double *embeddings;    /* 指向 response 内部存储，生命周期与 response 绑定 */
    size_t embedding_count;
    size_t dimension;
    cm_usage_t usage;
} cm_embedding_item_t;

typedef struct cm_embedding_response cm_embedding_response_t;

CM_API cm_status_t cm_embeddings(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_embedding_response_t **response,
    cm_error_t *error);

typedef void (*cm_embedding_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_embedding_response_t *response,
    const cm_error_t *error,
    void *userdata);

CM_API cm_status_t cm_embeddings_async(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_embedding_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

CM_API size_t cm_embedding_response_get_count(const cm_embedding_response_t *response);
CM_API size_t cm_embedding_response_get_dimension(const cm_embedding_response_t *response);
CM_API const double *cm_embedding_response_get_vector(
    const cm_embedding_response_t *response,
    size_t index);
CM_API const cm_usage_t *cm_embedding_response_get_usage(const cm_embedding_response_t *response);
CM_API cm_str_view_t cm_embedding_response_get_request_id(const cm_embedding_response_t *response);

CM_API void cm_embedding_response_destroy(cm_embedding_response_t *response);

/* ========================================================================
 * Rerank 请求/响应（Phase 4）
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    cm_str_view_t query;
    const char *const *documents;
    size_t document_count;
    int64_t top_n;
} cm_rerank_request_t;

CM_API void cm_rerank_request_init(cm_rerank_request_t *req);

typedef struct {
    uint32_t struct_size;
    size_t document_index;
    double relevance_score;
} cm_rerank_result_t;

typedef struct cm_rerank_response cm_rerank_response_t;

CM_API cm_status_t cm_rerank(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_rerank_response_t **response,
    cm_error_t *error);

typedef void (*cm_rerank_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_rerank_response_t *response,
    const cm_error_t *error,
    void *userdata);

CM_API cm_status_t cm_rerank_async(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_rerank_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

CM_API size_t cm_rerank_response_get_count(const cm_rerank_response_t *response);
CM_API const cm_rerank_result_t *cm_rerank_response_get_result(
    const cm_rerank_response_t *response,
    size_t index);
CM_API const cm_usage_t *cm_rerank_response_get_usage(const cm_rerank_response_t *response);
CM_API cm_str_view_t cm_rerank_response_get_request_id(const cm_rerank_response_t *response);

CM_API void cm_rerank_response_destroy(cm_rerank_response_t *response);

#ifdef __cplusplus
}
#endif

#endif /* CM_EMBEDDING_H */
