/**
 * @file cm_str_view.c
 * @brief String view helpers and status code formatting utilities.
 */

#include "cm_types.h"
#include <string.h>

/** @brief Wraps a NUL-terminated C string in a non-owning cm_str_view_t. */
cm_str_view_t cm_str_from_cstr(const char *s) {
    if (s == NULL) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }
    size_t len = strlen(s);
    return (cm_str_view_t){ .data = s, .len = len };
}

/** @brief Compares two string views for byte-for-byte equality. */
bool cm_str_view_eq(cm_str_view_t a, cm_str_view_t b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        /* Distinguish absent NULL view (data == NULL) from empty string (data != NULL, len == 0). */
        return (a.data == b.data) || (a.data == NULL && b.data == NULL) ||
               (a.data != NULL && b.data != NULL);
    }
    if (a.data == NULL || b.data == NULL) {
        return false;
    }
    return memcmp(a.data, b.data, a.len) == 0;
}

/** @brief Converts a status code to a static human-readable label. */
const char *cm_status_str(cm_status_t status) {
    switch (status) {
        case CM_OK: return "OK";
        case CM_ERR_INVALID_ARGUMENT: return "InvalidArgument";
        case CM_ERR_NO_MEMORY: return "NoMemory";
        case CM_ERR_UNSUPPORTED: return "Unsupported";
        case CM_ERR_NETWORK: return "Network";
        case CM_ERR_TIMEOUT: return "Timeout";
        case CM_ERR_TLS: return "TLS";
        case CM_ERR_AUTH: return "Auth";
        case CM_ERR_RATE_LIMIT: return "RateLimit";
        case CM_ERR_QUOTA: return "Quota";
        case CM_ERR_HTTP: return "HTTP";
        case CM_ERR_PROTOCOL: return "Protocol";
        case CM_ERR_CANCELLED: return "Cancelled";
        case CM_ERR_PROVIDER: return "Provider";
        case CM_ERR_INTERNAL: return "Internal";
        default: return "Unknown";
    }
}
