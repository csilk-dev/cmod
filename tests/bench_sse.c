/**
 * @file bench_sse.c
 * @brief Micro-benchmark: SSE parser throughput on a large synthetic stream.
 *        Not registered as a CTest test; run manually.
 */

#define _POSIX_C_SOURCE 199309L
#include "cmod/cm_sse_parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static long g_events = 0;

static cm_stream_action_t bench_cb(const cm_event_t* ev, void* ud)
{
    (void)ev;
    (void)ud;
    g_events++;
    return CM_STREAM_CONTINUE;
}

int main(void)
{
    /* Build a 10 MB synthetic SSE stream: 100k events */
    size_t nevents = 100000;
    const char* template = "data: {\"choices\":[{\"delta\":{\"content\":\"token\"}}]}\n\n";
    size_t tlen = strlen(template);
    size_t total = nevents * tlen;
    char* stream = malloc(total + 1);
    if (!stream)
        return 1;
    for (size_t i = 0; i < nevents; ++i)
        memcpy(stream + i * tlen, template, tlen);

    cm_sse_parser_t* parser = cm_sse_parser_create();

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    /* Feed in 4KB chunks to simulate network chunking */
    size_t chunk = 4096;
    for (size_t off = 0; off < total; off += chunk) {
        size_t n = (off + chunk <= total) ? chunk : total - off;
        cm_sse_parser_feed(parser, stream + off, n, bench_cb, NULL);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;

    cm_sse_parser_destroy(parser);
    free(stream);

    printf("SSE bench: %zu events, %.2f MB in %.3f s => %.1f MB/s, %.0f events/s\n",
           nevents,
           (double)total / 1e6,
           elapsed,
           (double)total / 1e6 / elapsed,
           (double)g_events / elapsed);
    printf("events parsed: %ld (expected %zu)\n", g_events, nevents);
    return g_events == (long)nevents ? 0 : 1;
}
