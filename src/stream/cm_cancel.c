/**
 * @file cm_cancel.c
 * @brief Cancellation token implementation.
 */

#include "cmod/cm_cancel.h"
#include <stdlib.h>

struct cm_cancel_token {
    volatile int cancelled;
};

cm_cancel_token_t* cm_cancel_token_create(void)
{
    return (cm_cancel_token_t*)calloc(1, sizeof(cm_cancel_token_t));
}

void cm_cancel_token_cancel(cm_cancel_token_t* token)
{
    if (token)
        token->cancelled = 1;
}

bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token)
{
    return token ? token->cancelled != 0 : false;
}

void cm_cancel_token_destroy(cm_cancel_token_t* token)
{
    free(token);
}
