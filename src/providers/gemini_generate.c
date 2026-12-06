/**
 * @file gemini_generate.c
 * @brief Google Gemini generateContent API adapter.
 *
 * Maps cm_chat_request_t to Gemini v1beta :generateContent format:
 *   - POST {base_url}/v1beta/models/{model}:generateContent?key=KEY
 *   - contents: [{"role":"user|model","parts":[{"text":"..."}]}]
 *   - systemInstruction: {"parts":[{"text":"..."}]} (from system message)
 * Decodes candidates[0].content.parts[0].text + usageMetadata.
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "provider_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Build Gemini generateContent JSON body. Returns malloc'd string. */
static char* build_gemini_body(const cm_chat_request_t* req)
{
    size_t cap = 16384;
    char* buf = (char*)malloc(cap);
    if (!buf)
        return NULL;
    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"contents\":[");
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

        /* Gemini roles: "user" or "model" (assistant -> model) */
        const char* role = (m->role == CM_ROLE_ASSISTANT) ? "model" : "user";
        n = snprintf(buf + pos, cap - pos, "{\"role\":\"%s\",\"parts\":[", role);
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;

        int first_part = 1;
        for (size_t j = 0; j < m->part_count; ++j) {
            if (m->parts[j].type != CM_PART_TEXT)
                continue;
            if (!first_part) {
                if (pos + 1 >= cap)
                    goto fail;
                buf[pos++] = ',';
            }
            first_part = 0;
            n = snprintf(buf + pos, cap - pos, "{\"text\":\"");
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            char esc[4096];
            size_t el =
                cm_json_escape(m->parts[j].as.text.data, m->parts[j].as.text.len, esc, sizeof(esc));
            if (el + pos >= cap)
                goto fail;
            memcpy(buf + pos, esc, el);
            pos += el;
            if (pos + 2 >= cap)
                goto fail;
            buf[pos++] = '"';
            buf[pos++] = '}';
        }

        if (pos + 2 >= cap)
            goto fail;
        buf[pos++] = ']';
        buf[pos++] = '}';
    }

    if (pos + 1 >= cap)
        goto fail;
    buf[pos++] = ']';

    /* systemInstruction from first system message */
    for (size_t i = 0; i < req->message_count; ++i) {
        if (req->messages[i].role == CM_ROLE_SYSTEM) {
            n = snprintf(buf + pos, cap - pos, ",\"systemInstruction\":{\"parts\":[{\"text\":\"");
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
            if (pos + 4 >= cap)
                goto fail;
            buf[pos++] = '"';
            buf[pos++] = '}';
            buf[pos++] = ']';
            buf[pos++] = '}';
            break;
        }
    }

    /* generationConfig */
    if (req->options.has_temperature || req->options.has_max_output_tokens) {
        n = snprintf(buf + pos, cap - pos, ",\"generationConfig\":{");
        if (n < 0 || (size_t)n >= cap - pos)
            goto fail;
        pos += (size_t)n;
        int first_cfg = 1;
        if (req->options.has_temperature) {
            n = snprintf(buf + pos, cap - pos, "\"temperature\":%g", req->options.temperature);
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
            first_cfg = 0;
        }
        if (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) {
            if (!first_cfg) {
                if (pos + 1 >= cap)
                    goto fail;
                buf[pos++] = ',';
            }
            n = snprintf(buf + pos,
                         cap - pos,
                         "\"maxOutputTokens\":%lld",
                         (long long)req->options.max_output_tokens);
            if (n < 0 || (size_t)n >= cap - pos)
                goto fail;
            pos += (size_t)n;
        }
        if (pos + 1 >= cap)
            goto fail;
        buf[pos++] = '}';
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
char* cm_test_build_gemini_body(const cm_chat_request_t* req)
{
    return build_gemini_body(req);
}

int gemini_http_chat(cm_http_client_t* http,
                     const char* base_url,
                     const char* api_key,
                     const cm_chat_request_t* req,
                     const char* remote_model,
                     cm_chat_response_t** resp,
                     cm_error_t* error)
{
    char* json = build_gemini_body(req);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* URL: {base}/v1beta/models/{model}:generateContent?key=KEY */
    char url[1024];
    int n = snprintf(url,
                     sizeof(url),
                     "%s/v1beta/models/%s:generateContent?key=%s",
                     base_url,
                     remote_model,
                     api_key);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    const char* hdrs[] = {"Content-Type: application/json", NULL};

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(http,
                          cm_str_from_cstr(url),
                          CM_STR_LIT("application/json"),
                          cm_str_from_cstr(json),
                          hdrs,
                          1,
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

    /* Decode Gemini response */
    const char* body = http_resp.body;
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* candidates[0].content.parts[0].text */
    const char* candidates = strstr(body, "\"candidates\"");
    if (candidates) {
        const char* text_p = cm_find_json_str(candidates, "\"text\"");
        if (text_p) {
            char text[8192];
            if (cm_copy_json_str(text_p, text, sizeof(text)) > 0) {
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
        /* finishReason */
        char fr[64];
        if (cm_extract_json_str(candidates, "\"finishReason\"", fr, sizeof(fr)) > 0) {
            if (strcmp(fr, "STOP") == 0)
                r->finish_reason = CM_FINISH_STOP;
            else if (strcmp(fr, "MAX_TOKENS") == 0)
                r->finish_reason = CM_FINISH_LENGTH;
            else
                r->finish_reason = CM_FINISH_UNKNOWN;
        } else {
            r->finish_reason = CM_FINISH_STOP;
        }
    }

    /* usageMetadata */
    const char* usage = strstr(body, "\"usageMetadata\"");
    if (usage) {
        long long pt = 0, ct = 0, tt = 0;
        cm_extract_json_num(usage, "\"promptTokenCount\"", &pt);
        cm_extract_json_num(usage, "\"candidatesTokenCount\"", &ct);
        cm_extract_json_num(usage, "\"totalTokenCount\"", &tt);
        r->usage.prompt_tokens = (uint64_t)pt;
        r->usage.completion_tokens = (uint64_t)ct;
        r->usage.total_tokens = (uint64_t)tt;
        r->usage.available = (pt || ct || tt);
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}
