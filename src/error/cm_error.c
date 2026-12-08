/**
 * @file cm_error.c
 * @brief Error object storage management and lifecycle implementation.
 */

#include "cm_error.h"
#include "cm_allocator.h"
#include <string.h>
#include <stdio.h>

/** @brief Fixed-size inline arena capacity before spilling strings to heap chunks. */
#define CM_ERROR_INLINE_SIZE 256

/** @brief Linked heap overflow chunk for error strings exceeding inline space. */
typedef struct cm_error_chunk {
    struct cm_error_chunk *next; /**< Next allocated overflow chunk, or NULL. */
    char data[];                 /**< Flexible array holding NUL-terminated string bytes. */
} cm_error_chunk_t;

/**
 * @brief Self-contained backing storage for a cm_error_t instance.
 *
 * Uses a bump-allocated inline buffer plus singly-linked overflow chunks so
 * previously stored cm_str_view_t pointers are never invalidated by realloc.
 */
struct cm_error_storage {
    const cm_allocator_t *allocator;     /**< Resolved allocator used for this error. */
    char inline_buf[CM_ERROR_INLINE_SIZE]; /**< Inline bump buffer for small strings. */
    size_t inline_used;                  /**< Bytes consumed in @ref inline_buf. */
    cm_error_chunk_t *chunks;            /**< Head of heap-allocated overflow chunks. */
};

/**
 * @brief Copies a string into error storage without invalidating prior views.
 *
 * @param storage Backing storage arena for the error object.
 * @param src Source character buffer (need not be NUL-terminated).
 * @param len Byte length of @p src.
 * @return Owned string view pointing into @p storage, or {NULL, 0} if empty or OOM.
 */
static cm_str_view_t cm_error_store_str(
    cm_error_storage_t *storage,
    const char *src,
    size_t len)
{
    if (src == NULL || len == 0) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }

    size_t total = len + 1; /* Include NUL terminator for safe debug printing. */
    char *dst;

    if (total <= CM_ERROR_INLINE_SIZE - storage->inline_used) {
        dst = storage->inline_buf + storage->inline_used;
        storage->inline_used += total;
    } else {
        /* Allocate an immutable overflow chunk so existing views never relocate. */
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

/** @brief Initializes an error object and allocates its backing storage. */
void cm_error_init(cm_error_t *error, const cm_allocator_t *allocator) {
    if (error == NULL) return;

    if (allocator == NULL || allocator->malloc_fn == NULL ||
        allocator->realloc_fn == NULL || allocator->free_fn == NULL) {
        allocator = cm_default_allocator();
    }

    cm_error_storage_t *storage = allocator->malloc_fn(
        allocator->ctx, sizeof(cm_error_storage_t));
    if (storage == NULL) {
        /* Extreme OOM fallback: zero the struct to avoid dangling pointers. */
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

/**
 * @brief Frees all heap-allocated overflow string chunks in @p storage.
 *
 * @param storage Storage object whose chunk list will be released and cleared.
 */
static void cm_error_free_chunks(cm_error_storage_t *storage) {
    cm_error_chunk_t *c = storage->chunks;
    while (c != NULL) {
        cm_error_chunk_t *next = c->next;
        storage->allocator->free_fn(storage->allocator->ctx, c);
        c = next;
    }
    storage->chunks = NULL;
}

/** @brief Resets all error fields while retaining the backing storage and allocator. */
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

    /* Clear all cm_str_view_t fields since the underlying storage was wiped. */
    error->provider_code = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->message = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->request_id = (cm_str_view_t){ .data = NULL, .len = 0 };
    error->raw_error_json = (cm_str_view_t){ .data = NULL, .len = 0 };
}

/** @brief Releases all internal storage owned by @p error and clears its fields. */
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

/**
 * @brief Internal helper that stores a string copy into a target view field.
 *
 * @param error Initialized error object.
 * @param field Destination view field inside @p error.
 * @param src Source string bytes.
 * @param len Byte length of @p src.
 */
static void cm_error_set_field(
    cm_error_t *error,
    cm_str_view_t *field,
    const char *src,
    size_t len)
{
    if (error == NULL || error->_storage == NULL) return;
    *field = cm_error_store_str(error->_storage, src, len);
}

/** @brief Copies a NUL-terminated human-readable message into @p error. */
void cm_error_set_message(cm_error_t *error, const char *msg) {
    if (error == NULL) return;
    size_t len = msg ? strlen(msg) : 0;
    cm_error_set_field(error, &error->message, msg, len);
}

/** @brief Sets @p error->message from a length-delimited string. */
void cm_error_set_message_n(cm_error_t *error, const char *msg, size_t len) {
    cm_error_set_field(error, &error->message, msg, len);
}

/** @brief Sets @p error->provider_code from a length-delimited string. */
void cm_error_set_provider_code_n(cm_error_t *error, const char *code, size_t len) {
    cm_error_set_field(error, &error->provider_code, code, len);
}

/** @brief Sets @p error->request_id from a length-delimited string. */
void cm_error_set_request_id_n(cm_error_t *error, const char *req_id, size_t len) {
    cm_error_set_field(error, &error->request_id, req_id, len);
}

/** @brief Sets @p error->raw_error_json from a length-delimited string. */
void cm_error_set_raw_json_n(cm_error_t *error, const char *json, size_t len) {
    cm_error_set_field(error, &error->raw_error_json, json, len);
}

/** @brief Returns the allocator bound to @p error, falling back to the default allocator. */
const cm_allocator_t *cm_error_allocator(const cm_error_t *error) {
    if (error != NULL && error->_storage != NULL && error->_storage->allocator != NULL) {
        return error->_storage->allocator;
    }
    return cm_default_allocator();
}
