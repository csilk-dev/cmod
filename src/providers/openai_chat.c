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
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define OPENAI_CHAT_PATH "/chat/completions"

/* Escape a JSON string into dst. Returns bytes written (excluding NUL). */
static size_t json_escape(const char* src, size_t len, char* dst, size_t dst_size)
{
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
        case '"':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = '"';
            }
            break;
        case '\\':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = '\\';
            }
            break;
        case '\n':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 'n';
            }
            break;
        case '\r':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 'r';
            }
            break;
        case '\t':
            if (pos + 2 < dst_size) {
                dst[pos++] = '\\';
                dst[pos++] = 't';
            }
            break;
        default:
            if (c < 0x20) {
                if (pos + 6 < dst_size) {
                    pos += snprintf(dst + pos, dst_size - pos, "\\u%04x", c);
                }
            } else {
                dst[pos++] = (char)c;
            }
            break;
        }
    }
    dst[pos] = '\0';
    return pos;
}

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
static char* build_json_body_impl(const cm_chat_request_t* req)
{
    size_t cap = 8192;
    char* buf = (char*)malloc(cap);
    if (!buf)
        return NULL;

    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"model\":\"");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    {
        char esc[1024];
        size_t elen = json_escape(req->model_id.data, req->model_id.len, esc, sizeof(esc));
        if (elen + pos >= cap)
            goto fail;
        memcpy(buf + pos, esc, elen);
        pos += elen;
    }

    n = snprintf(buf + pos, cap - pos, "\",\"messages\":[");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (i > 0) {
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = ',';
        }
        n = snprintf(buf + pos, cap - pos, "{\"role\":\"");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;

        const char* role_str = "user";
        switch (m->role) {
        case CM_ROLE_SYSTEM:
            role_str = "system";
            break;
        case CM_ROLE_USER:
            role_str = "user";
            break;
        case CM_ROLE_ASSISTANT:
            role_str = "assistant";
            break;
        case CM_ROLE_DEVELOPER:
            role_str = "developer";
            break;
        case CM_ROLE_TOOL:
            role_str = "tool";
            break;
        default:
            role_str = "user";
            break;
        }
        size_t rlen = strlen(role_str);
        if (rlen + pos >= cap)
            goto fail;
        memcpy(buf + pos, role_str, rlen);
        pos += rlen;

        n = snprintf(buf + pos, cap - pos, "\",\"content\":\"");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;

        for (size_t j = 0; j < m->part_count; ++j) {
            if (m->parts[j].type == CM_PART_TEXT) {
                char esc[2048];
                size_t elen = json_escape(
                    m->parts[j].as.text.data, m->parts[j].as.text.len, esc, sizeof(esc));
                if (elen + pos >= cap)
                    goto fail;
                memcpy(buf + pos, esc, elen);
                pos += elen;
            }
        }

        if (pos + 2 >= cap)
            goto fail;
        buf[pos++] = '"';
        buf[pos++] = '}';
    }

    n = snprintf(buf + pos, cap - pos, "],\"stream\":false");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    if (req->options.has_temperature) {
        n = snprintf(buf + pos, cap - pos, ",\"temperature\":%g", req->options.temperature);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    if (req->options.has_top_p) {
        n = snprintf(buf + pos, cap - pos, ",\"top_p\":%g", req->options.top_p);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    if (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) {
        n = snprintf(buf + pos,
                     cap - pos,
                     ",\"max_tokens\":%lld",
                     (long long)req->options.max_output_tokens);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    if (req->options.has_seed) {
        n = snprintf(buf + pos, cap - pos, ",\"seed\":%llu", (unsigned long long)req->options.seed);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    if (req->options.stop_sequence_count > 0 && req->options.stop_sequences) {
        n = snprintf(buf + pos, cap - pos, ",\"stop\":[");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
        for (size_t i = 0; i < req->options.stop_sequence_count; ++i) {
            if (i > 0) {
                if (pos + 1 >= cap)
                    goto fail;
                buf[pos++] = ',';
            }
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = '"';
            char esc[1024];
            size_t elen = json_escape(req->options.stop_sequences[i].data,
                                      req->options.stop_sequences[i].len,
                                      esc,
                                      sizeof(esc));
            if (elen + pos >= cap)
                goto fail;
            memcpy(buf + pos, esc, elen);
            pos += elen;
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = '"';
        }
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = ']';
    }

    /* tools */
    if (req->tool_count > 0 && req->tools) {
        n = snprintf(buf + pos, cap - pos, ",\"tools\":[");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
        for (size_t i = 0; i < req->tool_count; ++i) {
            const cm_tool_t* t = &req->tools[i];
            if (i > 0) {
                if (pos + 1 >= cap)
                    goto fail;
                buf[pos++] = ',';
            }
            n = snprintf(buf + pos, cap - pos, "{\"type\":\"function\",\"function\":{\"name\":\"");
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            {
                char esc[1024];
                size_t elen = json_escape(t->name.data, t->name.len, esc, sizeof(esc));
                if (elen + pos >= cap)
                    goto fail;
                memcpy(buf + pos, esc, elen);
                pos += elen;
            }
            n = snprintf(buf + pos, cap - pos, "\",\"description\":\"");
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            {
                char esc[2048];
                size_t elen =
                    json_escape(t->description.data, t->description.len, esc, sizeof(esc));
                if (elen + pos >= cap)
                    goto fail;
                memcpy(buf + pos, esc, elen);
                pos += elen;
            }
            n = snprintf(buf + pos, cap - pos, "\",\"parameters\":");
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            /* parameters is already a JSON object string, insert raw */
            if (t->parameters_json_schema.data && t->parameters_json_schema.len) {
                if (pos + t->parameters_json_schema.len >= cap)
                    goto fail;
                memcpy(buf + pos, t->parameters_json_schema.data, t->parameters_json_schema.len);
                pos += t->parameters_json_schema.len;
            } else {
                if (pos + 2 >= cap)
                    goto fail;
                buf[pos++] = '{';
                buf[pos++] = '}';
            }
            if (pos + 2 >= cap)
                goto fail;
            buf[pos++] = '}'; /* close function */
            buf[pos++] = '}'; /* close tool object */
        }
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = ']';

        /* tool_choice */
        const char* tc = "\"auto\"";
        if (req->tool_choice == CM_TOOL_CHOICE_NONE)
            tc = "\"none\"";
        else if (req->tool_choice == CM_TOOL_CHOICE_REQUIRED)
            tc = "\"required\"";
        n = snprintf(buf + pos, cap - pos, ",\"tool_choice\":%s", tc);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
    }

    /* response_format (raw JSON, inserted as-is) */
    if (req->response_format_json.data && req->response_format_json.len) {
        n = snprintf(buf + pos, cap - pos, ",\"response_format\":");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
        if (pos + req->response_format_json.len >= cap)
            goto fail;
        memcpy(buf + pos, req->response_format_json.data, req->response_format_json.len);
        pos += req->response_format_json.len;
    }

    if (req->stream) {
        /* Replace the trailing "stream":false with true */
        const char* sf = "\"stream\":false";
        const char* st = "\"stream\":true";
        char* found = strstr(buf, sf);
        if (found) {
            memmove(found + strlen(st),
                    found + strlen(sf),
                    pos - (size_t)(found + strlen(sf) - buf) + 1);
            memcpy(found, st, strlen(st));
            pos = pos - strlen(sf) + strlen(st);
        }
    }

    if (pos + 1 >= cap)
        goto fail;
    buf[pos++] = '}';
    buf[pos] = '\0';

    return buf;

fail:
    free(buf);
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
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = http_resp.status_code;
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
