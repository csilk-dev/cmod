#ifndef CM_CANCEL_H
#define CM_CANCEL_H

#include "cm_types.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 线程安全的轻量级取消令牌（Phase 1 起支持同步与流式取消）
 * ======================================================================== */

typedef struct cm_cancel_token cm_cancel_token_t;

/* 创建取消令牌（allocator 可为 NULL，表示使用默认分配器） */
CM_API cm_cancel_token_t *cm_cancel_token_create(const cm_allocator_t *allocator);

/* 从任意线程安全地请求取消 */
CM_API void cm_cancel_token_cancel(cm_cancel_token_t *token);

/* 查询是否已取消（线程安全） */
CM_API bool cm_cancel_token_is_cancelled(const cm_cancel_token_t *token);

/* 销毁令牌（传入 NULL 安全，不操作） */
CM_API void cm_cancel_token_destroy(cm_cancel_token_t *token);

#ifdef __cplusplus
}
#endif

#endif /* CM_CANCEL_H */
