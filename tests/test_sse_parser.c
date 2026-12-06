#include "cmod/cm_sse_parser.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

static int g_event_count = 0;
static char g_last_data[4096];
static size_t g_last_len = 0;

static cm_stream_action_t on_event(const cm_event_t* event, void* userdata)
{
    (void)userdata;
    g_event_count++;
    if (event->type == CM_EVENT_TEXT_DELTA) {
        assert(event->as.text.data != NULL);
        assert(event->as.text.len > 0);
        g_last_len =
            event->as.text.len < sizeof(g_last_data) ? event->as.text.len : sizeof(g_last_data) - 1;
        memcpy(g_last_data, event->as.text.data, g_last_len);
        g_last_data[g_last_len] = '\0';
    }
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    cm_sse_parser_t* parser = cm_sse_parser_create();
    assert(parser != NULL);

    /* SSE event: data line + empty line dispatches the event */
    const char* sse = "data: Hello\n\n";
    int consumed = cm_sse_parser_feed(parser, sse, strlen(sse), on_event, NULL);
    assert(consumed == (int)strlen(sse));
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "Hello") == 0);

    /* Test chunked input: split across feeds mid-line and mid-event */
    g_event_count = 0;
    g_last_len = 0;
    const char* chunk1 = "data: Wo";
    consumed = cm_sse_parser_feed(parser, chunk1, strlen(chunk1), on_event, NULL);
    assert(g_event_count == 0); /* no line terminator yet */

    const char* chunk2 = "rld\n"; /* line complete but no empty line yet */
    consumed = cm_sse_parser_feed(parser, chunk2, strlen(chunk2), on_event, NULL);
    assert(g_event_count == 0); /* event not dispatched until empty line */

    const char* chunk3 = "\n"; /* empty line: dispatch */
    consumed = cm_sse_parser_feed(parser, chunk3, strlen(chunk3), on_event, NULL);
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "World") == 0);

    /* Multi-line data: joined with \n per SSE spec */
    g_event_count = 0;
    g_last_len = 0;
    const char* multi = "data: line1\ndata: line2\n\n";
    cm_sse_parser_feed(parser, multi, strlen(multi), on_event, NULL);
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "line1\nline2") == 0);

    /* CRLF line endings */
    g_event_count = 0;
    g_last_len = 0;
    const char* crlf = "data: crlf\r\n\r\n";
    cm_sse_parser_feed(parser, crlf, strlen(crlf), on_event, NULL);
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "crlf") == 0);

    /* Comment lines are ignored */
    g_event_count = 0;
    const char* comment = ": this is a comment\ndata: real\n\n";
    cm_sse_parser_feed(parser, comment, strlen(comment), on_event, NULL);
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "real") == 0);

    /* event: and id: fields parsed without emitting */
    g_event_count = 0;
    const char* with_meta = "event: message\nid: 42\ndata: payload\n\n";
    cm_sse_parser_feed(parser, with_meta, strlen(with_meta), on_event, NULL);
    assert(g_event_count == 1);
    assert(strcmp(g_last_data, "payload") == 0);

    cm_sse_parser_destroy(parser);
    printf("test_sse_parser passed.\n");
    return 0;
}
