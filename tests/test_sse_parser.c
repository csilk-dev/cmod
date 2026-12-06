#include "cmod/cm_sse_parser.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

static int g_event_count = 0;

static cm_stream_action_t on_event(const cm_event_t* event, void* userdata)
{
    (void)userdata;
    g_event_count++;
    if (event->type == CM_EVENT_TEXT_DELTA) {
        assert(event->as.text.data != NULL);
        assert(event->as.text.len > 0);
    }
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    cm_sse_parser_t* parser = cm_sse_parser_create();
    assert(parser != NULL);

    /* Feed a simple SSE data: line */
    const char* sse = "data: Hello\n";
    int consumed = cm_sse_parser_feed(parser, sse, strlen(sse), on_event, NULL);
    assert(consumed > 0);
    assert(g_event_count == 1);

    /* Test chunked input */
    g_event_count = 0;
    const char* chunk1 = "data: Wo";
    consumed = cm_sse_parser_feed(parser, chunk1, strlen(chunk1), on_event, NULL);
    /* Not complete yet - no newline */

    const char* chunk2 = "rld\n";
    consumed = cm_sse_parser_feed(parser, chunk2, strlen(chunk2), on_event, NULL);
    assert(g_event_count == 1);

    cm_sse_parser_destroy(parser);
    printf("test_sse_parser passed.\n");
    return 0;
}