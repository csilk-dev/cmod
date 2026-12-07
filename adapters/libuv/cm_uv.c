/* libuv 集成适配模块（Phase 5 桩） */
#include "cm_uv.h"

cm_status_t cm_uv_attach(cm_client_t *client, uv_loop_t *loop, cm_error_t *error) {
    (void)client; (void)loop;
    if (error != NULL) {
        error->code = CM_ERR_UNSUPPORTED;
        cm_error_set_message(error, "libuv adapter not yet implemented (Phase 5)");
    }
    return CM_ERR_UNSUPPORTED;
}

cm_status_t cm_uv_detach(cm_client_t *client, cm_error_t *error) {
    (void)client; (void)error;
    return CM_ERR_UNSUPPORTED;
}
