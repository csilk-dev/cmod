#ifndef CM_ERROR_H
#define CM_ERROR_H

#include "cm_types.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 统一错误对象：可清理所有权模型
 *
 * 调用方在栈上声明，cm_error_init() 初始化一次，使用完毕后
 * cm_error_cleanup() 释放内部按需分配的内存。所有 cm_str_view_t
 * 字段均指向 cm_error_t 自身持有的内联缓冲或堆内存，生命周期
 * 完全独立于 client 与 response。
 *
 * 契约：一个 cm_error_t 生命周期内只 init 一次；库内部函数不会对
 * 调用方传入的 error 重新 init（避免丢失调用方自定义分配器的存储）。
 * 若传入未初始化的对象，库仍会安全写入 code/http_status 等字段，
 * 但 message 等字符串字段不会生效（无存储），属调用方误用。
 * ======================================================================== */

typedef struct cm_error_storage cm_error_storage_t; /* 内部不透明存储 */

typedef struct {
    uint32_t struct_size;
    cm_status_t code;
    long http_status;            /* HTTP 状态码，无响应时为 0 */
    cm_str_view_t provider_code; /* 厂商错误码（指向自身存储） */
    cm_str_view_t message;       /* 人类可读消息（指向自身存储） */
    cm_str_view_t request_id;    /* 请求 ID（指向自身存储） */
    int64_t retry_after_ms;      /* 429 时的建议等待时间，0 表示未知 */
    bool retryable;              /* 是否建议重试 */
    cm_str_view_t raw_error_json;/* 原始错误 JSON（调试模式下可用，指向自身存储） */
    cm_error_storage_t *_storage;/* 内部拥有内存与分配器引用 */
} cm_error_t;

/* 初始化错误对象（allocator 可为 NULL，表示使用默认分配器） */
CM_API void cm_error_init(cm_error_t *error, const cm_allocator_t *allocator);

/* 重置错误内容，但保留分配器与存储 */
CM_API void cm_error_reset(cm_error_t *error);

/* 释放内部存储，调用后所有 cm_str_view_t 字段失效 */
CM_API void cm_error_cleanup(cm_error_t *error);

/* 设置错误消息（内部存储拷贝，供各模块调用） */
CM_API void cm_error_set_message(cm_error_t *error, const char *msg);

#ifdef __cplusplus
}
#endif

#endif /* CM_ERROR_H */
