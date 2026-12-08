/**
 * @file cm_embedding.h
 * @brief Synchronous and asynchronous embedding and reranking APIs.
 *
 * Provides `cm_embeddings()` / `cm_embeddings_async()` (contiguous matrix
 * storage of embedding vectors) and `cm_rerank()` / `cm_rerank_async()`
 * (relevance-scored document ranking), along with opaque response handles
 * and accessors.
 *
 * @note Supported protocols: OpenAI Chat, Gemini, DashScope, and Ollama for
 *       embeddings; DashScope for reranking (other protocols return
 *       `CM_ERR_UNSUPPORTED`).
 * @note Caller-supplied input arrays and string views must stay valid until
 *       synchronous calls return; async calls deep-copy inputs internally.
 *       Returned vectors, results, usage pointers, and request IDs borrow
 *       from the owning response handle until `*_destroy()`.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_EMBEDDING_H
#define CM_EMBEDDING_H

#include "cm_types.h"
#include "cm_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Embedding Request / Response
 * ======================================================================== */

/**
 * @brief Input request for `cm_embeddings()` and `cm_embeddings_async()`.
 *
 * @note Initialize with `cm_embedding_request_init()` to set `struct_size`.
 */
typedef struct {
    uint32_t struct_size;      /**< ABI size guard; set to `sizeof(cm_embedding_request_t)` by `cm_embedding_request_init()`. */
    cm_str_view_t model_id;    /**< SDK model identifier registered with `CM_CAP_EMBEDDING`. */
    const char *const *inputs; /**< Borrowed array of `input_count` NUL-terminated UTF-8 input strings. */
    size_t input_count;        /**< Number of input strings in `inputs` (must be > 0). */
} cm_embedding_request_t;

/**
 * @brief Initializes a `cm_embedding_request_t` with zeroed fields and ABI size.
 *
 * @param req Embedding request structure to initialize; safe no-op if `NULL`.
 */
CM_API void cm_embedding_request_init(cm_embedding_request_t *req);

/**
 * @brief Flat embedding result descriptor (contiguous vector matrix view).
 *
 * @note `embeddings` points to `embedding_count * dimension` contiguous
 *       `double` values borrowed from the owning response; do not free.
 */
typedef struct {
    uint32_t struct_size;     /**< ABI size guard (`sizeof(cm_embedding_item_t)`). */
    const double *embeddings; /**< Borrowed contiguous row-major array of `embedding_count * dimension` floats. */
    size_t embedding_count;   /**< Number of embedding vectors in `embeddings`. */
    size_t dimension;         /**< Dimensionality (element count) of each embedding vector. */
    cm_usage_t usage;         /**< Token usage reported for the embedding request. */
} cm_embedding_item_t;

/**
 * @brief Opaque handle representing a completed embedding response.
 *
 * Destroy handles returned by `cm_embeddings()` via
 * `cm_embedding_response_destroy()`.
 */
typedef struct cm_embedding_response cm_embedding_response_t;

/**
 * @brief Executes a synchronous embedding generation request.
 *
 * Thread-safe on a started @p client. Validates `CM_CAP_EMBEDDING` and
 * retries conservatively within the client's retry budget.
 *
 * @param client       Started client handle.
 * @param request      Embedding request (`inputs != NULL && input_count > 0`).
 * @param cancel_token Optional cancellation token, or `NULL`.
 * @param response     Output pointer receiving an opaque `cm_embedding_response_t *`
 *                     on `CM_OK` (cleared to `NULL` on entry/error). Free via
 *                     `cm_embedding_response_destroy()`. May be `NULL`.
 * @param error        Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on success, or a `cm_status_t` error code.
 */
CM_API cm_status_t cm_embeddings(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_embedding_response_t **response,
    cm_error_t *error);

/**
 * @brief Completion callback invoked when an async embedding request finishes.
 *
 * @param request  Request handle for the completed operation (valid during callback).
 * @param status   Final operation status (`CM_OK` on success).
 * @param response Borrowed embedding response handle when `status == CM_OK`,
 *                 or `NULL` on failure. Valid ONLY during this callback.
 * @param error    Borrowed error object when `status != CM_OK`, or `NULL` on `CM_OK`.
 *                 Valid ONLY during this callback.
 * @param userdata Opaque context pointer supplied to `cm_embeddings_async()`.
 */
typedef void (*cm_embedding_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_embedding_response_t *response,
    const cm_error_t *error,
    void *userdata);

/**
 * @brief Submits an embedding generation request asynchronously.
 *
 * Deep-copies @p request internally. Drive completion via `cm_client_poll()`
 * or `cm_uv_attach()`.
 *
 * @param client      Started client handle.
 * @param request     Embedding request to deep-copy and enqueue.
 * @param callback    Optional completion callback invoked on the driver/loop thread.
 * @param userdata    Opaque context pointer forwarded to @p callback.
 * @param out_request Optional output receiving a caller-owned `cm_request_t *`
 *                    (release with `cm_request_destroy()`), or `NULL` to let
 *                    the SDK release it automatically on completion.
 * @param error       Optional initialized `cm_error_t` for submission errors.
 * @return `CM_OK` once queued, or a `CM_ERR_*` status on validation/submission error.
 */
CM_API cm_status_t cm_embeddings_async(
    cm_client_t *client,
    const cm_embedding_request_t *request,
    cm_embedding_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

/**
 * @brief Returns the number of embedding vectors in an embedding response.
 *
 * @param response Embedding response handle, or `NULL`.
 * @return Number of vectors, or `0` if @p response is `NULL`.
 */
CM_API size_t cm_embedding_response_get_count(const cm_embedding_response_t *response);

/**
 * @brief Returns the dimensionality of each vector in an embedding response.
 *
 * @param response Embedding response handle, or `NULL`.
 * @return Vector length in `double` elements, or `0` if @p response is `NULL`.
 */
CM_API size_t cm_embedding_response_get_dimension(const cm_embedding_response_t *response);

/**
 * @brief Returns a borrowed pointer to the embedding vector at @p index.
 *
 * @param response Embedding response handle, or `NULL`.
 * @param index    Zero-based input index (`0 <= index < count`).
 * @return Borrowed pointer to `dimension` contiguous `double` elements (valid
 *         until `cm_embedding_response_destroy()`), or `NULL` if @p response
 *         is `NULL`, @p index is out of range, or dimension is `0`.
 */
CM_API const double *cm_embedding_response_get_vector(
    const cm_embedding_response_t *response,
    size_t index);

/**
 * @brief Returns token usage statistics for an embedding response.
 *
 * @param response Embedding response handle, or `NULL`.
 * @return Borrowed pointer to `cm_usage_t` (valid until response destruction),
 *         or `NULL` if @p response is `NULL`.
 */
CM_API const cm_usage_t *cm_embedding_response_get_usage(const cm_embedding_response_t *response);

/**
 * @brief Returns the provider request identifier for an embedding response.
 *
 * @param response Embedding response handle, or `NULL`.
 * @return Non-owning `cm_str_view_t` backed by @p response (valid until
 *         `cm_embedding_response_destroy()`), or `{NULL, 0}` if absent or `NULL`.
 */
CM_API cm_str_view_t cm_embedding_response_get_request_id(const cm_embedding_response_t *response);

/**
 * @brief Destroys an embedding response handle and frees its vector matrix.
 *
 * @param response Embedding response handle to destroy, or `NULL` (safe no-op).
 */
CM_API void cm_embedding_response_destroy(cm_embedding_response_t *response);

/* ========================================================================
 * Rerank Request / Response
 * ======================================================================== */

/**
 * @brief Input request for `cm_rerank()` and `cm_rerank_async()`.
 *
 * @note Initialize with `cm_rerank_request_init()` to set `struct_size`.
 */
typedef struct {
    uint32_t struct_size;         /**< ABI size guard; set to `sizeof(cm_rerank_request_t)` by `cm_rerank_request_init()`. */
    cm_str_view_t model_id;       /**< SDK model identifier registered with `CM_CAP_RERANK`. */
    cm_str_view_t query;          /**< Search query string to rank documents against (non-empty). */
    const char *const *documents; /**< Borrowed array of `document_count` NUL-terminated UTF-8 document strings. */
    size_t document_count;        /**< Number of documents in `documents` (must be > 0). */
    int64_t top_n;                /**< Maximum ranked results to return (`0` lets the provider return all; must be `>= 0`). */
} cm_rerank_request_t;

/**
 * @brief Initializes a `cm_rerank_request_t` with zeroed fields and ABI size.
 *
 * @param req Rerank request structure to initialize; safe no-op if `NULL`.
 */
CM_API void cm_rerank_request_init(cm_rerank_request_t *req);

/**
 * @brief Single ranked document entry returned in a `cm_rerank_response_t`.
 */
typedef struct {
    uint32_t struct_size;   /**< ABI size guard (`sizeof(cm_rerank_result_t)`). */
    size_t document_index;  /**< Zero-based index into the original `cm_rerank_request_t.documents` array. */
    double relevance_score; /**< Provider-assigned relevance score for the document. */
} cm_rerank_result_t;

/**
 * @brief Opaque handle representing a completed rerank response.
 *
 * Destroy handles returned by `cm_rerank()` via `cm_rerank_response_destroy()`.
 */
typedef struct cm_rerank_response cm_rerank_response_t;

/**
 * @brief Executes a synchronous document reranking request.
 *
 * Thread-safe on a started @p client. Validates `CM_CAP_RERANK` and
 * verifies all returned `document_index` values are within bounds.
 *
 * @param client       Started client handle.
 * @param request      Rerank request (`query`, `documents`, `document_count > 0`, `top_n >= 0`).
 * @param cancel_token Optional cancellation token, or `NULL`.
 * @param response     Output pointer receiving an opaque `cm_rerank_response_t *`
 *                     on `CM_OK` (cleared to `NULL` on entry/error). Free via
 *                     `cm_rerank_response_destroy()`. May be `NULL`.
 * @param error        Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on success, or a `cm_status_t` error code.
 */
CM_API cm_status_t cm_rerank(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_rerank_response_t **response,
    cm_error_t *error);

/**
 * @brief Completion callback invoked when an async rerank request finishes.
 *
 * @param request  Request handle for the completed operation (valid during callback).
 * @param status   Final operation status (`CM_OK` on success).
 * @param response Borrowed rerank response handle when `status == CM_OK`,
 *                 or `NULL` on failure. Valid ONLY during this callback.
 * @param error    Borrowed error object when `status != CM_OK`, or `NULL` on `CM_OK`.
 *                 Valid ONLY during this callback.
 * @param userdata Opaque context pointer supplied to `cm_rerank_async()`.
 */
typedef void (*cm_rerank_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_rerank_response_t *response,
    const cm_error_t *error,
    void *userdata);

/**
 * @brief Submits a document reranking request asynchronously.
 *
 * Deep-copies @p request internally. Drive completion via `cm_client_poll()`
 * or `cm_uv_attach()`.
 *
 * @param client      Started client handle.
 * @param request     Rerank request to deep-copy and enqueue.
 * @param callback    Optional completion callback invoked on the driver/loop thread.
 * @param userdata    Opaque context pointer forwarded to @p callback.
 * @param out_request Optional output receiving a caller-owned `cm_request_t *`
 *                    (release with `cm_request_destroy()`), or `NULL` to let
 *                    the SDK release it automatically on completion.
 * @param error       Optional initialized `cm_error_t` for submission errors.
 * @return `CM_OK` once queued, or a `CM_ERR_*` status on validation/submission error.
 */
CM_API cm_status_t cm_rerank_async(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_rerank_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

/**
 * @brief Returns the number of ranked results in a rerank response.
 *
 * @param response Rerank response handle, or `NULL`.
 * @return Number of result entries, or `0` if @p response is `NULL`.
 */
CM_API size_t cm_rerank_response_get_count(const cm_rerank_response_t *response);

/**
 * @brief Returns a borrowed pointer to the ranked result at @p index.
 *
 * @param response Rerank response handle, or `NULL`.
 * @param index    Zero-based rank position (`0 <= index < count`).
 * @return Borrowed pointer to `cm_rerank_result_t` (valid until
 *         `cm_rerank_response_destroy()`), or `NULL` if @p response is `NULL`
 *         or @p index is out of range.
 */
CM_API const cm_rerank_result_t *cm_rerank_response_get_result(
    const cm_rerank_response_t *response,
    size_t index);

/**
 * @brief Returns token usage statistics for a rerank response.
 *
 * @param response Rerank response handle, or `NULL`.
 * @return Borrowed pointer to `cm_usage_t` (valid until response destruction),
 *         or `NULL` if @p response is `NULL`.
 */
CM_API const cm_usage_t *cm_rerank_response_get_usage(const cm_rerank_response_t *response);

/**
 * @brief Returns the provider request identifier for a rerank response.
 *
 * @param response Rerank response handle, or `NULL`.
 * @return Non-owning `cm_str_view_t` backed by @p response (valid until
 *         `cm_rerank_response_destroy()`), or `{NULL, 0}` if absent or `NULL`.
 */
CM_API cm_str_view_t cm_rerank_response_get_request_id(const cm_rerank_response_t *response);

/**
 * @brief Destroys a rerank response handle and frees its results array.
 *
 * @param response Rerank response handle to destroy, or `NULL` (safe no-op).
 */
CM_API void cm_rerank_response_destroy(cm_rerank_response_t *response);

#ifdef __cplusplus
}
#endif

#endif /* CM_EMBEDDING_H */
