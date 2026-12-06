/**
 * @file test_oom.c
 * @brief OOM fault-injection tests using linker --wrap=malloc/calloc/realloc.
 *
 * Each allocation is counted; when the count reaches g_fail_at, the
 * allocation returns NULL to simulate OOM. We verify that all SDK
 * entry points handle OOM gracefully (no crash, correct error code).
 *
 * Build: linked with -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc
 */

#define _GNU_SOURCE
#include "cmod/cmod.h"
#include "cmod/cm_sse_parser.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

/* ---- wrapped allocators ---- */
extern void* __real_malloc(size_t);
extern void* __real_calloc(size_t, size_t);
extern void* __real_realloc(void*, size_t);

static long g_alloc_count = 0;
static long g_fail_at = -1; /* -1 = never fail */

void* __wrap_malloc(size_t size)
{
    g_alloc_count++;
    if (g_fail_at >= 0 && g_alloc_count > g_fail_at)
        return NULL;
    return __real_malloc(size);
}

void* __wrap_calloc(size_t n, size_t size)
{
    g_alloc_count++;
    if (g_fail_at >= 0 && g_alloc_count > g_fail_at)
        return NULL;
    return __real_calloc(n, size);
}

void* __wrap_realloc(void* ptr, size_t size)
{
    g_alloc_count++;
    if (g_fail_at >= 0 && g_alloc_count > g_fail_at)
        return NULL;
    return __real_realloc(ptr, size);
}

static void reset_oom(long fail_at)
{
    g_alloc_count = 0;
    g_fail_at = fail_at;
}

int main(void)
{
    cm_error_t err;

    /* --- OOM during client creation --- */
    for (long n = 0; n < 10; ++n) {
        reset_oom(n);
        cm_error_init(&err, NULL);
        cm_client_config_t cfg = {0};
        cm_client_config_init(&cfg);
        cm_client_t* c = cm_client_create(&cfg, &err);
        if (c) {
            /* If creation succeeded, destroy must also be clean */
            cm_client_destroy(c);
        } else {
            assert(err.code == CM_ERR_NOMEM || err.code == CM_ERR_INVALID_ARG);
        }
        cm_error_cleanup(&err);
    }

    /* --- OOM during endpoint registration --- */
    reset_oom(-1);
    cm_error_init(&err, NULL);
    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    assert(client != NULL);

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://x");

    for (long n = 1; n < 10; ++n) {
        reset_oom(n);
        cm_status_t rc = cm_client_add_endpoint(client, &ep, &err);
        /* Either succeeds or fails with NOMEM; must not crash */
        assert(rc == CM_OK || rc == CM_ERR_NOMEM);
        if (rc == CM_OK)
            break; /* once it succeeds, endpoint is registered */
    }

    /* --- OOM during model registration --- */
    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("m");
    model.endpoint_id = CM_STR_LIT("ep");
    model.remote_model = CM_STR_LIT("m");
    for (long n = 1; n < 10; ++n) {
        reset_oom(n);
        cm_status_t rc = cm_client_add_model(client, &model, &err);
        assert(rc == CM_OK || rc == CM_ERR_NOMEM || rc == CM_ERR_INVALID_ARG);
        if (rc == CM_OK)
            break;
    }

    /* --- OOM during tool set --- */
    cm_tool_t tool;
    cm_tool_init(&tool);
    for (long n = 0; n < 5; ++n) {
        reset_oom(n);
        cm_tool_set_name(&tool, "test_tool_name");
        /* Must not crash regardless of OOM */
    }
    cm_tool_cleanup(&tool);

    /* --- OOM during SSE parser creation --- */
    for (long n = 0; n < 3; ++n) {
        reset_oom(n);
        cm_sse_parser_t* p = cm_sse_parser_create();
        if (p) {
            cm_sse_parser_feed(p, "data: x\n", 8, NULL, NULL);
            cm_sse_parser_destroy(p);
        }
    }

    /* --- OOM during cancel token creation --- */
    for (long n = 0; n < 3; ++n) {
        reset_oom(n);
        cm_cancel_token_t* t = cm_cancel_token_create();
        if (t)
            cm_cancel_token_destroy(t);
    }

    reset_oom(-1);
    cm_client_destroy(client);
    cm_error_cleanup(&err);

    printf("test_oom passed.\n");
    return 0;
}
