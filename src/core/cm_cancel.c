#include "cm_cancel.h"
#include "cm_allocator.h"
#include <stdatomic.h>
#include <stdlib.h>

struct cm_cancel_token {
    _Atomic bool cancelled;
    const cm_allocator_t *allocator;
};

cm_cancel_token_t *cm_cancel_token_create(const cm_allocator_t *allocator) {
    if (allocator == NULL || allocator->malloc_fn == NULL ||
        allocator->realloc_fn == NULL || allocator->free_fn == NULL) {
        allocator = cm_default_allocator();
    }

    cm_cancel_token_t *token = allocator->malloc_fn(
        allocator->ctx, sizeof(cm_cancel_token_t));
    if (token == NULL) {
        return NULL;
    }

    atomic_init(&token->cancelled, false);
    token->allocator = allocator;
    return token;
}

void cm_cancel_token_cancel(cm_cancel_token_t *token) {
    if (token == NULL) return;
    atomic_store(&token->cancelled, true);
}

bool cm_cancel_token_is_cancelled(const cm_cancel_token_t *token) {
    if (token == NULL) return false;
    return atomic_load(&token->cancelled);
}

void cm_cancel_token_destroy(cm_cancel_token_t *token) {
    if (token == NULL) return;
    if (token->allocator != NULL && token->allocator->free_fn != NULL) {
        token->allocator->free_fn(token->allocator->ctx, token);
    } else {
        free(token);
    }
}
