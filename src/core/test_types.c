#include "cmod/cm_types.h"
#include <assert.h>

int main(void)
{
    /* Test CM_STR_LIT macro */
    cm_str_view_t s = CM_STR_LIT("hello");
    assert(s.len == 5);
    assert(s.data[0] == 'h');

    /* Test cm_str_from_cstr */
    cm_str_view_t from_c = cm_str_from_cstr("world");
    assert(from_c.len == 5);

    /* Test NULL input */
    cm_str_view_t null_s = cm_str_from_cstr(NULL);
    assert(null_s.data == NULL);
    assert(null_s.len == 0);

    return 0;
}