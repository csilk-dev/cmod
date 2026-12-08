/* libFuzzer harness for multi-protocol response, error, and stream decoders */
#include "cmodel.h"
#include "cm_adapter.h"
#include "cm_stream_framer.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static cm_stream_action_t fuzz_emit_cb(const cm_event_t *ev, void *ud) {
    (void)ev;
    (void)ud;
    return CM_STREAM_CONTINUE;
}

typedef struct {
    const cm_protocol_adapter_vtable_t *v;
    void *state;
    cm_error_t *err;
} fuzz_stream_ctx_t;

static cm_status_t fuzz_on_frame(const cm_sse_event_t *sse, void *ud) {
    fuzz_stream_ctx_t *ctx = (fuzz_stream_ctx_t *)ud;
    return ctx->v->decode_stream_event(NULL, ctx->state, sse, fuzz_emit_cb, NULL, ctx->err);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;

    cm_adapter_init_builtin();

    static const cm_protocol_t protos[] = {
        CM_PROTOCOL_OPENAI_CHAT,
        CM_PROTOCOL_OPENAI_RESPONSES,
        CM_PROTOCOL_ANTHROPIC,
        CM_PROTOCOL_GEMINI,
        CM_PROTOCOL_DASHSCOPE,
        CM_PROTOCOL_OLLAMA
    };
    cm_protocol_t proto = protos[data[0] % (sizeof(protos) / sizeof(protos[0]))];
    uint8_t mode = data[1] % 3;
    const uint8_t *payload = data + 2;
    size_t plen = size - 2;

    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(proto);
    if (!v) return 0;

    cm_error_t err;
    cm_error_init(&err, NULL);

    if (mode == 0) {
        cm_http_response_t resp = {
            .http_status = 200,
            .body = (const char *)payload,
            .body_len = plen,
        };
        cm_result_t res = {0};
        if (v->decode_response(NULL, &resp, &res, NULL, &err) == CM_OK) {
            cm_result_free(&res);
        } else {
            cm_result_free(&res);
        }
    } else if (mode == 1) {
        if (v->decode_error) {
            cm_http_response_t resp = {
                .http_status = 429,
                .body = (const char *)payload,
                .body_len = plen,
            };
            err.http_status = 429;
            v->decode_error(NULL, &resp, &err);
        }
    } else {
        void *st = NULL;
        if (v->stream_state_create &&
            v->stream_state_create(NULL, NULL, &st, &err) == CM_OK) {
            cm_stream_framer_config_t fcfg;
            cm_stream_framer_config_init(&fcfg);
            fcfg.framing = v->stream_framing;
            fcfg.max_event_bytes = 64 * 1024;
            fcfg.max_buffer_bytes = 128 * 1024;
            cm_stream_framer_t *framer = cm_stream_framer_create(&fcfg, &err);
            if (framer) {
                fuzz_stream_ctx_t sctx = { v, st, &err };
                if (cm_stream_framer_feed(framer, payload, plen, fuzz_on_frame, &sctx) == CM_OK &&
                    cm_stream_framer_flush(framer, fuzz_on_frame, &sctx) == CM_OK &&
                    v->stream_state_finish) {
                    v->stream_state_finish(NULL, st, fuzz_emit_cb, NULL, &err);
                }
                cm_stream_framer_destroy(framer);
            }
            v->stream_state_destroy(NULL, st);
        }
    }

    cm_error_cleanup(&err);
    return 0;
}
