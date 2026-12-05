#include "cmod/cmod.h"
#include "cmod/cm_sse_parser.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

/* Collect events for verification */
static char g_text[4096];
static size_t g_text_len;
static int g_start_count;
static int g_finish_count;
static int g_usage_count;
static int g_error_count;
static cm_finish_reason_t g_finish_reason;

static cm_stream_action_t on_event(const cm_event_t* ev, void* userdata) {
    (void)userdata;
    switch (ev->type) {
        case CM_EVENT_START:
            g_start_count++;
            break;
        case CM_EVENT_TEXT_DELTA:
            if (g_text_len + ev->as.text.len < sizeof(g_text)) {
                memcpy(g_text + g_text_len, ev->as.text.data, ev->as.text.len);
                g_text_len += ev->as.text.len;
                g_text[g_text_len] = '\0';
            }
            break;
        case CM_EVENT_USAGE:
            g_usage_count++;
            break;
        case CM_EVENT_FINISH:
            g_finish_count++;
            g_finish_reason = ev->as.finish.reason;
            break;
        case CM_EVENT_ERROR:
            g_error_count++;
            break;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

/* SSE parser feeds raw data: lines; we simulate OpenAI SSE format.
   But the parser emits TEXT_DELTA with the raw data payload.
   For this test, we feed SSE directly and verify the parser emits events. */
int main(void) {
    /* --- Test 1: SSE parser with OpenAI-style data --- */
    cm_sse_parser_t* parser = cm_sse_parser_create();
    assert(parser != NULL);

    g_text_len = 0;
    g_start_count = 0;
    g_finish_count = 0;
    g_usage_count = 0;

    const char* sse =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" world\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5,\"total_tokens\":15}}\n\n"
        "data: [DONE]\n\n";

    int consumed = cm_sse_parser_feed(parser, sse, strlen(sse), on_event, NULL);
    assert(consumed == (int)strlen(sse));

    /* Parser emits TEXT_DELTA for each data: line (raw JSON payloads + [DONE]) */
    assert(g_text_len > 0);
    assert(strstr(g_text, "Hello") != NULL);
    assert(strstr(g_text, "world") != NULL);
    assert(strstr(g_text, "[DONE]") != NULL);

    cm_sse_parser_destroy(parser);

    /* --- Test 2: chunked feeding (split mid-line) --- */
    parser = cm_sse_parser_create();
    g_text_len = 0;
    g_text[0] = '\0';

    const char* part1 = "data: {\"choices\":[{\"delta\":{\"conte";
    const char* part2 = "nt\":\"chunked\"}}]}\n\n";

    cm_sse_parser_feed(parser, part1, strlen(part1), on_event, NULL);
    assert(g_text_len == 0); /* no complete line yet */

    cm_sse_parser_feed(parser, part2, strlen(part2), on_event, NULL);
    assert(strstr(g_text, "chunked") != NULL);

    cm_sse_parser_destroy(parser);

    /* --- Test 3: cancel token lifecycle --- */
    cm_cancel_token_t* token = cm_cancel_token_create();
    assert(!cm_cancel_token_is_cancelled(token));
    cm_cancel_token_cancel(token);
    assert(cm_cancel_token_is_cancelled(token));
    cm_cancel_token_destroy(token);

    /* NULL token is not cancelled */
    assert(!cm_cancel_token_is_cancelled(NULL));

    printf("test_stream passed.\n");
    return 0;
}
