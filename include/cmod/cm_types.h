/**
 * @file cm_types.h
 * @brief Core type definitions for cmod SDK.
 *
 * Provides non-owning string views, bytes views, and compile-time
 * string literal macros for C11-compatible API surface.
 */

#ifndef CMOD_CM_TYPES_H
#define CMOD_CM_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Non-owning string view.
 *
 * Does not require NUL termination. Use cm_str_from_cstr() to
 * construct from a regular C string.
 */
typedef struct {
    const char* data; /**< Pointer to string data */
    size_t len;       /**< Length in bytes (not including NUL) */
} cm_str_view_t;

/**
 * @brief Non-owning bytes view.
 */
typedef struct {
    const void* data; /**< Pointer to binary data */
    size_t len;       /**< Length in bytes */
} cm_bytes_view_t;

/**
 * @brief Compile-time string literal macro.
 *
 * Usage: CM_STR_LIT("hello") creates a cm_str_view_t with
 * compile-time known length.
 */
#define CM_STR_LIT(s) ((cm_str_view_t){.data = ("" s), .len = sizeof("" s) - 1})

/**
 * @brief Construct a string view from a null-terminated C string.
 * @param s The C string (may be NULL).
 * @return A string view; .data == NULL and .len == 0 if s is NULL.
 */
static inline cm_str_view_t cm_str_from_cstr(const char* s)
{
    if (!s)
        return (cm_str_view_t){0};
    cm_str_view_t v = {.data = s, .len = 0};
    const char* p = s;
    while (*p++)
        v.len++;
    return v;
}

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TYPES_H */