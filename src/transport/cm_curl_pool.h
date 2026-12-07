#ifndef CM_CURL_POOL_INTERNAL_H
#define CM_CURL_POOL_INTERNAL_H

#include "cm_allocator.h"
#include "cm_error.h"
#include <stddef.h>

typedef struct cm_curl_pool cm_curl_pool_t;

cm_curl_pool_t *cm_curl_pool_create(const cm_allocator_t *allocator,
                                    size_t max_idle,
                                    cm_error_t *error);
void cm_curl_pool_destroy(cm_curl_pool_t *pool);

#endif
