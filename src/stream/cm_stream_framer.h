#ifndef CM_STREAM_FRAMER_INTERNAL_H
#define CM_STREAM_FRAMER_INTERNAL_H

#include "cm_types.h"
#include "cm_adapter.h"
#include "cm_sse_parser.h"
#include "cm_allocator.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t struct_size;
    cm_stream_framing_t framing;
    size_t max_event_bytes;
    size_t max_buffer_bytes;
    const cm_allocator_t *allocator;
} cm_stream_framer_config_t;

void cm_stream_framer_config_init(cm_stream_framer_config_t *config);

typedef struct cm_stream_framer cm_stream_framer_t;

cm_stream_framer_t *cm_stream_framer_create(
    const cm_stream_framer_config_t *config,
    cm_error_t *error);

void cm_stream_framer_destroy(cm_stream_framer_t *framer);

cm_status_t cm_stream_framer_feed(
    cm_stream_framer_t *framer,
    const void *data,
    size_t len,
    cm_sse_callback_fn callback,
    void *userdata);

cm_status_t cm_stream_framer_flush(
    cm_stream_framer_t *framer,
    cm_sse_callback_fn callback,
    void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_STREAM_FRAMER_INTERNAL_H */
