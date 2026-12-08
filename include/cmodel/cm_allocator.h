#ifndef CM_ALLOCATOR_H
#define CM_ALLOCATOR_H

#include "cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 可选自定义分配器
 * ======================================================================== */

typedef void *(*cm_malloc_fn)(void *ctx, size_t size);
typedef void *(*cm_realloc_fn)(void *ctx, void *ptr, size_t size);
typedef void  (*cm_free_fn)(void  *ctx, void *ptr);

typedef struct {
    void *ctx;
    cm_malloc_fn malloc_fn;
    cm_realloc_fn realloc_fn;
    cm_free_fn  free_fn;
} cm_allocator_t;

/* 返回默认分配器（基于 malloc/realloc/free） */
CM_API const cm_allocator_t *cm_default_allocator(void);

#ifdef __cplusplus
}
#endif

#endif /* CM_ALLOCATOR_H */
