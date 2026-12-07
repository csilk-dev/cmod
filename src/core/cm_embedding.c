/*
 * Embedding / Rerank 统一 API（Phase 4 桩）
 *
 * 公共头 cm_embedding.h 已声明接口；实现在对应协议适配器就绪前
 * 返回 CM_ERR_UNSUPPORTED，保证符号完整可链接（用户代码不会因
 * 缺符号而 dlopen 失败）。
 */
#include "cm_client.h"
#include "cm_embedding.h"
#include "cm_error.h"
#include <string.h>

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
    (void)client; (void)request; (void)cancel_token;
    if (response != NULL) *response = NULL;
    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "cm_embeddings not yet implemented (Phase 4)");
    }
    return CM_ERR_UNSUPPORTED;
}

void cm_embedding_response_destroy(cm_embedding_response_t *response) {
    (void)response; /* 桩：cm_embeddings 必失败，response 恒为 NULL */
}

void cm_rerank_request_init(cm_rerank_request_t *req) {
    if (req == NULL) return;
    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(cm_rerank_request_t);
}

cm_status_t cm_rerank(
    cm_client_t *client,
    const cm_rerank_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_rerank_response_t **response,
    cm_error_t *error)
{
    (void)client; (void)request; (void)cancel_token;
    if (response != NULL) *response = NULL;
    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "cm_rerank not yet implemented (Phase 4)");
    }
    return CM_ERR_UNSUPPORTED;
}

void cm_rerank_response_destroy(cm_rerank_response_t *response) {
    (void)response; /* 桩：cm_rerank 必失败，response 恒为 NULL */
}
