/**
 * @file cm_embed.h
 * @brief Embedding and Rerank API for cmod SDK (Phase 4).
 */

#ifndef CMOD_CM_EMBED_H
#define CMOD_CM_EMBED_H

#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_response.h" /* for cm_usage_t */

#ifdef __cplusplus
extern "C" {
#endif

struct cm_client; /* forward */

/* ==================== Embedding ==================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    const cm_str_view_t* inputs; /**< Array of input strings (or single string) */
    size_t input_count;
    int dimensions;                /**< 0 = model default; >0 = reduced dims (text-embedding-3) */
    cm_str_view_t encoding_format; /**< "" or "float" (default) or "base64" */
} cm_embed_request_t;

typedef struct {
    char* model;
    float* embeddings; /**< [input_count * dimension] flattened */
    size_t count;      /**< Number of embeddings (= input_count) */
    size_t dimension;  /**< Dimension per embedding */
    cm_usage_t usage;
} cm_embed_response_t;

void cm_embed_request_init(cm_embed_request_t* req);

/**
 * @brief Compute embeddings for the given inputs.
 */
cm_status_t cm_embed(struct cm_client* client,
                     const cm_embed_request_t* req,
                     cm_embed_response_t** response,
                     cm_error_t* error);

void cm_embed_response_destroy(cm_embed_response_t* resp);

/* ==================== Rerank ==================== */

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    cm_str_view_t query;
    const cm_str_view_t* documents; /**< Array of document strings */
    size_t document_count;
    int top_n; /**< 0 = all */
} cm_rerank_request_t;

typedef struct {
    int index;   /**< Original document index */
    float score; /**< Relevance score */
} cm_rerank_result_t;

typedef struct {
    cm_rerank_result_t* results;
    size_t result_count;
    cm_usage_t usage;
} cm_rerank_response_t;

void cm_rerank_request_init(cm_rerank_request_t* req);

/**
 * @brief Rerank documents by relevance to the query.
 */
cm_status_t cm_rerank(struct cm_client* client,
                      const cm_rerank_request_t* req,
                      cm_rerank_response_t** response,
                      cm_error_t* error);

void cm_rerank_response_destroy(cm_rerank_response_t* resp);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_EMBED_H */
