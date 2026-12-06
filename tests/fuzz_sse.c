/**
 * @file fuzz_sse.c
 * @brief libFuzzer harness for the SSE parser — feeds arbitrary bytes in
 *        arbitrary chunk splits, must never crash/hang/leak.
 *
 * Build: clang -fsanitize=fuzzer,address -I include tests/fuzz_sse.c
 *        src/stream/sse_parser.c -o fuzz_sse
 */
#include "cmod/cm_sse_parser.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static cm_stream_action_t sink_cb(const cm_event_t* ev, void* ud)
{
    (void)ev;
    (void)ud;
    return CM_STREAM_CONTINUE;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    cm_sse_parser_t* p = cm_sse_parser_create();
    if (!p)
        return 0;
    /* feed in pseudo-random chunk splits derived from the input itself */
    size_t off = 0;
    while (off < size) {
        size_t remaining = size - off;
        size_t chunk = 1 + (data[off] % 97); /* 1..97 bytes */
        if (chunk > remaining)
            chunk = remaining;
        cm_sse_parser_feed(p, (const char*)data + off, chunk, sink_cb, NULL);
        off += chunk;
    }
    cm_sse_parser_destroy(p);
    return 0;
}
