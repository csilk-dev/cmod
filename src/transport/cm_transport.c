#include "cm_transport.h"

cm_status_t cm_transport_perform(
    void *pool,
    const cm_http_request_t *req,
    const cm_endpoint_config_t *endpoint,
    cm_cancel_token_t *cancel_token,
    cm_http_response_t *out,
    cm_error_t *error)
{
    (void)pool; (void)req; (void)endpoint; (void)cancel_token; (void)out;
    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "transport not yet implemented");
    }
    return CM_ERR_UNSUPPORTED;
}
