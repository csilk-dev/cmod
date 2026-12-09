#include "cmodel.h"
#include "cm_adapter.h"
#include "cm_error_internal.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define POISON_MAGIC 0xDEADBEEF87654321ULL

typedef struct {
    uint64_t magic;
} p_hdr_t;

typedef struct {
    size_t live;
} p_ctx_t;

static void *p_malloc(void *ctx, size_t size) {
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = (p_hdr_t *)malloc(sizeof(p_hdr_t) + (size ? size : 1));
    if (!h) return NULL;
    h->magic = POISON_MAGIC;
    c->live++;
    return (void *)(h + 1);
}

static void *p_realloc(void *ctx, void *ptr, size_t size) {
    if (!ptr) return p_malloc(ctx, size);
    p_hdr_t *old = ((p_hdr_t *)ptr) - 1;
    if (old->magic != POISON_MAGIC) abort();
    p_hdr_t *nh = (p_hdr_t *)realloc(old, sizeof(p_hdr_t) + (size ? size : 1));
    return nh ? (void *)(nh + 1) : NULL;
}

static void p_free(void *ctx, void *ptr) {
    if (!ptr) return;
    p_ctx_t *c = (p_ctx_t *)ctx;
    p_hdr_t *h = ((p_hdr_t *)ptr) - 1;
    if (h->magic != POISON_MAGIC) {
        fprintf(stderr, "POISON VIOLATION in OpenAI test!\n");
        abort();
    }
    h->magic = 0;
    c->live--;
    free(h);
}

static int test_openai_encode_fixes(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    if (!v || v->abi_version != 3) return 1;

    /* 故意构造非 NUL 结尾的视图切片（末尾带 "GARBAGE"） */
    const char *raw_model = "gpt-4o-miniGARBAGE";
    const char *raw_text = "helloGARBAGE";
    const char *raw_img = "https://img.test/a.pngGARBAGE";
    const char *raw_tool = "get_weatherGARBAGE";

    cm_content_part_t parts[2];
    cm_content_part_init(&parts[0], CM_PART_TEXT);
    parts[0].as.text = (cm_str_view_t){ .data = raw_text, .len = 5 };
    cm_content_part_init(&parts[1], CM_PART_IMAGE_URL);
    parts[1].as.media_url.url = (cm_str_view_t){ .data = raw_img, .len = 22 };
    parts[1].as.media_url.detail = CM_STR_LIT("high");

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = parts;
    msg.part_count = 2;

    cm_tool_t tool;
    cm_tool_init(&tool);
    tool.name = (cm_str_view_t){ .data = raw_tool, .len = 11 };
    tool.parameters_json_schema = CM_STR_LIT("{\"type\":\"object\"}");

    cm_str_view_t stops[1] = { CM_STR_LIT("END") };

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.messages = &msg;
    req.message_count = 1;
    req.tools = &tool;
    req.tool_count = 1;
    req.tool_choice.type = CM_TOOL_CHOICE_NAMED;
    req.tool_choice.function_name = (cm_str_view_t){ .data = raw_tool, .len = 11 };
    req.options.stop_sequences = stops;
    req.options.stop_sequence_count = 1;
    req.provider_options_json = CM_STR_LIT("{\"openai\":{\"user\":\"u1\"}}");

    cm_operation_t op = {
        .op_type = CM_OP_CHAT,
        .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1/"),
        .remote_model = (cm_str_view_t){ .data = raw_model, .len = 11 },
        .stream = false,
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-test-1234", .raw_secret_len = 12 };

    cm_http_request_t http_req;
    cm_error_t err;
    cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &http_req, &err) != CM_OK) return 1;

    /* 校验 URL 去重斜杠与完整 Bearer 前缀 */
    int ok = strcmp(http_req.url, "https://api.openai.com/v1/chat/completions") == 0 &&
             http_req.header_count == 2 &&
             strcmp(http_req.headers[1], "Authorization: Bearer sk-test-1234") == 0;

    yyjson_doc *doc = yyjson_read(http_req.body, http_req.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(root, "model")), "gpt-4o-mini") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(root, "user")), "u1") == 0;
        yyjson_val *m0 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 0);
        yyjson_val *c0 = yyjson_arr_get(yyjson_obj_get(m0, "content"), 0);
        yyjson_val *c1 = yyjson_arr_get(yyjson_obj_get(m0, "content"), 1);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(c0, "type")), "text") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(c0, "text")), "hello") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(c1, "type")), "image_url") == 0;
        yyjson_val *iu = yyjson_obj_get(c1, "image_url");
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(iu, "url")), "https://img.test/a.png") == 0;
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(iu, "detail")), "high") == 0;
        yyjson_val *tc = yyjson_obj_get(root, "tool_choice");
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(tc, "function"), "name")), "get_weather") == 0;
        yyjson_doc_free(doc);
    }

    v->free_http_request(NULL, &http_req);
    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_decode_and_error(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);

    const char *body =
        "{\"id\":\"chatcmpl-1\",\"choices\":[{\"finish_reason\":\"tool_calls\","
        "\"message\":{\"content\":\"hi\",\"reasoning_content\":\"step1\","
        "\"tool_calls\":[{\"id\":\"call_1\",\"type\":\"function\","
        "\"function\":{\"name\":\"fn\",\"arguments\":\"{\\\"x\\\":1}\"}}]}}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5,\"total_tokens\":15,"
        "\"prompt_tokens_details\":{\"cached_tokens\":4},"
        "\"completion_tokens_details\":{\"reasoning_tokens\":2}}}";

    cm_http_response_t resp = { .http_status = 200, .body = body, .body_len = strlen(body) };
    cm_result_t res = {0};
    cm_error_t err;
    cm_error_init(&err, &alloc);
    if (v->decode_response(NULL, &resp, &res, &alloc, &err) != CM_OK) return 1;

    int ok = strcmp(res.request_id.data, "chatcmpl-1") == 0 &&
             strcmp(res.message_text.data, "hi") == 0 &&
             strcmp(res.thinking_text.data, "step1") == 0 &&
             res.finish_reason == CM_FINISH_TOOL_CALL &&
             res.usage.cached_tokens == 4 &&
             res.usage.reasoning_tokens == 2 &&
             res.tool_call_count == 1 &&
             strcmp(res.tool_calls[0].name.data, "fn") == 0;
    cm_result_free(&res);

    /* 错误解析测试 */
    char *hdrs[1] = { (char *)"X-Request-Id: req_999" };
    const char *ebody = "{\"error\":{\"message\":\"too many\",\"code\":\"rate_limit_exceeded\"}}";
    cm_http_response_t eresp = {
        .http_status = 429, .headers = hdrs, .header_count = 1,
        .body = ebody, .body_len = strlen(ebody)
    };
    cm_error_reset(&err);
    cm_status_t erc = v->decode_error(NULL, &eresp, &err);
    ok = ok && erc == CM_ERR_RATE_LIMIT &&
         strcmp(err.provider_code.data, "rate_limit_exceeded") == 0 &&
         strcmp(err.message.data, "too many") == 0 &&
         strcmp(err.request_id.data, "req_999") == 0;

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

typedef struct {
    char text[64];
    char thinking[64];
    char tool_name[32];
    char tool_args[64];
    bool got_ready;
    bool got_finish;
    bool got_usage;
    int event_order[8];
    int event_count;
} stream_acc_t;

static cm_stream_action_t on_ev(const cm_event_t *ev, void *ud) {
    stream_acc_t *a = (stream_acc_t *)ud;
    if (a->event_count < 8) a->event_order[a->event_count++] = (int)ev->type;
    if (ev->type == CM_EVENT_TEXT_DELTA) strncat(a->text, ev->as.text.data, ev->as.text.len);
    if (ev->type == CM_EVENT_THINKING_DELTA) strncat(a->thinking, ev->as.text.data, ev->as.text.len);
    if (ev->type == CM_EVENT_TOOL_CALL_READY) {
        a->got_ready = true;
        snprintf(a->tool_name, sizeof(a->tool_name), "%.*s",
                 (int)ev->as.tool_call.name.len, ev->as.tool_call.name.data);
        snprintf(a->tool_args, sizeof(a->tool_args), "%.*s",
                 (int)ev->as.tool_call.arguments_json.len, ev->as.tool_call.arguments_json.data);
    }
    if (ev->type == CM_EVENT_USAGE) a->got_usage = true;
    if (ev->type == CM_EVENT_FINISH) a->got_finish = true;
    return CM_STREAM_CONTINUE;
}

static int test_openai_stream_events(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);

    void *st = NULL;
    if (v->stream_state_create(NULL, &alloc, &st, NULL) != CM_OK) return 1;
    stream_acc_t acc = {0};

    const char *chunks[] = {
        "{\"id\":\"c1\",\"choices\":[{\"delta\":{\"reasoning_content\":\"hmm\"}}]}",
        "{\"id\":\"c1\",\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}",
        "{\"id\":\"c1\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"id1\",\"function\":{\"name\":\"calc\",\"arguments\":\"{\"}}]}}]}",
        "{\"id\":\"c1\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"a\\\":1}\"}}]},\"finish_reason\":\"tool_calls\"}]}",
        "{\"id\":\"c1\",\"choices\":[],\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":4,\"total_tokens\":7}}",
        "[DONE]"
    };
    for (size_t i = 0; i < sizeof(chunks) / sizeof(chunks[0]); i++) {
        cm_sse_event_t sse = { .data = (char *)chunks[i] };
        if (v->decode_stream_event(NULL, st, &sse, on_ev, &acc, NULL) != CM_OK) return 1;
    }
    v->stream_state_finish(NULL, st, on_ev, &acc, NULL);
    v->stream_state_destroy(NULL, st);

    int ok = strcmp(acc.thinking, "hmm") == 0 &&
             strcmp(acc.text, "ok") == 0 &&
             acc.got_ready && acc.got_finish && acc.got_usage &&
             strcmp(acc.tool_name, "calc") == 0 &&
             strcmp(acc.tool_args, "{\"a\":1}") == 0;
    /* Verify canonical ordering: TOOL_CALL_READY -> USAGE -> FINISH */
    int idx_ready = -1, idx_usage = -1, idx_finish = -1;
    for (int i = 0; i < acc.event_count; i++) {
        if (acc.event_order[i] == CM_EVENT_TOOL_CALL_READY) idx_ready = i;
        if (acc.event_order[i] == CM_EVENT_USAGE) idx_usage = i;
        if (acc.event_order[i] == CM_EVENT_FINISH) idx_finish = i;
    }
    ok = ok && idx_ready >= 0 && idx_usage > idx_ready && idx_finish > idx_usage;
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_official_alignment(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);

    cm_content_part_t tp[2];
    cm_content_part_init(&tp[0], CM_PART_TEXT);
    tp[0].as.text = CM_STR_LIT("part1 ");
    cm_content_part_init(&tp[1], CM_PART_TEXT);
    tp[1].as.text = CM_STR_LIT("part2");

    cm_message_t msgs[2];
    cm_message_init(&msgs[0], CM_ROLE_USER);
    msgs[0].name = CM_STR_LIT("alice");
    msgs[0].parts = &tp[0]; msgs[0].part_count = 1;
    cm_message_init(&msgs[1], CM_ROLE_TOOL);
    msgs[1].tool_call_id = CM_STR_LIT("call_1");
    msgs[1].parts = tp; msgs[1].part_count = 2;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.messages = msgs; req.message_count = 2;
    req.options.has_max_output_tokens = true;
    req.options.max_output_tokens = 1024;

    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("o3-mini"),
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-o3", .raw_secret_len = 5 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;

    int ok = 1;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        ok = ok && yyjson_obj_get(root, "max_tokens") == NULL &&
             yyjson_get_int(yyjson_obj_get(root, "max_completion_tokens")) == 1024;
        yyjson_val *m0 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 0);
        yyjson_val *m1 = yyjson_arr_get(yyjson_obj_get(root, "messages"), 1);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(m0, "name")), "alice") == 0 &&
             strcmp(yyjson_get_str(yyjson_obj_get(m1, "content")), "part1 part2") == 0;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);

    const char *rbody =
        "{\"id\":\"chatcmpl-ref\",\"choices\":[{\"finish_reason\":\"stop\","
        "\"message\":{\"role\":\"assistant\",\"content\":null,\"refusal\":\"cannot comply\"}}]}";
    cm_http_response_t hresp = { .http_status = 200, .body = rbody, .body_len = strlen(rbody) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hresp, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.refusal_text.data && strcmp(res.refusal_text.data, "cannot comply") == 0;
    cm_result_free(&res);
    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static cm_stream_action_t stop_on_ready(const cm_event_t *ev, void *ud) {
    (void)ud;
    if (ev->type == CM_EVENT_TOOL_CALL_READY) return CM_STREAM_STOP;
    return CM_STREAM_CONTINUE;
}

static int test_openai_edge_cases(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    /* 1. Assistant message with THINKING + TEXT encodes content as plain string */
    cm_content_part_t parts[2];
    cm_content_part_init(&parts[0], CM_PART_THINKING);
    parts[0].as.thinking.text = CM_STR_LIT("internal");
    cm_content_part_init(&parts[1], CM_PART_TEXT);
    parts[1].as.text = CM_STR_LIT("final answer");
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_ASSISTANT);
    msg.parts = parts; msg.part_count = 2;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;
    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("gpt-4o"),
        .allocator = &alloc,
    };
    cm_http_request_t hreq;
    if (v->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *m0 = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "messages"), 0);
        yyjson_val *c = yyjson_obj_get(m0, "content");
        ok = ok && yyjson_is_str(c) && strcmp(yyjson_get_str(c), "final answer") == 0;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);

    /* 2. Embedding merges model_provider_options_json */
    const char *ein[] = { "hello" };
    cm_embedding_request_t ereq; cm_embedding_request_init(&ereq);
    ereq.inputs = ein; ereq.input_count = 1;
    cm_operation_t eop = {
        .op_type = CM_OP_EMBEDDING, .embedding_request = &ereq,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("text-embedding-3-small"),
        .model_provider_options_json = CM_STR_LIT("{\"openai\":{\"dimensions\":256}}"),
        .allocator = &alloc,
    };
    if (v->encode_request(NULL, &eop, NULL, &hreq, &err) != CM_OK) return 1;
    doc = yyjson_read(hreq.body, hreq.body_len, 0);
    if (doc) {
        ok = ok && yyjson_get_int(yyjson_obj_get(yyjson_doc_get_root(doc), "dimensions")) == 256;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);

    /* 3. decode_response array content */
    const char *ab = "{\"id\":\"c_arr\",\"model\":\"gpt-4o\",\"system_fingerprint\":\"fp_1\","
                     "\"choices\":[{\"finish_reason\":\"stop\","
                     "\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"ab\"},{\"type\":\"text\",\"text\":\"cd\"}]}}]}";
    cm_http_response_t hr = { .http_status = 200, .body = ab, .body_len = strlen(ab) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.message_text.data && strcmp(res.message_text.data, "abcd") == 0;
    ok = ok && res.provider_metadata_json.data &&
         strstr(res.provider_metadata_json.data, "\"fp_1\"") != NULL;
    cm_result_free(&res);

    /* 4. stream_state_finish propagates CM_STREAM_STOP */
    void *st = NULL;
    if (v->stream_state_create(NULL, &alloc, &st, &err) != CM_OK) return 1;
    cm_sse_event_t ev = { .data = (char *)"{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"i1\",\"function\":{\"name\":\"fn\"}}]}}]}" };
    ok = ok && v->decode_stream_event(NULL, st, &ev, stop_on_ready, NULL, &err) == CM_OK;
    ok = ok && v->stream_state_finish(NULL, st, stop_on_ready, NULL, &err) == CM_ERR_CANCELLED;

    /* 5. mid-stream error object in SSE chunk */
    cm_sse_event_t eev = { .data = (char *)"{\"error\":{\"message\":\"overloaded\",\"code\":\"server_error\"}}" };
    cm_error_reset(&err);
    ok = ok && v->decode_stream_event(NULL, st, &eev, stop_on_ready, NULL, &err) == CM_ERR_PROVIDER;
    ok = ok && err.provider_code.data && strcmp(err.provider_code.data, "server_error") == 0;
    ok = ok && err.message.data && strcmp(err.message.data, "overloaded") == 0;
    v->stream_state_destroy(NULL, st);

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_multimodal_file_audio(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);

    cm_content_part_t parts[3];
    cm_content_part_init(&parts[0], CM_PART_TEXT);
    parts[0].as.text = CM_STR_LIT("inspect");
    cm_content_part_init(&parts[1], CM_PART_AUDIO_DATA);
    parts[1].as.media_data.mime_type = CM_STR_LIT("audio/mpeg");
    parts[1].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"MP3", 3 };
    cm_content_part_init(&parts[2], CM_PART_FILE_DATA);
    parts[2].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"PDF", 3 };

    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = parts; msg.part_count = 3;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;

    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("gpt-4o-audio-preview"),
        .allocator = &alloc,
    };
    cm_credential_t cred = { .raw_secret = "sk-mm", .raw_secret_len = 5 };
    cm_http_request_t hreq;
    cm_error_t err; cm_error_init(&err, &alloc);
    if (v->encode_request(NULL, &op, &cred, &hreq, &err) != CM_OK) return 1;

    int ok = 1;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *carr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "messages"), 0), "content");
        yyjson_val *p1 = yyjson_arr_get(carr, 1);
        yyjson_val *p2 = yyjson_arr_get(carr, 2);
        ok = ok && yyjson_arr_size(carr) == 3 &&
             strcmp(yyjson_get_str(yyjson_obj_get(p1, "type")), "input_audio") == 0 &&
             strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(p1, "input_audio"), "format")), "mp3") == 0 &&
             strcmp(yyjson_get_str(yyjson_obj_get(p2, "type")), "file") == 0 &&
             strncmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(p2, "file"), "file_data")),
                     "data:application/pdf;base64,", 28) == 0;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);
    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_protocol_alignment_v2(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    /* 1. CM_PART_JSON + CM_PART_FILE_DATA filename + model_max_output_tokens fallback */
    cm_content_part_t parts[2];
    cm_content_part_init(&parts[0], CM_PART_JSON);
    parts[0].as.text = CM_STR_LIT("{\"k\":1}");
    cm_content_part_init(&parts[1], CM_PART_FILE_DATA);
    parts[1].as.media_data.mime_type = CM_STR_LIT("application/pdf");
    parts[1].as.media_data.bytes = (cm_bytes_view_t){ (const uint8_t *)"PDF", 3 };
    cm_message_t msg; cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = parts; msg.part_count = 2;
    cm_chat_request_t req; cm_chat_request_init(&req);
    req.messages = &msg; req.message_count = 1;
    cm_operation_t op = {
        .op_type = CM_OP_CHAT, .chat_request = &req,
        .base_url = CM_STR_LIT("https://api.openai.com/v1"),
        .remote_model = CM_STR_LIT("gpt-4o"),
        .model_max_output_tokens = 2048,
        .allocator = &alloc,
    };
    cm_http_request_t hreq;
    if (v->encode_request(NULL, &op, NULL, &hreq, &err) != CM_OK) return 1;
    yyjson_doc *doc = yyjson_read(hreq.body, hreq.body_len, 0);
    ok = ok && doc != NULL;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        ok = ok && yyjson_get_int(yyjson_obj_get(root, "max_tokens")) == 2048;
        yyjson_val *carr = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root, "messages"), 0), "content");
        yyjson_val *p0 = yyjson_arr_get(carr, 0), *p1 = yyjson_arr_get(carr, 1);
        ok = ok && strcmp(yyjson_get_str(yyjson_obj_get(p0, "type")), "text") == 0 &&
             strcmp(yyjson_get_str(yyjson_obj_get(p0, "text")), "{\"k\":1}") == 0 &&
             strcmp(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(p1, "file"), "filename")), "document.pdf") == 0;
        yyjson_doc_free(doc);
    }
    v->free_http_request(NULL, &hreq);

    /* 2. prompt_tokens_details.audio_tokens / image_tokens + empty arguments default "{}" */
    const char *rb =
        "{\"id\":\"c_mm\",\"choices\":[{\"finish_reason\":\"tool_calls\","
        "\"message\":{\"tool_calls\":[{\"id\":\"t1\",\"type\":\"function\",\"function\":{\"name\":\"ping\"}}]}}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":2,"
        "\"prompt_tokens_details\":{\"cached_tokens\":1,\"audio_tokens\":3,\"image_tokens\":4}}}";
    cm_http_response_t hr = { .http_status = 200, .body = rb, .body_len = strlen(rb) };
    cm_result_t res = {0};
    if (v->decode_response(NULL, &hr, &res, &alloc, &err) != CM_OK) return 1;
    ok = ok && res.usage.audio_tokens == 3 && res.usage.image_tokens == 4 &&
         res.usage.total_tokens == 12 && res.tool_call_count == 1 &&
         strcmp(res.tool_calls[0].arguments_json.data, "{}") == 0;
    cm_result_free(&res);

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

static int test_openai_error_code_mapping_v3(void) {
    p_ctx_t pctx = {0};
    cm_allocator_t alloc = { &pctx, p_malloc, p_realloc, p_free };
    const cm_protocol_adapter_vtable_t *v = cm_adapter_lookup(CM_PROTOCOL_OPENAI_CHAT);
    cm_error_t err; cm_error_init(&err, &alloc);
    int ok = 1;

    const char *q429 = "{\"error\":{\"message\":\"You exceeded your current quota\",\"type\":\"insufficient_quota\",\"code\":\"insufficient_quota\"}}";
    cm_http_response_t hq = { .http_status = 429, .body = q429, .body_len = strlen(q429) };
    ok = ok && v->decode_error(NULL, &hq, &err) == CM_ERR_QUOTA && err.code == CM_ERR_QUOTA;

    cm_error_reset(&err);
    const char *b429 = "{\"error\":{\"message\":\"Hard limit\",\"code\":\"billing_hard_limit_reached\"}}";
    cm_http_response_t hb = { .http_status = 429, .body = b429, .body_len = strlen(b429) };
    ok = ok && v->decode_error(NULL, &hb, &err) == CM_ERR_QUOTA && err.code == CM_ERR_QUOTA;

    cm_error_reset(&err);
    const char *auth200 = "{\"error\":{\"message\":\"Invalid key\",\"code\":\"invalid_api_key\"}}";
    cm_http_response_t ha = { .http_status = 200, .body = auth200, .body_len = strlen(auth200) };
    cm_result_t res = {0};
    ok = ok && v->decode_response(NULL, &ha, &res, &alloc, &err) == CM_ERR_AUTH &&
         err.code == CM_ERR_AUTH;
    cm_result_free(&res);

    cm_error_cleanup(&err);
    return (ok && pctx.live == 0) ? 0 : 1;
}

int main(void) {
    if (test_openai_encode_fixes() != 0) { fprintf(stderr, "openai_encode failed\n"); return 1; }
    if (test_openai_decode_and_error() != 0) { fprintf(stderr, "openai_decode failed\n"); return 1; }
    if (test_openai_stream_events() != 0) { fprintf(stderr, "openai_stream failed\n"); return 1; }
    if (test_openai_official_alignment() != 0) { fprintf(stderr, "openai_alignment failed\n"); return 1; }
    if (test_openai_edge_cases() != 0) { fprintf(stderr, "openai_edge_cases failed\n"); return 1; }
    if (test_openai_multimodal_file_audio() != 0) { fprintf(stderr, "openai_multimodal_file_audio failed\n"); return 1; }
    if (test_openai_protocol_alignment_v2() != 0) { fprintf(stderr, "openai_protocol_alignment_v2 failed\n"); return 1; }
    if (test_openai_error_code_mapping_v3() != 0) { fprintf(stderr, "openai_error_code_mapping_v3 failed\n"); return 1; }
    printf("test_openai_chat: all checks passed\n");
    return 0;
}
