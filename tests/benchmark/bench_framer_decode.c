#define _POSIX_C_SOURCE 200809L
#include "cmodel.h"
#include "cm_adapter.h"
#include "cm_stream_framer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

typedef struct {
    size_t frames;
} bench_cnt_t;

static cm_status_t on_bench_frame(const cm_sse_event_t *ev, void *ud) {
    (void)ev;
    ((bench_cnt_t *)ud)->frames++;
    return CM_OK;
}

static void bench_framer(const char *label, cm_stream_framing_t framing,
                         const char *unit_payload, size_t repeats, size_t chunk_sz) {
    size_t ulen = strlen(unit_payload);
    size_t total = ulen * repeats;
    char *buf = (char *)malloc(total);
    if (!buf) return;
    for (size_t i = 0; i < repeats; i++) {
        memcpy(buf + i * ulen, unit_payload, ulen);
    }

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_stream_framer_config_t cfg;
    cm_stream_framer_config_init(&cfg);
    cfg.framing = framing;
    cm_stream_framer_t *framer = cm_stream_framer_create(&cfg, &err);
    if (!framer) {
        free(buf);
        cm_error_cleanup(&err);
        return;
    }

    bench_cnt_t cnt = {0};
    double t0 = now_sec();
    for (size_t off = 0; off < total; off += chunk_sz) {
        size_t n = (total - off < chunk_sz) ? (total - off) : chunk_sz;
        if (cm_stream_framer_feed(framer, buf + off, n, on_bench_frame, &cnt) != CM_OK) break;
    }
    cm_stream_framer_flush(framer, on_bench_frame, &cnt);
    double dt = now_sec() - t0;

    double mbps = (double)total / (1024.0 * 1024.0) / (dt > 0 ? dt : 1e-9);
    double eps = (double)cnt.frames / (dt > 0 ? dt : 1e-9);
    printf("%-28s chunk=%4zu B | %7.2f MB/s | %9.0f frames/s (%zu frames in %.3f ms)\n",
           label, chunk_sz, mbps, eps, cnt.frames, dt * 1000.0);

    cm_stream_framer_destroy(framer);
    cm_error_cleanup(&err);
    free(buf);
}

#ifdef CMODEL_HAVE_OPENAI_CHAT
static cm_stream_action_t on_bench_ev(const cm_event_t *ev, void *ud) {
    (void)ev;
    ((bench_cnt_t *)ud)->frames++;
    return CM_STREAM_CONTINUE;
}

static void bench_openai_decode(size_t iters) {
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    if (!v) return;

    static const char body[] =
        "{\"id\":\"chatcmpl-bench\",\"choices\":[{\"index\":0,\"message\":"
        "{\"role\":\"assistant\",\"content\":\"benchmark response text\"},"
        "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,"
        "\"completion_tokens\":4,\"total_tokens\":14}}";

    cm_http_response_t resp = { .http_status = 200, .body = body, .body_len = sizeof(body) - 1 };
    cm_error_t err;
    cm_error_init(&err, NULL);

    double t0 = now_sec();
    for (size_t i = 0; i < iters; i++) {
        cm_result_t res = {0};
        if (v->decode_response(NULL, &resp, &res, NULL, &err) != CM_OK) break;
        cm_result_free(&res);
    }
    double dt = now_sec() - t0;
    printf("%-28s iters=%6zu | %9.0f decodes/s (%.3f ms)\n",
           "OpenAI decode_response", iters, (double)iters / (dt > 0 ? dt : 1e-9), dt * 1000.0);

    void *st = NULL;
    if (v->stream_state_create(NULL, NULL, &st, &err) == CM_OK) {
        cm_sse_event_t ev = {
            .data = "{\"id\":\"s1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"tok\"}}]}"
        };
        bench_cnt_t cnt = {0};
        t0 = now_sec();
        for (size_t i = 0; i < iters; i++) {
            v->decode_stream_event(NULL, st, &ev, on_bench_ev, &cnt, &err);
        }
        dt = now_sec() - t0;
        printf("%-28s iters=%6zu | %9.0f events/s  (%.3f ms)\n",
               "OpenAI decode_stream_event", iters, (double)iters / (dt > 0 ? dt : 1e-9), dt * 1000.0);
        v->stream_state_destroy(NULL, st);
    }
    cm_error_cleanup(&err);
}
#endif

int main(void) {
    cm_adapter_init_builtin();

    static const char sse_sample[] =
        "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hello\"}}]}\n\n";
    static const char ndjson_sample[] =
        "{\"model\":\"qwen3\",\"message\":{\"role\":\"assistant\",\"content\":\"hello\"},\"done\":false}\n";

    bench_framer("SSE framer (64B chunks)", CM_STREAM_FRAMING_SSE, sse_sample, 20000, 64);
    bench_framer("SSE framer (4KB chunks)", CM_STREAM_FRAMING_SSE, sse_sample, 20000, 4096);
    bench_framer("NDJSON framer (64B chunks)", CM_STREAM_FRAMING_NDJSON, ndjson_sample, 20000, 64);
    bench_framer("NDJSON framer (4KB chunks)", CM_STREAM_FRAMING_NDJSON, ndjson_sample, 20000, 4096);

#ifdef CMODEL_HAVE_OPENAI_CHAT
    bench_openai_decode(20000);
#endif
    return 0;
}
