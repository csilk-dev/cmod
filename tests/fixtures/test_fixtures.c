#include "cmodel.h"
#include "cm_adapter.h"
#include "cm_stream_framer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef CMODEL_FIXTURES_DIR
#define CMODEL_FIXTURES_DIR "."
#endif

#if defined(CMODEL_HAVE_OPENAI_CHAT) || defined(CMODEL_HAVE_OPENAI_RESPONSES) || \
    defined(CMODEL_HAVE_ANTHROPIC) || defined(CMODEL_HAVE_GEMINI) || \
    defined(CMODEL_HAVE_DASHSCOPE) || defined(CMODEL_HAVE_OLLAMA)

#define F_MAGIC 0xCAFE1234567890ABULL
typedef struct { uint64_t magic; } f_hdr_t;
typedef struct { size_t live; } f_ctx_t;

static void *fmalloc(void *ctx, size_t sz) {
    f_ctx_t *c = (f_ctx_t *)ctx;
    f_hdr_t *h = (f_hdr_t *)malloc(sizeof(f_hdr_t) + (sz ? sz : 1));
    if (!h) return NULL;
    h->magic = F_MAGIC;
    c->live++;
    return (void *)(h + 1);
}

static void *frealloc(void *ctx, void *ptr, size_t sz) {
    if (!ptr) return fmalloc(ctx, sz);
    f_hdr_t *old = ((f_hdr_t *)ptr) - 1;
    if (old->magic != F_MAGIC) abort();
    f_hdr_t *nh = (f_hdr_t *)realloc(old, sizeof(f_hdr_t) + (sz ? sz : 1));
    return nh ? (void *)(nh + 1) : NULL;
}

static void ffree(void *ctx, void *ptr) {
    if (!ptr) return;
    f_ctx_t *c = (f_ctx_t *)ctx;
    f_hdr_t *h = ((f_hdr_t *)ptr) - 1;
    if (h->magic != F_MAGIC) abort();
    h->magic = 0;
    c->live--;
    free(h);
}

static char *read_fixture(const char *name, size_t *out_len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", CMODEL_FIXTURES_DIR, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

typedef struct {
    char text[256];
    char thinking[256];
    char tool_id[64];
    char tool_name[64];
    char tool_args[256];
    bool got_tool;
    bool got_usage;
    bool got_finish;
    cm_finish_reason_t finish_reason;
    cm_usage_t usage;
} stream_acc_t;

static void append_sv(char *dst, size_t cap, cm_str_view_t sv) {
    if (!sv.data || sv.len == 0) return;
    size_t cur = strlen(dst);
    size_t rem = (cur < cap) ? (cap - cur - 1) : 0;
    size_t n = sv.len < rem ? sv.len : rem;
    memcpy(dst + cur, sv.data, n);
    dst[cur + n] = '\0';
}

static cm_stream_action_t on_stream_event(const cm_event_t *ev, void *ud) {
    stream_acc_t *a = (stream_acc_t *)ud;
    switch (ev->type) {
        case CM_EVENT_TEXT_DELTA:
            append_sv(a->text, sizeof(a->text), ev->as.text);
            break;
        case CM_EVENT_THINKING_DELTA:
            append_sv(a->thinking, sizeof(a->thinking), ev->as.text);
            break;
        case CM_EVENT_TOOL_CALL_READY:
            a->got_tool = true;
            snprintf(a->tool_id, sizeof(a->tool_id), "%.*s",
                     (int)ev->as.tool_call.id.len,
                     ev->as.tool_call.id.data ? ev->as.tool_call.id.data : "");
            snprintf(a->tool_name, sizeof(a->tool_name), "%.*s",
                     (int)ev->as.tool_call.name.len,
                     ev->as.tool_call.name.data ? ev->as.tool_call.name.data : "");
            snprintf(a->tool_args, sizeof(a->tool_args), "%.*s",
                     (int)ev->as.tool_call.arguments_json.len,
                     ev->as.tool_call.arguments_json.data ? ev->as.tool_call.arguments_json.data : "");
            break;
        case CM_EVENT_USAGE:
            a->got_usage = true;
            a->usage = ev->as.usage;
            break;
        case CM_EVENT_FINISH:
            a->got_finish = true;
            a->finish_reason = ev->as.finish_reason;
            break;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

typedef struct {
    const cm_protocol_adapter_vtable_t *v;
    void *state;
    stream_acc_t *acc;
    cm_error_t *err;
} replay_ctx_t;

static cm_status_t on_frame(const cm_sse_event_t *ev, void *ud) {
    replay_ctx_t *rc = (replay_ctx_t *)ud;
    return rc->v->decode_stream_event(NULL, rc->state, ev, on_stream_event, rc->acc, rc->err);
}

static int replay_stream_fixture(cm_protocol_t proto, const char *filename,
                                 size_t chunk_sz, stream_acc_t *acc) {
    f_ctx_t fctx = {0};
    cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
    cm_error_t err;
    cm_error_init(&err, &alloc);

    size_t len = 0;
    char *raw = read_fixture(filename, &len);
    if (!raw) { cm_error_cleanup(&err); return 0; }

    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(proto);
    if (!v) { free(raw); cm_error_cleanup(&err); return 0; }

    void *st = NULL;
    if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) {
        free(raw); cm_error_cleanup(&err); return 0;
    }

    cm_stream_framer_config_t fcfg;
    cm_stream_framer_config_init(&fcfg);
    fcfg.framing = v->stream_framing;
    fcfg.allocator = &alloc;
    cm_stream_framer_t *framer = cm_stream_framer_create(&fcfg, &err);
    if (!framer) {
        v->stream_state_destroy(NULL, st);
        free(raw); cm_error_cleanup(&err); return 0;
    }

    memset(acc, 0, sizeof(*acc));
    replay_ctx_t rctx = { v, st, acc, &err };
    cm_status_t rc = CM_OK;
    for (size_t off = 0; off < len; off += chunk_sz) {
        size_t n = (len - off < chunk_sz) ? (len - off) : chunk_sz;
        rc = cm_stream_framer_feed(framer, raw + off, n, on_frame, &rctx);
        if (rc != CM_OK) break;
    }
    if (rc == CM_OK) {
        rc = cm_stream_framer_flush(framer, on_frame, &rctx);
    }
    if (rc == CM_OK && v->stream_state_finish) {
        rc = v->stream_state_finish(NULL, st, on_stream_event, acc, &err);
    }

    cm_stream_framer_destroy(framer);
    v->stream_state_destroy(NULL, st);
    cm_error_cleanup(&err);
    free(raw);
    return (rc == CM_OK && fctx.live == 0) ? 1 : 0;
}

static int run_sync_fixture(cm_protocol_t proto, const char *filename,
                            long http_status, cm_result_t *out, cm_error_t *err_out,
                            const cm_allocator_t *alloc) {
    size_t len = 0;
    char *raw = read_fixture(filename, &len);
    if (!raw) return 0;

    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(proto);
    if (!v) { free(raw); return 0; }

    cm_http_response_t resp = {
        .http_status = http_status,
        .body = raw,
        .body_len = len,
    };
    int ok = 0;
    if (http_status >= 400) {
        err_out->http_status = http_status;
        if (v->decode_error != NULL) {
            cm_status_t st = v->decode_error(NULL, &resp, err_out);
            ok = (st != CM_OK && err_out->code == st);
        }
    } else {
        ok = (v->decode_response(NULL, &resp, out, alloc, err_out) == CM_OK);
    }
    free(raw);
    return ok;
}
#endif

int main(void) {
    cm_adapter_init_builtin();
    int passed = 0;

#ifdef CMODEL_HAVE_OPENAI_CHAT
    {
        f_ctx_t fctx = {0};
        cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
        cm_error_t err; cm_error_init(&err, &alloc);
        cm_result_t res = {0};

        if (!run_sync_fixture(CM_PROTOCOL_OPENAI_CHAT, "openai_chat_tool.json", 200, &res, &err, &alloc)) return 1;
        if (res.tool_call_count != 1 || strcmp(res.tool_calls[0].name.data, "get_weather") != 0 ||
            res.finish_reason != CM_FINISH_TOOL_CALL || res.usage.total_tokens != 60) return 1;
        cm_result_free(&res);

        if (!run_sync_fixture(CM_PROTOCOL_OPENAI_CHAT, "openai_error_429.json", 429, NULL, &err, &alloc)) return 1;
        if (strcmp(err.provider_code.data, "rate_limit_exceeded") != 0 ||
            strstr(err.message.data, "Rate limit") == NULL) return 1;

        cm_error_cleanup(&err);
        if (fctx.live != 0) return 1;

        stream_acc_t acc;
        if (!replay_stream_fixture(CM_PROTOCOL_OPENAI_CHAT, "openai_chat_stream.sse", 7, &acc)) return 1;
        if (strcmp(acc.text, "Hello world") != 0 || !acc.got_finish ||
            acc.finish_reason != CM_FINISH_STOP || !acc.got_usage || acc.usage.total_tokens != 12) return 1;
        passed++;
    }
#endif

#ifdef CMODEL_HAVE_OPENAI_RESPONSES
    {
        f_ctx_t fctx = {0};
        cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
        cm_error_t err; cm_error_init(&err, &alloc);
        cm_result_t res = {0};

        if (!run_sync_fixture(CM_PROTOCOL_OPENAI_RESPONSES, "openai_responses_chat.json", 200, &res, &err, &alloc)) return 1;
        if (strcmp(res.request_id.data, "resp_fixture_01") != 0 ||
            strcmp(res.thinking_text.data, "Checking weather first.") != 0 ||
            strcmp(res.thinking_signature.data, "enc_resp_sig_1") != 0 ||
            strcmp(res.message_text.data, "Let me look that up.") != 0 ||
            res.tool_call_count != 1 || strcmp(res.tool_calls[0].id.data, "call_resp_9") != 0 ||
            res.finish_reason != CM_FINISH_TOOL_CALL ||
            res.usage.cached_tokens != 5 || res.usage.reasoning_tokens != 6) return 1;
        cm_result_free(&res);
        cm_error_cleanup(&err);
        if (fctx.live != 0) return 1;

        stream_acc_t acc;
        if (!replay_stream_fixture(CM_PROTOCOL_OPENAI_RESPONSES, "openai_responses_stream.sse", 13, &acc)) return 1;
        if (strcmp(acc.thinking, "think ") != 0 ||
            strcmp(acc.text, "Hello Responses!") != 0 ||
            !acc.got_tool || strcmp(acc.tool_id, "call_s1") != 0 ||
            strcmp(acc.tool_name, "lookup") != 0 ||
            strcmp(acc.tool_args, "{\"q\":\"ok\"}") != 0 ||
            !acc.got_usage || acc.usage.total_tokens != 20 ||
            !acc.got_finish || acc.finish_reason != CM_FINISH_TOOL_CALL) return 1;
        passed++;
    }
#endif

#ifdef CMODEL_HAVE_ANTHROPIC
    {
        f_ctx_t fctx = {0};
        cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
        cm_error_t err; cm_error_init(&err, &alloc);
        cm_result_t res = {0};

        if (!run_sync_fixture(CM_PROTOCOL_ANTHROPIC, "anthropic_thinking_tool.json", 200, &res, &err, &alloc)) return 1;
        if (strcmp(res.thinking_text.data, "Let me check the weather tool.") != 0 ||
            strcmp(res.thinking_signature.data, "sig_think_001") != 0 ||
            res.tool_call_count != 1 || strcmp(res.tool_calls[0].name.data, "get_weather") != 0 ||
            res.usage.cached_tokens != 12) return 1;
        cm_result_free(&res);

        if (!run_sync_fixture(CM_PROTOCOL_ANTHROPIC, "anthropic_error_401.json", 401, NULL, &err, &alloc)) return 1;
        if (strcmp(err.provider_code.data, "authentication_error") != 0) return 1;

        cm_error_cleanup(&err);
        if (fctx.live != 0) return 1;

        stream_acc_t acc;
        if (!replay_stream_fixture(CM_PROTOCOL_ANTHROPIC, "anthropic_stream.sse", 11, &acc)) return 1;
        if (strcmp(acc.thinking, "step 1") != 0 || strcmp(acc.text, "Answer!") != 0 ||
            !acc.got_finish || acc.finish_reason != CM_FINISH_STOP) return 1;
        passed++;
    }
#endif

#ifdef CMODEL_HAVE_GEMINI
    {
        f_ctx_t fctx = {0};
        cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
        cm_error_t err; cm_error_init(&err, &alloc);
        cm_result_t res = {0};

        if (!run_sync_fixture(CM_PROTOCOL_GEMINI, "gemini_chat.json", 200, &res, &err, &alloc)) return 1;
        if (strcmp(res.thinking_text.data, "Thinking about Tokyo.") != 0 ||
            strcmp(res.thinking_signature.data, "gem_sig_xyz") != 0 ||
            strcmp(res.message_text.data, "Sunny in Tokyo.") != 0 ||
            res.usage.total_tokens != 21) return 1;
        cm_result_free(&res);
        cm_error_cleanup(&err);
        if (fctx.live != 0) return 1;

        stream_acc_t acc;
        if (!replay_stream_fixture(CM_PROTOCOL_GEMINI, "gemini_stream.sse", 5, &acc)) return 1;
        if (strcmp(acc.thinking, "plan ") != 0 || strcmp(acc.text, "hello gemini") != 0 ||
            !acc.got_finish || acc.usage.total_tokens != 13) return 1;
        passed++;
    }
#endif

#ifdef CMODEL_HAVE_DASHSCOPE
    {
        f_ctx_t fctx = {0};
        cm_allocator_t alloc = { &fctx, fmalloc, frealloc, ffree };
        cm_error_t err; cm_error_init(&err, &alloc);
        cm_result_t res = {0};

        if (!run_sync_fixture(CM_PROTOCOL_DASHSCOPE, "dashscope_rerank.json", 200, &res, &err, &alloc)) return 1;
        if (res.rerank_count != 2 || res.rerank_results[0].document_index != 2 ||
            fabs(res.rerank_results[0].relevance_score - 0.96) > 1e-6 ||
            strcmp(res.request_id.data, "ds-rerank-fixture-01") != 0) return 1;
        cm_result_free(&res);
        cm_error_cleanup(&err);
        if (fctx.live != 0) return 1;
        passed++;
    }
#endif

#ifdef CMODEL_HAVE_OLLAMA
    {
        stream_acc_t acc;
        if (!replay_stream_fixture(CM_PROTOCOL_OLLAMA, "ollama_stream.ndjson", 9, &acc)) return 1;
        if (strcmp(acc.thinking, "hmm") != 0 || strcmp(acc.text, "ok!") != 0 ||
            !acc.got_tool || strcmp(acc.tool_name, "lookup") != 0 ||
            !acc.got_finish || acc.usage.input_tokens != 11 || acc.usage.output_tokens != 6) return 1;
        passed++;
    }
#endif

    printf("test_fixtures: %d provider fixture suite(s) passed\n", passed);
    return 0;
}
