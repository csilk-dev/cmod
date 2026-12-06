/**
 * @file openai_chat.c
 * @brief OpenAI Chat Completions protocol adapter.
 *
 * Encodes unified cm_chat_request_t to OpenAI-compatible JSON
 * and decodes responses back to cm_chat_response_t.
 *
 * JSON encoding/decoding is done manually to avoid a hard dependency
 * on yyjson's non-inline symbols (this build ships yyjson.h only).
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_sse_parser.h"
#include "../stream/tool_assembly.h"
#include "json_writer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define OPENAI_CHAT_PATH "/chat/completions"

/* Find the start of a JSON string value after a key like "content":" */
static const char* find_json_string_value(const char* json, const char* key)
{
    const char* p = strstr(json, key);
    if (!p)
        return NULL;
    p += strlen(key);
    /* Skip whitespace and colon */
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != ':')
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != '"')
        return NULL;
    p++; /* skip opening quote */
    return p;
}

/* Copy a JSON string value (until unescaped quote) into out buffer.
   Returns length, or -1 on truncation. */
static int copy_json_string(const char* p, char* out, size_t out_size)
{
    size_t pos = 0;
    while (*p && *p != '"' && pos + 1 < out_size) {
        if (*p == '\\' && *(p + 1)) {
            p++; /* skip backslash */
            switch (*p) {
            case '"':
                out[pos++] = '"';
                break;
            case '\\':
                out[pos++] = '\\';
                break;
            case '/':
                out[pos++] = '/';
                break;
            case 'b':
                out[pos++] = '\b';
                break;
            case 'f':
                out[pos++] = '\f';
                break;
            case 'n':
                out[pos++] = '\n';
                break;
            case 'r':
                out[pos++] = '\r';
                break;
            case 't':
                out[pos++] = '\t';
                break;
            default:
                out[pos++] = *p;
                break;
            }
        } else {
            out[pos++] = *p;
        }
        p++;
    }
    out[pos] = '\0';
    return *p == '"' ? (int)pos : -1;
}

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
            if (jw_obj_open(w) < 0)
                return -1;
            if (jw_key(w, "type") < 0 || jw_val_cstr(w, "image_url") < 0)
                return -1;
            if (jw_key(w, "image_url") < 0 || jw_obj_open(w) < 0)
                return -1;
            if (jw_key(w, "url") < 0)
                return -1;
            if (jw_raw(w, "\"data:", 6) < 0)
                return -1;
            if (jw_raw(w, p->as.image_data.mime_type.data, p->as.image_data.mime_type.len) < 0)
                return -1;
            if (jw_raw(w, ";base64,", 8) < 0)
                return -1;
            if (jw_raw(w, p->as.image_data.base64_data.data, p->as.image_data.base64_data.len) < 0)
                return -1;
            if (jw_raw(w, "\"", 1) < 0)
                return -1;
            if (jw_obj_close(w) < 0)
                return -1;
            if (jw_obj_close(w) < 0)
                return -1;
            break;
        default:
            /* Skip unsupported part types in Phase 1 */
            w->depth--; /* undo arr_open's comma tracking for skipped item */
            w->need_comma[w->depth] = false;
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
    if (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) {
        if (jw_key(&w, "max_tokens") < 0 ||
            jw_val_int(&w, (long long)req->options.max_output_tokens) < 0)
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
static int extract_json_str(const char* json, const char* key, char* out, size_t out_size)
{
    const char* p = find_json_string_value(json, key);
    if (!p)
        return -1;
    return copy_json_string(p, out, out_size);
}

/* Extract a numeric field (after "key":) as long long. Returns 1 if found. */
static int extract_json_num(const char* json, const char* key, long long* out)
{
    const char* p = strstr(json, key);
    if (!p)
        return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p != ':')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    *out = atoll(p);
    return 1;
}

/* Forward declarations */
static void parse_sse_data_ex(const char* data,
                              size_t len,
                              cm_event_callback_fn cb,
                              void* userdata,
                              cm_tool_assembler_t* asm);

/* Parse tool_calls array from an OpenAI SSE delta. Feeds the assembler. */
static void parse_tool_calls(const char* json,
                             cm_tool_assembler_t* asm,
                             cm_event_callback_fn cb,
                             void* userdata)
{
    const char* tc = strstr(json, "\"tool_calls\"");
    if (!tc)
        return;

    /* Iterate over each tool_call object in the array */
    const char* p = strchr(tc, '[');
    if (!p)
        return;
    p++;

    while (*p && *p != ']') {
        if (*p != '{') {
            p++;
            continue;
        }

        /* Find the matching close brace of this tool_call object */
        int depth = 1;
        const char* start = p + 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '{')
                depth++;
            else if (*p == '}')
                depth--;
            if (depth > 0)
                p++;
        }
        size_t obj_len = (size_t)(p - start);

        /* Make a NUL-terminated copy of this tool_call object */
        char* obj = (char*)malloc(obj_len + 1);
        if (!obj)
            return;
        memcpy(obj, start, obj_len);
        obj[obj_len] = '\0';

        /* Extract index */
        long long idx = 0;
        extract_json_num(obj, "\"index\"", &idx);

        /* Extract id, name, arguments */
        char id[128] = {0}, name[256] = {0}, args[4096] = {0};
        int has_id = extract_json_str(obj, "\"id\"", id, sizeof(id)) > 0;
        int has_name = extract_json_str(obj, "\"name\"", name, sizeof(name)) > 0;
        int has_args = extract_json_str(obj, "\"arguments\"", args, sizeof(args)) > 0;

        cm_str_view_t id_v = has_id ? cm_str_from_cstr(id) : (cm_str_view_t){0};
        cm_str_view_t name_v = has_name ? cm_str_from_cstr(name) : (cm_str_view_t){0};
        cm_str_view_t args_v = has_args ? cm_str_from_cstr(args) : (cm_str_view_t){0};

        if (asm) {
            cm_tool_assembler_feed(asm, (int)idx, id_v, name_v, args_v, cb, userdata);
        }

        free(obj);
        p++; /* skip closing } */
    }
}

/* Parse one SSE data payload (OpenAI chat completion chunk) and emit events. */
static void parse_sse_data_ex(
    const char* data, size_t len, cm_event_callback_fn cb, void* userdata, cm_tool_assembler_t* asm)
{
    if (!data || len == 0)
        return;
    if (len == 6 && memcmp(data, "[DONE]", 6) == 0)
        return;

    /* Make a NUL-terminated copy for strstr-based parsing */
    char* json = (char*)malloc(len + 1);
    if (!json)
        return;
    memcpy(json, data, len);
    json[len] = '\0';

    /* Extract delta content */
    const char* delta = strstr(json, "\"delta\"");
    if (delta) {
        char content[4096];
        if (extract_json_str(delta, "\"content\"", content, sizeof(content)) > 0) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_TEXT_DELTA;
            ev.as.text.data = content;
            ev.as.text.len = strlen(content);
            if (cb)
                cb(&ev, userdata);
        }

        /* Tool calls */
        parse_tool_calls(delta, asm, cb, userdata);
    }

    /* Extract finish_reason */
    char finish[64];
    if (extract_json_str(json, "\"finish_reason\"", finish, sizeof(finish)) > 0) {
        /* Flush tool calls before emitting FINISH */
        if (asm && strcmp(finish, "tool_calls") == 0) {
            cm_tool_assembler_flush(asm, cb, userdata);
        }
        cm_event_t ev = {0};
        ev.type = CM_EVENT_FINISH;
        if (strcmp(finish, "stop") == 0)
            ev.as.finish.reason = CM_FINISH_STOP;
        else if (strcmp(finish, "length") == 0)
            ev.as.finish.reason = CM_FINISH_LENGTH;
        else if (strcmp(finish, "tool_calls") == 0)
            ev.as.finish.reason = CM_FINISH_TOOL_CALL;
        else if (strcmp(finish, "content_filter") == 0)
            ev.as.finish.reason = CM_FINISH_CONTENT_FILTER;
        else
            ev.as.finish.reason = CM_FINISH_UNKNOWN;
        if (cb)
            cb(&ev, userdata);
    }

    /* Extract usage */
    const char* usage = strstr(json, "\"usage\"");
    if (usage) {
        long long pt = 0, ct = 0, tt = 0;
        extract_json_num(usage, "\"prompt_tokens\"", &pt);
        extract_json_num(usage, "\"completion_tokens\"", &ct);
        extract_json_num(usage, "\"total_tokens\"", &tt);
        if (pt || ct || tt) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = (uint64_t)pt;
            ev.as.usage.completion_tokens = (uint64_t)ct;
            ev.as.usage.total_tokens = (uint64_t)tt;
            ev.as.usage.available = true;
            if (cb)
                cb(&ev, userdata);
        }
    }

    free(json);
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
            const char* ep = find_json_string_value(http_resp.body, "\"message\"");
            if (ep) {
                static _Thread_local char err_buf[512];
                if (copy_json_string(ep, err_buf, sizeof(err_buf)) >= 0) {
                    error->message.data = err_buf;
                    error->message.len = strlen(err_buf);
                }
            }
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    /* Manual JSON decode of the response body */
    const char* body = http_resp.body;

    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* id */
    const char* p = find_json_string_value(body, "\"id\"");
    if (p) {
        char tmp[256];
        if (copy_json_string(p, tmp, sizeof(tmp)) >= 0) {
            r->id = strdup(tmp);
        }
    }

    /* model */
    p = find_json_string_value(body, "\"model\"");
    if (p) {
        char tmp[256];
        if (copy_json_string(p, tmp, sizeof(tmp)) >= 0) {
            r->model = strdup(tmp);
        }
    }

    /* created */
    const char* cp = strstr(body, "\"created\"");
    if (cp) {
        cp += strlen("\"created\"");
        while (*cp == ' ' || *cp == '\t' || *cp == '\n' || *cp == '\r')
            cp++;
        if (*cp == ':')
            cp++;
        while (*cp == ' ' || *cp == '\t' || *cp == '\n' || *cp == '\r')
            cp++;
        r->created = (int)strtoll(cp, NULL, 10);
    }

    /* choices */
    const char* choices = strstr(body, "\"choices\"");
    if (choices) {
        choices = strchr(choices, '[');
        if (choices) {
            size_t nn = 0;
            const char* q = choices;
            while (*q) {
                if (*q == '{')
                    nn++;
                if (*q == ']')
                    break;
                q++;
            }
            r->choices = (cm_message_t*)calloc(nn, sizeof(cm_message_t));
            r->choices_count = nn;

            q = choices;
            size_t ci = 0;
            while (*q && ci < nn) {
                if (*q == '{') {
                    /* Find message object */
                    const char* msg = strstr(q, "\"message\"");
                    if (msg) {
                        msg = strchr(msg, '{');
                        if (msg) {
                            cm_message_t* cm = &r->choices[ci];
                            cm->struct_size = sizeof(cm_message_t);
                            cm->role = CM_ROLE_ASSISTANT;

                            const char* content_p = find_json_string_value(msg, "\"content\"");
                            if (content_p) {
                                char tmp[4096];
                                if (copy_json_string(content_p, tmp, sizeof(tmp)) >= 0) {
                                    cm_content_part_t* part =
                                        (cm_content_part_t*)calloc(1, sizeof(cm_content_part_t));
                                    if (part) {
                                        part->struct_size = sizeof(cm_content_part_t);
                                        part->type = CM_PART_TEXT;
                                        part->as.text.data = strdup(tmp);
                                        part->as.text.len = strlen(tmp);
                                        cm->parts = part;
                                        cm->part_count = 1;
                                    }
                                }
                            }

                            /* finish_reason of this choice (official response field) */
                            const char* fr = find_json_string_value(q, "\"finish_reason\"");
                            if (fr) {
                                char tmp[64];
                                if (copy_json_string(fr, tmp, sizeof(tmp)) >= 0) {
                                    if (strcmp(tmp, "tool_calls") == 0)
                                        r->finish_reason = CM_FINISH_TOOL_CALLS;
                                    else if (strcmp(tmp, "length") == 0)
                                        r->finish_reason = CM_FINISH_LENGTH;
                                    else if (strcmp(tmp, "content_filter") == 0)
                                        r->finish_reason = CM_FINISH_CONTENT_FILTER;
                                    else
                                        r->finish_reason = CM_FINISH_STOP;
                                }
                            }

                            /* tool_calls:
                             * [{"id","type":"function","function":{"name","arguments"}}] */
                            const char* tcs = strstr(msg, "\"tool_calls\"");
                            if (tcs && tcs < q + 65536) {
                                tcs = strchr(tcs, '[');
                                if (tcs) {
                                    size_t nt = 0;
                                    const char* tp = tcs;
                                    while (*tp && *tp != ']') {
                                        if (*tp == '{')
                                            nt++;
                                        tp++;
                                    }
                                    if (nt > 0) {
                                        cm_tool_call_ref_t* tcs_arr = (cm_tool_call_ref_t*)calloc(
                                            nt, sizeof(cm_tool_call_ref_t));
                                        cm->tool_calls = tcs_arr;
                                        cm->tool_call_count = nt;
                                        tp = tcs;
                                        size_t ti = 0;
                                        while (*tp && *tp != ']' && ti < nt) {
                                            if (*tp == '{') {
                                                cm_tool_call_ref_t* tc = &tcs_arr[ti];
                                                tc->struct_size = sizeof(cm_tool_call_ref_t);
                                                {
                                                    static const char fn_type[] = "function";
                                                    tc->type.data = fn_type;
                                                    tc->type.len = 8;
                                                }
                                                const char* idp =
                                                    find_json_string_value(tp, "\"id\"");
                                                if (idp) {
                                                    char tmp[256];
                                                    if (copy_json_string(idp, tmp, sizeof(tmp)) >=
                                                        0) {
                                                        tc->id.data = strdup(tmp);
                                                        tc->id.len = strlen(tmp);
                                                    }
                                                }
                                                const char* fn = strstr(tp, "\"function\"");
                                                if (fn) {
                                                    const char* np =
                                                        find_json_string_value(fn, "\"name\"");
                                                    if (np) {
                                                        char tmp[256];
                                                        if (copy_json_string(
                                                                np, tmp, sizeof(tmp)) >= 0) {
                                                            tc->function_name.data = strdup(tmp);
                                                            tc->function_name.len = strlen(tmp);
                                                        }
                                                    }
                                                    const char* ap =
                                                        find_json_string_value(fn, "\"arguments\"");
                                                    if (ap) {
                                                        char tmp[8192];
                                                        if (copy_json_string(
                                                                ap, tmp, sizeof(tmp)) >= 0) {
                                                            tc->arguments_json.data = strdup(tmp);
                                                            tc->arguments_json.len = strlen(tmp);
                                                        }
                                                    }
                                                }
                                                ti++;
                                                /* skip to next '{' */
                                                while (*tp && *tp != '{')
                                                    tp++;
                                                continue;
                                            }
                                            tp++;
                                        }
                                    }
                                }
                            }
                            ci++;
                        }
                    }
                }
                q++;
            }
        }
    }

    /* usage */
    const char* usage = strstr(body, "\"usage\"");
    if (usage) {
        const char* pt = strstr(usage, "\"prompt_tokens\"");
        if (pt) {
            pt += strlen("\"prompt_tokens\"");
            while (*pt == ' ' || *pt == '\t' || *pt == '\n' || *pt == '\r')
                pt++;
            if (*pt == ':')
                pt++;
            while (*pt == ' ' || *pt == '\t' || *pt == '\n' || *pt == '\r')
                pt++;
            r->usage.prompt_tokens = (uint64_t)strtoll(pt, NULL, 10);
            r->usage.available = true;
        }
        const char* ct = strstr(usage, "\"completion_tokens\"");
        if (ct) {
            ct += strlen("\"completion_tokens\"");
            while (*ct == ' ' || *ct == '\t' || *ct == '\n' || *ct == '\r')
                ct++;
            if (*ct == ':')
                ct++;
            while (*ct == ' ' || *ct == '\t' || *ct == '\n' || *ct == '\r')
                ct++;
            r->usage.completion_tokens = (uint64_t)strtoll(ct, NULL, 10);
        }
        const char* tt = strstr(usage, "\"total_tokens\"");
        if (tt) {
            tt += strlen("\"total_tokens\"");
            while (*tt == ' ' || *tt == '\t' || *tt == '\n' || *tt == '\r')
                tt++;
            if (*tt == ':')
                tt++;
            while (*tt == ' ' || *tt == '\t' || *tt == '\n' || *tt == '\r')
                tt++;
            r->usage.total_tokens = (uint64_t)strtoll(tt, NULL, 10);
        }
    }

    cm_http_response_free(&http_resp);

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
    int done; /* set when [DONE] received */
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
            /* Emit FINISH event */
            cm_event_t ev = {0};
            ev.type = CM_EVENT_FINISH;
            ev.as.finish.reason = CM_FINISH_STOP;
            if (ctx->cb)
                ctx->cb(&ev, ctx->userdata);
            return CM_STREAM_STOP;
        }
        parse_sse_data_ex(data, len, ctx->cb, ctx->userdata, ctx->asm);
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
    stream_parse_ctx_t parse_ctx = {cb, userdata, asm, 0};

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
        }
        return CM_ERR_HTTP;
    }

    if (error)
        error->code = CM_OK;
    return CM_OK;
}
