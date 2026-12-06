#include "cmod/cm_error.h"
#include <string.h>
#include <stdlib.h>

static const char* STATUS_MESSAGES[] = {[CM_OK] = "OK",
                                        [CM_ERR_NOMEM] = "Out of memory",
                                        [CM_ERR_INVALID_ARG] = "Invalid argument",
                                        [CM_ERR_HTTP] = "HTTP error",
                                        [CM_ERR_NETWORK] = "Network error",
                                        [CM_ERR_TIMEOUT] = "Timeout",
                                        [CM_ERR_TLS] = "TLS error",
                                        [CM_ERR_AUTH] = "Authentication failed",
                                        [CM_ERR_RATE_LIMIT] = "Rate limited",
                                        [CM_ERR_QUOTA] = "Quota exceeded",
                                        [CM_ERR_CANCELLED] = "Operation cancelled",
                                        [CM_ERR_PROVIDER] = "Provider error"};

void cm_error_init(cm_error_t* err, const void* allocator)
{
    (void)allocator;
    memset(err, 0, sizeof(*err));
    err->struct_size = sizeof(cm_error_t);
    err->code = CM_OK;
}

void cm_error_reset(cm_error_t* err)
{
    if (!err)
        return;
    cm_error_cleanup(err);
    err->code = CM_OK;
}

void cm_error_cleanup(cm_error_t* err)
{
    if (!err)
        return;
    err->message = (cm_str_view_t){0};
    err->provider_code = (cm_str_view_t){0};
    err->request_id = (cm_str_view_t){0};
    err->_storage = NULL;
}

const char* cm_strerror(cm_status_t code)
{
    size_t n = sizeof(STATUS_MESSAGES) / sizeof(STATUS_MESSAGES[0]);
    if (code >= 0 && (size_t)code < n)
        return STATUS_MESSAGES[code];
    return "Unknown error";
}