/**
 * @file cm_allocator.h
 * @brief Optional custom memory allocator interface for cmodel.
 *
 * Allows callers to route all internal SDK heap allocations (including
 * `yyjson` JSON arenas, stream framers, request encoding, async deep copies,
 * responses, and error storage) through a user-supplied allocator.
 *
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 * @note When an allocator is passed with any `NULL` function pointer (or a
 *       zero-initialized `cm_allocator_t`), the SDK falls back to
 *       `cm_default_allocator()`.
 */

#ifndef CM_ALLOCATOR_H
#define CM_ALLOCATOR_H

#include "cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Optional custom allocator
 * ======================================================================== */

/**
 * @brief Allocation callback signature matching `malloc` semantics.
 *
 * @param ctx  Opaque user context pointer from `cm_allocator_t.ctx`.
 * @param size Requested allocation size in bytes.
 * @return Pointer to allocated memory, or `NULL` on failure.
 */
typedef void *(*cm_malloc_fn)(void *ctx, size_t size);

/**
 * @brief Reallocation callback signature matching `realloc` semantics.
 *
 * @param ctx  Opaque user context pointer from `cm_allocator_t.ctx`.
 * @param ptr  Existing allocation pointer (or `NULL`).
 * @param size New allocation size in bytes.
 * @return Pointer to reallocated memory, or `NULL` on failure.
 */
typedef void *(*cm_realloc_fn)(void *ctx, void *ptr, size_t size);

/**
 * @brief Deallocation callback signature matching `free` semantics.
 *
 * @param ctx Opaque user context pointer from `cm_allocator_t.ctx`.
 * @param ptr Pointer previously returned by `malloc_fn` or `realloc_fn`
 *            (must safely accept `NULL`).
 */
typedef void  (*cm_free_fn)(void  *ctx, void *ptr);

/**
 * @brief Custom allocator vtable propagated across SDK objects.
 *
 * @note All three function pointers (`malloc_fn`, `realloc_fn`, `free_fn`)
 *       must be non-NULL for the custom allocator to take effect; otherwise
 *       the SDK falls back to `cm_default_allocator()`.
 * @note Thread-safety of the allocator callbacks is the caller's
 *       responsibility when sharing a `cm_client_t` across threads.
 */
typedef struct {
    void *ctx;                /**< Opaque user context forwarded to callbacks. */
    cm_malloc_fn malloc_fn;   /**< Allocation function. */
    cm_realloc_fn realloc_fn; /**< Reallocation function. */
    cm_free_fn  free_fn;      /**< Deallocation function. */
} cm_allocator_t;

/**
 * @brief Returns the SDK's default libc-backed allocator.
 *
 * Uses standard `malloc`, `realloc`, and `free` (clamping `size == 0` to `1`
 * for portable non-NULL zero-byte behavior).
 *
 * @return Pointer to a static, immutable `cm_allocator_t` instance.
 */
CM_API const cm_allocator_t *cm_default_allocator(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_ALLOCATOR_H */
