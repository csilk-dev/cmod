/**
 * @file cm_client_internal.h
 * @brief Internal client contracts shared between core, embedding, and async modules.
 */

#ifndef CM_CLIENT_INTERNAL_H
#define CM_CLIENT_INTERNAL_H

#include "cm_client.h"
#include "cm_embedding.h"
#include "cm_adapter.h"
#include "cm_curl_pool.h"
#include "cm_multi_engine.h"
#include "cm_orchestration_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Resolved routing tuple binding a logical model ID to its endpoint and protocol adapter.
 *
 * All pointers remain valid for the remaining lifetime of the started @c cm_client_t,
 * whose endpoint and model tables are frozen after @c cm_client_start().
 */
typedef struct {
    const cm_model_config_t *model;             /**< Borrowed model configuration entry. */
    const cm_endpoint_config_t *endpoint;       /**< Borrowed endpoint configuration entry. */
    const cm_protocol_adapter_vtable_t *adapter;/**< Protocol adapter vtable for the endpoint. */
} cm_resolved_target_t;

/**
 * @brief Resolve a model ID to its model config, endpoint config, and protocol adapter.
 *
 * Requires @p client to be started and validates that @p required_caps are supported
 * by the target model.
 *
 * @param client        Started client instance.
 * @param model_id      SDK model identifier to look up.
 * @param required_caps Bitmask of capabilities required by the operation.
 * @param out           Output resolved target tuple (borrowed pointers; must not be NULL).
 * @param error         Optional error output populated on failure.
 * @return CM_OK on success, or an error status such as CM_ERR_INVALID_ARGUMENT,
 *         CM_ERR_UNSUPPORTED, or CM_ERR_INTERNAL.
 */
cm_status_t cm_client_resolve_target(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_resolved_target_t *out,
    cm_error_t *error);

/**
 * @brief Validate chat-request features against a model's declared capabilities.
 *
 * Checks tool calling, structured JSON output, and multimodal part types whenever the
 * corresponding capability bits are marked as known in @p caps.
 *
 * @param caps    Model capability bitmap (known and supported bits).
 * @param request Chat request to validate.
 * @param error   Optional error output populated with CM_ERR_UNSUPPORTED on mismatch.
 * @return CM_OK if compatible (or if inputs are NULL), or CM_ERR_UNSUPPORTED.
 */
cm_status_t cm_client_validate_chat_caps(
    const cm_capabilities_t *caps,
    const cm_chat_request_t *request,
    cm_error_t *error);

/**
 * @brief Check whether a client has been started and its configuration tables are frozen.
 *
 * @param client Client instance (may be NULL).
 * @return true if @p client is non-NULL and started; false otherwise.
 */
CM_API bool cm_client_is_started(const cm_client_t *client);

/**
 * @brief Return the effective allocator configured for a client.
 *
 * @param client Client instance (may be NULL).
 * @return Client's custom allocator, or @c cm_default_allocator() when @p client is NULL.
 */
CM_API const cm_allocator_t *cm_client_allocator(const cm_client_t *client);

/**
 * @brief Return the synchronous curl easy-handle pool owned by a client.
 *
 * @param client Client instance (may be NULL).
 * @return Borrowed pool pointer, or NULL if @p client is NULL or not started.
 */
CM_API cm_curl_pool_t *cm_client_pool(const cm_client_t *client);

/**
 * @brief Return the configured maximum non-streaming HTTP response body size in bytes.
 *
 * @param client Client instance (may be NULL).
 * @return Maximum response bytes (0 indicates transport default).
 */
size_t cm_client_max_response_bytes(const cm_client_t *client);

/**
 * @brief Return the effective retry policy for a client, with defaults filled in.
 *
 * @param client Client instance (may be NULL).
 * @return Resolved retry policy structure.
 */
cm_retry_policy_t cm_client_retry_policy(const cm_client_t *client);

/**
 * @brief Fetch the raw credential secret for an endpoint into a caller-supplied buffer.
 *
 * Callers must scrub @p buf with @c memset_explicit() immediately after encoding the
 * request headers/query parameters.
 *
 * @param endpoint Endpoint configuration containing the optional credential provider.
 * @param buf      Destination buffer for the raw secret bytes.
 * @param cap      Capacity of @p buf in bytes.
 * @param out_len  Output length of the fetched secret (0 if no provider is configured).
 * @param error    Optional error output on credential-provider failure.
 * @return CM_OK on success, or an error status from the credential provider.
 */
cm_status_t cm_client_fetch_credential(
    const cm_endpoint_config_t *endpoint,
    char *buf, size_t cap, size_t *out_len,
    cm_error_t *error);

/**
 * @brief Return the multi-engine currently attached to a client, if any.
 *
 * @param client Client instance (may be NULL).
 * @return Borrowed @c cm_multi_engine_t pointer, or NULL if none is attached.
 */
CM_API cm_multi_engine_t *cm_client_get_multi_engine(const cm_client_t *client);

/**
 * @brief Return the client's active multi-engine, lazily creating the built-in poll engine.
 *
 * If an external loop bridge (e.g., libuv) is already attached, that engine is returned.
 * Otherwise, a built-in @c curl_multi_poll engine is created and owned by @p client.
 *
 * @param client Started client instance.
 * @param error  Optional error output on invalid state or allocation failure.
 * @return Borrowed @c cm_multi_engine_t pointer, or NULL on failure.
 */
cm_multi_engine_t *cm_client_get_or_create_poll_engine(cm_client_t *client, cm_error_t *error);

/**
 * @brief Return the opaque external event-loop context attached via @c cm_client_set_loop_bridge().
 *
 * @param client Client instance (may be NULL).
 * @return Borrowed loop context pointer, or NULL if none is attached.
 */
CM_API void *cm_client_get_loop_ctx(const cm_client_t *client);

/**
 * @brief Attach an external event-loop engine and cleanup hook to a client.
 *
 * Transfers responsibility for invoking @p cleanup_fn during @c cm_client_destroy() so
 * loop-bridge state and the multi-engine are torn down before the client is freed.
 *
 * @param client     Client instance (no-op if NULL).
 * @param engine     Multi-engine driven by the external event loop.
 * @param loop_ctx   Opaque event-loop adapter context.
 * @param cleanup_fn Optional teardown callback invoked by @c cm_client_destroy().
 */
CM_API void cm_client_set_loop_bridge(
    cm_client_t *client,
    cm_multi_engine_t *engine,
    void *loop_ctx,
    void (*cleanup_fn)(cm_client_t *));

/**
 * @brief Construct a caller-owned chat response by copying fields from a decoded @c cm_result_t.
 *
 * @param alloc  Allocator for the new response object and its internal string buffers.
 * @param result Decoded adapter result (borrowed; remains owned by caller).
 * @param out_rc Output status code (CM_OK or CM_ERR_NO_MEMORY).
 * @return Newly allocated @c cm_chat_response_t owned by caller, or NULL on failure.
 */
cm_chat_response_t *cm_chat_response_from_result(
    const cm_allocator_t *alloc,
    const cm_result_t *result,
    cm_status_t *out_rc);

/**
 * @brief Construct a caller-owned embedding response from a decoded @c cm_result_t.
 *
 * Transfers ownership of @c result->embeddings into the returned response and sets
 * @c result->embeddings to NULL so @c cm_result_free() will not double-free it.
 *
 * @param alloc  Allocator for the response wrapper and request-ID copy.
 * @param result Decoded adapter result whose embedding matrix is moved out.
 * @param out_rc Output status code (CM_OK or CM_ERR_NO_MEMORY).
 * @return Newly allocated @c cm_embedding_response_t owned by caller, or NULL on failure.
 */
cm_embedding_response_t *cm_embedding_response_from_result(
    const cm_allocator_t *alloc,
    cm_result_t *result,
    cm_status_t *out_rc);

/**
 * @brief Construct a caller-owned rerank response from a decoded @c cm_result_t.
 *
 * Validates that every @c document_index is strictly less than @p document_count, then
 * transfers ownership of @c result->rerank_results into the returned response and sets
 * @c result->rerank_results to NULL.
 *
 * @param alloc          Allocator for the response wrapper and request-ID copy.
 * @param result         Decoded adapter result whose rerank array is moved out.
 * @param document_count Total number of input documents for bounds validation.
 * @param out_rc         Output status code (CM_OK, CM_ERR_PROTOCOL, or CM_ERR_NO_MEMORY).
 * @param error          Optional error output populated on protocol/memory failure.
 * @return Newly allocated @c cm_rerank_response_t owned by caller, or NULL on failure.
 */
cm_rerank_response_t *cm_rerank_response_from_result(
    const cm_allocator_t *alloc,
    cm_result_t *result,
    size_t document_count,
    cm_status_t *out_rc,
    cm_error_t *error);

/**
 * @brief Execute a synchronous non-streaming operation with unified retry orchestration.
 *
 * Resolves the target model/endpoint/adapter, fetches and scrubs credentials, performs
 * HTTP transport with bounded exponential backoff + jitter, and decodes the response
 * into @p out_result (which the caller must release with @c cm_result_free()).
 *
 * @param client        Started client instance.
 * @param model_id      SDK model identifier.
 * @param required_caps Capabilities required by @p op.
 * @param op            Operation descriptor populated in-place with resolved metadata.
 * @param cancel_token  Optional cancellation token checked before send and during backoff.
 * @param out_result    Output decoded result structure (caller must call @c cm_result_free()).
 * @param error         Optional error output populated on failure.
 * @return CM_OK on success, or an error status code.
 */
cm_status_t cm_client_exec_sync(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_operation_t *op,
    cm_cancel_token_t *cancel_token,
    cm_result_t *out_result,
    cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_CLIENT_INTERNAL_H */
