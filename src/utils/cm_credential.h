#ifndef CM_CREDENTIAL_INTERNAL_H
#define CM_CREDENTIAL_INTERNAL_H

#include "cm_client.h"
#include "cm_error.h"

cm_status_t cm_credential_fetch(
    const cm_endpoint_config_t *endpoint,
    char *out_buf,
    size_t buf_cap,
    size_t *out_len,
    cm_error_t *error);

#endif
