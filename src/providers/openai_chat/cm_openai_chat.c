/*
 * OpenAI Chat Completions 兼容适配器（Phase 1）
 * 目标协议：OpenAI Chat Completions / NewAPI / DeepSeek / Qwen / vLLM
 * 认证：Authorization: Bearer <secret>
 */
#include "cm_openai_chat.h"
#include "cm_adapter.h"
#include "cm_response_internal.h"
#include <yyjson.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define CM_OPENAI_CHAT_PATH "/chat/completions"
#define CM_OPENAI_MAX_PARALLEL_TOOLS 16

/* ========================================================================
 * Adapter 上下文（静态单例；请求级状态在 stream_state 中）
 * ======================================================================== */

/* ========================================================================
 * 流状态机：并行工具调用累积 + 事件发射上下文
 * ======================================================================== */

typedef struct {
    const cm_allocator_t *allocator;
    cm_event_emit_fn emit;
    void *emit_ctx;

    struct {
        char *id;
        char *name;
        char *args;
        bool has_id;
    } tools[CM_OPENAI_MAX_PARALLEL_TOOLS];
    size_t tool_count;

    bool usage_emitted;
} openai_stream_state_t;

/* ========================================================================
 * 字符串辅助（http 请求缓冲用普通堆内存；Transport 负责释放）
 * ======================================================================== */

/* 堆上字符串拼接（用指定分配器，NULL 回退默认分配器） */
static char *str_dup_cat(const cm_allocator_t *a,
                        const char *s1, size_t l1, const char *s2, size_t l2) {
    const cm_allocator_t *al = (a != NULL && a->malloc_fn != NULL)
        ? a : cm_default_allocator();
    char *out = al->malloc_fn(al->ctx, l1 + l2 + 1);
    if (out == NULL) return NULL;
    if (l1) memcpy(out, s1, l1);
    if (l2) memcpy(out + l1, s2, l2);
    out[l1 + l2] = '\0';
    return out;
}

static cm_str_view_t yy_to_view(yyjson_val *node) {
    if (node == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    const char *val = yyjson_get_str(node);
    if (val == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
    return (cm_str_view_t){ .data = val, .len = strlen(val) };
}

/* 追加到动态 C 字符串（用指定分配器管理 realloc） */
static bool append_grow(const cm_allocator_t *a, char **buf, const char *add, size_t add_len) {
    size_t cur = *buf ? strlen(*buf) : 0;
    const cm_allocator_t *al = (a != NULL && a->realloc_fn != NULL)
        ? a : cm_default_allocator();
    char *nb = al->realloc_fn(al->ctx, *buf, cur + add_len + 1);
    if (nb == NULL) return false;
    memcpy(nb + cur, add, add_len);
    nb[cur + add_len] = '\0';
    *buf = nb;
    return true;
}

static const char *role_name(cm_role_t role) {
    switch (role) {
        case CM_ROLE_SYSTEM: return "system";
        case CM_ROLE_DEVELOPER: return "developer";
        case CM_ROLE_USER: return "user";
        case CM_ROLE_ASSISTANT: return "assistant";
        case CM_ROLE_TOOL: return "tool";
    }
    return "user";
}

/* ========================================================================
 * 编码统一消息到 yyjson messages 数组
 * 使用 yyjson mutable API：doc 作为 allocator，arr_add_val(arr, val)
 * ======================================================================== */
static bool encode_message(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                           const cm_message_t *msg, const cm_allocator_t *a) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (obj == NULL) return false;
    yyjson_mut_obj_add_strcpy(doc, obj, "role", role_name(msg->role));

    if (msg->role == CM_ROLE_TOOL || msg->tool_call_id.data != NULL) {
        if (msg->tool_call_id.data != NULL) {
            yyjson_mut_obj_add_strcpy(doc, obj, "tool_call_id",
                                      msg->tool_call_id.data);
        }
        if (msg->part_count > 0 && msg->parts[0].type == CM_PART_TEXT &&
            msg->parts[0].as.text.data != NULL) {
            yyjson_mut_obj_add_strcpy(doc, obj, "content",
                                      msg->parts[0].as.text.data);
        }
    } else if (msg->part_count > 0) {
        bool all_text = true;
        for (size_t i = 0; i < msg->part_count; i++) {
            if (msg->parts[i].type != CM_PART_TEXT) { all_text = false; break; }
        }
        if (all_text) {
            size_t total = 0;
            for (size_t i = 0; i < msg->part_count; i++)
                total += msg->parts[i].as.text.len;
            char *buf = a->malloc_fn(a->ctx, total + 1);
            if (buf == NULL) return false;
            size_t off = 0;
            for (size_t i = 0; i < msg->part_count; i++) {
                memcpy(buf + off, msg->parts[i].as.text.data,
                       msg->parts[i].as.text.len);
                off += msg->parts[i].as.text.len;
            }
            buf[total] = '\0';
            yyjson_mut_obj_add_strcpy(doc, obj, "content", buf);
            a->free_fn(a->ctx, buf);
        } else {
            yyjson_mut_val *carr = yyjson_mut_arr(doc);
            for (size_t i = 0; i < msg->part_count; i++) {
                const cm_content_part_t *p = &msg->parts[i];
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                if (p->type == CM_PART_TEXT) {
                    yyjson_mut_obj_add_strcpy(doc, item, "text", p->as.text.data);
                } else if (p->type == CM_PART_IMAGE_URL) {
                    yyjson_mut_obj_add_strcpy(doc, item, "image_url",
                                              p->as.media_url.url.data);
                }
                yyjson_mut_arr_add_val(carr, item);
            }
            yyjson_mut_obj_add_val(doc, obj, "content", carr);
        }
    }

    if (msg->role == CM_ROLE_ASSISTANT && msg->tool_call_count > 0) {
        yyjson_mut_val *tc_arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < msg->tool_call_count; i++) {
            const cm_tool_call_t *tc = &msg->tool_calls[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, tobj, "id", tc->id.data);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            yyjson_mut_val *fn = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, fn, "name", tc->name.data);
            yyjson_mut_obj_add_strcpy(doc, fn, "arguments", tc->arguments_json.data);
            yyjson_mut_obj_add_val(doc, tobj, "function", fn);
            yyjson_mut_arr_add_val(tc_arr, tobj);
        }
        yyjson_mut_obj_add_val(doc, obj, "tool_calls", tc_arr);
    }

    yyjson_mut_arr_add_val(arr, obj);
    return true;
}

/* ========================================================================
 * encode_request：将统一请求编码为目标协议 HTTP 请求
 * ======================================================================== */
static cm_status_t openai_encode_request(
    void *adapter_ctx,
    const cm_operation_t *op,
    const cm_credential_t *cred,
    cm_http_request_t *out,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));

    if (op == NULL || op->chat_request == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "operation or chat_request is NULL");
        }
        return CM_ERR_INVALID_ARGUMENT;
    }

    const cm_allocator_t *a =
        (op->allocator != NULL && op->allocator->malloc_fn != NULL)
            ? op->allocator : cm_default_allocator();

    out->url = str_dup_cat(a, op->base_url.data, op->base_url.len,
                           CM_OPENAI_CHAT_PATH, strlen(CM_OPENAI_CHAT_PATH));
    if (out->url == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->method = (char *)"POST";

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        a->free_fn(a->ctx, out->url); out->url = NULL;
        return CM_ERR_NO_MEMORY;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const cm_chat_request_t *req = op->chat_request;
    if (op->remote_model.data != NULL) {
        yyjson_mut_obj_add_strcpy(doc, root, "model", op->remote_model.data);
    }

    yyjson_mut_val *msgs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < req->message_count; i++) {
        if (!encode_message(doc, msgs, &req->messages[i], a)) {
            yyjson_mut_doc_free(doc);
            a->free_fn(a->ctx, out->url); out->url = NULL;
            if (error != NULL) error->code = CM_ERR_NO_MEMORY;
            return CM_ERR_NO_MEMORY;
        }
    }
    yyjson_mut_obj_add_val(doc, root, "messages", msgs);

    if (op->stream) {
        yyjson_mut_obj_add_bool(doc, root, "stream", true);
        yyjson_mut_val *so = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, so, "include_usage", true);
        yyjson_mut_obj_add_val(doc, root, "stream_options", so);
    }

    const cm_generation_options_t *o = &req->options;
    if (o->has_temperature) yyjson_mut_obj_add_real(doc, root, "temperature", o->temperature);
    if (o->has_top_p) yyjson_mut_obj_add_real(doc, root, "top_p", o->top_p);
    if (o->has_max_output_tokens) yyjson_mut_obj_add_int(doc, root, "max_tokens", o->max_output_tokens);
    if (o->has_seed) yyjson_mut_obj_add_uint(doc, root, "seed", o->seed);
    if (o->has_frequency_penalty) yyjson_mut_obj_add_real(doc, root, "frequency_penalty", o->frequency_penalty);
    if (o->has_presence_penalty) yyjson_mut_obj_add_real(doc, root, "presence_penalty", o->presence_penalty);

    if (req->tool_count > 0) {
        yyjson_mut_val *tools_arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < req->tool_count; i++) {
            const cm_tool_t *t = &req->tools[i];
            yyjson_mut_val *tobj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, tobj, "type", "function");
            yyjson_mut_val *fn = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, fn, "name", t->name.data);
            if (t->description.data != NULL)
                yyjson_mut_obj_add_strcpy(doc, fn, "description", t->description.data);
            if (t->parameters_json_schema.data != NULL) {
                yyjson_doc *parsed_doc = yyjson_read(t->parameters_json_schema.data, strlen(t->parameters_json_schema.data), 0);
                yyjson_mut_val *schema = parsed_doc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed_doc)) : NULL;
                if (parsed_doc) yyjson_doc_free(parsed_doc);
                if (schema != NULL)
                    yyjson_mut_obj_add_val(doc, fn, "parameters", schema);
            }
            if (t->strict) yyjson_mut_obj_add_bool(doc, fn, "strict", true);
            yyjson_mut_obj_add_val(doc, tobj, "function", fn);
            yyjson_mut_arr_add_val(tools_arr, tobj);
        }
        yyjson_mut_obj_add_val(doc, root, "tools", tools_arr);
    }

    if (req->response_format_json.data != NULL &&
        req->response_format_json.len > 0) {
        yyjson_doc *parsed_doc = yyjson_read(req->response_format_json.data, strlen(req->response_format_json.data), 0);
        yyjson_mut_val *rf = parsed_doc ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed_doc)) : NULL;
        if (parsed_doc) yyjson_doc_free(parsed_doc);
        if (rf != NULL) yyjson_mut_obj_add_val(doc, root, "response_format", rf);
    }

    out->body = yyjson_mut_write(doc, 0, NULL);
    if (out->body == NULL) {
        yyjson_mut_doc_free(doc);
        a->free_fn(a->ctx, out->url); out->url = NULL;
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->body_len = strlen(out->body);
    out->allocator = a;
    yyjson_mut_doc_free(doc);

    char *auth = str_dup_cat(a, "Authorization: Bearer ", 20,
                             cred ? cred->raw_secret : "",
                             cred ? cred->raw_secret_len : 0);
    out->headers = (char **)a->malloc_fn(a->ctx, sizeof(char *) * 2);
    if (out->headers == NULL || auth == NULL) {
        a->free_fn(a->ctx, out->body); out->body = NULL;
        a->free_fn(a->ctx, out->url); out->url = NULL;
        a->free_fn(a->ctx, auth);
        a->free_fn(a->ctx, out->headers); out->headers = NULL;
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    out->headers[0] = (char *)"Content-Type: application/json";
    out->headers[1] = auth;
    out->header_count = 2;

    return CM_OK;
}

/* 释放 encode_request 产出的堆内存（vtable 回调；使用 req 内记录的分配器）。
 * 注意：headers[0] 为字符串字面量，释放循环必须从下标 1 开始。 */
static void openai_free_http_request(void *adapter_ctx, cm_http_request_t *out) {
    (void)adapter_ctx;
    if (out == NULL) return;
    const cm_allocator_t *a = (out->allocator != NULL && out->allocator->free_fn != NULL)
        ? out->allocator : cm_default_allocator();
    if (out->url) { a->free_fn(a->ctx, out->url); out->url = NULL; }
    if (out->body) { a->free_fn(a->ctx, out->body); out->body = NULL; }
    if (out->headers) {
        for (size_t i = 1; i < out->header_count; i++) a->free_fn(a->ctx, out->headers[i]);
        a->free_fn(a->ctx, out->headers); out->headers = NULL;
    }
    out->header_count = 0;
}

/* ========================================================================
 * decode_response：解析完整 HTTP 响应为统一结果
 * ======================================================================== */
static cm_status_t openai_decode_response(
    void *adapter_ctx,
    const cm_http_response_t *http,
    cm_result_t *out,
    const cm_allocator_t *allocator,
    cm_error_t *error)
{
    (void)adapter_ctx;
    memset(out, 0, sizeof(*out));
    out->allocator = (allocator != NULL && allocator->malloc_fn != NULL)
        ? allocator : cm_default_allocator();
    out->finish_reason = CM_FINISH_STOP;

    yyjson_doc *doc = yyjson_read(http->body, http->body_len, 0);
    if (doc == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse provider response JSON");
        }
        return CM_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root) == 0) {
        yyjson_doc_free(doc);
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "response root is not an object");
        }
        return CM_ERR_PROTOCOL;
    }

    /* error 字段（厂商错误体） */
    yyjson_val *err = yyjson_obj_get(root, "error");
    if (err != NULL) {
        const char *msg = yyjson_get_str(yyjson_obj_get(err, "message"));
        const char *code = yyjson_get_str(yyjson_obj_get(err, "code"));
        if (error != NULL) {
            error->code = CM_ERR_PROVIDER;
            error->http_status = http->http_status;
            if (msg) cm_error_set_message(error, msg);
            (void)code;
        }
        yyjson_doc_free(doc);
        return CM_ERR_PROVIDER;
    }

    /* request_id：拷贝到 result 内部缓冲，避免 doc 释放后悬空 */
    cm_str_view_t id = yy_to_view(yyjson_obj_get(root, "id"));
    if (id.data != NULL) {
        size_t n = id.len < sizeof(out->request_id_buf) - 1 ? id.len : sizeof(out->request_id_buf) - 1;
        memcpy(out->request_id_buf, id.data, n);
        out->request_id_buf[n] = '\0';
        out->request_id = (cm_str_view_t){ .data = out->request_id_buf, .len = n };
    }

    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (usage != NULL) {
        yyjson_val *pi = yyjson_obj_get(usage, "prompt_tokens");
        yyjson_val *co = yyjson_obj_get(usage, "completion_tokens");
        yyjson_val *tt = yyjson_obj_get(usage, "total_tokens");
        yyjson_val *rt = yyjson_obj_get(usage, "completion_tokens_details");
        out->usage.input_tokens = pi ? yyjson_get_uint(pi) : 0;
        out->usage.output_tokens = co ? yyjson_get_uint(co) : 0;
        out->usage.total_tokens = tt ? yyjson_get_uint(tt) : 0;
        if (rt != NULL) {
            yyjson_val *rr = yyjson_obj_get(rt, "reasoning_tokens");
            if (rr) out->usage.reasoning_tokens = yyjson_get_uint(rr);
        }
        out->usage.available = true;
    }

    /* choices[0] */
    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        yyjson_val *fr = yyjson_obj_get(c0, "finish_reason");
        if (fr != NULL) {
            const char *f = yyjson_get_str(fr);
            if (f != NULL) {
                if (strcmp(f, "length") == 0) out->finish_reason = CM_FINISH_LENGTH;
                else if (strcmp(f, "tool_calls") == 0) out->finish_reason = CM_FINISH_TOOL_CALL;
                else if (strcmp(f, "content_filter") == 0) out->finish_reason = CM_FINISH_CONTENT_FILTER;
                else out->finish_reason = CM_FINISH_STOP;
            }
        }
        yyjson_val *message = yyjson_obj_get(c0, "message");
        if (message != NULL) {
            /* content 文本：拷贝到 text_buf */
            cm_str_view_t content = yy_to_view(yyjson_obj_get(message, "content"));
            if (content.data != NULL && content.len > 0) {
                out->text_buf = out->allocator->malloc_fn(
                    out->allocator->ctx, content.len + 1);
                if (out->text_buf != NULL) {
                    memcpy(out->text_buf, content.data, content.len);
                    out->text_buf[content.len] = '\0';
                    out->message_text = (cm_str_view_t){ .data = out->text_buf, .len = content.len };
                }
            }
            /* reasoning_content（部分兼容服务） */
            cm_str_view_t rc = yy_to_view(yyjson_obj_get(message, "reasoning_content"));
            if (rc.data != NULL && rc.len > 0) {
                size_t old = out->text_buf ? strlen(out->text_buf) : 0;
                char *nb = out->allocator->realloc_fn(
                    out->allocator->ctx, out->text_buf, old + rc.len + 1);
                if (nb != NULL) {
                    memcpy(nb + old, rc.data, rc.len);
                    nb[old + rc.len] = '\0';
                    out->thinking_text = (cm_str_view_t){ .data = nb, .len = rc.len };
                    out->text_buf = nb;
                }
            }
            /* tool_calls：字符串存入 result 字符串池 */
            yyjson_val *tcs = yyjson_obj_get(message, "tool_calls");
            if (yyjson_is_arr(tcs)) {
                size_t n = yyjson_arr_size(tcs);
                if (n > 0) {
                    out->tool_calls = out->allocator->malloc_fn(
                        out->allocator->ctx, n * sizeof(cm_tool_call_t));
                    if (out->tool_calls != NULL) {
                        memset(out->tool_calls, 0, n * sizeof(cm_tool_call_t));
                        out->tool_call_count = n;
                        for (size_t i = 0; i < n; i++) {
                            yyjson_val *tc = yyjson_arr_get(tcs, i);
                            cm_tool_call_t *dst = &out->tool_calls[i];
                            const char *idv = yyjson_get_str(yyjson_obj_get(tc, "id"));
                            dst->id = cm_result_store_str(out, idv ? idv : "", idv ? strlen(idv) : 0);
                            yyjson_val *fn = yyjson_obj_get(tc, "function");
                            if (fn != NULL) {
                                const char *nm = yyjson_get_str(yyjson_obj_get(fn, "name"));
                                const char *ar = yyjson_get_str(yyjson_obj_get(fn, "arguments"));
                                dst->name = cm_result_store_str(out, nm ? nm : "", nm ? strlen(nm) : 0);
                                dst->arguments_json = cm_result_store_str(out, ar ? ar : "", ar ? strlen(ar) : 0);
                            }
                        }
                    }
                }
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}
/* ========================================================================
 * 流状态机：创建 / 销毁 / 工具槽位
 * ======================================================================== */
static cm_status_t openai_stream_state_create(
    void *adapter_ctx,
    const cm_allocator_t *allocator,
    void **out_stream_state,
    cm_error_t *error)
{
    (void)adapter_ctx;
    const cm_allocator_t *a =
        (allocator != NULL && allocator->malloc_fn != NULL)
            ? allocator : cm_default_allocator();
    openai_stream_state_t *st = a->malloc_fn(a->ctx, sizeof(*st));
    if (st == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return CM_ERR_NO_MEMORY;
    }
    memset(st, 0, sizeof(*st));
    st->allocator = a;
    *out_stream_state = st;
    return CM_OK;
}

static void openai_stream_state_destroy(void *adapter_ctx, void *stream_state) {
    (void)adapter_ctx;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL) return;
    const cm_allocator_t *a = st->allocator;
    for (size_t i = 0; i < st->tool_count; i++) {
        a->free_fn(a->ctx, st->tools[i].id);
        a->free_fn(a->ctx, st->tools[i].name);
        a->free_fn(a->ctx, st->tools[i].args);
    }
    a->free_fn(a->ctx, st);
}

static int tool_slot(openai_stream_state_t *st, uint64_t index) {
    if (index < st->tool_count) return (int)index;
    if (st->tool_count >= CM_OPENAI_MAX_PARALLEL_TOOLS) return -1;
    memset(&st->tools[st->tool_count], 0, sizeof(st->tools[0]));
    return (int)st->tool_count++;
}

/* 将工具槽发射为 TOOL_CALL_READY */
static void emit_tool_ready(openai_stream_state_t *st, int idx) {
    if (idx < 0 || idx >= (int)st->tool_count) return;
    cm_event_t ev = {0};
    ev.type = CM_EVENT_TOOL_CALL_READY;
    cm_tool_call_t tc = {0};
    if (st->tools[idx].id)
        tc.id = (cm_str_view_t){ .data = st->tools[idx].id, .len = strlen(st->tools[idx].id) };
    if (st->tools[idx].name)
        tc.name = (cm_str_view_t){ .data = st->tools[idx].name, .len = strlen(st->tools[idx].name) };
    if (st->tools[idx].args)
        tc.arguments_json = (cm_str_view_t){ .data = st->tools[idx].args, .len = strlen(st->tools[idx].args) };
    ev.as.tool_call = tc;
    if (st->emit) st->emit(&ev, st->emit_ctx);
}

/* 发射文本增量 */
static void emit_text_delta(openai_stream_state_t *st, cm_str_view_t text) {
    if (text.data == NULL || text.len == 0) return;
    cm_event_t ev = {0};
    ev.type = CM_EVENT_TEXT_DELTA;
    ev.as.text = text;
    if (st->emit) st->emit(&ev, st->emit_ctx);
}

/* 发射推理增量 */
static void emit_thinking_delta(openai_stream_state_t *st, cm_str_view_t text,
                                cm_str_view_t sig) {
    if (text.data == NULL && sig.data == NULL) return;
    cm_event_t ev = {0};
    ev.type = CM_EVENT_THINKING_DELTA;
    ev.as.text = text; /* 简化：thinking 文本走 text 字段；signature 由上层另行处理 */
    if (st->emit) st->emit(&ev, st->emit_ctx);
}
/* decode_stream_event */

/* ========================================================================
 * decode_stream_event：单条 SSE data -> 0..N 个统一事件
 * ======================================================================== */
static cm_status_t openai_decode_stream_event(
    void *adapter_ctx,
    void *stream_state,
    const cm_sse_event_t *sse,
    cm_event_emit_fn emit,
    void *emit_ctx,
    cm_error_t *error)
{
    (void)adapter_ctx;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL || sse == NULL || sse->data == NULL) {
        return CM_OK; /* 空事件忽略 */
    }
    st->emit = emit;
    st->emit_ctx = emit_ctx;
    const cm_allocator_t *a = st->allocator;

    /* [DONE] 终止标记（仅 OpenAI 兼容协议） */
    if (strcmp(sse->data, "[DONE]") == 0) {
        return CM_OK;
    }

    yyjson_doc *doc = yyjson_read(sse->data, strlen(sse->data), 0);
    if (doc == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "failed to parse SSE chunk JSON");
        }
        return CM_ERR_PROTOCOL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root) == 0) {
        yyjson_doc_free(doc);
        return CM_OK;
    }

    /* usage（流尾可能携带） */
    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (usage != NULL && !st->usage_emitted) {
        cm_event_t ev = {0};
        ev.type = CM_EVENT_USAGE;
        yyjson_val *pi = yyjson_obj_get(usage, "prompt_tokens");
        yyjson_val *co = yyjson_obj_get(usage, "completion_tokens");
        yyjson_val *tt = yyjson_obj_get(usage, "total_tokens");
        ev.as.usage.input_tokens = pi ? yyjson_get_uint(pi) : 0;
        ev.as.usage.output_tokens = co ? yyjson_get_uint(co) : 0;
        ev.as.usage.total_tokens = tt ? yyjson_get_uint(tt) : 0;
        ev.as.usage.available = true;
        if (emit) emit(&ev, emit_ctx);
        st->usage_emitted = true;
    }

    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
        yyjson_val *c0 = yyjson_arr_get(choices, 0);
        yyjson_val *delta = yyjson_obj_get(c0, "delta");
        if (delta != NULL) {
            /* 文本增量 */
            cm_str_view_t content = yy_to_view(yyjson_obj_get(delta, "content"));
            if (content.data != NULL && content.len > 0) {
                emit_text_delta(st, content);
            }
            /* 推理增量（reasoning_content） */
            cm_str_view_t reasoning = yy_to_view(yyjson_obj_get(delta, "reasoning_content"));
            if (reasoning.data != NULL && reasoning.len > 0) {
                emit_thinking_delta(st, reasoning, (cm_str_view_t){0});
            }
            /* 工具调用增量 */
            yyjson_val *tcs = yyjson_obj_get(delta, "tool_calls");
            if (yyjson_is_arr(tcs)) {
                size_t n = yyjson_arr_size(tcs);
                for (size_t i = 0; i < n; i++) {
                    yyjson_val *tc = yyjson_arr_get(tcs, i);
                    yyjson_val *idxv = yyjson_obj_get(tc, "index");
                    uint64_t index = idxv ? yyjson_get_uint(idxv) : i;
                    int slot = tool_slot(st, index);
                    if (slot < 0) continue;
                    yyjson_val *idv = yyjson_obj_get(tc, "id");
                    if (idv != NULL) {
                        const char *v = yyjson_get_str(idv);
                        if (v) {
                            a->free_fn(a->ctx, st->tools[slot].id);
                            st->tools[slot].id =
                                str_dup_cat(a, v, strlen(v), NULL, 0);
                            st->tools[slot].has_id = true;
                        }
                    }
                    yyjson_val *fn = yyjson_obj_get(tc, "function");
                    if (fn != NULL) {
                        yyjson_val *nm = yyjson_obj_get(fn, "name");
                        if (nm != NULL) {
                            const char *v = yyjson_get_str(nm);
                            if (v) {
                                a->free_fn(a->ctx, st->tools[slot].name);
                                st->tools[slot].name =
                                    str_dup_cat(a, v, strlen(v), NULL, 0);
                            }
                        }
                        yyjson_val *ar = yyjson_obj_get(fn, "arguments");
                        if (ar != NULL) {
                            const char *v = yyjson_get_str(ar);
                            if (v && *v) {
                                append_grow(a, &st->tools[slot].args, v, strlen(v));
                            }
                        }
                    }
                    /* 发射 delta 事件 */
                    cm_event_t ev = {0};
                    ev.type = CM_EVENT_TOOL_CALL_DELTA;
                    if (emit) emit(&ev, emit_ctx);
                }
            }
        }
        /* finish_reason */
        yyjson_val *fr = yyjson_obj_get(c0, "finish_reason");
        if (fr != NULL) {
            const char *f = yyjson_get_str(fr);
            if (f != NULL) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_FINISH;
                if (strcmp(f, "length") == 0) ev.as.finish_reason = CM_FINISH_LENGTH;
                else if (strcmp(f, "tool_calls") == 0) ev.as.finish_reason = CM_FINISH_TOOL_CALL;
                else if (strcmp(f, "content_filter") == 0) ev.as.finish_reason = CM_FINISH_CONTENT_FILTER;
                else ev.as.finish_reason = CM_FINISH_STOP;
                if (emit) emit(&ev, emit_ctx);
            }
        }
    }

    yyjson_doc_free(doc);
    return CM_OK;
}

/* 流 EOF：冲刷未闭合的工具调用 */
static cm_status_t openai_stream_state_finish(
    void *adapter_ctx,
    void *stream_state,
    cm_event_emit_fn emit,
    void *emit_ctx,
    cm_error_t *error)
{
    (void)adapter_ctx;
    (void)error;
    openai_stream_state_t *st = (openai_stream_state_t *)stream_state;
    if (st == NULL) return CM_OK;
    st->emit = emit;
    st->emit_ctx = emit_ctx;
    for (size_t i = 0; i < st->tool_count; i++) {
        if (st->tools[i].name != NULL) {
            emit_tool_ready(st, (int)i);
        }
    }
    return CM_OK;
}

/* ========================================================================
 * Vtable 与注册
 * ======================================================================== */
static void openai_destroy(void *adapter_ctx) {
    (void)adapter_ctx; /* 静态单例，无需释放 */
}

static const cm_protocol_adapter_vtable_t g_openai_chat_vtable = {
    .abi_version = 2,
    .name = { .data = "openai-chat", .len = 11 },
    .protocol = CM_PROTOCOL_OPENAI_CHAT,
    .encode_request = openai_encode_request,
    .decode_response = openai_decode_response,
    .free_http_request = openai_free_http_request,
    .stream_state_create = openai_stream_state_create,
    .decode_stream_event = openai_decode_stream_event,
    .stream_state_finish = openai_stream_state_finish,
    .stream_state_destroy = openai_stream_state_destroy,
    .destroy = openai_destroy,
};

void cm_openai_chat_adapter_register(void) {
    cm_adapter_register(&g_openai_chat_vtable);
}
