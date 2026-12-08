/**
 * @file cm_error.h
 * @brief Unified error object and cleanable ownership model for cmodel.
 *
 * Callers typically declare `cm_error_t` on the stack, initialize it once
 * with `cm_error_init()`, optionally clear it between calls with
 * `cm_error_reset()`, and release internal storage with `cm_error_cleanup()`.
 *
 * Ownership & lifetime contract:
 * - All `cm_str_view_t` fields (`provider_code`, `message`, `request_id`,
 *   `raw_error_json`) point into `cm_error_t`'s own inline buffer or
 *   allocator-backed chunk list, completely independent of `cm_client_t` or
 *   response handles.
 * - Initialize a `cm_error_t` exactly once before use; internal SDK functions
 *   never re-initialize a caller-provided `cm_error_t` so custom allocator
 *   bindings are preserved.
 * - Passing an uninitialized `cm_error_t` (where `_storage == NULL`) allows
 *   scalar fields such as `code` and `http_status` to be written safely, but
 *   string fields cannot be stored and remain empty.
 * - Credentials are never persisted in `raw_error_json` or `message`.
 *
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_ERROR_H
#define CM_ERROR_H

#include "cm_types.h"
#include "cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Unified error object: cleanable self-owned storage model
 * ======================================================================== */

/**
 * @brief Opaque internal backing storage for `cm_error_t` string fields.
 */
typedef struct cm_error_storage cm_error_storage_t;

/**
 * @brief Structured error context populated by SDK operations.
 *
 * @note Initialize with `cm_error_init()` (`struct_size` is set to
 *       `sizeof(cm_error_t)` for ABI versioning) and free with
 *       `cm_error_cleanup()`.
 */
typedef struct {
    uint32_t struct_size;          /**< ABI size guard; set to `sizeof(cm_error_t)` by `cm_error_init()`. */
    cm_status_t code;              /**< Unified SDK status/error code (`CM_OK` on success). */
    long http_status;              /**< HTTP response status code, or `0` if no HTTP response was received. */
    cm_str_view_t provider_code;   /**< Provider-specific error code string (owned by `_storage`). */
    cm_str_view_t message;         /**< Human-readable diagnostic message (owned by `_storage`). */
    cm_str_view_t request_id;      /**< Server/provider request identifier, if present (owned by `_storage`). */
    int64_t retry_after_ms;        /**< Suggested retry delay in milliseconds (e.g., from HTTP 429 `Retry-After`), or `0` if unknown. */
    bool retryable;                /**< Whether the failure is considered transient/retryable by SDK policy. */
    cm_str_view_t raw_error_json;  /**< Raw provider error JSON payload when available (owned by `_storage`, scrubbed of credentials). */
    cm_error_storage_t *_storage;  /**< Internal opaque storage and allocator reference; do not modify directly. */
} cm_error_t;

/**
 * @brief Initializes a `cm_error_t` and binds its backing allocator.
 *
 * Allocates internal storage via @p allocator (or `cm_default_allocator()`
 * if @p allocator is `NULL` or incomplete) and sets `struct_size` to
 * `sizeof(cm_error_t)`.
 *
 * @param error     Error struct to initialize; safe no-op if `NULL`.
 * @param allocator Optional custom allocator; pass `NULL` for default libc allocator.
 * @note Must be paired with `cm_error_cleanup()` to avoid leaking storage.
 */
CM_API void cm_error_init(cm_error_t *error, const cm_allocator_t *allocator);

/**
 * @brief Clears error fields for reuse while keeping the allocator and storage.
 *
 * Resets `code` to `CM_OK`, `http_status` to `0`, `retry_after_ms` to `0`,
 * `retryable` to `false`, clears all `cm_str_view_t` fields, and frees any
 * overflow heap chunks while preserving the bound allocator.
 *
 * @param error Error struct to reset; safe no-op if `NULL` or uninitialized.
 * @warning Any `cm_str_view_t` values previously read from @p error become
 *          invalid after this call.
 */
CM_API void cm_error_reset(cm_error_t *error);

/**
 * @brief Releases all internal storage owned by a `cm_error_t`.
 *
 * Frees overflow chunks and the `cm_error_storage_t` block using the bound
 * allocator, sets `_storage` to `NULL`, and zeroes all fields.
 *
 * @param error Error struct to clean up; safe no-op if `NULL` or already cleaned.
 * @warning All `cm_str_view_t` fields previously obtained from @p error
 *          become invalid after this call.
 */
CM_API void cm_error_cleanup(cm_error_t *error);

/**
 * @brief Copies a NUL-terminated error message into `error->message`.
 *
 * @param error Target error object (must be initialized via `cm_error_init()`,
 *              or this call is a no-op for the string field).
 * @param msg   NUL-terminated message string to copy, or `NULL` to clear.
 */
CM_API void cm_error_set_message(cm_error_t *error, const char *msg);

#ifdef __cplusplus
}
#endif

#endif /* CM_ERROR_H */
