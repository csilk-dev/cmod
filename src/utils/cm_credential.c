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
    return endpoint->credential_provider(
        endpoint->credential_userdata,
        endpoint->id,
        out_buf,
        buf_cap,
        out_len);
}
