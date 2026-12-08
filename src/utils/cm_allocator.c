/**
 * @file cm_allocator.c
 * @brief Default allocator implementation backed by standard libc heap routines.
 */

#include "cm_allocator.h"
#include <stdlib.h>

/**
 * @brief Allocates memory using standard libc malloc.
 *
 * @param ctx Unused allocator context pointer.
 * @param size Requested allocation size in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
static void *default_malloc(void *ctx, size_t size) {
    (void)ctx;
    /* Normalize zero-byte requests to 1 so malloc never returns ambiguous NULL. */
    if (size == 0) size = 1;
    return malloc(size);
}

/**
 * @brief Resizes an existing allocation using standard libc realloc.
 *
 * @param ctx Unused allocator context pointer.
 * @param ptr Existing allocation pointer, or NULL for a fresh allocation.
 * @param size Requested new size in bytes.
 * @return Pointer to resized memory, or NULL on failure.
 */
static void *default_realloc(void *ctx, void *ptr, size_t size) {
    (void)ctx;
    /* Normalize zero-byte requests to 1 to avoid libc free-on-zero semantics. */
    if (size == 0) size = 1;
    return realloc(ptr, size);
}

/**
 * @brief Frees memory using standard libc free.
 *
 * @param ctx Unused allocator context pointer.
 * @param ptr Pointer previously returned by default_malloc or default_realloc.
 */
static void default_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

/** @brief Singleton default allocator vtable instance. */
static const cm_allocator_t default_allocator = {
    .ctx = NULL,
    .malloc_fn = default_malloc,
    .realloc_fn = default_realloc,
    .free_fn = default_free,
};

/**
 * @brief Returns the library's default libc-backed allocator.
 *
 * @return Pointer to a static, immutable cm_allocator_t instance.
 */
const cm_allocator_t *cm_default_allocator(void) {
    return &default_allocator;
}
