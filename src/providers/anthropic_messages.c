/**
 * @file anthropic_messages.c
 * @brief Anthropic Messages API adapter.
 *
 * Maps cm_chat_request_t to Anthropic /v1/messages format:
 *   - system message extracted to top-level "system" field
 *   - messages: [{"role":"user|assistant","content":"..."}]
 *   - max_tokens is required (default 4096)
 * Decodes the response content[] array back to cm_chat_response_t.
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "provider_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define ANTHROPIC_MESSAGES_PATH "/v1/messages"

/* Build Anthropic Messages JSON body. Returns malloc'd string. */
static char* build_anthropic_body(const cm_chat_request_t* req, const char* remote_model)
{
    size_t cap = 16384;
    char* buf = (char*)malloc(cap);
    if (!buf)
        return NULL;
    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"model\":\"%s\",\"max_tokens\":", remote_model);
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    long long max_tok = req->options.has_max_output_tokens && req->options.max_output_tokens > 0
                            ? (long long)req->options.max_output_tokens
                            : 4096;
    n = snprintf(buf + pos, cap - pos, "%lld", max_tok);
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    /* system: concatenate all CM_ROLE_SYSTEM messages */
    for (size_t i = 0; i < req->message_count; ++i) {
        if (req->messages[i].role == CM_ROLE_SYSTEM) {
            n = snprintf(buf + pos, cap - pos, ",\"system\":\"");
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            for (size_t j = 0; j < req->messages[i].part_count; ++j) {
                if (req->messages[i].parts[j].type == CM_PART_TEXT) {
                    char esc[4096];
                    size_t el = cm_json_escape(req->messages[i].parts[j].as.text.data,
                                               req->messages[i].parts[j].as.text.len,
                                               esc,
                                               sizeof(esc));
                    if (el + pos >= cap)
                        goto fail;
                    memcpy(buf + pos, esc, el);
                    pos += el;
                }
            }
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = '"';
            break; /* use first system message */
        }
    }

    /* messages array (skip system role) */
    n = snprintf(buf + pos, cap - pos, ",\"messages\":[");
    if (n < 0 || (size_t)n >= cap - pos)
        goto fail;
    pos += (size_t)n;

    int first = 1;
    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER)
            continue;

        if (!first) {
            if (pos + 1 >= cap)
                goto fail;
            buf[pos++] = ',';
        }
        first = 0;

        const char* role = (m->role == CM_ROLE_ASSISTANT) ? "assistant" : "user";
        n = snprintf(buf + pos, cap - pos, "{\"role\":\"%s\",\"content\":\"", role);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;

        for (size_t j = 0; j < m->part_count; ++j) {
            if (m->parts[j].type == CM_PART_TEXT) {
                char esc[4096];
                size_t el = cm_json_escape(
                    m->parts[j].as.text.data, m->parts[j].as.text.len, esc, sizeof(esc));
                if (el + pos >= cap)
                    goto fail;
                memcpy(buf + pos, esc, el);
                pos += el;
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

    if (pos + 1 >= cap)
        goto fail;
    buf[pos++] = '}';
    buf[pos] = '\0';
    return buf;

fail:
    free(buf);
    return NULL;
}

/* Test hook */
char* cm_test_build_anthropic_body(const cm_chat_request_t* req, const char* remote_model)
{
    return build_anthropic_body(req, remote_model);
}

int anthropic_http_chat(cm_http_client_t* http,
                        const char* base_url,
                        const char* api_key,
                        const char* api_version,
                        const cm_chat_request_t* req,
                        const char* remote_model,
                        cm_chat_response_t** resp,
                        cm_error_t* error)
{
    char* json = build_anthropic_body(req, remote_model);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char key_hdr[512], ver_hdr[128];
    snprintf(key_hdr, sizeof(key_hdr), "x-api-key: %s", api_key);
    snprintf(ver_hdr, sizeof(ver_hdr), "anthropic-version: %s", api_version);

    const char* hdrs[] = {key_hdr, ver_hdr, "Content-Type: application/json", NULL};

    char url[512];
    int n = snprintf(url, sizeof(url), "%s%s", base_url, ANTHROPIC_MESSAGES_PATH);
    if (n < 0 || (size_t)n >= sizeof(url)) {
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
                          3,
                          &http_resp,
                          60000);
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

    /* Decode Anthropic response */
    const char* body = http_resp.body;
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char tmp[256];
    if (cm_extract_json_str(body, "\"id\"", tmp, sizeof(tmp)) > 0)
        r->id = strdup(tmp);
    if (cm_extract_json_str(body, "\"model\"", tmp, sizeof(tmp)) > 0)
        r->model = strdup(tmp);

    /* content[] array: find first "text" field */
    const char* content = strstr(body, "\"content\"");
    if (content) {
        char text[8192];
        if (cm_extract_json_str(content, "\"text\"", text, sizeof(text)) > 0) {
            r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
            r->choices_count = 1;
            cm_message_t* cm = &r->choices[0];
            cm->struct_size = sizeof(cm_message_t);
            cm->role = CM_ROLE_ASSISTANT;
            cm_content_part_t* part = (cm_content_part_t*)calloc(1, sizeof(cm_content_part_t));
            if (part) {
                part->struct_size = sizeof(cm_content_part_t);
                part->type = CM_PART_TEXT;
                part->as.text.data = strdup(text);
                part->as.text.len = strlen(text);
                cm->parts = part;
                cm->part_count = 1;
            }
        }
    }

    /* stop_reason -> finish_reason */
    if (cm_extract_json_str(body, "\"stop_reason\"", tmp, sizeof(tmp)) > 0) {
        if (strcmp(tmp, "end_turn") == 0)
            r->finish_reason = CM_FINISH_STOP;
        else if (strcmp(tmp, "max_tokens") == 0)
            r->finish_reason = CM_FINISH_LENGTH;
        else if (strcmp(tmp, "tool_use") == 0)
            r->finish_reason = CM_FINISH_TOOL_CALL;
        else
            r->finish_reason = CM_FINISH_UNKNOWN;
    } else {
        r->finish_reason = CM_FINISH_STOP;
    }

    /* usage: input_tokens / output_tokens */
    const char* usage = strstr(body, "\"usage\"");
    if (usage) {
        long long it = 0, ot = 0;
        cm_extract_json_num(usage, "\"input_tokens\"", &it);
        cm_extract_json_num(usage, "\"output_tokens\"", &ot);
        r->usage.prompt_tokens = (uint64_t)it;
        r->usage.completion_tokens = (uint64_t)ot;
        r->usage.total_tokens = (uint64_t)(it + ot);
        r->usage.available = (it || ot);
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}
