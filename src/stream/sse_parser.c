/**
 * @file sse_parser.c
 * @brief Server-Sent Events (SSE) parser implementation.
 *
 * Compliant with the SSE spec (https://html.spec.whatwg.org/multipage/server-sent-events.html):
 * - Lines are terminated by \n, \r, or \r\n
 * - Multiple "data:" lines in one event are joined with '\n'
 * - Empty line dispatches the accumulated event
 * - Lines starting with ':' are comments
 * - "event:" and "id:" fields are parsed (event name stored, id stored)
 */

#include "cmod/cm_sse_parser.h"
#include <stdlib.h>
#include <string.h>

#define BUFFER_SIZE 65536

struct cm_sse_parser {
    char line_buf[BUFFER_SIZE];
    size_t line_len;
    char data_buf[BUFFER_SIZE]; /* accumulated data: lines for current event */
    size_t data_len;
    char event_name[128];
    char last_event_id[256];
};

struct cm_sse_parser* cm_sse_parser_create(void)
{
    return calloc(1, sizeof(struct cm_sse_parser));
}

/* Dispatch the accumulated event (called on empty line) */
static void dispatch_event(cm_sse_parser_t* parser, cm_event_callback_fn cb, void* userdata)
{
    if (parser->data_len > 0 && cb) {
        cm_event_t event = {0};
        event.type = CM_EVENT_TEXT_DELTA;
        event.sse_event.data = parser->event_name;
        event.sse_event.len = strlen(parser->event_name);
        event.as.text.data = parser->data_buf;
        event.as.text.len = parser->data_len;
        cb(&event, userdata);
    }
    parser->data_len = 0;
    parser->event_name[0] = '\0';
}

/* Handle one complete line */
static void handle_line(
    const char* line, size_t len, cm_sse_parser_t* parser, cm_event_callback_fn cb, void* userdata)
{
    /* Empty line: dispatch accumulated event */
    if (len == 0) {
        dispatch_event(parser, cb, userdata);
        return;
    }

    /* Comment */
    if (line[0] == ':')
        return;

    /* Parse field: value */
    const char* colon = memchr(line, ':', len);
    const char* field = line;
    size_t field_len = colon ? (size_t)(colon - line) : len;
    const char* value = colon ? colon + 1 : line + len;
    size_t value_len = colon ? len - (size_t)(colon - line) - 1 : 0;

    /* Skip one leading space in value */
    if (value_len > 0 && value[0] == ' ') {
        value++;
        value_len--;
    }

    if (field_len == 4 && memcmp(field, "data", 4) == 0) {
        /* Append to data buffer, separated by \n if not first line */
        if (parser->data_len > 0) {
            if (parser->data_len + 1 >= sizeof(parser->data_buf))
                return; /* overflow: drop */
            parser->data_buf[parser->data_len++] = '\n';
        }
        if (parser->data_len + value_len >= sizeof(parser->data_buf))
            return; /* overflow: drop */
        memcpy(parser->data_buf + parser->data_len, value, value_len);
        parser->data_len += value_len;
    } else if (field_len == 5 && memcmp(field, "event", 5) == 0) {
        size_t n =
            value_len < sizeof(parser->event_name) - 1 ? value_len : sizeof(parser->event_name) - 1;
        memcpy(parser->event_name, value, n);
        parser->event_name[n] = '\0';
    } else if (field_len == 2 && memcmp(field, "id", 2) == 0) {
        size_t n = value_len < sizeof(parser->last_event_id) - 1
                       ? value_len
                       : sizeof(parser->last_event_id) - 1;
        memcpy(parser->last_event_id, value, n);
        parser->last_event_id[n] = '\0';
    }
    /* "retry:" field ignored in Phase 1 */
}

int cm_sse_parser_feed(cm_sse_parser_t* parser,
                       const char* data,
                       size_t len,
                       cm_event_callback_fn callback,
                       void* userdata)
{
    if (!parser || !data)
        return -1;

    for (size_t i = 0; i < len; ++i) {
        char c = data[i];
        if (c == '\n' || c == '\r') {
            /* Line complete (handles \n, \r, \r\n: the \r in \r\n will produce
               an empty line, which dispatches the event — correct per spec
               if we treat \r\n as two terminators only when \r is followed by \n.
               Simpler: treat \r as terminator too, but skip the following \n.) */
            if (c == '\r' && i + 1 < len && data[i + 1] == '\n')
                i++; /* skip the \n of \r\n */
            handle_line(parser->line_buf, parser->line_len, parser, callback, userdata);
            parser->line_len = 0;
        } else if (parser->line_len < sizeof(parser->line_buf) - 1) {
            parser->line_buf[parser->line_len++] = c;
        } else {
            return -1; /* Line too long */
        }
    }

    return (int)len;
}

void cm_sse_parser_destroy(cm_sse_parser_t* parser)
{
    free(parser);
}
