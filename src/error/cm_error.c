#include "cm_error.h"
#include "cm_allocator.h"
#include <string.h>
#include <stdio.h>

/* 内部错误存储：自带内存，生命周期独立于 client 与 response */
#define CM_ERROR_INLINE_SIZE 256

typedef struct cm_error_chunk {
    struct cm_error_chunk *next;
    char data[];
} cm_error_chunk_t;

struct cm_error_storage {
    const cm_allocator_t *allocator;
    char inline_buf[CM_ERROR_INLINE_SIZE];
    size_t inline_used;
    cm_error_chunk_t *chunks;
};

/* 将字符串复制到存储中，返回指向存储的 cm_str_view_t（保证已写入视图指针不失效） */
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

    if (total <= CM_ERROR_INLINE_SIZE - storage->inline_used) {
        dst = storage->inline_buf + storage->inline_used;
        storage->inline_used += total;
    } else {
        cm_error_chunk_t *chunk = storage->allocator->malloc_fn(
            storage->allocator->ctx, sizeof(cm_error_chunk_t) + total);
        if (chunk == NULL) {
            return (cm_str_view_t){ .data = NULL, .len = 0 };
        }
        chunk->next = storage->chunks;
        storage->chunks = chunk;
        dst = chunk->data;
    }

    memcpy(dst, src, len);
    dst[len] = '\0';
    return (cm_str_view_t){ .data = dst, .len = len };
}

void cm_error_init(cm_error_t *error, const cm_allocator_t *allocator) {
    if (error == NULL) return;

    if (allocator == NULL || allocator->malloc_fn == NULL ||
        allocator->realloc_fn == NULL || allocator->free_fn == NULL) {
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
    storage->inline_used = 0;
    storage->chunks = NULL;

    memset(error, 0, sizeof(*error));
    error->struct_size = (uint32_t)sizeof(cm_error_t);
    error->code = CM_OK;
    error->http_status = 0;
    error->retry_after_ms = 0;
    error->retryable = false;
    error->_storage = storage;
}

static void cm_error_free_chunks(cm_error_storage_t *storage) {
    cm_error_chunk_t *c = storage->chunks;
    while (c != NULL) {
        cm_error_chunk_t *next = c->next;
        storage->allocator->free_fn(storage->allocator->ctx, c);
        c = next;
    }
    storage->chunks = NULL;
}

void cm_error_reset(cm_error_t *error) {
    if (error == NULL || error->_storage == NULL) return;

    error->code = CM_OK;
    error->http_status = 0;
    error->retry_after_ms = 0;
    error->retryable = false;

    cm_error_storage_t *storage = error->_storage;
    memset(storage->inline_buf, 0, sizeof(storage->inline_buf));
    storage->inline_used = 0;
    cm_error_free_chunks(storage);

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

    cm_error_free_chunks(storage);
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

void cm_error_set_message(cm_error_t *error, const char *msg) {
    if (error == NULL) return;
    size_t len = msg ? strlen(msg) : 0;
    cm_error_set_field(error, &error->message, msg, len);
}

void cm_error_set_message_n(cm_error_t *error, const char *msg, size_t len) {
    cm_error_set_field(error, &error->message, msg, len);
}

void cm_error_set_provider_code_n(cm_error_t *error, const char *code, size_t len) {
    cm_error_set_field(error, &error->provider_code, code, len);
}

void cm_error_set_request_id_n(cm_error_t *error, const char *req_id, size_t len) {
    cm_error_set_field(error, &error->request_id, req_id, len);
}

void cm_error_set_raw_json_n(cm_error_t *error, const char *json, size_t len) {
    cm_error_set_field(error, &error->raw_error_json, json, len);
}

const cm_allocator_t *cm_error_allocator(const cm_error_t *error) {
    if (error != NULL && error->_storage != NULL && error->_storage->allocator != NULL) {
        return error->_storage->allocator;
    }
    return cm_default_allocator();
}
