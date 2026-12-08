/* libFuzzer harness for SSE and NDJSON Stream Framer */
#include "cm_stream_framer.h"
#include "cm_error.h"
#include <stddef.h>
#include <stdint.h>

static cm_status_t fuzz_frame_cb(const cm_sse_event_t *ev, void *ud) {
    (void)ev;
    (void)ud;
    return CM_OK;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;

    cm_stream_framing_t mode = (data[0] & 1) ? CM_STREAM_FRAMING_NDJSON : CM_STREAM_FRAMING_SSE;
    size_t chunk_sz = (size_t)(data[1] % 64) + 1;
    const uint8_t *payload = data + 2;
    size_t plen = size - 2;

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_stream_framer_config_t cfg;
    cm_stream_framer_config_init(&cfg);
    cfg.framing = mode;
    cfg.max_event_bytes = 64 * 1024;
    cfg.max_buffer_bytes = 128 * 1024;

    cm_stream_framer_t *framer = cm_stream_framer_create(&cfg, &err);
    if (framer) {
        cm_status_t rc = CM_OK;
        for (size_t off = 0; off < plen; off += chunk_sz) {
            size_t n = (plen - off < chunk_sz) ? (plen - off) : chunk_sz;
            rc = cm_stream_framer_feed(framer, payload + off, n, fuzz_frame_cb, NULL);
            if (rc != CM_OK) break;
        }
        if (rc == CM_OK) {
            cm_stream_framer_flush(framer, fuzz_frame_cb, NULL);
        }
        cm_stream_framer_destroy(framer);
    }

    cm_error_cleanup(&err);
    return 0;
}
