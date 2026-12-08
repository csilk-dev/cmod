/**
 * @file cm_cancel.c
 * @brief Thread-safe atomic cancellation token implementation.
 */

#include "cm_cancel.h"
#include "cm_allocator.h"
#include <stdatomic.h>
#include <stdlib.h>

/**
 * @brief Internal representation of an atomic cancellation token.
 */
struct cm_cancel_token {
    _Atomic bool cancelled;          /**< Lock-free cancellation flag safe for cross-thread polling. */
    const cm_allocator_t *allocator; /**< Allocator used to allocate and free this token. */
};

/** @brief Create a new cancellation token using a custom or default allocator. */
cm_cancel_token_t *cm_cancel_token_create(const cm_allocator_t *allocator) {
    /* Require a complete vtable before accepting a custom allocator */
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

/** @brief Signal cancellation on @p token (thread-safe and idempotent). */
void cm_cancel_token_cancel(cm_cancel_token_t *token) {
    if (token == NULL) return;
    atomic_store(&token->cancelled, true);
}

/** @brief Query whether cancellation has been requested on @p token (thread-safe). */
bool cm_cancel_token_is_cancelled(const cm_cancel_token_t *token) {
    if (token == NULL) return false;
    return atomic_load(&token->cancelled);
}

/** @brief Destroy a cancellation token using the allocator recorded at creation. */
void cm_cancel_token_destroy(cm_cancel_token_t *token) {
    if (token == NULL) return;
    if (token->allocator != NULL && token->allocator->free_fn != NULL) {
        token->allocator->free_fn(token->allocator->ctx, token);
    } else {
        free(token);
    }
}
