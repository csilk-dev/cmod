/**
 * @file sse_parser.c
 * @brief Server-Sent Events (SSE) parser implementation.
 */

#include "cmod/cm_sse_parser.h"
#include <stdlib.h>
#include <string.h>

#define BUFFER_SIZE 65536

struct cm_sse_parser {
    char buffer[BUFFER_SIZE];
    size_t filled;
    char line_buf[BUFFER_SIZE];
    size_t line_len;
    char last_event_id[256];
};

struct cm_sse_parser* cm_sse_parser_create(void) {
    return calloc(1, sizeof(struct cm_sse_parser));
}

static int decode_sse_line(
    const char* line,
    size_t len,
    cm_sse_parser_t* parser,
    cm_event_callback_fn cb,
    void* userdata
) {
    (void)parser;

    /* Skip comments and empty lines */
    if (len == 0 || line[0] == ':') return 0;

    /* Parse field: value */
    const char* colon = memchr(line, ':', len);
    if (!colon) return 0;

    const char* field = line;
    size_t field_len = colon - line;
    const char* value = colon + 1;
    size_t value_len = len - (colon - line) - 1;

    /* Skip leading space in value */
    if (value_len > 0 && value[0] == ' ') value++;
    value_len = value_len > 0 ? value_len - 1 : 0;

    if (field_len == 4 && memcmp(field, "data", 4) == 0) {
        cm_event_t event = {0};
        event.type = CM_EVENT_TEXT_DELTA;
        event.as.text.data = value;
        event.as.text.len = value_len;
        if (cb) cb(&event, userdata);
    }

    return 0;
}

int cm_sse_parser_feed(
    cm_sse_parser_t* parser,
    const char* data,
    size_t len,
    cm_event_callback_fn callback,
    void* userdata
) {
    if (!parser || !data) return -1;

    size_t processed = 0;
    for (size_t i = 0; i < len && processed < len; ++i) {
        char c = data[i];
        if (c == '\n') {
            /* Line complete */
            int ret = decode_sse_line(parser->line_buf, parser->line_len, parser, callback, userdata);
            if (ret < 0) return -1;
            parser->line_len = 0;
            processed = i + 1;
        } else if (c == '\r') {
            /* Skip \r */
        } else if (parser->line_len < sizeof(parser->line_buf) - 1) {
            parser->line_buf[parser->line_len++] = c;
        }
    }

    /* Copy remaining data to buffer for next call */
    if (parser->filled + (len - processed) < BUFFER_SIZE) {
        memcpy(parser->buffer, data + processed, len - processed);
        parser->filled = len - processed;
    } else {
        return -1; /* Buffer overflow */
    }

    return (int)processed;
}

void cm_sse_parser_destroy(cm_sse_parser_t* parser) {
    free(parser);
}