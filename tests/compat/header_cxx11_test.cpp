#include <cmodel/cmodel.h>
#include "cmodel.h"
#include <cstring>

#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
#include <cmodel/cm_uv.h>
#endif

int main() {
    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);

    cm_chat_request_t req;
    cm_chat_request_init(&req);

    cm_str_view_t s = CM_STR_LIT("cxx11-compat");
    if (s.len != 12 || std::strcmp(cm_status_str(CM_OK), "OK") != 0) {
        cm_error_cleanup(&err);
        return 1;
    }

    cm_error_cleanup(&err);
    return 0;
}
