#include "cmod/cm_transport.h"
#include "cmod/cm_error.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

/* Offline tests: validate argument checking and streaming callback plumbing
   without actual network access. */

static int g_chunk_count = 0;
static size_t g_total_bytes = 0;

static int chunk_cb(const char* data, size_t len, void* userdata)
{
    (void)data;
    (void)userdata;
    g_chunk_count++;
    g_total_bytes += len;
    return 0;
}

static int abort_cb(const char* data, size_t len, void* userdata)
{
    (void)data;
    (void)len;
    (void)userdata;
    return 1; /* abort */
}

int main(void)
{
    /* --- Client lifecycle --- */
    cm_http_client_t* cli = cm_http_client_create();
    assert(cli != NULL);

    /* --- Argument validation --- */
    cm_http_response_t resp = {0};
    const char* hdrs[] = {"X-Test: 1", NULL};

    /* NULL client */
    int rc = cm_http_post(NULL,
                          CM_STR_LIT("http://x"),
                          CM_STR_LIT("text/plain"),
                          CM_STR_LIT("{}"),
                          hdrs,
                          1,
                          &resp,
                          1000);
    assert(rc == CM_ERR_INVALID_ARG);

    /* NULL url */
    rc = cm_http_post(
        cli, (cm_str_view_t){0}, CM_STR_LIT("text/plain"), CM_STR_LIT("{}"), hdrs, 1, &resp, 1000);
    assert(rc == CM_ERR_INVALID_ARG);

    /* NULL response */
    rc = cm_http_post(cli,
                      CM_STR_LIT("http://x"),
                      CM_STR_LIT("text/plain"),
                      CM_STR_LIT("{}"),
                      hdrs,
                      1,
                      NULL,
                      1000);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Streaming: NULL chunk_cb --- */
    int status = 0;
    rc = cm_http_post_stream(cli,
                             CM_STR_LIT("http://x"),
                             CM_STR_LIT("application/json"),
                             CM_STR_LIT("{}"),
                             hdrs,
                             1,
                             NULL,
                             NULL,
                             &status,
                             1000);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Streaming to unreachable host should fail gracefully (not crash) --- */
    g_chunk_count = 0;
    g_total_bytes = 0;
    rc = cm_http_post_stream(cli,
                             CM_STR_LIT("http://127.0.0.1:1/none"),
                             CM_STR_LIT("application/json"),
                             CM_STR_LIT("{}"),
                             hdrs,
                             1,
                             chunk_cb,
                             NULL,
                             &status,
                             500);
    /* Expect network error, not a crash */
    assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT);

    /* --- Buffered POST to unreachable host --- */
    rc = cm_http_post(cli,
                      CM_STR_LIT("http://127.0.0.1:1/none"),
                      CM_STR_LIT("application/json"),
                      CM_STR_LIT("{}"),
                      hdrs,
                      1,
                      &resp,
                      500);
    assert(rc == CM_ERR_NETWORK || rc == CM_ERR_TIMEOUT);
    cm_http_response_free(&resp);

    /* --- Response free is safe on zeroed struct --- */
    cm_http_response_t empty = {0};
    cm_http_response_free(&empty);
    cm_http_response_free(NULL);

    cm_http_client_destroy(cli);
    cm_http_client_destroy(NULL);

    printf("test_transport passed.\n");
    return 0;
}
