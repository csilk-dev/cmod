#include <cmodel/cmodel.h>
#include "cmodel.h"
#include <stdio.h>
#include <string.h>

#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
#include <cmodel/cm_uv.h>
#endif

int main(void) {
    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);

    cm_str_view_t s = CM_STR_LIT("c11-compat");
    if (s.len != 10 || strcmp(cm_status_str(CM_OK), "OK") != 0 ||
        CMOD_VERSION_MAJOR != 0 || CMOD_VERSION_MINOR != 1 ||
        CMOD_VERSION_PATCH != 0 || strcmp(CMOD_VERSION_STRING, "0.1.0") != 0) {
        cm_error_cleanup(&err);
        return 1;
    }

    cm_error_cleanup(&err);
    return 0;
}
