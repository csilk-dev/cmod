#ifndef CM_SSE_PARSER_INTERNAL_H
#define CM_SSE_PARSER_INTERNAL_H

#include "cm_types.h"
#include "cm_adapter.h"
#include "cm_allocator.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * SSE Parser 配置
 * ======================================================================== */

typedef struct {
    uint32_t struct_size;
    size_t max_event_bytes;   /* 单事件长度上限，0 = 默认 64KB */
    size_t max_buffer_bytes;  /* 累计缓冲上限，0 = 默认 4MB */
    const cm_allocator_t *allocator; /* 可为 NULL，表示默认 */
} cm_sse_parser_config_t;

void cm_sse_parser_config_init(cm_sse_parser_config_t *config);

/* ========================================================================
 * SSE 解析回调：每解析出一个完整事件（按空行边界）调用一次
 * event 的指针指向 parser 内部缓冲，仅在回调期间有效
 * 返回 CM_OK 继续，非 0 中止解析
 * ======================================================================== */

typedef cm_status_t (*cm_sse_callback_fn)(
    const cm_sse_event_t *event,
    void *userdata);

typedef struct cm_sse_parser cm_sse_parser_t;

/* 创建 / 销毁 */
cm_sse_parser_t *cm_sse_parser_create(const cm_sse_parser_config_t *config,
                                      cm_error_t *error);
void cm_sse_parser_destroy(cm_sse_parser_t *parser);

/* 喂入任意网络字节片段；内部完成分帧 */
cm_status_t cm_sse_parser_feed(cm_sse_parser_t *parser,
                               const void *data,
                               size_t len,
                               cm_sse_callback_fn callback,
                               void *userdata);

/* 流结束：冲刷可能未闭合的事件 */
cm_status_t cm_sse_parser_flush(cm_sse_parser_t *parser,
                                cm_sse_callback_fn callback,
                                void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_SSE_PARSER_INTERNAL_H */
