#include "cm_curl_pool.h"
#include <string.h>

struct cm_curl_pool {
    const cm_allocator_t *allocator;
    size_t max_idle;
};

cm_curl_pool_t *cm_curl_pool_create(const cm_allocator_t *allocator,
                                    size_t max_idle,
                                    cm_error_t *error)
{
    const cm_allocator_t *a =
        (allocator != NULL && allocator->malloc_fn != NULL)
            ? allocator : cm_default_allocator();
    cm_curl_pool_t *p = a->malloc_fn(a->ctx, sizeof(*p));
    if (p == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(p, 0, sizeof(*p));
    p->allocator = a;
    p->max_idle = max_idle ? max_idle : 16;
    return p;
}

void cm_curl_pool_destroy(cm_curl_pool_t *pool) {
    if (pool == NULL) return;
    pool->allocator->free_fn(pool->allocator->ctx, pool);
}
