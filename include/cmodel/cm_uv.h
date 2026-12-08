#ifndef CM_UV_H
#define CM_UV_H

#include "cm_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 可选 libuv 集成模块（Phase 5，不属于核心必需 API）
 *
 * 将 curl multi 的 socket/timer 事件接入 libuv 事件循环。
 * detach 前必须确保活跃请求已停止或完成迁移。
 * ======================================================================== */

#if !defined(UV_H)
/* 前向声明，避免在公共头中强行拉入 uv.h（支持先/后包含 <uv.h>） */
struct uv_loop_s;
typedef struct uv_loop_s uv_loop_t;
#endif

/* 将 client 附加到 libuv 事件循环 */
CM_API cm_status_t cm_uv_attach(
    cm_client_t *client,
    uv_loop_t *loop,
    cm_error_t *error);

/* 从事件循环分离（先确保活跃请求已停止或完成迁移） */
CM_API cm_status_t cm_uv_detach(
    cm_client_t *client,
    cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_UV_H */
