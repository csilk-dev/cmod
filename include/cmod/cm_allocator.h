/**
 * @file cm_allocator.h
 * @brief Custom memory allocator interface for cmod SDK.
 *
 * Allows embedding applications to provide their own memory
 * allocation functions (useful for embedded systems).
 */

#ifndef CMOD_CM_ALLOCATOR_H
#define CMOD_CM_ALLOCATOR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void* (*cm_malloc_fn)(void* ctx, size_t size);
typedef void* (*cm_realloc_fn)(void* ctx, void* ptr, size_t size);
typedef void (*cm_free_fn)(void* ctx, void* ptr);

/** @brief Custom allocator (malloc/realloc/free triple + context). */
/** @brief Custom allocator (malloc/realloc/free + context).  */
/** @brief Custom allocator. */
typedef struct {
    void* ctx;
    cm_malloc_fn malloc_fn;
    cm_realloc_fn realloc_fn;
    cm_free_fn free_fn;
} cm_allocator_t;

/**
 * @brief Default allocator using system malloc/free.
 */
extern const cm_allocator_t cm_default_allocator;

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_ALLOCATOR_H */