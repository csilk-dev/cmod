#ifndef CM_TRANSPORT_INTERNAL_H
#define CM_TRANSPORT_INTERNAL_H

#include "cm_adapter.h"
#include "cm_cancel.h"
#include "cm_error.h"

/* 同步执行一条内部 HTTP 请求（桩：Phase 1 细化） */
cm_status_t cm_transport_perform(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    cm_http_response_t *out,
    cm_error_t *error);

#endif
