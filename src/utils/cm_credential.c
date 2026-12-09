/**
 * @file cm_credential.c
 * @brief Credential provider invocation and secure buffer scrubbing.
 */

#if defined(__APPLE__) && !defined(__STDC_WANT_LIB_EXT1__)
#  define __STDC_WANT_LIB_EXT1__ 1
#endif
#if defined(_WIN32)
#  include <windows.h>
#endif

#include "cm_credential.h"
#include "cm_client.h"
#include "cm_error.h"
#include <string.h>

/** @brief Securely zero @p len bytes at @p ptr using the platform's non-elided primitive. */
void cm_secure_zero(void *ptr, size_t len) {
    if (ptr == NULL || len == 0) return;
#if defined(_WIN32)
    SecureZeroMemory(ptr, len);
#elif defined(CMODEL_HAVE_MEMSET_EXPLICIT)
    memset_explicit(ptr, 0, len);
#elif defined(__APPLE__)
    (void)memset_s(ptr, len, 0, len);
#elif defined(CMODEL_HAVE_EXPLICIT_BZERO)
    explicit_bzero(ptr, len);
#else
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
#endif
}

/** @brief Invokes the endpoint's credential_provider callback into a temporary buffer and scrubs on error. */
cm_status_t cm_credential_fetch(
    const cm_endpoint_config_t *endpoint,
    char *out_buf,
    size_t buf_cap,
    size_t *out_len,
    cm_error_t *error)
{
    if (endpoint == NULL || endpoint->credential_provider == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_AUTH;
            cm_error_set_message(error, "endpoint has no credential_provider");
        }
        return CM_ERR_AUTH;
    }
    if (out_buf == NULL || buf_cap == 0 || out_len == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "invalid credential output buffer");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }
    *out_len = 0;
    cm_status_t rc = endpoint->credential_provider(
        endpoint->credential_userdata,
        endpoint->id,
        out_buf,
        buf_cap,
        out_len);
    if (rc != CM_OK) {
        /* Scrub any partial secret bytes written before the provider failed. */
        cm_secure_zero(out_buf, buf_cap);
        *out_len = 0;
        if (error != NULL) {
            /* Preserve an explicit code/message if the callback already set one. */
            if (error->code == CM_OK) error->code = rc;
            if (error->message.data == NULL) {
                cm_error_set_message(error, "credential_provider failed");
            }
        }
        return rc;
    }
    /* Require strictly less than buf_cap so callers can safely NUL-terminate. */
    if (*out_len >= buf_cap) {
        cm_secure_zero(out_buf, buf_cap);
        *out_len = 0;
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "credential length exceeds buffer capacity");
        }
        return CM_ERR_NO_MEMORY;
    }
    return CM_OK;
}
