#include "cm_client.h"
#include "cm_error.h"
#include <string.h>

/*
 * 凭证获取：调用 endpoint 的 credential_provider 回调，
 * 将原始密钥写入临时缓冲。调用方（Core）在 Header 构造完成后
 * 必须使用 memset_explicit 擦除该缓冲。
 */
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
        memset_explicit(out_buf, 0, buf_cap);
        *out_len = 0;
        if (error != NULL) {
            if (error->code == CM_OK) error->code = rc;
            if (error->message.data == NULL) {
                cm_error_set_message(error, "credential_provider failed");
            }
        }
        return rc;
    }
    if (*out_len >= buf_cap) {
        memset_explicit(out_buf, 0, buf_cap);
        *out_len = 0;
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "credential length exceeds buffer capacity");
        }
        return CM_ERR_NO_MEMORY;
    }
    return CM_OK;
}
