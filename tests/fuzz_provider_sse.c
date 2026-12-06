/**
 * @file fuzz_provider_sse.c
 * @brief libFuzzer harness for all provider SSE stream parsers (OpenAI /
 *        Anthropic / Gemini) — arbitrary bytes fed through the real parse
 *        path (SSE parser + yyjson decode + tool assembler). Must never
 *        crash/hang/leak.
 *
 * Build: clang -fsanitize=fuzzer,address,undefined -I include \
 *          tests/fuzz_provider_sse.c src/stream/sse_parser.c \
 *          src/stream/tool_assembly.c src/providers/openai_chat.c \
 *          src/providers/anthropic_messages.c src/providers/gemini_generate.c \
 *          third_party/yyjson/yyjson.c -lcurl -o fuzz_provider_sse
 */
#include "cmod/cmod.h"
#include "cmod/cm_provider.h"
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
    /* NUL-terminate into a heap buffer: parser treats input as C string */
    char* buf = (char*)malloc(size + 1);
    if (!buf)
        return 0;
    memcpy(buf, data, size);
    buf[size] = '\0';

    /* Route by first byte so each run exercises all three parsers */
    uint8_t which = size > 0 ? data[0] : 0;
    if ((which & 3) == 0)
        cm_test_openai_sse_stream(buf, sink_cb, NULL);
    else if ((which & 3) == 1)
        cm_test_anthropic_sse_stream(buf, sink_cb, NULL);
    else if ((which & 3) == 2)
        cm_test_gemini_sse_stream(buf, sink_cb, NULL);
    else {
        cm_test_openai_sse_stream(buf, sink_cb, NULL);
        cm_test_anthropic_sse_stream(buf, sink_cb, NULL);
        cm_test_gemini_sse_stream(buf, sink_cb, NULL);
    }
    free(buf);
    return 0;
}
