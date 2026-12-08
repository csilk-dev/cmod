/**
 * @file cm_types.h
 * @brief Core visibility macros, non-owning string/byte views, and status codes.
 *
 * Defines `CM_API` symbol export/import attributes, non-owning `cm_str_view_t`
 * and `cm_bytes_view_t` slices, compile-time literal construction, and the
 * unified `cm_status_t` result/error code enumeration.
 *
 * @note Views (`cm_str_view_t` and `cm_bytes_view_t`) are non-owning and are
 *       NOT guaranteed to be NUL-terminated. Always respect `len`.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_TYPES_H
#define CM_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Shared-library symbol visibility macro (C11 / C++11 compatible)
 * ======================================================================== */

/**
 * @def CM_API
 * @brief Symbol export/import linkage annotation for public SDK functions.
 *
 * Resolves to `__declspec(dllexport)` when building a Windows DLL
 * (`CMODEL_BUILDING_DLL`), `__declspec(dllimport)` when consuming a Windows
 * DLL (`CMODEL_USING_DLL`), `__attribute__((visibility("default")))` on
 * GCC/Clang ELF/Mach-O targets, or empty for static builds.
 */
#ifndef CM_API
#  if defined(_WIN32) || defined(__CYGWIN__)
#    if defined(CMODEL_BUILDING_DLL)
#      define CM_API __declspec(dllexport)
#    elif defined(CMODEL_USING_DLL)
#      define CM_API __declspec(dllimport)
#    else
#      define CM_API
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define CM_API __attribute__((visibility("default")))
#  else
#    define CM_API
#  endif
#endif

/* ========================================================================
 * Non-owning string and byte views (not guaranteed NUL-terminated)
 * ======================================================================== */

/**
 * @brief Non-owning UTF-8 / text string slice.
 *
 * @warning `data` is NOT guaranteed to be NUL-terminated and may be `NULL`
 *          when `len == 0`. Caller-supplied views must remain valid for the
 *          duration of synchronous calls; asynchronous APIs deep-copy inputs
 *          internally. Response-returned views borrow from the owning response
 *          handle and become invalid once that handle is destroyed.
 */
typedef struct {
    const char *data; /**< Pointer to character buffer (may be NULL if len is 0). */
    size_t len;       /**< Byte length of the string slice, excluding any NUL byte. */
} cm_str_view_t;

/**
 * @brief Non-owning raw binary byte slice.
 *
 * @warning `data` is NOT owned by this struct and may be `NULL` when
 *          `len == 0`. Callers must keep referenced buffers alive for the
 *          duration of synchronous calls.
 */
typedef struct {
    const void *data; /**< Pointer to raw byte buffer (may be NULL if len is 0). */
    size_t len;       /**< Length of the byte buffer in bytes. */
} cm_bytes_view_t;

/**
 * @def CM_STR_LIT(s)
 * @brief Compile-time safe string-literal view constructor.
 *
 * Concatenates `""` with @p s so non-literal `char *` pointers are rejected
 * at compile time, preventing silent pointer-size truncation via `sizeof`.
 *
 * @param s A C string literal (e.g., `"gpt-4o"`).
 * @return A `cm_str_view_t` covering the literal without its trailing NUL byte.
 */
#ifdef __cplusplus
#define CM_STR_LIT(s) (cm_str_view_t{ ("" s), sizeof("" s) - 1 })
#else
#define CM_STR_LIT(s) ((cm_str_view_t){ .data = ("" s), .len = sizeof("" s) - 1 })
#endif

/**
 * @brief Constructs a `cm_str_view_t` from a NUL-terminated C string at runtime.
 *
 * @param s NUL-terminated C string, or `NULL` (returns `{NULL, 0}`).
 * @return Non-owning `cm_str_view_t` referencing @p s with length `strlen(s)`,
 *         or `{NULL, 0}` if @p s is `NULL`.
 * @note Does not allocate memory; the returned view borrows @p s.
 */
CM_API cm_str_view_t cm_str_from_cstr(const char *s);

/**
 * @brief Compares two `cm_str_view_t` slices for byte-for-byte equality.
 *
 * @param a First string view.
 * @param b Second string view.
 * @return `true` if lengths match and bytes are identical (or both are empty
 *         with matching nullness: both `data == NULL` or both `data != NULL`),
 *         `false` otherwise.
 * @note Distinguishes a null view (`data == NULL, len == 0`) from an empty
 *       non-null string (`data != NULL, len == 0`).
 */
CM_API bool cm_str_view_eq(cm_str_view_t a, cm_str_view_t b);

/* ========================================================================
 * Unified status and error codes
 * ======================================================================== */

/**
 * @brief Unified status codes returned by cmodel SDK functions.
 */
typedef enum {
    CM_OK = 0,               /**< Operation succeeded. */
    CM_ERR_INVALID_ARGUMENT, /**< Invalid argument, unstarted client, or bad config. */
    CM_ERR_NO_MEMORY,        /**< Memory allocation failed. */
    CM_ERR_UNSUPPORTED,      /**< Unsupported protocol, operation, or model capability. */
    CM_ERR_NETWORK,          /**< Transport/socket/DNS network failure. */
    CM_ERR_TIMEOUT,          /**< Connect, request, or stream idle timeout exceeded. */
    CM_ERR_TLS,              /**< TLS handshake or certificate verification failure. */
    CM_ERR_AUTH,             /**< Authentication or authorization failure (e.g., 401/403). */
    CM_ERR_RATE_LIMIT,       /**< Provider rate limit exceeded (e.g., HTTP 429). */
    CM_ERR_QUOTA,            /**< Account quota or billing limit exhausted. */
    CM_ERR_HTTP,             /**< Other non-2xx HTTP status failure. */
    CM_ERR_PROTOCOL,         /**< Malformed provider JSON, SSE/NDJSON frame, or protocol error. */
    CM_ERR_CANCELLED,        /**< Cancelled via cancel token, request cancel, or stream stop. */
    CM_ERR_PROVIDER,         /**< Provider-reported server/business error payload. */
    CM_ERR_INTERNAL          /**< Unexpected internal SDK or dependency error. */
} cm_status_t;

/**
 * @brief Converts a `cm_status_t` code to a static human-readable string.
 *
 * @param status Status code to format.
 * @return Pointer to a static NUL-terminated string literal (e.g., `"OK"`,
 *         `"InvalidArgument"`, or `"Unknown"`). Do not free.
 */
CM_API const char *cm_status_str(cm_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* CM_TYPES_H */
