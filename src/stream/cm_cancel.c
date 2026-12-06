/**
 * @file cm_cancel.c
 * @brief Cancellation token implementation (thread-safe via C11 atomics).
 */

#include "cmod/cm_cancel.h"
#include <stdlib.h>
#include <stdatomic.h>

struct cm_cancel_token {
    atomic_int cancelled;
};

cm_cancel_token_t* cm_cancel_token_create(void)
{
    cm_cancel_token_t* token = (cm_cancel_token_t*)calloc(1, sizeof(cm_cancel_token_t));
    if (token)
        atomic_init(&token->cancelled, 0);
    return token;
}

void cm_cancel_token_cancel(cm_cancel_token_t* token)
{
    if (token)
        atomic_store_explicit(&token->cancelled, 1, memory_order_release);
}

bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token)
{
    if (!token)
        return false;
    /* Cast away const for atomic load: the atomic object itself is not modified
       in a way that affects logical constness. */
    return atomic_load_explicit((atomic_int*)&token->cancelled, memory_order_acquire) != 0;
}

void cm_cancel_token_destroy(cm_cancel_token_t* token)
{
    free(token);
}
