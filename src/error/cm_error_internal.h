#ifndef CM_ERROR_INTERNAL_H
#define CM_ERROR_INTERNAL_H

#include "cm_error.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void cm_error_set_message_n(cm_error_t *error, const char *msg, size_t len);
void cm_error_set_provider_code_n(cm_error_t *error, const char *code, size_t len);
void cm_error_set_request_id_n(cm_error_t *error, const char *req_id, size_t len);
void cm_error_set_raw_json_n(cm_error_t *error, const char *json, size_t len);
const cm_allocator_t *cm_error_allocator(const cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_ERROR_INTERNAL_H */
