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
            error->retry_after_ms = cm_parse_retry_after_ms(&http_resp);
            yyjson_doc* edoc = cm_json_parse(http_resp.body, strlen(http_resp.body));
            if (edoc) {
                const char* ms =
                    cm_jstr(cm_jget(cm_jget(yyjson_doc_get_root(edoc), "error"), "message"));
                if (ms) {
                    static _Thread_local char err_buf[512];
                    size_t n = strlen(ms);
                    if (n >= sizeof(err_buf))
                        n = sizeof(err_buf) - 1;
                    memcpy(err_buf, ms, n);
                    err_buf[n] = '\0';
                    error->message.data = err_buf;
                    error->message.len = n;
                }
                yyjson_doc_free(edoc);
            }
        }
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    /* Decode Gemini response with yyjson.
     * Official schema (ai.google.dev/api/generate-content#response-body):
     * {"candidates":[{"content":{"role":"model","parts":[{"text":...}|
     *    {"functionCall":{"name","args":{...}}}]},"finishReason":"STOP|...",
     *    "index":0}],
     *  "usageMetadata":{"promptTokenCount","candidatesTokenCount",
     *                   "totalTokenCount","thoughtsTokenCount"},
     *  "modelVersion":"..."} */
    const char* body = http_resp.body;
    cm_chat_response_t* r = (cm_chat_response_t*)calloc(1, sizeof(*r));
    if (!r) {
        cm_http_response_free(&http_resp);
        if (error)
            error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    yyjson_doc* doc = cm_json_parse(body, strlen(body));
    if (doc) {
        yyjson_val* root = yyjson_doc_get_root(doc);

        r->model = cm_jdup_str(cm_jget(root, "modelVersion"));

        yyjson_val* candidates = cm_jget(root, "candidates");
        yyjson_val* cand = cm_jat(candidates, 0);
        if (cand) {
            /* content.parts[] */
            yyjson_val* content = cm_jget(cand, "content");
            yyjson_val* parts = cm_jget(content, "parts");
            if (cm_jis_arr(parts) && yyjson_arr_size(parts) > 0) {
                size_t ntext = 0, nfc = 0;
                size_t idx, max;
                yyjson_val* part;
                yyjson_arr_foreach(parts, idx, max, part)
                {
                    if (cm_jis_str(cm_jget(part, "text")))
                        ntext++;
                    if (cm_jis_obj(cm_jget(part, "functionCall")))
                        nfc++;
                }
                if (ntext || nfc) {
                    r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
                    r->choices_count = 1;
                    cm_message_t* cm = &r->choices[0];
                    cm->struct_size = sizeof(cm_message_t);
                    cm->role = CM_ROLE_ASSISTANT;
                    if (ntext) {
                        cm_content_part_t* parr =
                            (cm_content_part_t*)calloc(ntext, sizeof(cm_content_part_t));
                        cm->parts = parr;
                        size_t pi = 0;
                        yyjson_arr_foreach(parts, idx, max, part)
                        {
                            yyjson_val* t = cm_jget(part, "text");
                            if (cm_jis_str(t) && pi < ntext) {
                                cm_content_part_t* pp = &parr[pi++];
                                pp->struct_size = sizeof(cm_content_part_t);
                                pp->type = CM_PART_TEXT;
                                pp->as.text.data = cm_jdup_str(t);
                                pp->as.text.len = yyjson_get_len(t);
                            }
                        }
                        cm->part_count = pi;
                    }
                    if (nfc) {
                        cm_tool_call_ref_t* tarr =
                            (cm_tool_call_ref_t*)calloc(nfc, sizeof(cm_tool_call_ref_t));
                        cm->tool_calls = tarr;
                        cm->tool_call_count = nfc;
                        size_t fi = 0;
                        yyjson_arr_foreach(parts, idx, max, part)
                        {
                            yyjson_val* fc = cm_jget(part, "functionCall");
                            if (cm_jis_obj(fc) && fi < nfc) {
                                cm_tool_call_ref_t* tc = &tarr[fi++];
                                tc->struct_size = sizeof(cm_tool_call_ref_t);
                                {
                                    static const char ft[] = "functionCall";
                                    tc->type.data = ft;
                                    tc->type.len = 12;
                                }
                                tc->function_name.data = cm_jdup_str(cm_jget(fc, "name"));
                                tc->function_name.len = cm_jlen(cm_jget(fc, "name"));
                                char* args = cm_jwrite(cm_jget(fc, "args"));
                                tc->arguments_json.data = args;
                                tc->arguments_json.len = args ? strlen(args) : 0;
                            }
                        }
                    }
                }
            }

            /* finishReason (official enum) */
            const char* fr = cm_jstr(cm_jget(cand, "finishReason"));
            if (fr) {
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

        /* usageMetadata */
        yyjson_val* um = cm_jget(root, "usageMetadata");
        if (cm_jis_obj(um)) {
            uint64_t pt = (uint64_t)cm_juint(cm_jget(um, "promptTokenCount"));
            uint64_t ct = (uint64_t)cm_juint(cm_jget(um, "candidatesTokenCount"));
            uint64_t tt = (uint64_t)cm_juint(cm_jget(um, "totalTokenCount"));
            uint64_t rt = (uint64_t)cm_juint(cm_jget(um, "thoughtsTokenCount"));
            r->usage.prompt_tokens = pt;
            r->usage.completion_tokens = ct;
            r->usage.total_tokens = tt;
            r->usage.reasoning_tokens = rt;
            r->usage.available = (pt || ct || tt);
        }

        yyjson_doc_free(doc);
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

    yyjson_doc* doc = cm_json_parse(data, event->as.text.len);
    if (!doc)
        return CM_STREAM_CONTINUE;
    yyjson_val* root = yyjson_doc_get_root(doc);

    /* error chunk: {"error":{"code":N,"message":"...","status":"..."}} */
    yyjson_val* err = cm_jget(root, "error");
    if (cm_jis_obj(err)) {
        if (ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_ERROR;
            ev.as.error.code = CM_ERR_PROVIDER;
            ev.as.error.http_status = cm_jint(cm_jget(err, "code"));
            const char* ms = cm_jstr(cm_jget(err, "message"));
            if (ms) {
                static _Thread_local char eb[512];
                size_t n = strlen(ms);
                if (n >= sizeof(eb))
                    n = sizeof(eb) - 1;
                memcpy(eb, ms, n);
                eb[n] = '\0';
                ev.as.error.message.data = eb;
                ev.as.error.message.len = n;
            }
            ctx->cb(&ev, ctx->userdata);
        }
        yyjson_doc_free(doc);
        return CM_STREAM_STOP;
    }

    /* candidates[0].content.parts[] */
    yyjson_val* cand = cm_jat(cm_jget(root, "candidates"), 0);
    if (cand) {
        yyjson_val* parts = cm_jget(cm_jget(cand, "content"), "parts");
        if (cm_jis_arr(parts)) {
            size_t idx, max;
            yyjson_val* part;
            yyjson_arr_foreach(parts, idx, max, part)
            {
                yyjson_val* text = cm_jget(part, "text");
                if (cm_jis_str(text) && ctx->cb) {
                    cm_event_t ev = {0};
                    ev.type = CM_EVENT_TEXT_DELTA;
                    ev.as.text.data = yyjson_get_str(text);
                    ev.as.text.len = yyjson_get_len(text);
                    ctx->cb(&ev, ctx->userdata);
                }
                yyjson_val* fc = cm_jget(part, "functionCall");
                if (cm_jis_obj(fc) && ctx->asm) {
                    cm_str_view_t name = {0}, args = {0};
                    name.data = cm_jstr(cm_jget(fc, "name"));
                    name.len = cm_jlen(cm_jget(fc, "name"));
                    yyjson_val* av = cm_jget(fc, "args");
                    if (cm_jis_obj(av)) {
                        char* raw = cm_jwrite(av);
                        args.data = raw; /* freed below via assembler copy */
                        args.len = raw ? strlen(raw) : 0;
                        cm_tool_assembler_feed(
                            ctx->asm, 0, (cm_str_view_t){0}, name, args, ctx->cb, ctx->userdata);
                        free(raw);
                    } else {
                        cm_tool_assembler_feed(ctx->asm,
                                               0,
                                               (cm_str_view_t){0},
                                               name,
                                               (cm_str_view_t){0},
                                               ctx->cb,
                                               ctx->userdata);
                    }
                }
            }
        }
        /* finishReason */
        const char* fr = cm_jstr(cm_jget(cand, "finishReason"));
        if (fr && ctx->cb) {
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
    yyjson_val* um = cm_jget(root, "usageMetadata");
    if (cm_jis_obj(um) && ctx->cb) {
        uint64_t pt = (uint64_t)cm_juint(cm_jget(um, "promptTokenCount"));
        uint64_t ct = (uint64_t)cm_juint(cm_jget(um, "candidatesTokenCount"));
        uint64_t tt = (uint64_t)cm_juint(cm_jget(um, "totalTokenCount"));
        if (pt || ct || tt) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = pt;
            ev.as.usage.completion_tokens = ct;
            ev.as.usage.total_tokens = tt;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    }

    yyjson_doc_free(doc);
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
            error->retry_after_ms = 0; /* streaming: headers not buffered */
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
            error->retry_after_ms = 0; /* streaming: headers not buffered */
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
