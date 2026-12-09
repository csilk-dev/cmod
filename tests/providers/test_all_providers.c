#include "cmodel.h"
#include "cm_adapter.h"
#include "cm_stream_framer.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define P_MAGIC 0xCAFEBABE00112233ULL
typedef struct { uint64_t magic; } p_hdr_t;
typedef struct { size_t live; } p_ctx_t;

static void *pmalloc(void *ctx, size_t sz) {
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = (p_hdr_t *)malloc(sizeof(p_hdr_t) + (sz ? sz : 1));
    if (!h) return NULL;
    h->magic = P_MAGIC;
    c->live++;
    return (void *)(h + 1);
}
static void *prealloc(void *ctx, void *ptr, size_t sz) {
    if (!ptr) return pmalloc(ctx, sz);
    p_hdr_t *old = ((p_hdr_t *)ptr) - 1;
    if (old->magic != P_MAGIC) abort();
    p_hdr_t *nh = (p_hdr_t *)realloc(old, sizeof(p_hdr_t) + (sz ? sz : 1));
    return nh ? (void *)(nh + 1) : NULL;
}
static void pfree(void *ctx, void *ptr) {
    if (!ptr) return;
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = ((p_hdr_t *)ptr) - 1;
    if (h->magic != P_MAGIC) abort();
    h->magic = 0;
    c->live--;
    free(h);
}

typedef struct {
    char text[128];
    char thinking[128];
    char signature[128];
    char tool_id[64];
    char tool_name[64];
    char tool_args[128];
    bool got_ready;
    bool got_usage;
    bool got_finish;
    int usage_count;
    int finish_count;
    int event_order[16];
    int event_count;
    cm_finish_reason_t finish_reason;
    cm_usage_t usage;
} acc_t;

static cm_stream_action_t on_ev(const cm_event_t *ev, void *ud) {
    acc_t *a = (acc_t *)ud;
    if (a->event_count < 16) a->event_order[a->event_count++] = (int)ev->type;
    switch (ev->type) {
        case CM_EVENT_TEXT_DELTA: strncat(a->text, ev->as.text.data, ev->as.text.len); break;
        case CM_EVENT_THINKING_DELTA: strncat(a->thinking, ev->as.text.data, ev->as.text.len); break;
        case CM_EVENT_THINKING_SIGNATURE: strncat(a->signature, ev->as.text.data, ev->as.text.len); break;
        case CM_EVENT_TOOL_CALL_READY:
            a->got_ready = true;
            snprintf(a->tool_id, sizeof(a->tool_id), "%.*s",
                     (int)ev->as.tool_call.id.len, ev->as.tool_call.id.data ? ev->as.tool_call.id.data : "");
            snprintf(a->tool_name, sizeof(a->tool_name), "%.*s",
                     (int)ev->as.tool_call.name.len, ev->as.tool_call.name.data ? ev->as.tool_call.name.data : "");
            snprintf(a->tool_args, sizeof(a->tool_args), "%.*s",
                     (int)ev->as.tool_call.arguments_json.len, ev->as.tool_call.arguments_json.data ? ev->as.tool_call.arguments_json.data : "");
            break;
        case CM_EVENT_USAGE: a->got_usage = true; a->usage_count++; a->usage = ev->as.usage; break;
        case CM_EVENT_FINISH: a->got_finish = true; a->finish_count++; a->finish_reason = ev->as.finish_reason; break;
        default: break;
    }
    return CM_STREAM_CONTINUE;
}

typedef struct {
    const cm_protocol_adapter_vtable_t *v;
    void *st;
    acc_t *acc;
    cm_error_t *err;
} bridge_t;

static cm_status_t on_frame(const cm_sse_event_t *f, void *ud) {
    bridge_t *b = (bridge_t *)ud;
    return b->v->decode_stream_event(NULL, b->st, f, on_ev, b->acc, b->err);
}

static cm_stream_action_t on_ev_stop_on_finish(const cm_event_t *ev, void *ud) {
    cm_stream_action_t act = on_ev(ev, ud);
    if (ev->type == CM_EVENT_FINISH) return CM_STREAM_STOP;
    return act;
}

static int test_anthropic(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
    if (!v || v->stream_framing != CM_STREAM_FRAMING_SSE) return 1;

    cm_content_part_t sys_p;
    cm_content_part_init(&sys_p, CM_PART_TEXT);
    sys_p.as.text = CM_STR_LIT("be concise");

    cm_content_part_t asst_p[2];
    cm_content_part_init(&asst_p[0], CM_PART_THINKING);
    asst_p[0].as.thinking.text = CM_STR_LIT("plan");
    asst_p[0].as.thinking.signature = CM_STR_LIT("sig123");
    cm_content_part_init(&asst_p[1], CM_PART_TEXT);
    asst_p[1].as.text = CM_STR_LIT("calling tool");

    cm_tool_call_t asst_tc = {
        .id = CM_STR_LIT("toolu_1"),
        .name = CM_STR_LIT("lookup"),
        .arguments_json = CM_STR_LIT("{\"q\":\"x\"}")
    };

    cm_content_part_t tool_p;
    cm_content_part_init(&tool_p, CM_PART_TEXT);
    tool_p.as.text = CM_STR_LIT("42");

    cm_message_t msgs[3];
    cm_message_init(&msgs[0], CM_ROLE_SYSTEM);
    msgs[0].parts = &sys_p; msgs[0].part_count = 1;
    cm_message_init(&msgs[1], CM_ROLE_ASSISTANT);
    msgs[1].parts = asst_p; msgs[1].part_count = 2;
    msgs[1].tool_calls = &asst_tc; msgs[1].tool_call_count = 1;
    cm_message_init(&msgs[2], CM_ROLE_TOOL);
    msgs[2].tool_call_id = CM_STR_LIT("toolu_1");
    msgs[2].parts = &tool_p; msgs[2].part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.messages = msgs; req.message_count = 3;

    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.anthropic.com"),
        .remote_model = CM_STR_LIT("claude-sonnet-4-20250514"),
        .model_max_output_tokens = 2048,
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-ant-abc", .raw_secret_len = 10 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;

    int ok = strcmp(hreq.url, "https://api.anthropic.com/v1/messages") == 0 &&
             hreq.header_count == 3 &&
             strcmp(hreq.headers[2], "x-api-key: sk-ant-abc") == 0;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    if (!doc) return 1;
    yyjson_val *root = yyjson_doc_get_root(doc);
    ok = ok && yyjson_get_int(yyjson_obj_get(root, "max_tokens")) == 2048;
    ok = ok && yyjson_is_arr(yyjson_obj_get(root, "system"));
    yyjson_val *m1 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 1);
    ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(m1, "role")), "user") == 0;
    yyjson_doc_free(doc);
    v->free_http_request(NULL, &hreq);

    /* decode response */
    const char *rbody =
        "{\"id\":\"msg_1\",\"stop_reason\":\"tool_use\","
        "\"content\":[{\"type\":\"thinking\",\"thinking\":\"ponder\",\"signature\":\"sig_xyz\"},"
        "{\"type\":\"text\",\"text\":\"done\"},"
        "{\"type\":\"tool_use\",\"id\":\"tu_9\",\"name\":\"get_t\",\"input\":{\"k\":1}}],"
        "\"usage\":{\"input_tokens\":10,\"output_tokens\":20,\"cache_read_input_tokens\":3}}";
    cm_http_response_t hresp = { .http_status = 200, .body = rbody, .body_len = strlen(rbody) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hresp, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && strcmp(res.request_id.data, "msg_1") == 0 &&
         strcmp(res.thinking_text.data, "ponder") == 0 &&
         strcmp(res.thinking_signature.data, "sig_xyz") == 0 &&
         strcmp(res.message_text.data, "done") == 0 &&
         res.tool_call_count == 1 &&
         strcmp(res.tool_calls[0].id.data, "tu_9") == 0 &&
         strcmp(res.tool_calls[0].arguments_json.data, "{\"k\":1}") == 0 &&
         res.usage.cached_tokens == 3;
    cm_result_free(&res);

    /* stream SSE */
    void *st = NULL;
    if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
    acc_t acc = {0};
    bridge_t br = { v, st, &acc, &err };
    cm_stream_framer_config_t fc; cm_stream_framer_config_init(&fc);
    fc.framing = v->stream_framing; fc.allocator = &alloc;
    cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
    const char *sse_stream =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_s1\",\"usage\":{\"input_tokens\":5}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"t1\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig_stream_1\"}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_2\",\"name\":\"fn\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"a\\\":2}\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":8}}\n\n";
    if (cm_stream_framer_feed(fr, sse_stream, strlen(sse_stream), on_frame, &br) != CM_OK) return 1;
    cm_stream_framer_flush(fr, on_frame, &br);
    cm_stream_framer_destroy(fr);
    v->stream_state_destroy(NULL, st);

    ok = ok && strcmp(acc.thinking, "t1") == 0 &&
         strcmp(acc.signature, "sig_stream_1") == 0 && acc.got_ready &&
         strcmp(acc.tool_id, "tu_2") == 0 && strcmp(acc.tool_args, "{\"a\":2}") == 0 &&
         acc.got_usage && acc.usage.total_tokens == 13 &&
         acc.got_finish && acc.finish_reason == CM_FINISH_TOOL_CALL;

    /* stream SSE without message_delta (message_stop fallback) */
    {
        void *st2 = NULL;
        if (v->stream_state_create(NULL, &alloc, &st2, &err) != CM_OK) return 1;
        acc_t acc2 = {0};
        bridge_t br2 = { v, st2, &acc2, &err };
        cm_stream_framer_t *fr2 = cm_stream_framer_create(&fc, &err);
        const char *sse_no_delta =
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_s2\",\"usage\":{\"input_tokens\":10}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"th\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        if (cm_stream_framer_feed(fr2, sse_no_delta, strlen(sse_no_delta), on_frame, &br2) != CM_OK) return 1;
        cm_stream_framer_flush(fr2, on_frame, &br2);
        v->stream_state_finish(NULL, st2, on_ev, &acc2, &err);
        cm_stream_framer_destroy(fr2);
        v->stream_state_destroy(NULL, st2);

        ok = ok && strcmp(acc2.thinking, "th") == 0 && strcmp(acc2.text, "hi") == 0 &&
             acc2.got_usage && acc2.usage_count == 1 &&
             acc2.usage.input_tokens == 10 && acc2.usage.total_tokens == 10 &&
             acc2.got_finish && acc2.finish_count == 1 && acc2.finish_reason == CM_FINISH_STOP;
    }

    /* tool_use stream ending in message_stop without message_delta */
    {
        void *st3 = NULL;
        if (v->stream_state_create(NULL, &alloc, &st3, &err) != CM_OK) return 1;
        acc_t acc3 = {0};
        bridge_t br3 = { v, st3, &acc3, &err };
        cm_stream_framer_t *fr3 = cm_stream_framer_create(&fc, &err);
        const char *sse_tool_no_delta =
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_s3\"}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_3\",\"name\":\"fn\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{}\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        if (cm_stream_framer_feed(fr3, sse_tool_no_delta, strlen(sse_tool_no_delta), on_frame, &br3) != CM_OK) return 1;
        cm_stream_framer_flush(fr3, on_frame, &br3);
        v->stream_state_finish(NULL, st3, on_ev, &acc3, &err);
        cm_stream_framer_destroy(fr3);
        v->stream_state_destroy(NULL, st3);

        ok = ok && acc3.got_ready && acc3.got_finish && acc3.finish_count == 1 &&
             acc3.finish_reason == CM_FINISH_TOOL_CALL;
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_gemini(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
    if (!v || v->stream_framing != CM_STREAM_FRAMING_SSE) return 1;

    cm_content_part_t up; cm_content_part_init(&up, CM_PART_TEXT);
    up.as.text = CM_STR_LIT("hi");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &up; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;
    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
        .remote_model = CM_STR_LIT("gemini-2.5-flash"),
        .stream = true, .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "AIzaTest", .raw_secret_len = 8 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
    int ok = strcmp(hreq.url, "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-flash:streamGenerateContent?alt=sse") == 0 &&
             strcmp(hreq.headers[1], "x-goog-api-key: AIzaTest") == 0;
    v->free_http_request(NULL, &hreq);

    const char *rbody =
        "{\"responseId\":\"gem_1\",\"candidates\":[{\"finishReason\":\"STOP\","
        "\"content\":{\"parts\":[{\"thought\":true,\"text\":\"reason\",\"thoughtSignature\":\"gsig\"},"
        "{\"text\":\"world\"},{\"functionCall\":{\"name\":\"sum\",\"args\":{\"a\":1}}}]}}],"
        "\"usageMetadata\":{\"promptTokenCount\":4,\"candidatesTokenCount\":6,\"totalTokenCount\":10,\"thoughtsTokenCount\":2}}";
    cm_http_response_t hresp = { .http_status = 200, .body = rbody, .body_len = strlen(rbody) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hresp, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && strcmp(res.request_id.data, "gem_1") == 0 &&
         strcmp(res.thinking_text.data, "reason") == 0 &&
         strcmp(res.thinking_signature.data, "gsig") == 0 &&
         strcmp(res.message_text.data, "world") == 0 &&
         res.tool_call_count == 1 &&
         strcmp(res.tool_calls[0].id.data, "gemini_call_0") == 0 &&
         res.finish_reason == CM_FINISH_TOOL_CALL &&
         res.usage.reasoning_tokens == 2;
    cm_result_free(&res);
    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_dashscope(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
    if (!v || v->stream_framing != CM_STREAM_FRAMING_SSE) return 1;

    cm_content_part_t up; cm_content_part_init(&up, CM_PART_TEXT);
    up.as.text = CM_STR_LIT("hello qwen");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &up; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;
    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://dashscope.aliyuncs.com"),
        .remote_model = CM_STR_LIT("qwen-plus"),
        .stream = true, .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-ds-1", .raw_secret_len = 7 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
    int ok = strcmp(hreq.url, "https://dashscope.aliyuncs.com/api/v1/services/aigc/text-generation/generation") == 0 &&
             hreq.header_count == 3 &&
             strcmp(hreq.headers[2], "X-DashScope-SSE: enable") == 0;
    v->free_http_request(NULL, &hreq);

    const char *ebody = "{\"code\":\"InvalidApiKey\",\"message\":\"bad key\",\"request_id\":\"ds_err_1\"}";
    cm_http_response_t eresp = { .http_status = 401, .body = ebody, .body_len = strlen(ebody) };
    cm_status_t erc = v->decode_error(NULL, &eresp, &err);
    ok = ok && erc == CM_ERR_AUTH &&
         strcmp(err.provider_code.data, "InvalidApiKey") == 0 &&
         strcmp(err.request_id.data, "ds_err_1") == 0;
    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_ollama(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OLLAMA);
    if (!v || v->stream_framing != CM_STREAM_FRAMING_NDJSON) return 1;

    cm_content_part_t up; cm_content_part_init(&up, CM_PART_TEXT);
    up.as.text = CM_STR_LIT("hi local");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &up; msg.part_count = 1;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;
    req.options.has_max_output_tokens = true;
    req.options.max_output_tokens = 128;

    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("http://127.0.0.1:11434"),
        .remote_model = CM_STR_LIT("qwen3:8b"),
        .stream = true, .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = NULL, .raw_secret_len = 0 }; /* 无凭证 */
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
    int ok = strcmp(hreq.url, "http://127.0.0.1:11434/api/chat") == 0 &&
             hreq.header_count == 1;
    v->free_http_request(NULL, &hreq);

    void *st = NULL;
    if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
    acc_t acc = {0};
    bridge_t br = { v, st, &acc, &err };
    cm_stream_framer_config_t fc; cm_stream_framer_config_init(&fc);
    fc.framing = v->stream_framing; fc.allocator = &alloc;
    cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
    const char *ndjson =
        "{\"message\":{\"role\":\"assistant\",\"thinking\":\"think\"},\"done\":false}\n"
        "{\"message\":{\"role\":\"assistant\",\"content\":\"ans\",\"tool_calls\":[{\"function\":{\"name\":\"ping\",\"arguments\":{\"n\":1}}}]},\"done\":false}\n"
        "{\"done\":true,\"done_reason\":\"stop\",\"prompt_eval_count\":7,\"eval_count\":9}\n";
    if (cm_stream_framer_feed(fr, ndjson, strlen(ndjson), on_frame, &br) != CM_OK) return 1;
    cm_stream_framer_flush(fr, on_frame, &br);
    cm_stream_framer_destroy(fr);
    v->stream_state_destroy(NULL, st);

    ok = ok && strcmp(acc.thinking, "think") == 0 &&
         strcmp(acc.text, "ans") == 0 &&
         acc.got_ready && strcmp(acc.tool_name, "ping") == 0 &&
         strcmp(acc.tool_args, "{\"n\":1}") == 0 &&
         acc.got_usage && acc.usage.total_tokens == 16 &&
         acc.got_finish && acc.finish_reason == CM_FINISH_TOOL_CALL;

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

int test_official_alignment_suite(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    /* 1. Anthropic: /v1 dedup + coalesced tool_results + redacted_thinking + output_config */
    {
        const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
        cm_content_part_t red; cm_content_part_init(&red, CM_PART_THINKING);
        red.as.thinking.signature = CM_STR_LIT("enc_redacted_blob");
        cm_content_part_t t1; cm_content_part_init(&t1, CM_PART_TEXT); t1.as.text = CM_STR_LIT("r1");
        cm_content_part_t t2; cm_content_part_init(&t2, CM_PART_TEXT); t2.as.text = CM_STR_LIT("r2");

        cm_message_t msgs[3];
        cm_message_init(&msgs[0], CM_ROLE_ASSISTANT);
        msgs[0].parts = &red; msgs[0].part_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_TOOL);
        msgs[1].tool_call_id = CM_STR_LIT("tu_1"); msgs[1].parts = &t1; msgs[1].part_count = 1;
        cm_message_init(&msgs[2], CM_ROLE_TOOL);
        msgs[2].tool_call_id = CM_STR_LIT("tu_2"); msgs[2].parts = &t2; msgs[2].part_count = 1;

        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 3;
        req.response_format_json = CM_STR_LIT("{\"type\":\"json_schema\",\"json_schema\":{\"schema\":{\"type\":\"object\"}}}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://api.anthropic.com/v1"),
            .remote_model = CM_STR_LIT("claude-sonnet-4-20250514"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (va->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        ok = ok && strcmp(hreq.url, "https://api.anthropic.com/v1/messages") == 0;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *arr = yyjson_obj_get(root, "messages");
            ok = ok && yyjson_arr_size(arr) == 2;
            yyjson_val *m0c0 = yyjson_arr_get(yyjson_obj_get(yyjson_arr_get(arr, 0), "content"), 0);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(m0c0, "type")), "redacted_thinking") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(m0c0, "data")), "enc_redacted_blob") == 0;
            yyjson_val *m1c = yyjson_obj_get(yyjson_arr_get(arr, 1), "content");
            ok = ok && yyjson_arr_size(m1c) == 2;
            ok = ok && yyjson_obj_get(yyjson_obj_get(root, "output_config"), "format") != NULL;
            yyjson_doc_free(doc);
        }
        va->free_http_request(NULL, &hreq);
    }

    /* 2. Gemini: thoughtSignature on functionCall + coalesced functionResponse JSON + responseSchema */
    {
        const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
        const char *gbody =
            "{\"candidates\":[{\"finishReason\":\"STOP\",\"content\":{\"parts\":["
            "{\"functionCall\":{\"name\":\"f1\",\"args\":{\"x\":1}},\"thoughtSignature\":\"fc_sig_99\"}"
            "]}}]}";
        cm_http_response_t hresp = { .http_status = 200, .body = gbody, .body_len = strlen(gbody) };
        cm_result_t res = {0};
        if (vg->decode_response(NULL, &hresp, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.thinking_signature.data && strcmp(res.thinking_signature.data, "fc_sig_99") == 0;
        cm_result_free(&res);

        cm_content_part_t th; cm_content_part_init(&th, CM_PART_THINKING);
        th.as.thinking.signature = CM_STR_LIT("fc_sig_99");
        cm_tool_call_t tc = { .id = CM_STR_LIT("gemini_call_0"), .name = CM_STR_LIT("f1"), .arguments_json = CM_STR_LIT("{\"x\":1}") };
        cm_content_part_t tr1; cm_content_part_init(&tr1, CM_PART_TEXT); tr1.as.text = CM_STR_LIT("{\"temp\":25}");
        cm_content_part_t tr2; cm_content_part_init(&tr2, CM_PART_TEXT); tr2.as.text = CM_STR_LIT("plain");

        cm_message_t msgs[3];
        cm_message_init(&msgs[0], CM_ROLE_ASSISTANT);
        msgs[0].parts = &th; msgs[0].part_count = 1;
        msgs[0].tool_calls = &tc; msgs[0].tool_call_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_TOOL);
        msgs[1].name = CM_STR_LIT("f1"); msgs[1].parts = &tr1; msgs[1].part_count = 1;
        cm_message_init(&msgs[2], CM_ROLE_TOOL);
        msgs[2].name = CM_STR_LIT("f2"); msgs[2].parts = &tr2; msgs[2].part_count = 1;

        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 3;
        req.response_format_json = CM_STR_LIT("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}}}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
            .remote_model = CM_STR_LIT("gemini-2.5-pro"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vg->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *contents = yyjson_obj_get(root, "contents");
            ok = ok && yyjson_arr_size(contents) == 2;
            yyjson_val *fc_part = yyjson_arr_get(yyjson_obj_get(yyjson_arr_get(contents, 0), "parts"), 0);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fc_part, "thoughtSignature")), "fc_sig_99") == 0;
            yyjson_val *u_parts = yyjson_obj_get(yyjson_arr_get(contents, 1), "parts");
            ok = ok && yyjson_arr_size(u_parts) == 2;
            yyjson_val *fr0_resp = yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(u_parts, 0), "functionResponse"), "response");
            ok = ok && yyjson_get_int(yyjson_obj_get(fr0_resp, "temp")) == 25;
            yyjson_val *gc = yyjson_obj_get(root, "generationConfig");
            ok = ok && yyjson_obj_get(gc, "responseSchema") != NULL;
            yyjson_doc_free(doc);
        }
        vg->free_http_request(NULL, &hreq);
    }

    /* 3. DashScope: multimodal endpoint + tool_choice + response_format + array content decode */
    {
        const cm_protocol_adapter_vtable_t *vd = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
        cm_content_part_t parts[2];
        cm_content_part_init(&parts[0], CM_PART_TEXT); parts[0].as.text = CM_STR_LIT("look");
        cm_content_part_init(&parts[1], CM_PART_IMAGE_URL); parts[1].as.media_url.url = CM_STR_LIT("https://img.test/1.png");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
        msg.parts = parts; msg.part_count = 2;
        cm_tool_t tool; cm_tool_init(&tool); tool.name = CM_STR_LIT("fn1");
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        req.tools = &tool; req.tool_count = 1;
        req.tool_choice.type = CM_TOOL_CHOICE_NAMED; req.tool_choice.function_name = CM_STR_LIT("fn1");
        req.response_format_json = CM_STR_LIT("{\"type\":\"json_object\"}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://dashscope.aliyuncs.com"),
            .remote_model = CM_STR_LIT("qwen-vl-max"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vd->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        ok = ok && strstr(hreq.url, "/multimodal-generation/generation") != NULL;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *params = yyjson_obj_get(root, "parameters");
            ok = ok && yyjson_obj_get(params, "tool_choice") != NULL &&
                 yyjson_obj_get(params, "response_format") != NULL;
            yyjson_doc_free(doc);
        }
        vd->free_http_request(NULL, &hreq);

        const char *mm_resp = "{\"output\":{\"choices\":[{\"finish_reason\":\"stop\",\"message\":{\"content\":[{\"text\":\"a cat\"}]}}]}}";
        cm_http_response_t hr = { .http_status = 200, .body = mm_resp, .body_len = strlen(mm_resp) };
        cm_result_t res = {0};
        if (vd->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.message_text.data && strcmp(res.message_text.data, "a cat") == 0;
        cm_result_free(&res);
    }

    /* 4. Ollama: format schema + penalties */
    {
        const cm_protocol_adapter_vtable_t *vo = cm_adapter_lookup(CM_PROTOCOL_OLLAMA);
        cm_content_part_t up; cm_content_part_init(&up, CM_PART_TEXT); up.as.text = CM_STR_LIT("hi");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER); msg.parts = &up; msg.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        req.options.has_frequency_penalty = true; req.options.frequency_penalty = 0.5;
        req.response_format_json = CM_STR_LIT("{\"type\":\"json_object\"}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("http://127.0.0.1:11434"),
            .remote_model = CM_STR_LIT("llama3.1"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vo->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(root, "format")), "json") == 0 &&
                 yyjson_obj_get(yyjson_obj_get(root, "options"), "frequency_penalty") != NULL;
            yyjson_doc_free(doc);
        }
        vo->free_http_request(NULL, &hreq);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_provider_edge_cases(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    /* 1. Anthropic: redacted_thinking stream + empty tool_use input default "{}" */
    {
        const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
        const char *rb = "{\"id\":\"m1\",\"stop_reason\":\"tool_use\",\"content\":[{\"type\":\"tool_use\",\"id\":\"tu1\",\"name\":\"ping\"}]}";
        cm_http_response_t hr = { .http_status = 200, .body = rb, .body_len = strlen(rb) };
        cm_result_t res = {0};
        if (va->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.tool_call_count == 1 && strcmp(res.tool_calls[0].arguments_json.data, "{}") == 0;
        cm_result_free(&res);

        void *st = NULL;
        if (va->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { va, st, &acc, &err };
        cm_sse_event_t ev = { .event = (char *)"content_block_start",
                              .data = (char *)"{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"redacted_thinking\",\"data\":\"red_sig_1\"}}" };
        ok = ok && on_frame(&ev, &br) == CM_OK && strcmp(acc.signature, "red_sig_1") == 0;

        /* tool_use with inline non-empty input in content_block_start */
        cm_sse_event_t ev_t1 = { .event = (char *)"content_block_start",
                                 .data = (char *)"{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_inline\",\"name\":\"sum\",\"input\":{\"x\":5}}}" };
        cm_sse_event_t ev_t2 = { .event = (char *)"content_block_stop",
                                 .data = (char *)"{\"type\":\"content_block_stop\",\"index\":1}" };
        ok = ok && on_frame(&ev_t1, &br) == CM_OK && on_frame(&ev_t2, &br) == CM_OK &&
             acc.got_ready && strcmp(acc.tool_id, "tu_inline") == 0 &&
             strcmp(acc.tool_args, "{\"x\":5}") == 0;
        va->stream_state_destroy(NULL, st);
    }

    /* 2. Gemini: models/ prefix normalization + thinking text + signature + tool_calls + trailing usage */
    {
        const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
        cm_content_part_t th; cm_content_part_init(&th, CM_PART_THINKING);
        th.as.thinking.text = CM_STR_LIT("step");
        th.as.thinking.signature = CM_STR_LIT("sig_fc");
        cm_tool_call_t tc = { .id = CM_STR_LIT("gemini_call_0"), .name = CM_STR_LIT("f1"), .arguments_json = CM_STR_LIT("{}") };
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_ASSISTANT);
        msg.parts = &th; msg.part_count = 1;
        msg.tool_calls = &tc; msg.tool_call_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
            .remote_model = CM_STR_LIT("models/gemini-2.5-pro"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vg->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        ok = ok && strcmp(hreq.url, "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-pro:generateContent") == 0;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *parts = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "contents"), 0), "parts");
            yyjson_val *p0 = yyjson_arr_get(parts, 0);
            yyjson_val *p1 = yyjson_arr_get(parts, 1);
            ok = ok && yyjson_get_bool(yyjson_obj_get(p0, "thought")) == true &&
                 yyjson_obj_get(p0, "thoughtSignature") == NULL &&
                 strcmp(yyjson_get_str(yyjson_obj_get(p1, "thoughtSignature")), "sig_fc") == 0;
            yyjson_doc_free(doc);
        }
        vg->free_http_request(NULL, &hreq);

        /* promptFeedback blockReason */
        const char *blk = "{\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}";
        cm_http_response_t brsp = { .http_status = 200, .body = blk, .body_len = strlen(blk) };
        cm_result_t res = {0};
        if (vg->decode_response(NULL, &brsp, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.finish_reason == CM_FINISH_CONTENT_FILTER;
        cm_result_free(&res);

        /* trailing usageMetadata without finishReason */
        void *st = NULL;
        if (vg->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { vg, st, &acc, &err };
        cm_sse_event_t ev1 = { .data = (char *)"{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"hi\"}]}}]}" };
        cm_sse_event_t ev2 = { .data = (char *)"{\"usageMetadata\":{\"promptTokenCount\":3,\"candidatesTokenCount\":5,\"totalTokenCount\":8}}" };
        ok = ok && on_frame(&ev1, &br) == CM_OK && on_frame(&ev2, &br) == CM_OK;
        ok = ok && vg->stream_state_finish(NULL, st, on_ev, &acc, &err) == CM_OK;
        ok = ok && acc.got_usage && acc.usage.total_tokens == 8 && strcmp(acc.text, "hi") == 0;

        cm_sse_event_t eev = { .data = (char *)"{\"error\":{\"status\":\"RESOURCE_EXHAUSTED\",\"message\":\"quota\"}}" };
        cm_error_reset(&err);
        ok = ok && on_frame(&eev, &br) == CM_ERR_PROVIDER &&
             err.provider_code.data && strcmp(err.provider_code.data, "RESOURCE_EXHAUSTED") == 0;
        vg->stream_state_destroy(NULL, st);
    }

    /* 3. DashScope: embedding provider_options_json */
    {
        const cm_protocol_adapter_vtable_t *vd = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
        const char *ein[] = { "vec" };
        cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
        ereq.inputs = ein; ereq.input_count = 1;
        cm_operation_t op = {
            .op_type = CM_OP_EMBEDDING, .embedding_request = &ereq,
            .base_url = CM_STR_LIT("https://dashscope.aliyuncs.com"),
            .remote_model = CM_STR_LIT("text-embedding-v3"),
            .model_provider_options_json = CM_STR_LIT("{\"dashscope\":{\"dimension\":512}}"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vd->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *params = yyjson_obj_get(yyjson_doc_get_root(doc), "parameters");
            ok = ok && params && yyjson_get_int(yyjson_obj_get(params, "dimension")) == 512;
            yyjson_doc_free(doc);
        }
        vd->free_http_request(NULL, &hreq);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_responses(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_RESPONSES);
    if (!v || v->stream_framing != CM_STREAM_FRAMING_SSE) return 1;

    cm_content_part_t sys_p; cm_content_part_init(&sys_p, CM_PART_TEXT);
    sys_p.as.text = CM_STR_LIT("be brief");

    cm_content_part_t usr_p[2];
    cm_content_part_init(&usr_p[0], CM_PART_TEXT); usr_p[0].as.text = CM_STR_LIT("check");
    cm_content_part_init(&usr_p[1], CM_PART_IMAGE_URL);
    usr_p[1].as.media_url.url = CM_STR_LIT("https://img.test/x.png");
    usr_p[1].as.media_url.detail = CM_STR_LIT("low");

    cm_tool_call_t asst_tc = {
        .id = CM_STR_LIT("call_1"),
        .name = CM_STR_LIT("fn1"),
        .arguments_json = CM_STR_LIT("{\"k\":1}")
    };
    cm_content_part_t tr_p; cm_content_part_init(&tr_p, CM_PART_TEXT);
    tr_p.as.text = CM_STR_LIT("{\"v\":2}");

    cm_message_t msgs[4];
    cm_message_init(&msgs[0], CM_ROLE_SYSTEM); msgs[0].parts = &sys_p; msgs[0].part_count = 1;
    cm_message_init(&msgs[1], CM_ROLE_USER); msgs[1].parts = usr_p; msgs[1].part_count = 2;
    cm_message_init(&msgs[2], CM_ROLE_ASSISTANT); msgs[2].tool_calls = &asst_tc; msgs[2].tool_call_count = 1;
    cm_message_init(&msgs[3], CM_ROLE_TOOL); msgs[3].tool_call_id = CM_STR_LIT("call_1");
    msgs[3].parts = &tr_p; msgs[3].part_count = 1;

    cm_tool_t tool; cm_tool_init(&tool);
    tool.name = CM_STR_LIT("fn1");
    tool.parameters_json_schema = CM_STR_LIT("{\"type\":\"object\"}");
    tool.strict = true;

    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = msgs; req.message_count = 4;
    req.tools = &tool; req.tool_count = 1;
    req.tool_choice.type = CM_TOOL_CHOICE_NAMED;
    req.tool_choice.function_name = CM_STR_LIT("fn1");
    req.options.has_max_output_tokens = true;
    req.options.max_output_tokens = 512;
    req.response_format_json = CM_STR_LIT("{\"type\":\"json_schema\",\"json_schema\":{\"schema\":{\"type\":\"object\"}}}");
    req.provider_options_json = CM_STR_LIT("{\"openai_responses\":{\"store\":false}}");

    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("gpt-4.1"),
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-resp", .raw_secret_len = 7 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;

    int ok = strcmp(hreq.url, "https://api.openai.com/v1/responses") == 0 &&
             hreq.header_count == 2 &&
             strcmp(hreq.headers[1], "Authorization: Bearer sk-resp") == 0;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(root, "instructions")), "be brief") == 0 &&
             yyjson_get_int(yyjson_obj_get(root, "max_output_tokens")) == 512 &&
             yyjson_get_bool(yyjson_obj_get(root, "store")) == false;
        yyjson_val *inp = yyjson_obj_get(root, "input");
        ok = ok && yyjson_arr_size(inp) == 3;
        yyjson_val *fc1 = yyjson_arr_get(inp, 1);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fc1, "type")), "function_call") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fc1, "id")), "fc_call_1") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fc1, "call_id")), "call_1") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(inp, 2), "type")), "function_call_output") == 0;
        yyjson_val *fmt = yyjson_obj_get(yyjson_obj_get(root, "text"), "format");
        ok = ok && fmt && strcmp(yyjson_get_str(yyjson_obj_get(fmt, "type")), "json_schema") == 0;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);

    /* verify pre-prefixed fc_ ID is preserved without double prefixing */
    {
        cm_tool_call_t fc_tc = {
            .id = CM_STR_LIT("fc_existing"),
            .name = CM_STR_LIT("fn1"),
            .arguments_json = CM_STR_LIT("{}")
        };
        cm_message_t m_fc; cm_message_init(&m_fc, CM_ROLE_ASSISTANT);
        m_fc.tool_calls = &fc_tc; m_fc.tool_call_count = 1;
        cm_chat_request_t req_fc; cm_chat_request_init(&req_fc);
        req_fc.messages = &m_fc; req_fc.message_count = 1;
        cm_operation_t op_fc = {
            .op_type = CM_OP_CHAT, .chat_request = &req_fc,
            .base_url = CM_STR_LIT("https://api.openai.com/v1"),
            .remote_model = CM_STR_LIT("gpt-4.1"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq_fc;
        if (v->encode_request(NULL, &op_fc, &cred, &hreq_fc, &err) != CM_OK) return 1;
        yyjson_doc *doc_fc = yyjson_read(hreq_fc.body, hreq_fc.body_len, 0);
        ok = ok && doc_fc != NULL;
        if (doc_fc) {
            yyjson_val *inp_fc = yyjson_obj_get(yyjson_doc_get_root(doc_fc), "input");
            yyjson_val *item0 = yyjson_arr_get(inp_fc, 0);
            ok = ok && item0 != NULL &&
                 strcmp(yyjson_get_str(yyjson_obj_get(item0, "id")), "fc_existing") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(item0, "call_id")), "fc_existing") == 0;
            yyjson_doc_free(doc_fc);
        }
        v->free_http_request(NULL, &hreq_fc);
    }

    /* incomplete + refusal + error decoding */
    const char *rbody =
        "{\"id\":\"resp_inc\",\"status\":\"incomplete\",\"incomplete_details\":{\"reason\":\"max_output_tokens\"},"
        "\"output\":[{\"type\":\"message\",\"content\":[{\"type\":\"refusal\",\"refusal\":\"no\"}]}]}";
    cm_http_response_t hr = { .http_status = 200, .body = rbody, .body_len = strlen(rbody) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.finish_reason == CM_FINISH_LENGTH &&
         res.refusal_text.data && strcmp(res.refusal_text.data, "no") == 0 &&
         res.provider_metadata_json.data &&
         strstr(res.provider_metadata_json.data, "\"incomplete\"") != NULL;
    cm_result_free(&res);

    /* unsupported embedding */
    cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
    cm_operation_t eop = { .op_type = CM_OP_EMBEDDING, .embedding_request = &ereq, .allocator = &alloc };
    ok = ok && v->encode_request(NULL, &eop, &cred, &hreq, &err) == CM_ERR_UNSUPPORTED;

    /* stream SSE tests (normal completion, omitted response.completed, tool fallback, empty, stop) */
    cm_stream_framer_config_t fc; cm_stream_framer_config_init(&fc);
    fc.framing = v->stream_framing; fc.allocator = &alloc;

    /* 1. Normal stream with response.completed: no duplicate finish on stream_state_finish */
    {
        void *st = NULL;
        if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { v, st, &acc, &err };
        cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
        const char *sse =
            "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_s1\"}}\n\n"
            "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"hi\"}\n\n"
            "event: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_s1\",\"status\":\"completed\",\"usage\":{\"input_tokens\":4,\"output_tokens\":2,\"total_tokens\":6}}}\n\n";
        if (cm_stream_framer_feed(fr, sse, strlen(sse), on_frame, &br) != CM_OK) return 1;
        cm_stream_framer_flush(fr, on_frame, &br);
        if (v->stream_state_finish(NULL, st, on_ev, &acc, &err) != CM_OK) return 1;
        cm_stream_framer_destroy(fr);
        v->stream_state_destroy(NULL, st);
        ok = ok && strcmp(acc.text, "hi") == 0 &&
             acc.got_usage && acc.usage_count == 1 && acc.usage.total_tokens == 6 &&
             acc.got_finish && acc.finish_count == 1 && acc.finish_reason == CM_FINISH_STOP;
    }

    /* 2. Text stream omitting response.completed: fallback CM_EVENT_FINISH emitted once */
    {
        void *st = NULL;
        if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { v, st, &acc, &err };
        cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
        const char *sse =
            "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_s2\"}}\n\n"
            "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"1, 2, 3\"}\n\n"
            "event: response.output_text.done\ndata: {\"type\":\"response.output_text.done\",\"text\":\"1, 2, 3\"}\n\n";
        if (cm_stream_framer_feed(fr, sse, strlen(sse), on_frame, &br) != CM_OK) return 1;
        cm_stream_framer_flush(fr, on_frame, &br);
        if (v->stream_state_finish(NULL, st, on_ev, &acc, &err) != CM_OK) return 1;
        cm_stream_framer_destroy(fr);
        v->stream_state_destroy(NULL, st);
        ok = ok && strcmp(acc.text, "1, 2, 3") == 0 &&
             acc.got_finish && acc.finish_count == 1 && acc.finish_reason == CM_FINISH_STOP;
    }

    /* 3. Tool-call stream omitting response.completed and .done: flush tool_ready + CM_FINISH_TOOL_CALL */
    {
        void *st = NULL;
        if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { v, st, &acc, &err };
        cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
        const char *sse =
            "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_s3\"}}\n\n"
            "event: response.output_item.added\ndata: {\"type\":\"response.output_item.added\",\"item\":{\"id\":\"fc_1\",\"type\":\"function_call\",\"call_id\":\"call_t1\",\"name\":\"get_weather\"}}\n\n"
            "event: response.function_call_arguments.delta\ndata: {\"type\":\"response.function_call_arguments.delta\",\"item_id\":\"fc_1\",\"delta\":\"{\\\"city\\\":\\\"Tokyo\\\"}\"}\n\n";
        if (cm_stream_framer_feed(fr, sse, strlen(sse), on_frame, &br) != CM_OK) return 1;
        cm_stream_framer_flush(fr, on_frame, &br);
        if (v->stream_state_finish(NULL, st, on_ev, &acc, &err) != CM_OK) return 1;
        cm_stream_framer_destroy(fr);
        v->stream_state_destroy(NULL, st);
        ok = ok && acc.got_ready && strcmp(acc.tool_id, "call_t1") == 0 &&
             strcmp(acc.tool_name, "get_weather") == 0 &&
             strcmp(acc.tool_args, "{\"city\":\"Tokyo\"}") == 0 &&
             acc.got_finish && acc.finish_count == 1 && acc.finish_reason == CM_FINISH_TOOL_CALL;
    }

    /* 4. Empty stream: stream_state_finish emits no finish event */
    {
        void *st = NULL;
        if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        if (v->stream_state_finish(NULL, st, on_ev, &acc, &err) != CM_OK) return 1;
        v->stream_state_destroy(NULL, st);
        ok = ok && !acc.got_finish && acc.finish_count == 0;
    }

    /* 5. Stop on fallback finish: stream_state_finish returns CM_ERR_CANCELLED */
    {
        void *st = NULL;
        if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { v, st, &acc, &err };
        cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
        const char *sse =
            "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"x\"}\n\n";
        if (cm_stream_framer_feed(fr, sse, strlen(sse), on_frame, &br) != CM_OK) return 1;
        cm_stream_framer_flush(fr, on_frame, &br);
        cm_status_t frc = v->stream_state_finish(NULL, st, on_ev_stop_on_finish, &acc, &err);
        cm_stream_framer_destroy(fr);
        v->stream_state_destroy(NULL, st);
        ok = ok && frc == CM_ERR_CANCELLED && acc.finish_count == 1;
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_multimodal_file_audio_suite(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    cm_credential_t cred = { .raw_secret = "sk-mm", .raw_secret_len = 5 };
    int ok = 1;

    /* Anthropic: CM_PART_FILE_DATA & CM_PART_FILE_URL */
    {
        const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
        cm_content_part_t parts[2];
        cm_content_part_init(&parts[0], CM_PART_FILE_DATA);
        parts[0].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"PDF", 3 };
        cm_content_part_init(&parts[1], CM_PART_FILE_URL);
        parts[1].as.media_url.url = CM_STR_LIT("https://example.com/a.pdf");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
        msg.parts = parts; msg.part_count = 2;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        cm_operation_t op = { .op_type = CM_OP_CHAT, .chat_request = &req,
                              .base_url = CM_STR_LIT("https://api.anthropic.com"),
                              .remote_model = CM_STR_LIT("claude-sonnet"), .allocator = &alloc };
        cm_http_request_t hreq;
        if (va->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *carr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "messages"), 0), "content");
            yyjson_val *b0 = yyjson_arr_get(carr, 0), *b1 = yyjson_arr_get(carr, 1);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(b0, "type")), "document") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(b0, "source"), "media_type")), "application/pdf") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(b1, "type")), "document") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(b1, "source"), "url")), "https://example.com/a.pdf") == 0;
            yyjson_doc_free(doc);
        }
        va->free_http_request(NULL, &hreq);
    }

    /* Gemini: CM_PART_FILE_DATA, CM_PART_AUDIO_DATA, CM_PART_AUDIO_URL */
    {
        const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
        cm_content_part_t parts[3];
        cm_content_part_init(&parts[0], CM_PART_FILE_DATA);
        parts[0].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"PDF", 3 };
        cm_content_part_init(&parts[1], CM_PART_AUDIO_DATA);
        parts[1].as.media_data.mime_type = CM_STR_LIT("audio/wav");
        parts[1].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"WAV", 3 };
        cm_content_part_init(&parts[2], CM_PART_AUDIO_URL);
        parts[2].as.media_url.url = CM_STR_LIT("gs://bucket/clip.mp3");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
        msg.parts = parts; msg.part_count = 3;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        cm_operation_t op = { .op_type = CM_OP_CHAT, .chat_request = &req,
                              .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
                              .remote_model = CM_STR_LIT("gemini-2.5-flash"), .allocator = &alloc };
        cm_http_request_t hreq;
        if (vg->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *parts_arr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "contents"), 0), "parts");
            ok = ok && yyjson_arr_size(parts_arr) == 3 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(parts_arr, 0), "inlineData"), "mimeType")), "application/pdf") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(parts_arr, 1), "inlineData"), "mimeType")), "audio/wav") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(parts_arr, 2), "fileData"), "mimeType")), "audio/mpeg") == 0;
            yyjson_doc_free(doc);
        }
        vg->free_http_request(NULL, &hreq);
    }

    /* OpenAI Responses: input_file & input_audio */
    {
        const cm_protocol_adapter_vtable_t *vr = cm_adapter_lookup(CM_PROTOCOL_OPENAI_RESPONSES);
        cm_content_part_t parts[3];
        cm_content_part_init(&parts[0], CM_PART_FILE_DATA);
        parts[0].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"PDF", 3 };
        cm_content_part_init(&parts[1], CM_PART_FILE_URL);
        parts[1].as.media_url.url = CM_STR_LIT("https://example.com/doc.pdf");
        cm_content_part_init(&parts[2], CM_PART_AUDIO_DATA);
        parts[2].as.media_data.mime_type = CM_STR_LIT("audio/wav");
        parts[2].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"WAV", 3 };
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
        msg.parts = parts; msg.part_count = 3;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = &msg; req.message_count = 1;
        cm_operation_t op = { .op_type = CM_OP_CHAT, .chat_request = &req,
                              .base_url = CM_STR_LIT("https://api.openai.com/v1"),
                              .remote_model = CM_STR_LIT("gpt-4.1"), .allocator = &alloc };
        cm_http_request_t hreq;
        if (vr->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *carr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "input"), 0), "content");
            ok = ok && yyjson_arr_size(carr) == 3 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(carr, 0), "type")), "input_file") == 0 &&
                 strncmp(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(carr, 0), "file_data")), "data:application/pdf;base64,", 28) == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(carr, 1), "file_url")), "https://example.com/doc.pdf") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(carr, 2), "input_audio"), "format")), "wav") == 0;
            yyjson_doc_free(doc);
        }
        vr->free_http_request(NULL, &hreq);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_protocol_alignment_v2(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    cm_credential_t cred = { .raw_secret = "sk-align", .raw_secret_len = 8 };
    int ok = 1;

    /* 1. OpenAI Responses: reasoning/refusal roundtrip, format meta, filename, stream output_item.done */
    {
        const cm_protocol_adapter_vtable_t *vr = cm_adapter_lookup(CM_PROTOCOL_OPENAI_RESPONSES);
        cm_content_part_t ap[3];
        cm_content_part_init(&ap[0], CM_PART_THINKING);
        ap[0].as.thinking.text = CM_STR_LIT("summary step");
        ap[0].as.thinking.signature = CM_STR_LIT("enc_blob_1");
        cm_content_part_init(&ap[1], CM_PART_TEXT);
        ap[1].as.text = CM_STR_LIT("ok");
        cm_content_part_init(&ap[2], CM_PART_REFUSAL);
        ap[2].as.text = CM_STR_LIT("nope");

        cm_content_part_t uf; cm_content_part_init(&uf, CM_PART_FILE_DATA);
        uf.as.media_data.mime_type = CM_STR_LIT("text/plain");
        uf.as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"abc", 3 };

        cm_message_t msgs[2];
        cm_message_init(&msgs[0], CM_ROLE_USER); msgs[0].parts = &uf; msgs[0].part_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_ASSISTANT); msgs[1].parts = ap; msgs[1].part_count = 3;

        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 2;
        req.response_format_json = CM_STR_LIT("{\"type\":\"json_schema\",\"json_schema\":{\"name\":\"my_schema\",\"strict\":true,\"schema\":{\"type\":\"object\"}}}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://api.openai.com/v1"),
            .remote_model = CM_STR_LIT("gpt-5"),
            .model_max_output_tokens = 1024,
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vr->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        ok = ok && doc != NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            ok = ok && yyjson_get_int(yyjson_obj_get(root, "max_output_tokens")) == 1024;
            yyjson_val *fmt = yyjson_obj_get(yyjson_obj_get(root, "text"), "format");
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fmt, "name")), "my_schema") == 0 &&
                 yyjson_get_bool(yyjson_obj_get(fmt, "strict")) == true;
            yyjson_val *inp = yyjson_obj_get(root, "input");
            ok = ok && yyjson_arr_size(inp) == 3;
            yyjson_val *u0 = yyjson_arr_get(yyjson_obj_get(yyjson_arr_get(inp, 0), "content"), 0);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(u0, "filename")), "document.txt") == 0;
            yyjson_val *r1 = yyjson_arr_get(inp, 1);
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(r1, "type")), "reasoning") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(r1, "encrypted_content")), "enc_blob_1") == 0;
            yyjson_doc_free(doc);
        }
        vr->free_http_request(NULL, &hreq);

        /* incomplete status overrides function_call finish_reason */
        const char *inc_fc =
            "{\"id\":\"r_inc\",\"status\":\"incomplete\",\"incomplete_details\":{\"reason\":\"max_output_tokens\"},"
            "\"output\":[{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"c1\",\"name\":\"f\",\"arguments\":\"{}\"}]}";
        cm_http_response_t hr = { .http_status = 200, .body = inc_fc, .body_len = strlen(inc_fc) };
        cm_result_t res = {0};
        if (vr->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.finish_reason == CM_FINISH_LENGTH;
        cm_result_free(&res);

        /* response.reasoning_text.delta + response.output_item.done */
        void *st = NULL;
        if (vr->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { vr, st, &acc, &err };
        cm_sse_event_t evs[3] = {
            { .event = (char *)"response.reasoning_text.delta",
              .data = (char *)"{\"type\":\"response.reasoning_text.delta\",\"delta\":\"rt\"}" },
            { .event = (char *)"response.output_item.done",
              .data = (char *)"{\"type\":\"response.output_item.done\",\"item\":{\"type\":\"reasoning\",\"encrypted_content\":\"enc_s1\"}}" },
            { .event = (char *)"response.output_item.done",
              .data = (char *)"{\"type\":\"response.output_item.done\",\"item\":{\"type\":\"function_call\",\"id\":\"fc_2\",\"call_id\":\"c2\",\"name\":\"fn2\",\"arguments\":\"{\\\"x\\\":2}\"}}" },
        };
        for (size_t i = 0; i < 3; i++) {
            ok = ok && on_frame(&evs[i], &br) == CM_OK;
        }
        ok = ok && strcmp(acc.thinking, "rt") == 0 && strcmp(acc.signature, "enc_s1") == 0 &&
             acc.got_ready && strcmp(acc.tool_id, "c2") == 0 && strcmp(acc.tool_args, "{\"x\":2}") == 0;
        vr->stream_state_destroy(NULL, st);
    }

    /* 2. Anthropic: root.request_id in error + model_context_window_exceeded + tool flush on message_stop */
    {
        const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
        const char *ebody = "{\"type\":\"error\",\"request_id\":\"req_ant_body\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"busy\"}}";
        cm_http_response_t er = { .http_status = 529, .body = ebody, .body_len = strlen(ebody) };
        cm_error_reset(&err);
        ok = ok && va->decode_error(NULL, &er, &err) == CM_ERR_PROVIDER &&
             err.request_id.data && strcmp(err.request_id.data, "req_ant_body") == 0;

        const char *ctx_resp = "{\"id\":\"m_ctx\",\"stop_reason\":\"model_context_window_exceeded\",\"content\":[{\"type\":\"text\",\"text\":\"cut\"}]}";
        cm_http_response_t cr = { .http_status = 200, .body = ctx_resp, .body_len = strlen(ctx_resp) };
        cm_result_t res = {0};
        if (va->decode_response(NULL, &cr, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.finish_reason == CM_FINISH_LENGTH;
        cm_result_free(&res);

        void *st = NULL;
        if (va->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { va, st, &acc, &err };
        cm_sse_event_t evs[2] = {
            { .event = (char *)"content_block_start",
              .data = (char *)"{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_f\",\"name\":\"f\"}}" },
            { .event = (char *)"message_stop", .data = (char *)"{\"type\":\"message_stop\"}" },
        };
        ok = ok && on_frame(&evs[0], &br) == CM_OK && on_frame(&evs[1], &br) == CM_OK &&
             acc.got_ready && strcmp(acc.tool_id, "tu_f") == 0 && strcmp(acc.tool_args, "{}") == 0 &&
             acc.got_finish && acc.finish_reason == CM_FINISH_TOOL_CALL;
        va->stream_state_destroy(NULL, st);
    }

    /* 3. Gemini: /v1 dedup + nested merge + auto tool name + array error + promptTokensDetails + stream promptFeedback */
    {
        const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
        cm_tool_call_t tc = { .id = CM_STR_LIT("call_real_1"), .name = CM_STR_LIT("weather"), .arguments_json = CM_STR_LIT("{}") };
        cm_content_part_t trp; cm_content_part_init(&trp, CM_PART_TEXT); trp.as.text = CM_STR_LIT("ok");
        cm_message_t msgs[2];
        cm_message_init(&msgs[0], CM_ROLE_ASSISTANT); msgs[0].tool_calls = &tc; msgs[0].tool_call_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_TOOL); msgs[1].tool_call_id = CM_STR_LIT("call_real_1");
        msgs[1].parts = &trp; msgs[1].part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 2;
        req.options.has_temperature = true; req.options.temperature = 0.2;
        req.provider_options_json = CM_STR_LIT("{\"gemini\":{\"generationConfig\":{\"temperature\":0.9,\"thinkingConfig\":{\"thinkingBudget\":128}}}}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://proxy.example/v1"),
            .remote_model = CM_STR_LIT("gemini-2.5-flash"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vg->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        ok = ok && strcmp(hreq.url, "https://proxy.example/v1/models/gemini-2.5-flash:generateContent") == 0;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *gc = yyjson_obj_get(root, "generationConfig");
            ok = ok && yyjson_get_real(yyjson_obj_get(gc, "temperature")) < 0.3 &&
                 yyjson_get_int(yyjson_obj_get(yyjson_obj_get(gc, "thinkingConfig"), "thinkingBudget")) == 128;
            yyjson_val *fr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root, "contents"), 1), "parts"), 0), "functionResponse");
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(fr, "name")), "weather") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(fr, "id")), "call_real_1") == 0;
            yyjson_doc_free(doc);
        }
        vg->free_http_request(NULL, &hreq);

        const char *arr_err = "[{\"error\":{\"status\":\"INVALID_ARGUMENT\",\"message\":\"bad\"}}]";
        cm_http_response_t aresp = { .http_status = 400, .body = arr_err, .body_len = strlen(arr_err) };
        cm_error_reset(&err);
        ok = ok && vg->decode_error(NULL, &aresp, &err) == CM_ERR_PROTOCOL &&
             err.provider_code.data && strcmp(err.provider_code.data, "INVALID_ARGUMENT") == 0;

        const char *mm_usage =
            "{\"candidates\":[{\"finishReason\":\"MAX_TOKENS\",\"content\":{\"parts\":[{\"functionCall\":{\"name\":\"ping\"}}]}}],"
            "\"usageMetadata\":{\"promptTokenCount\":20,\"candidatesTokenCount\":5,\"promptTokensDetails\":[{\"modality\":\"IMAGE\",\"tokenCount\":12},{\"modality\":\"AUDIO\",\"tokenCount\":3}]}}";
        cm_http_response_t mresp = { .http_status = 200, .body = mm_usage, .body_len = strlen(mm_usage) };
        cm_result_t res = {0};
        if (vg->decode_response(NULL, &mresp, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.finish_reason == CM_FINISH_LENGTH &&
             res.usage.image_tokens == 12 && res.usage.audio_tokens == 3 &&
             res.tool_call_count == 1 && strcmp(res.tool_calls[0].arguments_json.data, "{}") == 0;
        cm_result_free(&res);

        void *st = NULL;
        if (vg->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { vg, st, &acc, &err };
        cm_sse_event_t pf_ev = { .data = (char *)"{\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}" };
        ok = ok && on_frame(&pf_ev, &br) == CM_OK && acc.got_finish && acc.finish_reason == CM_FINISH_CONTENT_FILTER;
        vg->stream_state_destroy(NULL, st);
    }

    /* 4. DashScope: audio/video multimodal + canonical stream ordering + legacy output.text */
    {
        const cm_protocol_adapter_vtable_t *vd = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
        cm_content_part_t parts[2];
        cm_content_part_init(&parts[0], CM_PART_AUDIO_URL); parts[0].as.media_url.url = CM_STR_LIT("https://a.mp3");
        cm_content_part_init(&parts[1], CM_PART_VIDEO_URL); parts[1].as.media_url.url = CM_STR_LIT("https://v.mp4");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER); msg.parts = parts; msg.part_count = 2;
        cm_chat_request_t req; cm_chat_request_init(&req); req.messages = &msg; req.message_count = 1;
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://dashscope.aliyuncs.com"),
            .remote_model = CM_STR_LIT("qwen-omni-turbo"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vd->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        ok = ok && strstr(hreq.url, "/multimodal-generation/generation") != NULL;
        vd->free_http_request(NULL, &hreq);

        const char *legacy_resp = "{\"output\":{\"text\":\"legacy ok\",\"finish_reason\":\"stop\"},\"usage\":{\"input_tokens\":2,\"output_tokens\":3,\"image_tokens\":1,\"output_tokens_details\":{\"reasoning_tokens\":2}}}";
        cm_http_response_t lr = { .http_status = 200, .body = legacy_resp, .body_len = strlen(legacy_resp) };
        cm_result_t res = {0};
        if (vd->decode_response(NULL, &lr, &res, &alloc, &err) != CM_OK) return 1;
        ok = ok && res.message_text.data && strcmp(res.message_text.data, "legacy ok") == 0 &&
             res.usage.image_tokens == 1 && res.usage.reasoning_tokens == 2;
        cm_result_free(&res);

        void *st = NULL;
        if (vd->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { vd, st, &acc, &err };
        cm_sse_event_t evs[2] = {
            { .data = (char *)"{\"output\":{\"choices\":[{\"message\":{\"tool_calls\":[{\"index\":0,\"id\":\"d1\",\"function\":{\"name\":\"fn\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"null\"}]}}" },
            { .data = (char *)"{\"output\":{\"choices\":[{\"message\":{},\"finish_reason\":\"tool_calls\"}]},\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}" },
        };
        ok = ok && on_frame(&evs[0], &br) == CM_OK && on_frame(&evs[1], &br) == CM_OK;
        ok = ok && vd->stream_state_finish(NULL, st, on_ev, &acc, &err) == CM_OK;
        int idx_r = -1, idx_u = -1, idx_f = -1;
        for (int i = 0; i < acc.event_count; i++) {
            if (acc.event_order[i] == CM_EVENT_TOOL_CALL_READY) idx_r = i;
            if (acc.event_order[i] == CM_EVENT_USAGE) idx_u = i;
            if (acc.event_order[i] == CM_EVENT_FINISH) idx_f = i;
        }
        ok = ok && idx_r >= 0 && idx_u > idx_r && idx_f > idx_u && acc.finish_count == 1;
        vd->stream_state_destroy(NULL, st);
    }

    /* 5. Ollama: /api dedup + auto tool_name + assistant thinking + nested options + EOF fallback */
    {
        const cm_protocol_adapter_vtable_t *vo = cm_adapter_lookup(CM_PROTOCOL_OLLAMA);
        cm_content_part_t th; cm_content_part_init(&th, CM_PART_THINKING); th.as.thinking.text = CM_STR_LIT("step");
        cm_tool_call_t tc = { .id = CM_STR_LIT("tc_1"), .name = CM_STR_LIT("calc"), .arguments_json = CM_STR_LIT("{}") };
        cm_content_part_t trp; cm_content_part_init(&trp, CM_PART_TEXT); trp.as.text = CM_STR_LIT("42");
        cm_message_t msgs[2];
        cm_message_init(&msgs[0], CM_ROLE_ASSISTANT); msgs[0].parts = &th; msgs[0].part_count = 1;
        msgs[0].tool_calls = &tc; msgs[0].tool_call_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_TOOL); msgs[1].tool_call_id = CM_STR_LIT("tc_1");
        msgs[1].parts = &trp; msgs[1].part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 2;
        req.provider_options_json = CM_STR_LIT("{\"ollama\":{\"options\":{\"num_ctx\":8192}}}");
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("http://127.0.0.1:11434/api/"),
            .remote_model = CM_STR_LIT("qwen3"),
            .model_max_output_tokens = 256,
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vo->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        ok = ok && strcmp(hreq.url, "http://127.0.0.1:11434/api/chat") == 0;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *m0 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 0);
            yyjson_val *m1 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 1);
            yyjson_val *opts = yyjson_obj_get(root, "options");
            ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(m0, "thinking")), "step") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(m1, "tool_name")), "calc") == 0 &&
                 yyjson_get_int(yyjson_obj_get(opts, "num_predict")) == 256 &&
                 yyjson_get_int(yyjson_obj_get(opts, "num_ctx")) == 8192;
            yyjson_doc_free(doc);
        }
        vo->free_http_request(NULL, &hreq);

        void *st = NULL;
        if (vo->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { vo, st, &acc, &err };
        cm_sse_event_t ev = { .data = (char *)"{\"message\":{\"role\":\"assistant\",\"content\":\"partial\"},\"done\":false}" };
        ok = ok && on_frame(&ev, &br) == CM_OK &&
             vo->stream_state_finish(NULL, st, on_ev, &acc, &err) == CM_OK &&
             acc.got_finish && acc.finish_count == 1 && acc.finish_reason == CM_FINISH_STOP;
        vo->stream_state_destroy(NULL, st);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_protocol_alignment_v3(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, pmalloc, prealloc, pfree };
    cm_error_t err; cm_error_init(&err, &alloc);
    cm_credential_t cred = { .raw_secret = "sk-test", .raw_secret_len = 7 };
    int ok = 1;

    /* 1. OpenAI Responses: quota error HTTP + stream */
    {
        const cm_protocol_adapter_vtable_t *vr = cm_adapter_lookup(CM_PROTOCOL_OPENAI_RESPONSES);
        const char *qbody = "{\"error\":{\"message\":\"quota exceeded\",\"code\":\"insufficient_quota\"}}";
        cm_http_response_t hq = { .http_status = 429, .body = qbody, .body_len = strlen(qbody) };
        ok = ok && vr->decode_error(NULL, &hq, &err) == CM_ERR_QUOTA && err.code == CM_ERR_QUOTA;
        cm_error_reset(&err);

        void *st = NULL;
        if (vr->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        cm_sse_event_t ev = {
            .event = (char *)"response.failed",
            .data = (char *)"{\"type\":\"response.failed\",\"response\":{\"error\":{\"code\":\"insufficient_quota\",\"message\":\"no credit\"}}}"
        };
        ok = ok && vr->decode_stream_event(NULL, st, &ev, on_ev, &acc, &err) == CM_ERR_QUOTA &&
             err.code == CM_ERR_QUOTA;
        vr->stream_state_destroy(NULL, st);
        cm_error_reset(&err);
    }

    /* 2. Anthropic: consecutive tool+user role merge, data URI image, cache_creation+read tokens, billing_error */
    {
        const cm_protocol_adapter_vtable_t *va = cm_adapter_lookup(CM_PROTOCOL_ANTHROPIC);
        cm_content_part_t trp; cm_content_part_init(&trp, CM_PART_TEXT); trp.as.text = CM_STR_LIT("sunny");
        cm_content_part_t uimg; cm_content_part_init(&uimg, CM_PART_IMAGE_URL); uimg.as.media_url.url = CM_STR_LIT("data:image/jpeg;base64,AAAA");
        cm_message_t msgs[2];
        cm_message_init(&msgs[0], CM_ROLE_TOOL);
        msgs[0].tool_call_id = CM_STR_LIT("tu_1");
        msgs[0].parts = &trp; msgs[0].part_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_USER);
        msgs[1].parts = &uimg; msgs[1].part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req);
        req.messages = msgs; req.message_count = 2;
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://api.anthropic.com"),
            .remote_model = CM_STR_LIT("claude-sonnet-4-5"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (va->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *marr = yyjson_obj_get(yyjson_doc_get_root(doc), "messages");
            yyjson_val *m0 = yyjson_arr_get(marr, 0);
            yyjson_val *c = yyjson_obj_get(m0, "content");
            yyjson_val *b0 = yyjson_arr_get(c, 0);
            yyjson_val *b1 = yyjson_arr_get(c, 1);
            yyjson_val *src = yyjson_obj_get(b1, "source");
            ok = ok && yyjson_arr_size(marr) == 1 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(m0, "role")), "user") == 0 &&
                 yyjson_arr_size(c) == 2 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(b0, "type")), "tool_result") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(src, "type")), "base64") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(src, "media_type")), "image/jpeg") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(src, "data")), "AAAA") == 0;
            yyjson_doc_free(doc);
        }
        va->free_http_request(NULL, &hreq);

        const char *resp_cache =
            "{\"id\":\"m_c\",\"stop_reason\":\"end_turn\","
            "\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],"
            "\"usage\":{\"input_tokens\":10,\"cache_creation_input_tokens\":20,\"cache_read_input_tokens\":30,\"output_tokens\":5}}";
        cm_http_response_t hrc = { .http_status = 200, .body = resp_cache, .body_len = strlen(resp_cache) };
        cm_result_t res = {0};
        ok = ok && va->decode_response(NULL, &hrc, &res, &alloc, &err) == CM_OK &&
             res.usage.input_tokens == 60 && res.usage.cached_tokens == 30 &&
             res.usage.output_tokens == 5 && res.usage.total_tokens == 65;
        cm_result_free(&res);

        void *st = NULL;
        if (va->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
        acc_t acc = {0};
        bridge_t br = { va, st, &acc, &err };
        const char *sse_cache =
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"ms_c\",\"usage\":{\"input_tokens\":10,\"cache_creation_input_tokens\":20,\"cache_read_input_tokens\":30}}}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":5}}\n\n";
        cm_stream_framer_config_t fc; cm_stream_framer_config_init(&fc);
        fc.framing = va->stream_framing; fc.allocator = &alloc;
        cm_stream_framer_t *fr = cm_stream_framer_create(&fc, &err);
        ok = ok && cm_stream_framer_feed(fr, sse_cache, strlen(sse_cache), on_frame, &br) == CM_OK &&
             va->stream_state_finish(NULL, st, on_ev, &acc, &err) == CM_OK &&
             acc.usage.input_tokens == 60 && acc.usage.cached_tokens == 30 &&
             acc.usage.output_tokens == 5 && acc.usage.total_tokens == 65;
        cm_stream_framer_destroy(fr);
        va->stream_state_destroy(NULL, st);

        const char *eb = "{\"type\":\"error\",\"error\":{\"type\":\"billing_error\",\"message\":\"card declined\"}}";
        cm_http_response_t he = { .http_status = 400, .body = eb, .body_len = strlen(eb) };
        ok = ok && va->decode_error(NULL, &he, &err) == CM_ERR_QUOTA;
        cm_error_reset(&err);
    }

    /* 3. Gemini: consecutive tool+user merge, data URI inlineData, details.reason error mapping */
    {
        const cm_protocol_adapter_vtable_t *vg = cm_adapter_lookup(CM_PROTOCOL_GEMINI);
        cm_content_part_t trp; cm_content_part_init(&trp, CM_PART_TEXT); trp.as.text = CM_STR_LIT("{\"v\":1}");
        cm_content_part_t uimg; cm_content_part_init(&uimg, CM_PART_IMAGE_URL); uimg.as.media_url.url = CM_STR_LIT("data:image/webp;base64,BBBB");
        cm_message_t msgs[2];
        cm_message_init(&msgs[0], CM_ROLE_TOOL); msgs[0].name = CM_STR_LIT("fn"); msgs[0].parts = &trp; msgs[0].part_count = 1;
        cm_message_init(&msgs[1], CM_ROLE_USER); msgs[1].parts = &uimg; msgs[1].part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req); req.messages = msgs; req.message_count = 2;
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("https://generativelanguage.googleapis.com"),
            .remote_model = CM_STR_LIT("gemini-2.5-flash"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vg->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *carr = yyjson_obj_get(yyjson_doc_get_root(doc), "contents");
            yyjson_val *c0 = yyjson_arr_get(carr, 0);
            yyjson_val *parts = yyjson_obj_get(c0, "parts");
            yyjson_val *p1 = yyjson_arr_get(parts, 1);
            yyjson_val *inl = yyjson_obj_get(p1, "inlineData");
            ok = ok && yyjson_arr_size(carr) == 1 && yyjson_arr_size(parts) == 2 &&
                 inl != NULL &&
                 strcmp(yyjson_get_str(yyjson_obj_get(inl, "mimeType")), "image/webp") == 0 &&
                 strcmp(yyjson_get_str(yyjson_obj_get(inl, "data")), "BBBB") == 0;
            yyjson_doc_free(doc);
        }
        vg->free_http_request(NULL, &hreq);

        const char *g_key = "{\"error\":{\"code\":400,\"status\":\"INVALID_ARGUMENT\",\"message\":\"bad key\",\"details\":[{\"reason\":\"API_KEY_INVALID\"}]}}";
        cm_http_response_t hk = { .http_status = 400, .body = g_key, .body_len = strlen(g_key) };
        ok = ok && vg->decode_error(NULL, &hk, &err) == CM_ERR_AUTH;
        cm_error_reset(&err);

        const char *g_q = "{\"error\":{\"code\":429,\"status\":\"RESOURCE_EXHAUSTED\",\"message\":\"quota\",\"details\":[{\"reason\":\"QUOTA_EXCEEDED\"}]}}";
        cm_http_response_t hq = { .http_status = 429, .body = g_q, .body_len = strlen(g_q) };
        ok = ok && vg->decode_error(NULL, &hq, &err) == CM_ERR_QUOTA;
        cm_error_reset(&err);
    }

    /* 4. DashScope error code mapping */
    {
        const cm_protocol_adapter_vtable_t *vd = cm_adapter_lookup(CM_PROTOCOL_DASHSCOPE);
        const char *ds_q = "{\"code\":\"Arrearage\",\"message\":\"overdue\"}";
        cm_http_response_t hq = { .http_status = 400, .body = ds_q, .body_len = strlen(ds_q) };
        ok = ok && vd->decode_error(NULL, &hq, &err) == CM_ERR_QUOTA;
        cm_error_reset(&err);

        const char *ds_rl = "{\"code\":\"Throttling.RateQuota\",\"message\":\"throttle\"}";
        cm_http_response_t hrl = { .http_status = 429, .body = ds_rl, .body_len = strlen(ds_rl) };
        ok = ok && vd->decode_error(NULL, &hrl, &err) == CM_ERR_RATE_LIMIT;
        cm_error_reset(&err);

        const char *ds_auth = "{\"code\":\"InvalidApiKey\",\"message\":\"bad\"}";
        cm_http_response_t ha = { .http_status = 401, .body = ds_auth, .body_len = strlen(ds_auth) };
        ok = ok && vd->decode_error(NULL, &ha, &err) == CM_ERR_AUTH;
        cm_error_reset(&err);
    }

    /* 5. Ollama: data URI image extraction */
    {
        const cm_protocol_adapter_vtable_t *vo = cm_adapter_lookup(CM_PROTOCOL_OLLAMA);
        cm_content_part_t img; cm_content_part_init(&img, CM_PART_IMAGE_URL);
        img.as.media_url.url = CM_STR_LIT("data:image/png;base64,CCCC");
        cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER); msg.parts = &img; msg.part_count = 1;
        cm_chat_request_t req; cm_chat_request_init(&req); req.messages = &msg; req.message_count = 1;
        cm_operation_t op = {
            .op_type = CM_OP_CHAT, .chat_request = &req,
            .base_url = CM_STR_LIT("http://127.0.0.1:11434"),
            .remote_model = CM_STR_LIT("llava"),
            .allocator = &alloc,
        };
        cm_http_request_t hreq;
        if (vo->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
        yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
        if (doc) {
            yyjson_val *m0 = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "messages"), 0);
            yyjson_val *imgs = yyjson_obj_get(m0, "images");
            ok = ok && imgs != NULL && yyjson_arr_size(imgs) == 1 &&
                 strcmp(yyjson_get_str(yyjson_arr_get(imgs, 0)), "CCCC") == 0;
            yyjson_doc_free(doc);
        }
        vo->free_http_request(NULL, &hreq);
    }

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

int main(void) {
    if (test_anthropic() != 0) { fprintf(stderr, "anthropic test failed\n"); return 1; }
    if (test_gemini() != 0) { fprintf(stderr, "gemini test failed\n"); return 1; }
    if (test_dashscope() != 0) { fprintf(stderr, "dashscope test failed\n"); return 1; }
    if (test_ollama() != 0) { fprintf(stderr, "ollama test failed\n"); return 1; }
    if (test_official_alignment_suite() != 0) { fprintf(stderr, "official alignment suite failed\n"); return 1; }
    if (test_provider_edge_cases() != 0) { fprintf(stderr, "provider edge cases failed\n"); return 1; }
    if (test_openai_responses() != 0) { fprintf(stderr, "openai responses test failed\n"); return 1; }
    if (test_multimodal_file_audio_suite() != 0) { fprintf(stderr, "multimodal file/audio test failed\n"); return 1; }
    if (test_protocol_alignment_v2() != 0) { fprintf(stderr, "protocol alignment v2 test failed\n"); return 1; }
    if (test_protocol_alignment_v3() != 0) { fprintf(stderr, "protocol alignment v3 test failed\n"); return 1; }
    printf("test_all_providers: all 6 protocol suites passed\n");
    return 0;
}
