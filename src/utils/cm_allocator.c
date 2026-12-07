#include "cm_allocator.h"
#include <stdlib.h>

static void *default_malloc(void *ctx, size_t size) {
    (void)ctx;
    if (size == 0) size = 1;
    return malloc(size);
}

static void *default_realloc(void *ctx, void *ptr, size_t size) {
    (void)ctx;
    if (size == 0) size = 1;
    return realloc(ptr, size);
}

static void default_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static const cm_allocator_t default_allocator = {
    .ctx = NULL,
    .malloc_fn = default_malloc,
    .realloc_fn = default_realloc,
    .free_fn = default_free,
};

const cm_allocator_t *cm_default_allocator(void) {
    return &default_allocator;
}
