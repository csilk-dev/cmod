/**
 * @file cm_cancel.h
 * @brief Cancellation token for long-running SDK operations.
 */

#ifndef CMOD_CM_CANCEL_H
#define CMOD_CM_CANCEL_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque cancel token.
 */
typedef struct cm_cancel_token cm_cancel_token_t;

/**
 * @brief Create a cancel token.
 * @return Token handle, or NULL on OOM.
 */
cm_cancel_token_t* cm_cancel_token_create(void);

/**
 * @brief Signal cancellation. Thread-safe.
 * @param token The token (may be NULL).
 */
void cm_cancel_token_cancel(cm_cancel_token_t* token);

/**
 * @brief Check if the token has been cancelled.
 * @param token The token (NULL returns false).
 * @return true if cancelled.
 */
bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token);

/**
 * @brief Destroy a cancel token.
 * @param token The token (may be NULL).
 */
void cm_cancel_token_destroy(cm_cancel_token_t* token);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_CANCEL_H */
