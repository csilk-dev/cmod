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
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define OPENAI_CHAT_PATH "/chat/completions"

/* Escape a JSON string into dst. Returns bytes written (excluding NUL). */
static size_t json_escape(const char* src, size_t len, char* dst, size_t dst_size) {
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
            case '"':  if (pos + 2 < dst_size) { dst[pos++]='\\'; dst[pos++]='"'; } break;
            case '\\': if (pos + 2 < dst_size) { dst[pos++]='\\'; dst[pos++]='\\'; } break;
            case '\n': if (pos + 2 < dst_size) { dst[pos++]='\\'; dst[pos++]='n'; } break;
            case '\r': if (pos + 2 < dst_size) { dst[pos++]='\\'; dst[pos++]='r'; } break;
            case '\t': if (pos + 2 < dst_size) { dst[pos++]='\\'; dst[pos++]='t'; } break;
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
static const char* find_json_string_value(const char* json, const char* key) {
    const char* p = strstr(json, key);
    if (!p) return NULL;
    p += strlen(key);
    /* Skip whitespace and colon */
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return NULL;
    p++; /* skip opening quote */
    return p;
}

/* Copy a JSON string value (until unescaped quote) into out buffer.
   Returns length, or -1 on truncation. */
static int copy_json_string(const char* p, char* out, size_t out_size) {
    size_t pos = 0;
    while (*p && *p != '"' && pos + 1 < out_size) {
        if (*p == '\\' && *(p+1)) {
            p++; /* skip backslash */
            switch (*p) {
                case '"': out[pos++]='"'; break;
                case '\\': out[pos++]='\\'; break;
                case '/': out[pos++]='/'; break;
                case 'b': out[pos++]='\b'; break;
                case 'f': out[pos++]='\f'; break;
                case 'n': out[pos++]='\n'; break;
                case 'r': out[pos++]='\r'; break;
                case 't': out[pos++]='\t'; break;
                default: out[pos++]=*p; break;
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
static char* build_json_body(const cm_chat_request_t* req) {
    size_t cap = 8192;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;

    size_t pos = 0;
    int n;

    n = snprintf(buf + pos, cap - pos, "{\"model\":\"");
    if (n < 0 || (size_t)n >= cap - pos) goto fail;
    pos += (size_t)n;

    {
        char esc[1024];
        size_t elen = json_escape(req->model_id.data, req->model_id.len, esc, sizeof(esc));
        if (elen + pos >= cap) goto fail;
        memcpy(buf + pos, esc, elen);
        pos += elen;
    }

    n = snprintf(buf + pos, cap - pos, "\",\"messages\":[");
    if (n < 0 || (size_t)n >= cap - pos) goto fail;
    pos += (size_t)n;

    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (i > 0) {
            if (pos + 1 >= cap) goto fail;
            buf[pos++] = ',';
        }
        n = snprintf(buf + pos, cap - pos, "{\"role\":\"");
        if (n < 0 || (size_t)n >= cap - pos) goto fail;
        pos += (size_t)n;

        const char* role_str = "user";
        switch (m->role) {
            case CM_ROLE_SYSTEM: role_str = "system"; break;
            case CM_ROLE_USER: role_str = "user"; break;
            case CM_ROLE_ASSISTANT: role_str = "assistant"; break;
            case CM_ROLE_DEVELOPER: role_str = "developer"; break;
            case CM_ROLE_TOOL: role_str = "tool"; break;
            default: role_str = "user"; break;
        }
        size_t rlen = strlen(role_str);
        if (rlen + pos >= cap) goto fail;
        memcpy(buf + pos, role_str, rlen);
        pos += rlen;

        n = snprintf(buf + pos, cap - pos, "\",\"content\":\"");
        if (n < 0 || (size_t)n >= cap - pos) goto fail;
        pos += (size_t)n;

        for (size_t j = 0; j < m->part_count; ++j) {
            if (m->parts[j].type == CM_PART_TEXT) {
                char esc[2048];
                size_t elen = json_escape(m->parts[j].as.text.data, m->parts[j].as.text.len, esc, sizeof(esc));
                if (elen + pos >= cap) goto fail;
                memcpy(buf + pos, esc, elen);
                pos += elen;
            }
        }

        if (pos + 2 >= cap) goto fail;
        buf[pos++] = '"';
        buf[pos++] = '}';
    }

    n = snprintf(buf + pos, cap - pos, "],\"stream\":false");
    if (n < 0 || (size_t)n >= cap - pos) goto fail;
    pos += (size_t)n;

    if (req->options.has_temperature) {
        n = snprintf(buf + pos, cap - pos, ",\"temperature\":%g", req->options.temperature);
        if (n < 0 || (size_t)n >= cap - pos) goto fail;
        pos += (size_t)n;
    }

    if (pos + 1 >= cap) goto fail;
    buf[pos++] = '}';
    buf[pos] = '\0';

    return buf;

fail:
    free(buf);
    return NULL;
}

int openai_http_chat(
    cm_http_client_t* http,
    const char* base_url,
    const char* api_key,
    const char* model,
    const cm_message_t* messages,
    size_t msg_count,
    cm_chat_response_t** resp,
    cm_error_t* error
) {
    cm_chat_request_t req = {0};
    req.struct_size = sizeof(cm_chat_request_t);
    req.model_id = cm_str_from_cstr(model);
    req.messages = (cm_message_t*)messages;
    req.message_count = msg_count;
    req.stream = 0;
    req.tool_choice = CM_TOOL_CHOICE_AUTO;
    cm_generation_options_init(&req.options);

    char* json = build_json_body(&req);
    if (!json) {
        if (error) error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);

    const char* hdrs[] = { auth, "Content-Type: application/json", NULL };

    char url[512];
    int n = snprintf(url, sizeof(url), "%s%s", base_url, OPENAI_CHAT_PATH);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        free(json);
        if (error) error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(
        http,
        cm_str_from_cstr(url),
        CM_STR_LIT("application/json"),
        cm_str_from_cstr(json),
        hdrs, 2,
        &http_resp,
        30000
    );

    free(json);

    if (rc != CM_OK) {
        if (error) error->code = rc;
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
        if (error) error->code = CM_ERR_NOMEM;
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
        while (*cp == ' ' || *cp == '\t' || *cp == '\n' || *cp == '\r') cp++;
        if (*cp == ':') cp++;
        while (*cp == ' ' || *cp == '\t' || *cp == '\n' || *cp == '\r') cp++;
        r->created = atoi(cp);
    }

    /* choices */
    const char* choices = strstr(body, "\"choices\"");
    if (choices) {
        choices = strchr(choices, '[');
        if (choices) {
            size_t nn = 0;
            const char* q = choices;
            while (*q) {
                if (*q == '{') nn++;
                if (*q == ']') break;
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
                                    cm_content_part_t* part = (cm_content_part_t*)calloc(1, sizeof(cm_content_part_t));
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
            while (*pt == ' ' || *pt == '\t' || *pt == '\n' || *pt == '\r') pt++;
            if (*pt == ':') pt++;
            while (*pt == ' ' || *pt == '\t' || *pt == '\n' || *pt == '\r') pt++;
            r->usage.prompt_tokens = (uint64_t)atoi(pt);
            r->usage.available = true;
        }
        const char* ct = strstr(usage, "\"completion_tokens\"");
        if (ct) {
            ct += strlen("\"completion_tokens\"");
            while (*ct == ' ' || *ct == '\t' || *ct == '\n' || *ct == '\r') ct++;
            if (*ct == ':') ct++;
            while (*ct == ' ' || *ct == '\t' || *ct == '\n' || *ct == '\r') ct++;
            r->usage.completion_tokens = (uint64_t)atoi(ct);
        }
        const char* tt = strstr(usage, "\"total_tokens\"");
        if (tt) {
            tt += strlen("\"total_tokens\"");
            while (*tt == ' ' || *tt == '\t' || *tt == '\n' || *tt == '\r') tt++;
            if (*tt == ':') tt++;
            while (*tt == ' ' || *tt == '\t' || *tt == '\n' || *tt == '\r') tt++;
            r->usage.total_tokens = (uint64_t)atoi(tt);
        }
    }

    cm_http_response_free(&http_resp);

    *resp = r;
    if (error) error->code = CM_OK;
    return CM_OK;
}
