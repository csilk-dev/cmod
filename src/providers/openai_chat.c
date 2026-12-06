/**
 * @file openai_chat.c
 * @brief OpenAI Chat Completions protocol adapter.
 *
 * Encodes unified cm_chat_request_t to OpenAI-compatible JSON
 * and decodes responses back to cm_chat_response_t.
 *
 * JSON encoding uses yyjson's mutable API (json_writer.h); decoding uses
 * yyjson's read API (provider_util.h). yyjson is vendored and compiled
 * into the library.
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_sse_parser.h"
#include "../stream/tool_assembly.h"
#include "json_writer.h"
#include "provider_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define OPENAI_CHAT_PATH "/chat/completions"

/* Find the start of a JSON string value after a key like "content":" */

/* Copy a JSON string value (until unescaped quote) into out buffer.
   Returns length, or -1 on truncation. */

/* Helper to build JSON body manually. */
/* ============================================================================
 * OpenAI Chat Completions request body builder.
 * Reference: https://platform.openai.com/docs/api-reference/chat/create
 * ==========================================================================*/

/* Encode one message's content per OpenAI spec:
 * - single TEXT part  -> "content": "string"
 * - otherwise         -> "content": [ {"type":"text","text":"..."}, ... ]
 *   image_url  -> {"type":"image_url","image_url":{"url":"...","detail":"..."}}
 *   image_data -> {"type":"image_url","image_url":{"url":"data:<mime>;base64,<data>"}}
 */
static int openai_encode_content(jw_t* w, const cm_message_t* m)
{
    if (m->part_count == 1 && m->parts[0].type == CM_PART_TEXT) {
        /* Simple string content */
        return jw_val_str(w, m->parts[0].as.text.data, m->parts[0].as.text.len);
    }

    /* Content parts array */
    if (jw_arr_open(w) < 0)
        return -1;
    for (size_t j = 0; j < m->part_count; ++j) {
        const cm_content_part_t* p = &m->parts[j];
        switch (p->type) {
        case CM_PART_TEXT:
            if (jw_obj_open(w) < 0)
                return -1;
            if (jw_key(w, "type") < 0 || jw_val_cstr(w, "text") < 0)
                return -1;
            if (jw_key(w, "text") < 0 || jw_val_str(w, p->as.text.data, p->as.text.len) < 0)
                return -1;
            if (jw_obj_close(w) < 0)
                return -1;
            break;
        case CM_PART_IMAGE_URL:
            if (jw_obj_open(w) < 0)
                return -1;
            if (jw_key(w, "type") < 0 || jw_val_cstr(w, "image_url") < 0)
                return -1;
            if (jw_key(w, "image_url") < 0 || jw_obj_open(w) < 0)
                return -1;
            if (jw_key(w, "url") < 0 ||
                jw_val_str(w, p->as.image_url.url.data, p->as.image_url.url.len) < 0)
                return -1;
            if (p->as.image_url.detail.len > 0) {
                if (jw_key(w, "detail") < 0 ||
                    jw_val_str(w, p->as.image_url.detail.data, p->as.image_url.detail.len) < 0)
                    return -1;
            }
            if (jw_obj_close(w) < 0)
                return -1; /* image_url */
            if (jw_obj_close(w) < 0)
                return -1; /* part */
            break;
        case CM_PART_IMAGE_DATA:
            /* OpenAI accepts base64 images as data: URLs in image_url */
            {
                jw_sb_t url;
                if (jw_sb_init(&url) < 0)
                    return -1;
                int rc =
                    jw_sb_raw(&url, "data:", 5) ||
                    jw_sb_raw(
                        &url, p->as.image_data.mime_type.data, p->as.image_data.mime_type.len) ||
                    jw_sb_raw(&url, ";base64,", 8) ||
                    jw_sb_raw(
                        &url, p->as.image_data.base64_data.data, p->as.image_data.base64_data.len);
                if (rc == 0 && jw_obj_open(w) == 0 && jw_key(w, "type") == 0 &&
                    jw_val_cstr(w, "image_url") == 0 && jw_key(w, "image_url") == 0 &&
                    jw_obj_open(w) == 0 && jw_key(w, "url") == 0 &&
                    jw_val_str(w, url.buf, url.len) == 0 && jw_obj_close(w) == 0 &&
                    jw_obj_close(w) == 0) {
                    jw_sb_free(&url);
                    break;
                }
                jw_sb_free(&url);
                return -1;
            }
        default:
            /* Skip unsupported part types */
            break;
        }
    }
    return jw_arr_close(w);
}

static const char* openai_role_str(cm_role_t r)
{
    switch (r) {
    case CM_ROLE_SYSTEM:
        return "system";
    case CM_ROLE_DEVELOPER:
        return "developer";
    case CM_ROLE_USER:
        return "user";
    case CM_ROLE_ASSISTANT:
        return "assistant";
    case CM_ROLE_TOOL:
        return "tool";
    default:
        return "user";
    }
}

/* Build the full OpenAI Chat Completions request JSON.
 * Reference: POST https://api.openai.com/v1/chat/completions */
static char* build_json_body_impl(const cm_chat_request_t* req)
{
    jw_t w;
    if (jw_init(&w) < 0)
        return NULL;

    if (jw_obj_open(&w) < 0)
        goto fail;

    /* model (required) */
    if (jw_key(&w, "model") < 0 || jw_val_str(&w, req->model_id.data, req->model_id.len) < 0)
        goto fail;

    /* messages (required) */
    if (jw_key(&w, "messages") < 0 || jw_arr_open(&w) < 0)
        goto fail;
    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "role") < 0 || jw_val_cstr(&w, openai_role_str(m->role)) < 0)
            goto fail;

        if (m->role == CM_ROLE_TOOL && m->tool_call_id.len > 0) {
            if (jw_key(&w, "tool_call_id") < 0 ||
                jw_val_str(&w, m->tool_call_id.data, m->tool_call_id.len) < 0)
                goto fail;
        }

        if (m->name.len > 0) {
            if (jw_key(&w, "name") < 0 || jw_val_str(&w, m->name.data, m->name.len) < 0)
                goto fail;
        }

        /* content: string or parts array */
        if (m->part_count > 0) {
            if (jw_key(&w, "content") < 0)
                goto fail;
            if (openai_encode_content(&w, m) < 0)
                goto fail;
        } else {
            /* null content (e.g. assistant message with only tool_calls) */
            if (jw_key(&w, "content") < 0 || jw_val_null(&w) < 0)
                goto fail;
        }

        /* assistant tool_calls */
        if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
            if (jw_key(&w, "tool_calls") < 0 || jw_arr_open(&w) < 0)
                goto fail;
            for (size_t j = 0; j < m->tool_call_count; ++j) {
                const cm_tool_call_ref_t* tc = &m->tool_calls[j];
                if (jw_obj_open(&w) < 0)
                    goto fail;
                if (jw_key(&w, "id") < 0 || jw_val_str(&w, tc->id.data, tc->id.len) < 0)
                    goto fail;
                if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "function") < 0)
                    goto fail;
                if (jw_key(&w, "function") < 0 || jw_obj_open(&w) < 0)
                    goto fail;
                if (jw_key(&w, "name") < 0 ||
                    jw_val_str(&w, tc->function_name.data, tc->function_name.len) < 0)
                    goto fail;
                if (jw_key(&w, "arguments") < 0 ||
                    jw_val_str(&w, tc->arguments_json.data, tc->arguments_json.len) < 0)
                    goto fail;
                if (jw_obj_close(&w) < 0)
                    goto fail; /* function */
                if (jw_obj_close(&w) < 0)
                    goto fail; /* tool_call */
            }
            if (jw_arr_close(&w) < 0)
                goto fail;
        }

        if (jw_obj_close(&w) < 0)
            goto fail; /* message */
    }
    if (jw_arr_close(&w) < 0)
        goto fail; /* messages */

    /* tools: [{"type":"function","function":{"name","description","parameters","strict"}}] */
    if (req->tool_count > 0 && req->tools) {
        if (jw_key(&w, "tools") < 0 || jw_arr_open(&w) < 0)
            goto fail;
        for (size_t i = 0; i < req->tool_count; ++i) {
            const cm_tool_t* t = &req->tools[i];
            if (jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "function") < 0)
                goto fail;
            if (jw_key(&w, "function") < 0 || jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "name") < 0 || jw_val_str(&w, t->name.data, t->name.len) < 0)
                goto fail;
            if (t->description.len > 0) {
                if (jw_key(&w, "description") < 0 ||
                    jw_val_str(&w, t->description.data, t->description.len) < 0)
                    goto fail;
            }
            if (t->parameters_json_schema.len > 0) {
                if (jw_key(&w, "parameters") < 0 ||
                    jw_val_raw(&w, t->parameters_json_schema.data, t->parameters_json_schema.len) <
                        0)
                    goto fail;
            } else {
                if (jw_key(&w, "parameters") < 0 || jw_obj_open(&w) < 0 || jw_obj_close(&w) < 0)
                    goto fail;
            }
            if (t->strict) {
                if (jw_key(&w, "strict") < 0 || jw_val_bool(&w, true) < 0)
                    goto fail;
            }
            if (jw_obj_close(&w) < 0)
                goto fail; /* function */
            if (jw_obj_close(&w) < 0)
                goto fail; /* tool */
        }
        if (jw_arr_close(&w) < 0)
            goto fail;

        /* tool_choice: "none"|"auto"|"required"|{"type":"function","function":{"name":"..."}} */
        if (jw_key(&w, "tool_choice") < 0)
            goto fail;
        switch (req->tool_choice) {
        case CM_TOOL_CHOICE_NONE:
            jw_val_cstr(&w, "none");
            break;
        case CM_TOOL_CHOICE_REQUIRED:
            jw_val_cstr(&w, "required");
            break;
        case CM_TOOL_CHOICE_NAMED:
            if (jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "function") < 0)
                goto fail;
            if (jw_key(&w, "function") < 0 || jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "name") < 0 ||
                jw_val_str(&w, req->tool_choice_name.data, req->tool_choice_name.len) < 0)
                goto fail;
            if (jw_obj_close(&w) < 0)
                goto fail;
            if (jw_obj_close(&w) < 0)
                goto fail;
            break;
        case CM_TOOL_CHOICE_AUTO:
        default:
            jw_val_cstr(&w, "auto");
            break;
        }
    }

    /* Generation options */
    if (req->options.has_temperature) {
        if (jw_key(&w, "temperature") < 0 || jw_val_double(&w, req->options.temperature) < 0)
            goto fail;
    }
    if (req->options.has_top_p) {
        if (jw_key(&w, "top_p") < 0 || jw_val_double(&w, req->options.top_p) < 0)
            goto fail;
    }
    if (req->options.has_max_completion_tokens && req->options.max_completion_tokens > 0) {
        /* o-series models require max_completion_tokens (max_tokens is rejected) */
        if (jw_key(&w, "max_completion_tokens") < 0 ||
            jw_val_int(&w, (long long)req->options.max_completion_tokens) < 0)
            goto fail;
    } else if (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) {
        if (jw_key(&w, "max_tokens") < 0 ||
            jw_val_int(&w, (long long)req->options.max_output_tokens) < 0)
            goto fail;
    }
    if (req->options.has_reasoning_effort && req->options.reasoning_effort.len > 0) {
        if (jw_key(&w, "reasoning_effort") < 0 ||
            jw_val_str(&w, req->options.reasoning_effort.data, req->options.reasoning_effort.len) <
                0)
            goto fail;
    }
    if (req->options.has_frequency_penalty) {
        if (jw_key(&w, "frequency_penalty") < 0 ||
            jw_val_double(&w, req->options.frequency_penalty) < 0)
            goto fail;
    }
    if (req->options.has_presence_penalty) {
        if (jw_key(&w, "presence_penalty") < 0 ||
            jw_val_double(&w, req->options.presence_penalty) < 0)
            goto fail;
    }
    if (req->options.has_seed) {
        if (jw_key(&w, "seed") < 0 || jw_val_uint(&w, (unsigned long long)req->options.seed) < 0)
            goto fail;
    }
    if (req->options.stop_sequence_count > 0 && req->options.stop_sequences) {
        if (jw_key(&w, "stop") < 0 || jw_arr_open(&w) < 0)
            goto fail;
        for (size_t i = 0; i < req->options.stop_sequence_count; ++i) {
            if (jw_val_str(&w,
                           req->options.stop_sequences[i].data,
                           req->options.stop_sequences[i].len) < 0)
                goto fail;
        }
        if (jw_arr_close(&w) < 0)
            goto fail;
    }

    /* response_format (raw JSON object) */
    if (req->response_format_json.len > 0) {
        if (jw_key(&w, "response_format") < 0 ||
            jw_val_raw(&w, req->response_format_json.data, req->response_format_json.len) < 0)
            goto fail;
    }

    /* stream + stream_options (include_usage so the final chunk carries usage) */
    if (jw_key(&w, "stream") < 0 || jw_val_bool(&w, req->stream != 0) < 0)
        goto fail;
    if (req->stream) {
        if (jw_key(&w, "stream_options") < 0 || jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "include_usage") < 0 || jw_val_bool(&w, true) < 0)
            goto fail;
        if (jw_obj_close(&w) < 0)
            goto fail;
    }

    if (jw_obj_close(&w) < 0)
        goto fail;
    return jw_detach(&w);

fail:
    jw_free(&w);
    return NULL;
}

/* Test hook: expose body builder */
char* cm_test_build_openai_body(const cm_chat_request_t* req)
{
    return build_json_body_impl(req);
}

/* Extract a JSON string field value (after "key":") into out.
   Returns length, -1 if not found or truncated. */

/* Extract a numeric field (after "key":) as long long. Returns 1 if found. */

/* Forward declarations */
static void parse_sse_data_ex(const char* data,
                              size_t len,
                              cm_event_callback_fn cb,
                              void* userdata,
                              cm_tool_assembler_t* asm,
                              int* finished_flag);

/* Parse one OpenAI SSE data payload (chat.completion chunk) with yyjson.
 * Official chunk schema (platform.openai.com/docs/api-reference/chat/streaming):
 * {"id","choices":[{"index","delta":{"role","content","tool_calls":[{"index","id",
 *   "type","function":{"name","arguments"}}]},"finish_reason":null}],"usage":{...}}
 */
static void parse_sse_data_ex(const char* data,
                              size_t len,
                              cm_event_callback_fn cb,
                              void* userdata,
                              cm_tool_assembler_t* asm,
                              int* finished_flag)
{
    if (!data || len == 0)
        return;
    if (len == 6 && memcmp(data, "[DONE]", 6) == 0)
        return;
    yyjson_doc* doc = cm_json_parse(data, len);
    if (!doc)
        return;
    yyjson_val* root = yyjson_doc_get_root(doc);

    yyjson_val* choices = cm_jget(root, "choices");
    if (cm_jis_arr(choices)) {
        size_t idx, max;
        yyjson_val* ch;
        yyjson_arr_foreach(choices, idx, max, ch)
        {
            yyjson_val* delta = cm_jget(ch, "delta");
            if (cm_jis_obj(delta)) {
                /* content -> TEXT_DELTA */
                yyjson_val* content = cm_jget(delta, "content");
                if (cm_jis_str(content) && cb) {
                    cm_event_t ev = {0};
                    ev.type = CM_EVENT_TEXT_DELTA;
                    ev.as.text.data = yyjson_get_str(content);
                    ev.as.text.len = yyjson_get_len(content);
                    cb(&ev, userdata);
                }
                /* tool_calls[] -> assembler */
                yyjson_val* tcs = cm_jget(delta, "tool_calls");
                if (cm_jis_arr(tcs) && asm) {
                    size_t ti, tmax;
                    yyjson_val* tc;
                    yyjson_arr_foreach(tcs, ti, tmax, tc)
                    {
                        cm_str_view_t id = {0}, name = {0}, args = {0};
                        id.data = cm_jstr(cm_jget(tc, "id"));
                        id.len = cm_jlen(cm_jget(tc, "id"));
                        yyjson_val* fn = cm_jget(tc, "function");
                        if (cm_jis_obj(fn)) {
                            name.data = cm_jstr(cm_jget(fn, "name"));
                            name.len = cm_jlen(cm_jget(fn, "name"));
                            args.data = cm_jstr(cm_jget(fn, "arguments"));
                            args.len = cm_jlen(cm_jget(fn, "arguments"));
                        }
                        int tindex = (int)cm_jint(cm_jget(tc, "index"));
                        cm_tool_assembler_feed(asm, tindex, id, name, args, cb, userdata);
                    }
                }
            }
            /* finish_reason */
            const char* fr = cm_jstr(cm_jget(ch, "finish_reason"));
            if (fr && cb) {
                if (finished_flag)
                    *finished_flag = 1;
                if (asm && strcmp(fr, "tool_calls") == 0)
                    cm_tool_assembler_flush(asm, cb, userdata);
                cm_event_t ev = {0};
                ev.type = CM_EVENT_FINISH;
                if (strcmp(fr, "stop") == 0)
                    ev.as.finish.reason = CM_FINISH_STOP;
                else if (strcmp(fr, "length") == 0)
                    ev.as.finish.reason = CM_FINISH_LENGTH;
                else if (strcmp(fr, "tool_calls") == 0)
                    ev.as.finish.reason = CM_FINISH_TOOL_CALLS;
                else if (strcmp(fr, "content_filter") == 0)
                    ev.as.finish.reason = CM_FINISH_CONTENT_FILTER;
                else
                    ev.as.finish.reason = CM_FINISH_UNKNOWN;
                cb(&ev, userdata);
            }
        }
    }

    /* usage (final chunk with stream_options.include_usage) */
    yyjson_val* usage = cm_jget(root, "usage");
    if (cm_jis_obj(usage) && cb) {
        uint64_t pt = (uint64_t)cm_juint(cm_jget(usage, "prompt_tokens"));
        uint64_t ct = (uint64_t)cm_juint(cm_jget(usage, "completion_tokens"));
        uint64_t tt = (uint64_t)cm_juint(cm_jget(usage, "total_tokens"));
        if (pt || ct || tt) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = pt;
            ev.as.usage.completion_tokens = ct;
            ev.as.usage.total_tokens = tt;
            ev.as.usage.available = true;
            cb(&ev, userdata);
        }
    }

    yyjson_doc_free(doc);
}

/* Decode an OpenAI chat completion JSON body into cm_chat_response_t (yyjson).
 * Exposed (non-static) so the async path reuses the exact same decoder. */
cm_chat_response_t* cm_openai_decode_chat_body(const char* body, size_t len)
{
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r)
        return NULL;

    yyjson_doc* doc = cm_json_parse(body, len);
    if (doc) {
        yyjson_val* root = yyjson_doc_get_root(doc);

        r->id = cm_jdup_str(cm_jget(root, "id"));
        r->model = cm_jdup_str(cm_jget(root, "model"));
        r->created = (int)cm_jint(cm_jget(root, "created"));
        {
            char* obj = cm_jdup_str(cm_jget(root, "object"));
            r->object = obj;
        }

        /* choices[] */
        yyjson_val* choices = cm_jget(root, "choices");
        if (cm_jis_arr(choices)) {
            size_t n = yyjson_arr_size(choices);
            r->choices = (cm_message_t*)calloc(n ? n : 1, sizeof(cm_message_t));
            r->choices_count = n;
            size_t idx, max;
            yyjson_val* ch;
            yyjson_arr_foreach(choices, idx, max, ch)
            {
                cm_message_t* cm = &r->choices[idx];
                cm->struct_size = sizeof(cm_message_t);
                cm->role = CM_ROLE_ASSISTANT;

                yyjson_val* msg = cm_jget(ch, "message");
                if (cm_jis_obj(msg)) {
                    yyjson_val* content = cm_jget(msg, "content");
                    if (cm_jis_str(content)) {
                        cm_content_part_t* part =
                            (cm_content_part_t*)calloc(1, sizeof(cm_content_part_t));
                        if (part) {
                            part->struct_size = sizeof(cm_content_part_t);
                            part->type = CM_PART_TEXT;
                            part->as.text.data = cm_jdup_str(content);
                            part->as.text.len = cm_jlen(content);
                            cm->parts = part;
                            cm->part_count = 1;
                        }
                    }
                    /* tool_calls[]: [{"id","type","function":{"name","arguments"}}] */
                    yyjson_val* tcs = cm_jget(msg, "tool_calls");
                    if (cm_jis_arr(tcs) && yyjson_arr_size(tcs) > 0) {
                        size_t nt = yyjson_arr_size(tcs);
                        cm_tool_call_ref_t* arr =
                            (cm_tool_call_ref_t*)calloc(nt, sizeof(cm_tool_call_ref_t));
                        cm->tool_calls = arr;
                        cm->tool_call_count = nt;
                        size_t ti, tmax;
                        yyjson_val* tc;
                        yyjson_arr_foreach(tcs, ti, tmax, tc)
                        {
                            cm_tool_call_ref_t* t = &arr[ti];
                            t->struct_size = sizeof(cm_tool_call_ref_t);
                            t->id.data = cm_jdup_str(cm_jget(tc, "id"));
                            t->id.len = cm_jlen(cm_jget(tc, "id"));
                            {
                                static const char fn[] = "function";
                                t->type.data = fn;
                                t->type.len = 8;
                            }
                            yyjson_val* fn = cm_jget(tc, "function");
                            if (cm_jis_obj(fn)) {
                                t->function_name.data = cm_jdup_str(cm_jget(fn, "name"));
                                t->function_name.len = cm_jlen(cm_jget(fn, "name"));
                                t->arguments_json.data = cm_jdup_str(cm_jget(fn, "arguments"));
                                t->arguments_json.len = cm_jlen(cm_jget(fn, "arguments"));
                            }
                        }
                    }
                }

                /* finish_reason per choice -> response-level finish_reason */
                yyjson_val* fr = cm_jget(ch, "finish_reason");
                const char* frs = cm_jstr(fr);
                if (frs) {
                    if (strcmp(frs, "tool_calls") == 0)
                        r->finish_reason = CM_FINISH_TOOL_CALLS;
                    else if (strcmp(frs, "length") == 0)
                        r->finish_reason = CM_FINISH_LENGTH;
                    else if (strcmp(frs, "content_filter") == 0)
                        r->finish_reason = CM_FINISH_CONTENT_FILTER;
                    else
                        r->finish_reason = CM_FINISH_STOP;
                }
            }
        }

        /* usage */
        yyjson_val* usage = cm_jget(root, "usage");
        if (cm_jis_obj(usage)) {
            r->usage.prompt_tokens = (uint64_t)cm_juint(cm_jget(usage, "prompt_tokens"));
            r->usage.completion_tokens = (uint64_t)cm_juint(cm_jget(usage, "completion_tokens"));
            r->usage.total_tokens = (uint64_t)cm_juint(cm_jget(usage, "total_tokens"));
            r->usage.available =
                (r->usage.prompt_tokens || r->usage.completion_tokens || r->usage.total_tokens);
        }

        yyjson_doc_free(doc);
    }
    return r;
}

int openai_http_chat(cm_http_client_t* http,
                     const char* base_url,
                     const char* api_key,
                     const cm_chat_request_t* req,
                     const char* remote_model,
                     cm_chat_response_t** resp,
                     cm_error_t* error)
{
    /* Build a local copy with the remote model name and stream=0 */
    cm_chat_request_t local = *req;
    local.model_id = cm_str_from_cstr(remote_model);
    local.stream = 0;

    char* json = build_json_body_impl(&local);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);

    const char* hdrs[] = {auth, "Content-Type: application/json", NULL};

    char url[512];
    int n = snprintf(url, sizeof(url), "%s%s", base_url, OPENAI_CHAT_PATH);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        explicit_bzero(auth, sizeof(auth));
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(http,
                          cm_str_from_cstr(url),
                          CM_STR_LIT("application/json"),
                          cm_str_from_cstr(json),
                          hdrs,
                          2,
                          &http_resp,
                          30000);

    explicit_bzero(auth, sizeof(auth));
    free(json);

    if (rc != CM_OK) {
        if (error)
            error->code = rc;
        return rc;
    }

    if (http_resp.status_code != 200) {
        /* Official error body: {"error":{"message":"...","type":"...","code":"..."}} */
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = http_resp.status_code;
            error->retry_after_ms = cm_parse_retry_after_ms(&http_resp);
            cm_fill_error_details(
                error, http_resp.body, http_resp.body ? strlen(http_resp.body) : 0, &http_resp);
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    /* Decode the response body with yyjson.
     * Official schema (platform.openai.com/docs/api-reference/chat/object):
     * {"id","object","created","model",
     *  "choices":[{"index","message":{"role","content","tool_calls"},
     *              "finish_reason"}],
     *  "usage":{"prompt_tokens","completion_tokens","total_tokens"}} */
    cm_chat_response_t* r = cm_openai_decode_chat_body(http_resp.body, strlen(http_resp.body));
    cm_http_response_free(&http_resp);
    if (!r) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}

/* ---- Streaming ---- */

/* Context passed through curl chunk callback → SSE parser → event callback */
typedef struct {
    cm_event_callback_fn cb;
    void* userdata;
    cm_tool_assembler_t* asm;
    int done;     /* set when [DONE] received */
    int finished; /* set when a finish_reason chunk was seen */
} stream_parse_ctx_t;

/* SSE parser callback: receives raw "data:" payload as TEXT_DELTA */
static cm_stream_action_t sse_data_handler(const cm_event_t* event, void* userdata)
{
    stream_parse_ctx_t* ctx = (stream_parse_ctx_t*)userdata;
    if (event->type == CM_EVENT_TEXT_DELTA) {
        const char* data = event->as.text.data;
        size_t len = event->as.text.len;
        if (len == 6 && memcmp(data, "[DONE]", 6) == 0) {
            ctx->done = 1;
            /* Flush any pending tool calls */
            if (ctx->asm)
                cm_tool_assembler_flush(ctx->asm, ctx->cb, ctx->userdata);
            /* Emit FINISH only if no finish_reason chunk was seen
             * (official streams always send finish_reason before [DONE]) */
            if (!ctx->finished && ctx->cb) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_FINISH;
                ev.as.finish.reason = CM_FINISH_STOP;
                ctx->cb(&ev, ctx->userdata);
            }
            return CM_STREAM_STOP;
        }
        parse_sse_data_ex(data, len, ctx->cb, ctx->userdata, ctx->asm, &ctx->finished);
    }
    return CM_STREAM_CONTINUE;
}

/* Curl chunk callback: feeds bytes into the SSE parser */
struct sse_feed_ctx {
    cm_sse_parser_t* parser;
    cm_event_callback_fn sse_cb;
    void* sse_userdata;
};

static int curl_chunk_to_sse(const char* data, size_t len, void* userdata)
{
    struct sse_feed_ctx* fc = (struct sse_feed_ctx*)userdata;
    int consumed = cm_sse_parser_feed(fc->parser, data, len, fc->sse_cb, fc->sse_userdata);
    if (consumed < 0)
        return 1; /* abort */
    return 0;
}

int openai_http_chat_stream(cm_http_client_t* http,
                            const char* base_url,
                            const char* api_key,
                            const cm_chat_request_t* req,
                            const char* remote_model,
                            cm_event_callback_fn cb,
                            void* userdata,
                            cm_error_t* error)
{
    cm_chat_request_t local = *req;
    local.model_id = cm_str_from_cstr(remote_model);
    local.stream = 1;

    char* json = build_json_body_impl(&local);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);

    const char* hdrs[] = {auth, "Content-Type: application/json", NULL};

    char url[512];
    int n = snprintf(url, sizeof(url), "%s%s", base_url, OPENAI_CHAT_PATH);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        explicit_bzero(auth, sizeof(auth));
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* Emit START event */
    cm_event_t start_ev = {0};
    start_ev.type = CM_EVENT_START;
    if (cb) {
        cm_stream_action_t act = cb(&start_ev, userdata);
        if (act == CM_STREAM_STOP) {
            explicit_bzero(auth, sizeof(auth));
            free(json);
            if (error)
                error->code = CM_ERR_CANCELLED;
            return CM_ERR_CANCELLED;
        }
    }

    /* Set up SSE parser pipeline */
    cm_sse_parser_t* parser = cm_sse_parser_create();
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    if (!parser || !asm) {
        cm_sse_parser_destroy(parser);
        cm_tool_assembler_destroy(asm);
        explicit_bzero(auth, sizeof(auth));
        free(json);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }
    stream_parse_ctx_t parse_ctx = {cb, userdata, asm, 0, 0};

    struct sse_feed_ctx feed_ctx = {parser, sse_data_handler, &parse_ctx};

    int status = 0;
    int rc = cm_http_post_stream(http,
                                 cm_str_from_cstr(url),
                                 CM_STR_LIT("application/json"),
                                 cm_str_from_cstr(json),
                                 hdrs,
                                 2,
                                 curl_chunk_to_sse,
                                 &feed_ctx,
                                 &status,
                                 60000 /* streaming timeout */
    );

    cm_sse_parser_destroy(parser);
    cm_tool_assembler_destroy(asm);
    explicit_bzero(auth, sizeof(auth));
    free(json);

    if (rc != CM_OK) {
        if (error) {
            error->code = rc;
            error->http_status = status;
            /* streaming: no buffered response headers; server hint unavailable */
            error->retry_after_ms = 0;
        }
        /* Emit ERROR event */
        if (cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_ERROR;
            ev.as.error.code = rc;
            ev.as.error.http_status = status;
            cb(&ev, userdata);
        }
        return rc;
    }

    if (status != 200) {
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = status;
            /* streaming: no buffered response headers; server hint unavailable */
            error->retry_after_ms = 0;
        }
        return CM_ERR_HTTP;
    }

    if (error)
        error->code = CM_OK;
    return CM_OK;
}

/* Test hook: parse an OpenAI SSE stream string without network (used by tests/fuzz). */
int cm_test_openai_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata)
{
    cm_sse_parser_t* parser = cm_sse_parser_create();
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    if (!parser || !asm) {
        cm_sse_parser_destroy(parser);
        cm_tool_assembler_destroy(asm);
        return CM_ERR_NOMEM;
    }
    stream_parse_ctx_t parse_ctx = {cb, userdata, asm, 0, 0};
    struct sse_feed_ctx feed_ctx = {parser, sse_data_handler, &parse_ctx};
    size_t len = strlen(sse_stream);
    size_t off = 0;
    while (off < len && !parse_ctx.done) {
        size_t chunk = len - off;
        if (chunk > 64)
            chunk = 64; /* simulate arbitrary TCP chunking */
        cm_sse_parser_feed(parser, sse_stream + off, chunk, sse_data_handler, &parse_ctx);
        off += chunk;
    }
    cm_sse_parser_destroy(parser);
    cm_tool_assembler_destroy(asm);
    (void)feed_ctx;
    return CM_OK;
}
