#include "cmod/cm_error.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    /* Check struct_size */
    assert(err.struct_size == sizeof(cm_error_t));
    assert(err.code == CM_OK);
    assert(err.http_status == 0);

    /* Test cm_strerror */
    assert(strcmp(cm_strerror(CM_OK), "OK") == 0);
    assert(strcmp(cm_strerror(CM_ERR_NOMEM), "Out of memory") == 0);
    assert(strcmp(cm_strerror(CM_ERR_TIMEOUT), "Timeout") == 0);

    /* Test reset */
    err.code = CM_ERR_TIMEOUT;
    err.http_status = 504;
    cm_error_reset(&err);
    assert(err.code == CM_OK);

    /* Test cleanup (should not crash) */
    cm_error_cleanup(&err);

    printf("test_error passed.\n");
    return 0;
}