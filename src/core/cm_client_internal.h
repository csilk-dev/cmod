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

typedef struct {
    const cm_model_config_t *model;
    const cm_endpoint_config_t *endpoint;
    const cm_protocol_adapter_vtable_t *adapter;
} cm_resolved_target_t;

cm_status_t cm_client_resolve_target(
    cm_client_t *client,
    cm_str_view_t model_id,
    cm_capability_bits_t required_caps,
    cm_resolved_target_t *out,
    cm_error_t *error);

cm_status_t cm_client_validate_chat_caps(
    const cm_capabilities_t *caps,
    const cm_chat_request_t *request,
    cm_error_t *error);

CM_API bool cm_client_is_started(const cm_client_t *client);
CM_API const cm_allocator_t *cm_client_allocator(const cm_client_t *client);
CM_API cm_curl_pool_t *cm_client_pool(const cm_client_t *client);
size_t cm_client_max_response_bytes(const cm_client_t *client);
cm_retry_policy_t cm_client_retry_policy(const cm_client_t *client);

cm_status_t cm_client_fetch_credential(
    const cm_endpoint_config_t *endpoint,
    char *buf, size_t cap, size_t *out_len,
    cm_error_t *error);

CM_API cm_multi_engine_t *cm_client_get_multi_engine(const cm_client_t *client);
cm_multi_engine_t *cm_client_get_or_create_poll_engine(cm_client_t *client, cm_error_t *error);
CM_API void *cm_client_get_loop_ctx(const cm_client_t *client);
CM_API void cm_client_set_loop_bridge(
    cm_client_t *client,
    cm_multi_engine_t *engine,
    void *loop_ctx,
    void (*cleanup_fn)(cm_client_t *));

cm_chat_response_t *cm_chat_response_from_result(
    const cm_allocator_t *alloc,
    const cm_result_t *result,
    cm_status_t *out_rc);

cm_embedding_response_t *cm_embedding_response_from_result(
    const cm_allocator_t *alloc,
    cm_result_t *result,
    cm_status_t *out_rc);

cm_rerank_response_t *cm_rerank_response_from_result(
    const cm_allocator_t *alloc,
    cm_result_t *result,
    size_t document_count,
    cm_status_t *out_rc,
    cm_error_t *error);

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
