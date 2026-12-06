/**
 * @file gemini_generate.c
 * @brief Google Gemini generateContent API adapter.
 *
 * Conforms to https://ai.google.dev/api/generate-content
 *
 * Request: POST {base}/v1beta/models/{model}:generateContent
 *   Header: x-goog-api-key: KEY  (key in query param also supported by API,
 *           but the header avoids leaking it into logs/proxies)
 *   Body:
 *   {
 *     "contents": [ {"role":"user|model","parts":[ ... ]} ],
 *     "systemInstruction": {"role":"system","parts":[{"text":"..."}]},
 *     "tools": [ {"functionDeclarations":[{"name","description","parameters"}]} ],
 *     "toolConfig": {"functionCallingConfig":{"mode":"AUTO|ANY|NONE"}},
 *     "generationConfig": {"temperature","topP","topK","maxOutputTokens",
 *                          "stopSequences","candidateCount","seed",
 *                          "responseMimeType","responseJsonSchema"}
 *   }
 *   Parts: {"text":...} | {"inlineData":{"mimeType","data"}} |
 *          {"fileData":{"mimeType","fileUri"}} |
 *          {"functionCall":{"name","args"}} | {"functionResponse":{"name","response"}}
 *
 * Response:
 *   {"candidates":[{"content":{"role":"model","parts":[...]},
 *                   "finishReason":"STOP|MAX_TOKENS|SAFETY|FUNCTION_CALL|..."}],
 *    "usageMetadata":{"promptTokenCount","candidatesTokenCount","totalTokenCount"},
 *    "promptFeedback":{"blockReason":...}}
 * Error: {"error":{"code":N,"message":"...","status":"..."}}
 */

#define _GNU_SOURCE
#include "cmod/cm_provider.h"
#include "cmod/cm_error.h"
#include "cmod/cm_transport.h"
#include "provider_util.h"
#include "json_writer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Encode one content part as a Gemini Part object */
static int gemini_encode_part(jw_t* w, const cm_content_part_t* p)
{
    switch (p->type) {
    case CM_PART_TEXT:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "text") < 0 || jw_val_str(w, p->as.text.data, p->as.text.len) < 0)
            return -1;
        return jw_obj_close(w);
    case CM_PART_IMAGE_URL:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "fileData") < 0 || jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "fileUri") < 0 ||
            jw_val_str(w, p->as.image_url.url.data, p->as.image_url.url.len) < 0)
            return -1;
        if (jw_key(w, "mimeType") < 0 || jw_val_cstr(w, "image/jpeg") < 0)
            return -1;
        if (jw_obj_close(w) < 0)
            return -1;
        return jw_obj_close(w);
    case CM_PART_IMAGE_DATA:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "inlineData") < 0 || jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "mimeType") < 0 ||
            jw_val_str(w, p->as.image_data.mime_type.data, p->as.image_data.mime_type.len) < 0)
            return -1;
        if (jw_key(w, "data") < 0 ||
            jw_val_str(w, p->as.image_data.base64_data.data, p->as.image_data.base64_data.len) < 0)
            return -1;
        if (jw_obj_close(w) < 0)
            return -1;
        return jw_obj_close(w);
    default:
        return 1; /* unsupported */
    }
}

/* Build Gemini generateContent JSON body. Returns malloc'd string.
 * Reference: POST .../v1beta/models/{model}:generateContent */
static char* build_gemini_body(const cm_chat_request_t* req)
{
    jw_t w;
    if (jw_init(&w) < 0)
        return NULL;

    if (jw_obj_open(&w) < 0)
        goto fail;

    /* contents (required) — skip system/developer (go to systemInstruction) */
    if (jw_key(&w, "contents") < 0 || jw_arr_open(&w) < 0)
        goto fail;
    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER)
            continue;

        /* Gemini roles: "user" or "model" */
        const char* role = (m->role == CM_ROLE_ASSISTANT) ? "model" : "user";
        if (jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "role") < 0 || jw_val_cstr(&w, role) < 0)
            goto fail;
        if (jw_key(&w, "parts") < 0 || jw_arr_open(&w) < 0)
            goto fail;

        /* regular content parts */
        for (size_t j = 0; j < m->part_count; ++j) {
            int rc = gemini_encode_part(&w, &m->parts[j]);
            if (rc < 0)
                goto fail;
        }

        /* assistant function calls -> functionCall parts */
        if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
            for (size_t j = 0; j < m->tool_call_count; ++j) {
                const cm_tool_call_ref_t* tc = &m->tool_calls[j];
                if (jw_obj_open(&w) < 0)
                    goto fail;
                if (jw_key(&w, "functionCall") < 0 || jw_obj_open(&w) < 0)
                    goto fail;
                if (jw_key(&w, "name") < 0 ||
                    jw_val_str(&w, tc->function_name.data, tc->function_name.len) < 0)
                    goto fail;
                if (jw_key(&w, "args") < 0 ||
                    jw_val_raw(&w, tc->arguments_json.data, tc->arguments_json.len) < 0)
                    goto fail;
                if (jw_obj_close(&w) < 0)
                    goto fail;
                if (jw_obj_close(&w) < 0)
                    goto fail;
            }
        }

        /* tool role -> functionResponse part in a user message */
        if (m->role == CM_ROLE_TOOL && m->tool_call_id.len > 0) {
            if (jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "functionResponse") < 0 || jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "name") < 0)
                goto fail;
            /* name is required by API; we use the tool_call_id as fallback */
            if (m->name.len > 0) {
                if (jw_val_str(&w, m->name.data, m->name.len) < 0)
                    goto fail;
            } else {
                if (jw_val_str(&w, m->tool_call_id.data, m->tool_call_id.len) < 0)
                    goto fail;
            }
            if (jw_key(&w, "response") < 0 || jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "result") < 0)
                goto fail;
            /* concatenate text parts into the result string */
            if (m->part_count == 1 && m->parts[0].type == CM_PART_TEXT) {
                if (jw_val_str(&w, m->parts[0].as.text.data, m->parts[0].as.text.len) < 0)
                    goto fail;
            } else {
                if (jw_arr_open(&w) < 0)
                    goto fail;
                for (size_t j = 0; j < m->part_count; ++j) {
                    if (m->parts[j].type != CM_PART_TEXT)
                        continue;
                    if (jw_val_str(&w, m->parts[j].as.text.data, m->parts[j].as.text.len) < 0)
                        goto fail;
                }
                if (jw_arr_close(&w) < 0)
                    goto fail;
            }
            if (jw_obj_close(&w) < 0)
                goto fail; /* response */
            if (jw_obj_close(&w) < 0)
                goto fail; /* functionResponse */
            if (jw_obj_close(&w) < 0)
                goto fail; /* part */
        }

        if (jw_arr_close(&w) < 0)
            goto fail; /* parts */
        if (jw_obj_close(&w) < 0)
            goto fail; /* content */
    }
    if (jw_arr_close(&w) < 0)
        goto fail; /* contents */

    /* systemInstruction from system/developer messages */
    {
        jw_sb_t sw;
        if (jw_sb_init(&sw) < 0)
            goto fail;
        bool any = false;
        for (size_t i = 0; i < req->message_count; ++i) {
            const cm_message_t* m = &req->messages[i];
            if (m->role != CM_ROLE_SYSTEM && m->role != CM_ROLE_DEVELOPER)
                continue;
            for (size_t j = 0; j < m->part_count; ++j) {
                if (m->parts[j].type == CM_PART_TEXT) {
                    if (any && jw_sb_raw(&sw, "\n\n", 2) < 0)
                        goto fail_sw;
                    if (jw_sb_raw(&sw, m->parts[j].as.text.data, m->parts[j].as.text.len) < 0)
                        goto fail_sw;
                    any = true;
                }
            }
        }
        if (any) {
            if (jw_key(&w, "systemInstruction") < 0 || jw_obj_open(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_key(&w, "role") < 0 || jw_val_cstr(&w, "system") < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_key(&w, "parts") < 0 || jw_arr_open(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_obj_open(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_key(&w, "text") < 0 || jw_val_str(&w, sw.buf, sw.len) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_obj_close(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_arr_close(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
            if (jw_obj_close(&w) < 0) {
                jw_sb_free(&sw);
                goto fail;
            }
        }
        jw_sb_free(&sw);
        goto sw_done;
    fail_sw:
        jw_sb_free(&sw);
        goto fail;
    sw_done:;
    }

    /* tools: [{"functionDeclarations":[{name,description,parameters}]}] */
    if (req->tool_count > 0 && req->tools) {
        if (jw_key(&w, "tools") < 0 || jw_arr_open(&w) < 0)
            goto fail;
        if (jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "functionDeclarations") < 0 || jw_arr_open(&w) < 0)
            goto fail;
        for (size_t i = 0; i < req->tool_count; ++i) {
            const cm_tool_t* t = &req->tools[i];
            if (jw_obj_open(&w) < 0)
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
            }
            if (jw_obj_close(&w) < 0)
                goto fail;
        }
        if (jw_arr_close(&w) < 0)
            goto fail; /* functionDeclarations */
        if (jw_obj_close(&w) < 0)
            goto fail; /* tool entry */
        if (jw_arr_close(&w) < 0)
            goto fail; /* tools */

        /* toolConfig.functionCallingConfig.mode */
        if (jw_key(&w, "toolConfig") < 0 || jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "functionCallingConfig") < 0 || jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "mode") < 0)
            goto fail;
        switch (req->tool_choice) {
        case CM_TOOL_CHOICE_NONE:
            jw_val_cstr(&w, "NONE");
            break;
        case CM_TOOL_CHOICE_REQUIRED:
            jw_val_cstr(&w, "ANY");
            break;
        case CM_TOOL_CHOICE_NAMED:
            if (jw_val_cstr(&w, "ANY") < 0)
                goto fail;
            /* allowedFunctionNames */
            if (jw_key(&w, "allowedFunctionNames") < 0 || jw_arr_open(&w) < 0)
                goto fail;
            if (jw_val_str(&w, req->tool_choice_name.data, req->tool_choice_name.len) < 0)
                goto fail;
            if (jw_arr_close(&w) < 0)
                goto fail;
            break;
        case CM_TOOL_CHOICE_AUTO:
        default:
            jw_val_cstr(&w, "AUTO");
            break;
        }
        if (jw_obj_close(&w) < 0)
            goto fail;
        if (jw_obj_close(&w) < 0)
            goto fail;
    }

    /* generationConfig (official camelCase field names) */
    {
        bool any = req->options.has_temperature || req->options.has_top_p ||
                   (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) ||
                   req->options.has_seed ||
                   (req->options.stop_sequence_count > 0 && req->options.stop_sequences) ||
                   req->response_format_json.len > 0;
        if (any) {
            if (jw_key(&w, "generationConfig") < 0 || jw_obj_open(&w) < 0)
                goto fail;
            if (req->options.has_temperature) {
                if (jw_key(&w, "temperature") < 0 ||
                    jw_val_double(&w, req->options.temperature) < 0)
                    goto fail;
            }
            if (req->options.has_top_p) {
                if (jw_key(&w, "topP") < 0 || jw_val_double(&w, req->options.top_p) < 0)
                    goto fail;
            }
            if (req->options.has_max_output_tokens && req->options.max_output_tokens > 0) {
                if (jw_key(&w, "maxOutputTokens") < 0 ||
                    jw_val_int(&w, (long long)req->options.max_output_tokens) < 0)
                    goto fail;
            }
            if (req->options.has_seed) {
                if (jw_key(&w, "seed") < 0 ||
                    jw_val_uint(&w, (unsigned long long)req->options.seed) < 0)
                    goto fail;
            }
            if (req->options.stop_sequence_count > 0 && req->options.stop_sequences) {
                if (jw_key(&w, "stopSequences") < 0 || jw_arr_open(&w) < 0)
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
            if (req->response_format_json.len > 0) {
                /* JSON mode: responseMimeType + responseJsonSchema */
                if (jw_key(&w, "responseMimeType") < 0 || jw_val_cstr(&w, "application/json") < 0)
                    goto fail;
                if (jw_key(&w, "responseJsonSchema") < 0 ||
                    jw_val_raw(&w, req->response_format_json.data, req->response_format_json.len) <
                        0)
                    goto fail;
            }
            if (jw_obj_close(&w) < 0)
                goto fail;
        }
    }

    if (jw_obj_close(&w) < 0)
        goto fail;
    return jw_detach(&w);

fail:
    jw_free(&w);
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

    /* URL: {base}/v1beta/models/{model}:generateContent
     * API key via x-goog-api-key header (official; avoids key in URL/logs) */
    char url[1024];
    int n =
        snprintf(url, sizeof(url), "%s/v1beta/models/%s:generateContent", base_url, remote_model);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    char key_hdr[512];
    snprintf(key_hdr, sizeof(key_hdr), "x-goog-api-key: %s", api_key);
    const char* hdrs[] = {key_hdr, "Content-Type: application/json", NULL};

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(http,
                          cm_str_from_cstr(url),
                          CM_STR_LIT("application/json"),
                          cm_str_from_cstr(json),
                          hdrs,
                          2,
                          &http_resp,
                          60000);

    explicit_bzero(key_hdr, sizeof(key_hdr));
    free(json);

    if (rc != CM_OK) {
        if (error)
            error->code = rc;
        return rc;
    }
    if (http_resp.status_code != 200) {
        /* Official error body: {"error":{"code":N,"message":"...","status":"..."}} */
        if (error) {
            error->code = CM_ERR_HTTP;
            error->http_status = http_resp.status_code;
            const char* ep = cm_find_json_str(http_resp.body, "\"message\"");
            if (ep) {
                static _Thread_local char err_buf[512];
                if (cm_copy_json_str(ep, err_buf, sizeof(err_buf)) >= 0) {
                    error->message.data = err_buf;
                    error->message.len = strlen(err_buf);
                }
            }
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    /* Decode Gemini response per official schema */
    const char* body = http_resp.body;
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* candidates[0] */
    const char* candidates = strstr(body, "\"candidates\"");
    if (candidates) {
        const char* cand = strchr(candidates, '[');
        if (cand) {
            cand = strchr(cand, '{'); /* first candidate */
            if (cand) {
                /* content.parts[] — collect text parts + functionCall parts */
                const char* content = strstr(cand, "\"content\"");
                if (content) {
                    const char* parts = strstr(content, "\"parts\"");
                    if (parts) {
                        parts = strchr(parts, '[');
                        if (parts) {
                            /* count depth-1 blocks */
                            size_t nblocks = 0;
                            int depth = 0, in_str = 0, esc = 0;
                            const char* scan;
                            for (scan = parts; *scan; ++scan) {
                                if (esc) {
                                    esc = 0;
                                    continue;
                                }
                                if (in_str) {
                                    if (*scan == '\\')
                                        esc = 1;
                                    else if (*scan == '"')
                                        in_str = 0;
                                    continue;
                                }
                                if (*scan == '"') {
                                    in_str = 1;
                                    continue;
                                }
                                if (*scan == '{') {
                                    if (depth == 1)
                                        nblocks++;
                                    depth++;
                                    continue;
                                }
                                if (*scan == '}')
                                    depth--;
                                if (*scan == '[')
                                    depth++;
                                if (*scan == ']') {
                                    depth--;
                                    if (depth == 0)
                                        break;
                                }
                            }
                            if (nblocks > 0) {
                                cm_content_part_t* parr =
                                    (cm_content_part_t*)calloc(nblocks, sizeof(cm_content_part_t));
                                cm_tool_call_ref_t* tarr = NULL;
                                size_t nfc = 0;
                                /* count functionCall parts */
                                for (scan = parts; *scan; ++scan) {
                                    const char* fc = strstr(scan, "\"functionCall\"");
                                    if (!fc)
                                        break;
                                    nfc++;
                                    scan = fc + 13;
                                }
                                if (nfc > 0)
                                    tarr = (cm_tool_call_ref_t*)calloc(nfc,
                                                                       sizeof(cm_tool_call_ref_t));

                                r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
                                r->choices_count = 1;
                                cm_message_t* cm = &r->choices[0];
                                cm->struct_size = sizeof(cm_message_t);
                                cm->role = CM_ROLE_ASSISTANT;
                                cm->parts = parr;
                                cm->part_count = 0;
                                cm->tool_calls = tarr;
                                cm->tool_call_count = 0;

                                /* walk blocks */
                                size_t pi = 0, fi = 0;
                                const char* block_start = NULL;
                                depth = 0;
                                in_str = 0;
                                esc = 0;
                                for (scan = parts; *scan; ++scan) {
                                    if (esc) {
                                        esc = 0;
                                        continue;
                                    }
                                    if (in_str) {
                                        if (*scan == '\\')
                                            esc = 1;
                                        else if (*scan == '"')
                                            in_str = 0;
                                        continue;
                                    }
                                    if (*scan == '"') {
                                        in_str = 1;
                                        continue;
                                    }
                                    if (*scan == '{') {
                                        depth++;
                                        if (depth == 2)
                                            block_start = scan;
                                        continue;
                                    }
                                    if (*scan == '}') {
                                        if (depth == 2 && block_start) {
                                            size_t blen = (size_t)(scan - block_start + 1);
                                            char* blk = (char*)malloc(blen + 1);
                                            if (blk) {
                                                memcpy(blk, block_start, blen);
                                                blk[blen] = '\0';
                                                if (strstr(blk, "\"text\"")) {
                                                    char text[8192];
                                                    if (cm_extract_json_str(
                                                            blk, "\"text\"", text, sizeof(text)) >
                                                            0 &&
                                                        pi < nblocks) {
                                                        cm_content_part_t* pp = &parr[pi++];
                                                        pp->struct_size = sizeof(cm_content_part_t);
                                                        pp->type = CM_PART_TEXT;
                                                        pp->as.text.data = strdup(text);
                                                        pp->as.text.len = strlen(text);
                                                    }
                                                } else if (strstr(blk, "\"functionCall\"") &&
                                                           fi < nfc) {
                                                    cm_tool_call_ref_t* tc = &tarr[fi++];
                                                    tc->struct_size = sizeof(cm_tool_call_ref_t);
                                                    {
                                                        static const char ft[] = "functionCall";
                                                        tc->type.data = ft;
                                                        tc->type.len = 12;
                                                    }
                                                    char nb[256], args[8192];
                                                    if (cm_extract_json_str(
                                                            blk, "\"name\"", nb, sizeof(nb)) > 0) {
                                                        tc->function_name.data = strdup(nb);
                                                        tc->function_name.len = strlen(nb);
                                                    }
                                                    const char* ap =
                                                        cm_find_json_str(blk, "\"args\"");
                                                    if (ap) {
                                                        ap += strlen("\"args\"");
                                                        while (*ap == ' ' || *ap == ':' ||
                                                               *ap == '\t')
                                                            ap++;
                                                        if (*ap == '{') {
                                                            int d = 0, ins = 0, es = 0;
                                                            const char* st = ap;
                                                            while (*ap) {
                                                                if (es) {
                                                                    es = 0;
                                                                    ap++;
                                                                    continue;
                                                                }
                                                                if (ins) {
                                                                    if (*ap == '\\')
                                                                        es = 1;
                                                                    else if (*ap == '"')
                                                                        ins = 0;
                                                                    ap++;
                                                                    continue;
                                                                }
                                                                if (*ap == '"') {
                                                                    ins = 1;
                                                                    ap++;
                                                                    continue;
                                                                }
                                                                if (*ap == '{')
                                                                    d++;
                                                                if (*ap == '}') {
                                                                    d--;
                                                                    if (d == 0) {
                                                                        ap++;
                                                                        break;
                                                                    }
                                                                }
                                                                ap++;
                                                            }
                                                            size_t al = (size_t)(ap - st);
                                                            if (al < sizeof(args)) {
                                                                memcpy(args, st, al);
                                                                args[al] = '\0';
                                                                tc->arguments_json.data =
                                                                    strdup(args);
                                                                tc->arguments_json.len = al;
                                                            }
                                                        }
                                                    }
                                                }
                                                free(blk);
                                            }
                                            block_start = NULL;
                                        }
                                        depth--;
                                        continue;
                                    }
                                    if (*scan == '[')
                                        depth++;
                                    if (*scan == ']') {
                                        depth--;
                                        if (depth == 0)
                                            break;
                                    }
                                }
                                cm->part_count = pi;
                                cm->tool_call_count = fi;
                            }
                        }
                    }
                }

                /* finishReason (official enum) */
                char fr[64];
                if (cm_extract_json_str(cand, "\"finishReason\"", fr, sizeof(fr)) > 0) {
                    if (strcmp(fr, "STOP") == 0)
                        r->finish_reason = CM_FINISH_STOP;
                    else if (strcmp(fr, "MAX_TOKENS") == 0)
                        r->finish_reason = CM_FINISH_LENGTH;
                    else if (strcmp(fr, "SAFETY") == 0 || strcmp(fr, "BLOCKLIST") == 0 ||
                             strcmp(fr, "PROHIBITED_CONTENT") == 0 || strcmp(fr, "SPII") == 0)
                        r->finish_reason = CM_FINISH_CONTENT_FILTER;
                    else if (strcmp(fr, "FUNCTION_CALL") == 0 ||
                             strcmp(fr, "MALFORMED_FUNCTION_CALL") == 0)
                        r->finish_reason = CM_FINISH_TOOL_CALLS;
                    else
                        r->finish_reason = CM_FINISH_UNKNOWN;
                } else {
                    r->finish_reason = CM_FINISH_STOP;
                }
            }
        }
    }

    /* modelVersion */
    {
        char mv[128];
        if (cm_extract_json_str(body, "\"modelVersion\"", mv, sizeof(mv)) > 0)
            r->model = strdup(mv);
    }

    /* usageMetadata (official field names) */
    const char* usage = strstr(body, "\"usageMetadata\"");
    if (usage) {
        long long pt = 0, ct = 0, tt = 0, rt = 0;
        cm_extract_json_num(usage, "\"promptTokenCount\"", &pt);
        cm_extract_json_num(usage, "\"candidatesTokenCount\"", &ct);
        cm_extract_json_num(usage, "\"totalTokenCount\"", &tt);
        cm_extract_json_num(usage, "\"thoughtsTokenCount\"", &rt);
        r->usage.prompt_tokens = (uint64_t)pt;
        r->usage.completion_tokens = (uint64_t)ct;
        r->usage.total_tokens = (uint64_t)tt;
        r->usage.reasoning_tokens = (uint64_t)rt;
        r->usage.available = (pt || ct || tt);
    }

    cm_http_response_free(&http_resp);
    *resp = r;
    if (error)
        error->code = CM_OK;
    return CM_OK;
}

/* ==================== Streaming ==================== */
/*
 * Gemini streaming: POST .../v1beta/models/{model}:streamGenerateContent?alt=sse
 * (docs: ai.google.dev/api/generate-content — alt=sse returns SSE instead of
 * a chunked JSON array). Each event:
 *   data: {"candidates":[{"content":{"parts":[{"text":...}|{"functionCall":...}],
 *                      "finishReason":"..."}],"usageMetadata":{...}}
 */

#include "cmod/cm_sse_parser.h"
#include "../stream/tool_assembly.h"

typedef struct {
    cm_event_callback_fn cb;
    void* userdata;
    cm_tool_assembler_t* asm;
    int done;
} gemini_stream_ctx_t;

static cm_stream_action_t gemini_sse_handler(const cm_event_t* event, void* userdata)
{
    gemini_stream_ctx_t* ctx = (gemini_stream_ctx_t*)userdata;
    if (event->type != CM_EVENT_TEXT_DELTA)
        return CM_STREAM_CONTINUE;

    const char* data = event->as.text.data;
    if (!data)
        return CM_STREAM_CONTINUE;

    /* error chunk: {"error":{"code":N,"message":"...","status":"..."}} */
    if (strstr(data, "\"error\"")) {
        if (ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_ERROR;
            ev.as.error.code = CM_ERR_PROVIDER;
            long long code = 0;
            cm_extract_json_num(data, "\"code\"", &code);
            ev.as.error.http_status = code;
            const char* mp = cm_find_json_str(data, "\"message\"");
            if (mp) {
                static _Thread_local char eb[512];
                if (cm_copy_json_str(mp, eb, sizeof(eb)) >= 0) {
                    ev.as.error.message.data = eb;
                    ev.as.error.message.len = strlen(eb);
                }
            }
            ctx->cb(&ev, ctx->userdata);
        }
        return CM_STREAM_STOP;
    }

    const char* candidates = strstr(data, "\"candidates\"");
    if (candidates) {
        /* parts[] */
        const char* content = strstr(candidates, "\"content\"");
        if (content) {
            const char* parts = strstr(content, "\"parts\"");
            if (parts) {
                parts = strchr(parts, '[');
                if (parts) {
                    /* walk depth-1 blocks */
                    int depth = 0, in_str = 0, esc = 0;
                    const char* bs = NULL;
                    const char* p;
                    for (p = parts; *p; ++p) {
                        if (esc) {
                            esc = 0;
                            continue;
                        }
                        if (in_str) {
                            if (*p == '\\')
                                esc = 1;
                            else if (*p == '"')
                                in_str = 0;
                            continue;
                        }
                        if (*p == '"') {
                            in_str = 1;
                            continue;
                        }
                        if (*p == '{') {
                            depth++;
                            if (depth == 2)
                                bs = p;
                            continue;
                        }
                        if (*p == '}') {
                            if (depth == 2 && bs) {
                                size_t bl = (size_t)(p - bs + 1);
                                char* blk = (char*)malloc(bl + 1);
                                if (blk) {
                                    memcpy(blk, bs, bl);
                                    blk[bl] = '\0';
                                    if (strstr(blk, "\"text\"")) {
                                        char text[8192];
                                        if (cm_extract_json_str(
                                                blk, "\"text\"", text, sizeof(text)) > 0 &&
                                            ctx->cb) {
                                            char* t = strdup(text);
                                            cm_event_t ev = {0};
                                            ev.type = CM_EVENT_TEXT_DELTA;
                                            ev.as.text.data = t;
                                            ev.as.text.len = strlen(t);
                                            ctx->cb(&ev, ctx->userdata);
                                            free(t);
                                        }
                                    } else if (strstr(blk, "\"functionCall\"")) {
                                        char name[256], args[8192];
                                        long long idx = 0;
                                        cm_extract_json_num(blk, "\"index\"", &idx);
                                        if (cm_extract_json_str(
                                                blk, "\"name\"", name, sizeof(name)) > 0) {
                                            const char* ap = cm_find_json_str(blk, "\"args\"");
                                            size_t al = 0;
                                            if (ap) {
                                                ap += strlen("\"args\"");
                                                while (*ap == ' ' || *ap == ':' || *ap == '\t')
                                                    ap++;
                                                if (*ap == '{') {
                                                    int d = 0, ins = 0, es = 0;
                                                    const char* st = ap;
                                                    while (*ap) {
                                                        if (es) {
                                                            es = 0;
                                                            ap++;
                                                            continue;
                                                        }
                                                        if (ins) {
                                                            if (*ap == '\\')
                                                                es = 1;
                                                            else if (*ap == '"')
                                                                ins = 0;
                                                            ap++;
                                                            continue;
                                                        }
                                                        if (*ap == '"') {
                                                            ins = 1;
                                                            ap++;
                                                            continue;
                                                        }
                                                        if (*ap == '{')
                                                            d++;
                                                        if (*ap == '}') {
                                                            d--;
                                                            if (d == 0) {
                                                                ap++;
                                                                break;
                                                            }
                                                        }
                                                        ap++;
                                                    }
                                                    al = (size_t)(ap - st);
                                                    if (al >= sizeof(args))
                                                        al = sizeof(args) - 1;
                                                    memcpy(args, st, al);
                                                    args[al] = '\0';
                                                }
                                            }
                                            if (ctx->asm) {
                                                cm_str_view_t empty = {0};
                                                cm_str_view_t frag;
                                                frag.data = args;
                                                frag.len = al;
                                                cm_tool_assembler_feed(ctx->asm,
                                                                       (int)idx,
                                                                       empty,
                                                                       cm_str_from_cstr(name),
                                                                       frag,
                                                                       ctx->cb,
                                                                       ctx->userdata);
                                            }
                                        }
                                    }
                                    free(blk);
                                }
                                bs = NULL;
                            }
                            depth--;
                            continue;
                        }
                        if (*p == '[')
                            depth++;
                        if (*p == ']') {
                            depth--;
                            if (depth == 0)
                                break;
                        }
                    }
                }
            }
        }
        /* finishReason */
        char fr[64];
        if (cm_extract_json_str(candidates, "\"finishReason\"", fr, sizeof(fr)) > 0 && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_FINISH;
            if (strcmp(fr, "STOP") == 0)
                ev.as.finish.reason = CM_FINISH_STOP;
            else if (strcmp(fr, "MAX_TOKENS") == 0)
                ev.as.finish.reason = CM_FINISH_LENGTH;
            else if (strcmp(fr, "SAFETY") == 0 || strcmp(fr, "BLOCKLIST") == 0 ||
                     strcmp(fr, "PROHIBITED_CONTENT") == 0)
                ev.as.finish.reason = CM_FINISH_CONTENT_FILTER;
            else if (strcmp(fr, "FUNCTION_CALL") == 0 || strcmp(fr, "MALFORMED_FUNCTION_CALL") == 0)
                ev.as.finish.reason = CM_FINISH_TOOL_CALLS;
            else
                ev.as.finish.reason = CM_FINISH_UNKNOWN;
            ctx->cb(&ev, ctx->userdata);
            if (ctx->asm)
                cm_tool_assembler_flush(ctx->asm, ctx->cb, ctx->userdata);
            ctx->done = 1;
        }
    }

    /* usageMetadata */
    const char* um = strstr(data, "\"usageMetadata\"");
    if (um && ctx->cb) {
        long long pt = 0, ct = 0, tt = 0;
        cm_extract_json_num(um, "\"promptTokenCount\"", &pt);
        cm_extract_json_num(um, "\"candidatesTokenCount\"", &ct);
        cm_extract_json_num(um, "\"totalTokenCount\"", &tt);
        if (pt || ct || tt) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = (uint64_t)pt;
            ev.as.usage.completion_tokens = (uint64_t)ct;
            ev.as.usage.total_tokens = (uint64_t)tt;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    }

    return CM_STREAM_CONTINUE;
}

struct gemini_feed_ctx {
    cm_sse_parser_t* parser;
    cm_event_callback_fn sse_cb;
    void* sse_userdata;
};

static int gemini_curl_chunk(const char* data, size_t len, void* userdata)
{
    struct gemini_feed_ctx* fc = (struct gemini_feed_ctx*)userdata;
    int consumed = cm_sse_parser_feed(fc->parser, data, len, fc->sse_cb, fc->sse_userdata);
    if (consumed < 0)
        return 1;
    return 0;
}

int gemini_http_chat_stream(cm_http_client_t* http,
                            const char* base_url,
                            const char* api_key,
                            const cm_chat_request_t* req,
                            const char* remote_model,
                            cm_event_callback_fn cb,
                            void* userdata,
                            cm_error_t* error)
{
    /* Body: same as generateContent but without streaming-only concerns;
       Gemini streams via alt=sse on the streamGenerateContent method. */
    char* json = build_gemini_body(req);
    if (!json) {
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* URL: {base}/v1beta/models/{model}:streamGenerateContent?alt=sse */
    char url[1024];
    int n = snprintf(url,
                     sizeof(url),
                     "%s/v1beta/models/%s:streamGenerateContent?alt=sse",
                     base_url,
                     remote_model);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    char key_hdr[512];
    snprintf(key_hdr, sizeof(key_hdr), "x-goog-api-key: %s", api_key);
    const char* hdrs[] = {key_hdr, "Content-Type: application/json", NULL};

    if (cb) {
        cm_event_t ev = {0};
        ev.type = CM_EVENT_START;
        if (cb(&ev, userdata) == CM_STREAM_STOP) {
            explicit_bzero(key_hdr, sizeof(key_hdr));
            free(json);
            if (error)
                error->code = CM_ERR_CANCELLED;
            return CM_ERR_CANCELLED;
        }
    }

    cm_sse_parser_t* parser = cm_sse_parser_create();
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    if (!parser || !asm) {
        cm_sse_parser_destroy(parser);
        cm_tool_assembler_destroy(asm);
        explicit_bzero(key_hdr, sizeof(key_hdr));
        free(json);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    gemini_stream_ctx_t ctx = {0};
    ctx.cb = cb;
    ctx.userdata = userdata;
    ctx.asm = asm;

    struct gemini_feed_ctx feed = {parser, gemini_sse_handler, &ctx};

    int status = 0;
    int rc = cm_http_post_stream(http,
                                 cm_str_from_cstr(url),
                                 CM_STR_LIT("application/json"),
                                 cm_str_from_cstr(json),
                                 hdrs,
                                 2,
                                 gemini_curl_chunk,
                                 &feed,
                                 &status,
                                 120000);

    cm_sse_parser_destroy(parser);
    cm_tool_assembler_destroy(asm);
    explicit_bzero(key_hdr, sizeof(key_hdr));
    free(json);

    if (rc != CM_OK) {
        if (error) {
            error->code = rc;
            error->http_status = status;
        }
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

/* Test hook: feed a raw SSE stream (one or more "data:" frames)
 * through the Gemini stream handler with persistent state. */
int cm_test_gemini_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata)
{
    cm_sse_parser_t* parser = cm_sse_parser_create();
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    if (!parser || !asm) {
        cm_sse_parser_destroy(parser);
        cm_tool_assembler_destroy(asm);
        return -1;
    }
    gemini_stream_ctx_t ctx = {0};
    ctx.cb = cb;
    ctx.userdata = userdata;
    ctx.asm = asm;
    int consumed =
        cm_sse_parser_feed(parser, sse_stream, strlen(sse_stream), gemini_sse_handler, &ctx);
    cm_sse_parser_destroy(parser);
    cm_tool_assembler_destroy(asm);
    return consumed;
}
