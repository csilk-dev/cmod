/**
 * @file cm_credential.h
 * @brief Internal credential retrieval helper declarations.
 */

#ifndef CM_CREDENTIAL_INTERNAL_H
#define CM_CREDENTIAL_INTERNAL_H

#include "cm_client.h"
#include "cm_error.h"

/**
 * @brief Fetches an endpoint credential into a caller-supplied temporary buffer.
 *
 * Invokes @p endpoint->credential_provider and validates that the written
 * credential fits strictly within @p buf_cap. On any provider failure or
 * capacity overflow, @p out_buf is scrubbed with memset_explicit() before
 * returning.
 *
 * @invariant On success, the caller must scrub @p out_buf with
 *            memset_explicit() as soon as request headers are constructed.
 *
 * @param endpoint Endpoint configuration holding the credential callback.
 * @param out_buf Caller-owned temporary buffer receiving the raw secret.
 * @param buf_cap Capacity of @p out_buf in bytes (must be > 0).
 * @param out_len Receives the credential byte length on success; reset to 0 on error.
 * @param error Optional initialized error object populated on failure.
 * @return CM_OK on success, CM_ERR_AUTH if no provider is configured,
 *         CM_ERR_INVALID_ARGUMENT on bad output args, CM_ERR_NO_MEMORY if
 *         the credential meets or exceeds @p buf_cap, or the provider's status.
 */
cm_status_t cm_credential_fetch(
    const cm_endpoint_config_t *endpoint,
    char *out_buf,
    size_t buf_cap,
    size_t *out_len,
    cm_error_t *error);

#endif
