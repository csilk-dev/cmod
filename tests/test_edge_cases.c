/**
 * @file test_edge_cases.c
 * @brief Edge-case and robustness tests: empty inputs, malformed JSON,
 *        oversized lines, NULL handling.
 */

#include "cmod/cmod.h"
#include "cmod/cm_sse_parser.h"
#include "cmod/cm_provider.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

static int g_events = 0;
static cm_stream_action_t count_cb(const cm_event_t* ev, void* ud)
{
    (void)ev;
    (void)ud;
    g_events++;
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    /* --- SSE parser: empty input --- */
    cm_sse_parser_t* p = cm_sse_parser_create();
    assert(cm_sse_parser_feed(p, "", 0, count_cb, NULL) == 0);
    assert(cm_sse_parser_feed(p, NULL, 5, count_cb, NULL) == -1);
    assert(cm_sse_parser_feed(NULL, "x", 1, count_cb, NULL) == -1);

    /* --- SSE parser: line without colon is ignored --- */
    g_events = 0;
    assert(cm_sse_parser_feed(p, "garbage_no_colon\n\n", 18, count_cb, NULL) == 18);
    assert(g_events == 0);

    /* --- SSE parser: comment line --- */
    g_events = 0;
    assert(cm_sse_parser_feed(p, ": comment\n\n", 11, count_cb, NULL) == 11);
    assert(g_events == 0);

    /* --- SSE parser: empty data line does not emit (no data accumulated) --- */
    g_events = 0;
    assert(cm_sse_parser_feed(p, "data:\n\n", 7, count_cb, NULL) == 7);
    assert(g_events == 0);

    /* --- SSE parser: data without trailing empty line does not emit yet --- */
    g_events = 0;
    assert(cm_sse_parser_feed(p, "data: pending\n", 14, count_cb, NULL) == 14);
    assert(g_events == 0);
    /* Now the empty line dispatches it */
    assert(cm_sse_parser_feed(p, "\n", 1, count_cb, NULL) == 1);
    assert(g_events == 1);

    /* --- SSE parser: very long line (> line_buf) returns -1 --- */
    {
        char* big = malloc(70000);
        assert(big != NULL);
        memset(big, 'a', 69999);
        big[69999] = '\n';
        int rc = cm_sse_parser_feed(p, big, 70000, count_cb, NULL);
        assert(rc == -1); /* line too long */
        free(big);
    }
    cm_sse_parser_destroy(p);

    /* --- SSE parser: CRLF line endings --- */
    p = cm_sse_parser_create();
    g_events = 0;
    const char* crlf = "data: hello\r\n\r\n";
    assert(cm_sse_parser_feed(p, crlf, strlen(crlf), count_cb, NULL) == (int)strlen(crlf));
    assert(g_events == 1); /* one data line; empty line skipped */
    cm_sse_parser_destroy(p);

    /* --- OpenAI body builder: empty messages --- */
    {
        cm_chat_request_t req = {0};
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("m");
        req.messages = NULL;
        req.message_count = 0;
        char* body = cm_test_build_openai_body(&req);
        assert(body != NULL);
        assert(strstr(body, "\"messages\":[]") != NULL);
        free(body);
    }

    /* --- OpenAI body builder: special chars in text are escaped --- */
    {
        cm_message_t msg;
        cm_content_part_t part;
        cm_message_init(&msg);
        msg.role = CM_ROLE_USER;
        cm_content_part_init(&part);
        part.type = CM_PART_TEXT;
        part.as.text = CM_STR_LIT("quote\"newline\nbackslash\\tab\t");
        msg.parts = &part;
        msg.part_count = 1;

        cm_chat_request_t req = {0};
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("m");
        req.messages = &msg;
        req.message_count = 1;
        char* body = cm_test_build_openai_body(&req);
        assert(body != NULL);
        assert(strstr(body, "quote\\\"newline\\nbackslash\\\\tab\\t") != NULL);
        /* braces balanced */
        int depth = 0;
        for (char* q = body; *q; ++q) {
            if (*q == '{')
                depth++;
            else if (*q == '}')
                depth--;
        }
        assert(depth == 0);
        free(body);
    }

    /* --- Error: strerror for out-of-range code --- */
    assert(strcmp(cm_strerror((cm_status_t)999), "Unknown error") == 0);
    assert(strcmp(cm_strerror(CM_OK), "OK") == 0);

    /* --- cm_str_from_cstr with NULL --- */
    cm_str_view_t v = cm_str_from_cstr(NULL);
    assert(v.data == NULL && v.len == 0);

    /* --- cm_error_cleanup on NULL is safe --- */
    cm_error_cleanup(NULL);
    cm_error_reset(NULL); /* reset calls cleanup, then sets code — check it doesn't crash */

    printf("test_edge_cases passed.\n");
    return 0;
}
