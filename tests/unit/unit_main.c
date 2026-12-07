#include "cmodel.h"
#include <stdio.h>

int main(void) {
    cm_str_view_t a = CM_STR_LIT("hello");
    cm_str_view_t b = cm_str_from_cstr("hello");
    if (!cm_str_view_eq(a, b)) {
        fprintf(stderr, "str_view_eq failed\n");
        return 1;
    }
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_error_set_message(&err, "test message");
    if (err.message.len != 12) {
        fprintf(stderr, "error message len mismatch\n");
        return 1;
    }
    cm_error_cleanup(&err);

    cm_cancel_token_t *tok = cm_cancel_token_create(NULL);
    if (tok == NULL || cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_cancel(tok);
    if (!cm_cancel_token_is_cancelled(tok)) return 1;
    cm_cancel_token_destroy(tok);

    printf("unit_main: all basic checks passed\n");
    return 0;
}
