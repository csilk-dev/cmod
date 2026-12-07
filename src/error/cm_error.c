#include "cm_error.h"
#include "cm_allocator.h"
#include <string.h>
#include <stdio.h>

/* 内部错误存储：自带内存，生命周期独立于 client 与 response */
#define CM_ERROR_INLINE_SIZE 256

struct cm_error_storage {
    const cm_allocator_t *allocator;
    char inline_buf[CM_ERROR_INLINE_SIZE];
    char *heap_buf;
    size_t heap_cap;
    size_t heap_len;
};

/* 将字符串复制到存储中，返回指向存储的 cm_str_view_t */
static cm_str_view_t cm_error_store_str(
    cm_error_storage_t *storage,
    const char *src,
    size_t len)
{
    if (src == NULL || len == 0) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }

    size_t total = len + 1; /* 包含 NUL 终止，方便调试打印 */
    char *dst;

    if (total <= CM_ERROR_INLINE_SIZE && storage->heap_buf == NULL) {
        dst = storage->inline_buf;
    } else {
        if (storage->heap_buf == NULL) {
            /* 尚未分配堆缓冲 */
            size_t cap = total < 1024 ? 1024 : total;
            storage->heap_buf = storage->allocator->malloc_fn(
                storage->allocator->ctx, cap);
            if (storage->heap_buf == NULL) {
                return (cm_str_view_t){ .data = NULL, .len = 0 };
            }
            storage->heap_cap = cap;
            storage->heap_len = 0;
        } else if (storage->heap_len + total > storage->heap_cap) {
            /* 扩容 */
            size_t new_cap = storage->heap_cap * 2;
            while (new_cap < storage->heap_len + total) {
                new_cap *= 2;
            }
            char *new_buf = storage->allocator->realloc_fn(
                storage->allocator->ctx, storage->heap_buf, new_cap);
            if (new_buf == NULL) {
                return (cm_str_view_t){ .data = NULL, .len = 0 };
            }
            storage->heap_buf = new_buf;
            storage->heap_cap = new_cap;
        }
        dst = storage->heap_buf + storage->heap_len;
        storage->heap_len += total;
    }

    memcpy(dst, src, len);
    dst[len] = '\0';
    return (cm_str_view_t){ .data = dst, .len = len };
}

void cm_error_init(cm_error_t *error, const cm_allocator_t *allocator) {
    if (error == NULL) return;

    if (allocator == NULL) {
        allocator = cm_default_allocator();
    }

    cm_error_storage_t *storage = allocator->malloc_fn(
        allocator->ctx, sizeof(cm_error_storage_t));
    if (storage == NULL) {
        /* 极端情况下：至少将结构体置零，避免野指针 */
        memset(error, 0, sizeof(*error));
        error->struct_size = (uint32_t)sizeof(cm_error_t);
        error->_storage = NULL;
        return;
    }

    memset(storage->inline_buf, 0, sizeof(storage->inline_buf));
    storage->allocator = allocator;
    storage->heap_buf = NULL;
    storage->heap_cap = 0;
    storage->heap_len = 0;

    memset(error, 0, sizeof(*error));
    error->struct_size = (uint32_t)sizeof(cm_error_t);
    error->code = CM_OK;
    error->http_status = 0;
    error->retry_after_ms = 0;
    error->retryable = false;
    error->_storage = storage;
}

void cm_error_reset(cm_error_t *error) {
    if (error == NULL || error->_storage == NULL) return;

    error->code = CM_OK;
    error->http_status = 0;
    error->retry_after_ms = 0;
    error->retryable = false;

    cm_error_storage_t *storage = error->_storage;
    memset(storage->inline_buf, 0, sizeof(storage->inline_buf));
    storage->heap_len = 0;

    /* 所有 cm_str_view_t 字段清零，指向失效的旧存储 */
    error->provider_code = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->message = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->request_id = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->raw_error_json = (cm_str_view_t){ .data = NULL, .len = 0 };
}

void cm_error_cleanup(cm_error_t *error) {
    if (error == NULL || error->_storage == NULL) return;

    cm_error_storage_t *storage = error->_storage;
    const cm_allocator_t *allocator = storage->allocator;

    if (storage->heap_buf != NULL && allocator != NULL &&
        allocator->free_fn != NULL) {
        allocator->free_fn(allocator->ctx, storage->heap_buf);
    }

    allocator->free_fn(allocator->ctx, storage);
    error->_storage = NULL;

    error->code = CM_OK;
    error->http_status = 0;
    error->provider_code = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->message = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->request_id = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->raw_error_json = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->retry_after_ms = 0;
    error->retryable = false;
}

/* 内部辅助：设置一个字符串字段（分配存储） */
static void cm_error_set_field(
    cm_error_t *error,
    cm_str_view_t *field,
    const char *src,
    size_t len)
{
    if (error == NULL || error->_storage == NULL) return;
    *field = cm_error_store_str(error->_storage, src, len);
}

/* 公开的设置器，供内部模块调用（声明在 cm_error.h 中若需公开，
   此处保持内部使用，通过 cm_error_reset + 直接字段赋值即可） */

/* 设置错误信息的便捷函数（内部使用） */
void cm_error_set_message(cm_error_t *error, const char *msg) {
    if (error == NULL) return;
    size_t len = msg ? strlen(msg) : 0;
    cm_error_set_field(error, &error->message, msg, len);
}
