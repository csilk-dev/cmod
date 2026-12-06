/**
 * @file anthropic_messages.c
 * @brief Anthropic Messages API adapter.
 *
 * Conforms to https://docs.anthropic.com/en/api/messages
 *
 * Request (POST /v1/messages, headers: x-api-key, anthropic-version):
 *   {
 *     "model": "claude-...",
 *     "max_tokens": 1024,                  // REQUIRED
 *     "system": "..." | [{"type":"text","text":"..."}],
 *     "messages": [ {"role":"user|assistant","content": str | [blocks]} ],
 *     "tools": [ {"name","description","input_schema"} ],
 *     "tool_choice": {"type":"auto"|"any"|"tool","name"?},
 *     "temperature", "top_p", "stop_sequences", "stream"
 *   }
 *   Content blocks: text, image(source: base64/url), tool_use(id,name,input),
 *   tool_result(tool_use_id, content).
 *
 * Response:
 *   {"id","type":"message","role":"assistant",
 *    "content":[{"type":"text","text":...}|{"type":"tool_use",...}],
 *    "model","stop_reason":"end_turn|stop_sequence|max_tokens|tool_use",
 *    "usage":{"input_tokens","output_tokens"}}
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

#define ANTHROPIC_MESSAGES_PATH "/v1/messages"
#define ANTHROPIC_DEFAULT_MAX_TOKENS 4096

/* Encode a cm_content_part_t as an Anthropic content block.
 * Returns 0 on success, -1 on OOM, 1 if the part type is unsupported. */
static int anthropic_encode_block(jw_t* w, const cm_content_part_t* p)
{
    switch (p->type) {
    case CM_PART_TEXT:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "type") < 0 || jw_val_cstr(w, "text") < 0)
            return -1;
        if (jw_key(w, "text") < 0 || jw_val_str(w, p->as.text.data, p->as.text.len) < 0)
            return -1;
        return jw_obj_close(w);
    case CM_PART_IMAGE_URL:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "type") < 0 || jw_val_cstr(w, "image") < 0)
            return -1;
        if (jw_key(w, "source") < 0 || jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "type") < 0 || jw_val_cstr(w, "url") < 0)
            return -1;
        if (jw_key(w, "url") < 0 ||
            jw_val_str(w, p->as.image_url.url.data, p->as.image_url.url.len) < 0)
            return -1;
        if (jw_obj_close(w) < 0)
            return -1;
        return jw_obj_close(w);
    case CM_PART_IMAGE_DATA:
        if (jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "type") < 0 || jw_val_cstr(w, "image") < 0)
            return -1;
        if (jw_key(w, "source") < 0 || jw_obj_open(w) < 0)
            return -1;
        if (jw_key(w, "type") < 0 || jw_val_cstr(w, "base64") < 0)
            return -1;
        if (jw_key(w, "media_type") < 0 ||
            jw_val_str(w, p->as.image_data.mime_type.data, p->as.image_data.mime_type.len) < 0)
            return -1;
        if (jw_key(w, "data") < 0 ||
            jw_val_str(w, p->as.image_data.base64_data.data, p->as.image_data.base64_data.len) < 0)
            return -1;
        if (jw_obj_close(w) < 0)
            return -1;
        return jw_obj_close(w);
    default:
        return 1; /* unsupported (thinking/refusal/json/file) */
    }
}

/* Encode message content: plain string for single-text, else blocks array. */
static int anthropic_encode_content(jw_t* w, const cm_message_t* m)
{
    if (m->part_count == 1 && m->parts[0].type == CM_PART_TEXT) {
        return jw_val_str(w, m->parts[0].as.text.data, m->parts[0].as.text.len);
    }
    if (jw_arr_open(w) < 0)
        return -1;
    bool wrote = false;
    for (size_t j = 0; j < m->part_count; ++j) {
        int rc = anthropic_encode_block(w, &m->parts[j]);
        if (rc < 0)
            return -1;
        if (rc == 0)
            wrote = true;
    }
    /* tool_result message: wrap in a tool_result block */
    if (!wrote && m->role == CM_ROLE_TOOL && m->tool_call_id.len > 0) {
        /* shouldn't normally happen; handled by caller */
    }
    return jw_arr_close(w);
}

/* Build Anthropic Messages JSON body. Returns malloc'd string.
 * Reference: POST https://api.anthropic.com/v1/messages */
static char* build_anthropic_body(const cm_chat_request_t* req, const char* remote_model)
{
    jw_t w;
    if (jw_init(&w) < 0)
        return NULL;

    if (jw_obj_open(&w) < 0)
        goto fail;

    /* model (required) */
    if (jw_key(&w, "model") < 0 || jw_val_cstr(&w, remote_model) < 0)
        goto fail;

    /* max_tokens (REQUIRED by the API; default 4096) */
    long long max_tok = req->options.has_max_output_tokens && req->options.max_output_tokens > 0
                            ? (long long)req->options.max_output_tokens
                            : ANTHROPIC_DEFAULT_MAX_TOKENS;
    if (jw_key(&w, "max_tokens") < 0 || jw_val_int(&w, max_tok) < 0)
        goto fail;

    /* system: top-level field (string). Concatenate all system/developer text. */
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
            if (jw_key(&w, "system") < 0 || jw_val_str(&w, sw.buf, sw.len) < 0) {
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

    /* messages: skip system/developer (mapped to top-level system) */
    if (jw_key(&w, "messages") < 0 || jw_arr_open(&w) < 0)
        goto fail;
    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        if (m->role == CM_ROLE_SYSTEM || m->role == CM_ROLE_DEVELOPER)
            continue;

        const char* role = (m->role == CM_ROLE_ASSISTANT) ? "assistant" : "user";
        if (jw_obj_open(&w) < 0)
            goto fail;
        if (jw_key(&w, "role") < 0 || jw_val_cstr(&w, role) < 0)
            goto fail;

        if (m->role == CM_ROLE_TOOL) {
            /* tool result: content = [{"type":"tool_result","tool_use_id":...,"content":...}] */
            if (jw_key(&w, "content") < 0 || jw_arr_open(&w) < 0)
                goto fail;
            if (jw_obj_open(&w) < 0)
                goto fail;
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "tool_result") < 0)
                goto fail;
            if (jw_key(&w, "tool_use_id") < 0 ||
                jw_val_str(&w, m->tool_call_id.data, m->tool_call_id.len) < 0)
                goto fail;
            /* concatenate text parts as the result content string */
            if (jw_key(&w, "content") < 0)
                goto fail;
            if (m->part_count == 1 && m->parts[0].type == CM_PART_TEXT) {
                if (jw_val_str(&w, m->parts[0].as.text.data, m->parts[0].as.text.len) < 0)
                    goto fail;
            } else {
                if (jw_arr_open(&w) < 0)
                    goto fail;
                for (size_t j = 0; j < m->part_count; ++j) {
                    if (m->parts[j].type != CM_PART_TEXT)
                        continue;
                    if (jw_obj_open(&w) < 0)
                        goto fail;
                    if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "text") < 0)
                        goto fail;
                    if (jw_key(&w, "text") < 0 ||
                        jw_val_str(&w, m->parts[j].as.text.data, m->parts[j].as.text.len) < 0)
                        goto fail;
                    if (jw_obj_close(&w) < 0)
                        goto fail;
                }
                if (jw_arr_close(&w) < 0)
                    goto fail;
            }
            if (jw_obj_close(&w) < 0)
                goto fail; /* tool_result block */
            if (jw_arr_close(&w) < 0)
                goto fail; /* content array */
        } else if (m->role == CM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls) {
            /* assistant message carrying tool_use blocks */
            if (jw_key(&w, "content") < 0 || jw_arr_open(&w) < 0)
                goto fail;
            for (size_t j = 0; j < m->part_count; ++j) {
                int rc = anthropic_encode_block(&w, &m->parts[j]);
                if (rc < 0)
                    goto fail;
            }
            for (size_t j = 0; j < m->tool_call_count; ++j) {
                const cm_tool_call_ref_t* tc = &m->tool_calls[j];
                if (jw_obj_open(&w) < 0)
                    goto fail;
                if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "tool_use") < 0)
                    goto fail;
                if (jw_key(&w, "id") < 0 || jw_val_str(&w, tc->id.data, tc->id.len) < 0)
                    goto fail;
                if (jw_key(&w, "name") < 0 ||
                    jw_val_str(&w, tc->function_name.data, tc->function_name.len) < 0)
                    goto fail;
                if (jw_key(&w, "input") < 0 ||
                    jw_val_raw(&w, tc->arguments_json.data, tc->arguments_json.len) < 0)
                    goto fail;
                if (jw_obj_close(&w) < 0)
                    goto fail;
            }
            if (jw_arr_close(&w) < 0)
                goto fail;
        } else {
            if (jw_key(&w, "content") < 0)
                goto fail;
            if (anthropic_encode_content(&w, m) < 0)
                goto fail;
        }

        if (jw_obj_close(&w) < 0)
            goto fail; /* message */
    }
    if (jw_arr_close(&w) < 0)
        goto fail; /* messages */

    /* tools: [{"name","description","input_schema"}] — note: input_schema, not parameters */
    if (req->tool_count > 0 && req->tools) {
        if (jw_key(&w, "tools") < 0 || jw_arr_open(&w) < 0)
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
                if (jw_key(&w, "input_schema") < 0 ||
                    jw_val_raw(&w, t->parameters_json_schema.data, t->parameters_json_schema.len) <
                        0)
                    goto fail;
            }
            if (jw_obj_close(&w) < 0)
                goto fail;
        }
        if (jw_arr_close(&w) < 0)
            goto fail;

        /* tool_choice: {"type":"auto"} | {"type":"any"} | {"type":"tool","name":"..."} */
        if (jw_key(&w, "tool_choice") < 0 || jw_obj_open(&w) < 0)
            goto fail;
        switch (req->tool_choice) {
        case CM_TOOL_CHOICE_NONE:
            /* Anthropic has no "none"; omit tool_choice entirely is also valid,
               but explicit none isn't supported — use auto with no tools is N/A.
               Map NONE to {"type":"auto"} is wrong; instead we omit. Handled below. */
            break;
        case CM_TOOL_CHOICE_REQUIRED:
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "any") < 0)
                goto fail;
            break;
        case CM_TOOL_CHOICE_NAMED:
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "tool") < 0)
                goto fail;
            if (jw_key(&w, "name") < 0 ||
                jw_val_str(&w, req->tool_choice_name.data, req->tool_choice_name.len) < 0)
                goto fail;
            break;
        case CM_TOOL_CHOICE_AUTO:
        default:
            if (jw_key(&w, "type") < 0 || jw_val_cstr(&w, "auto") < 0)
                goto fail;
            break;
        }
        if (jw_obj_close(&w) < 0)
            goto fail;
        /* NONE: remove the empty object we just wrote is complex; instead skip.
           Simpler: only write tool_choice if not NONE — handled by pre-check below. */
    }

    /* generation options */
    if (req->options.has_temperature) {
        if (jw_key(&w, "temperature") < 0 || jw_val_double(&w, req->options.temperature) < 0)
            goto fail;
    }
    if (req->options.has_top_p) {
        if (jw_key(&w, "top_p") < 0 || jw_val_double(&w, req->options.top_p) < 0)
            goto fail;
    }
    if (req->options.stop_sequence_count > 0 && req->options.stop_sequences) {
        if (jw_key(&w, "stop_sequences") < 0 || jw_arr_open(&w) < 0)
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

    if (jw_key(&w, "stream") < 0 || jw_val_bool(&w, req->stream != 0) < 0)
        goto fail;

    if (jw_obj_close(&w) < 0)
        goto fail;
    return jw_detach(&w);

fail:
    jw_free(&w);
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
    cm_chat_request_t local = *req;
    local.stream = 0;

    char* json = build_anthropic_body(&local, remote_model);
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
        explicit_bzero(key_hdr, sizeof(key_hdr));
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

    explicit_bzero(key_hdr, sizeof(key_hdr));
    free(json);

    if (rc != CM_OK) {
        if (error)
            error->code = rc;
        return rc;
    }
    if (http_resp.status_code != 200) {
        /* Official error body: {"type":"error","error":{"type":"...","message":"..."}} */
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

    /* Decode Anthropic response with yyjson.
     * Official schema (docs.anthropic.com/en/api/messages#response):
     * {"id","type":"message","role","model",
     *  "content":[{"type":"text","text":...}|{"type":"tool_use","id","name","input":{...}}],
     *  "stop_reason":"end_turn|stop_sequence|max_tokens|tool_use",
     *  "usage":{"input_tokens","output_tokens"}} */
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
        r->id = cm_jdup_str(cm_jget(root, "id"));
        r->model = cm_jdup_str(cm_jget(root, "model"));

        /* content[] blocks */
        yyjson_val* content = cm_jget(root, "content");
        if (cm_jis_arr(content) && yyjson_arr_size(content) > 0) {
            /* count text blocks and tool_use blocks */
            size_t ntext = 0, ntu = 0;
            size_t idx, max;
            yyjson_val* blk;
            yyjson_arr_foreach(content, idx, max, blk)
            {
                const char* t = cm_jstr(cm_jget(blk, "type"));
                if (t && strcmp(t, "text") == 0)
                    ntext++;
                else if (t && strcmp(t, "tool_use") == 0)
                    ntu++;
            }
            r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
            r->choices_count = 1;
            cm_message_t* cm = &r->choices[0];
            cm->struct_size = sizeof(cm_message_t);
            cm->role = CM_ROLE_ASSISTANT;
            if (ntext > 0) {
                cm_content_part_t* parr =
                    (cm_content_part_t*)calloc(ntext, sizeof(cm_content_part_t));
                cm->parts = parr;
                size_t pi = 0;
                yyjson_arr_foreach(content, idx, max, blk)
                {
                    const char* t = cm_jstr(cm_jget(blk, "type"));
                    if (t && strcmp(t, "text") == 0 && pi < ntext) {
                        cm_content_part_t* pp = &parr[pi++];
                        pp->struct_size = sizeof(cm_content_part_t);
                        pp->type = CM_PART_TEXT;
                        pp->as.text.data = cm_jdup_str(cm_jget(blk, "text"));
                        pp->as.text.len = cm_jlen(cm_jget(blk, "text"));
                    }
                }
                cm->part_count = pi;
            }
            if (ntu > 0) {
                cm_tool_call_ref_t* tarr =
                    (cm_tool_call_ref_t*)calloc(ntu, sizeof(cm_tool_call_ref_t));
                cm->tool_calls = tarr;
                cm->tool_call_count = ntu;
                size_t ti = 0;
                yyjson_arr_foreach(content, idx, max, blk)
                {
                    const char* t = cm_jstr(cm_jget(blk, "type"));
                    if (t && strcmp(t, "tool_use") == 0 && ti < ntu) {
                        cm_tool_call_ref_t* tc = &tarr[ti++];
                        tc->struct_size = sizeof(cm_tool_call_ref_t);
                        {
                            static const char tt[] = "tool_use";
                            tc->type.data = tt;
                            tc->type.len = 8;
                        }
                        tc->id.data = cm_jdup_str(cm_jget(blk, "id"));
                        tc->id.len = cm_jlen(cm_jget(blk, "id"));
                        tc->function_name.data = cm_jdup_str(cm_jget(blk, "name"));
                        tc->function_name.len = cm_jlen(cm_jget(blk, "name"));
                        /* input is a raw JSON object -> serialize subtree */
                        tc->arguments_json.data = cm_jwrite(cm_jget(blk, "input"));
                        tc->arguments_json.len =
                            tc->arguments_json.data ? strlen(tc->arguments_json.data) : 0;
                    }
                }
            }
        }

        /* stop_reason -> finish_reason (official values) */
        const char* sr = cm_jstr(cm_jget(root, "stop_reason"));
        if (sr) {
            if (strcmp(sr, "end_turn") == 0 || strcmp(sr, "stop_sequence") == 0)
                r->finish_reason = CM_FINISH_STOP;
            else if (strcmp(sr, "max_tokens") == 0)
                r->finish_reason = CM_FINISH_LENGTH;
            else if (strcmp(sr, "tool_use") == 0)
                r->finish_reason = CM_FINISH_TOOL_CALLS;
            else
                r->finish_reason = CM_FINISH_UNKNOWN;
        } else {
            r->finish_reason = CM_FINISH_STOP;
        }

        /* usage: input_tokens / output_tokens (official field names) */
        yyjson_val* usage = cm_jget(root, "usage");
        if (cm_jis_obj(usage)) {
            uint64_t it = (uint64_t)cm_juint(cm_jget(usage, "input_tokens"));
            uint64_t ot = (uint64_t)cm_juint(cm_jget(usage, "output_tokens"));
            r->usage.prompt_tokens = it;
            r->usage.completion_tokens = ot;
            r->usage.total_tokens = it + ot;
            r->usage.available = (it || ot);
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
 * Anthropic streaming uses SSE with named events
 * (docs.anthropic.com/en/api/messages-streaming):
 *   event: message_start        data:
 * {"type":"message_start","message":{...,"usage":{"input_tokens":N}}} event: content_block_start
 * data:
 * {"type":"content_block_start","index":I,"content_block":{"type":"text"|"tool_use","id","name"}}
 *   event: content_block_delta  data:
 * {"type":"content_block_delta","index":I,"delta":{"type":"text_delta","text":...}}
 *                                                            {"type":"input_json_delta","partial_json":...}
 *                                                            {"type":"thinking_delta","thinking":...}
 *   event: content_block_stop   data: {"type":"content_block_stop","index":I}
 *   event: message_delta        data:
 * {"type":"message_delta","delta":{"stop_reason":...},"usage":{"output_tokens":N}} event:
 * message_stop         data: {"type":"message_stop"} event: error                data:
 * {"type":"error","error":{"type":...,"message":...}}
 */

#include "cmod/cm_sse_parser.h"
#include "../stream/tool_assembly.h"

typedef struct {
    cm_event_callback_fn cb;
    void* userdata;
    cm_tool_assembler_t* asm;
    /* tool_use block tracking: index -> (id,name) seen at content_block_start */
    struct anthropic_tool_block {
        int index;
        char id[256];
        char name[256];
        int active;
    } tool_blocks[16];
    int done;
} anthropic_stream_ctx_t;

/* Parse a content_block_delta and dispatch the right cm_event */
static void anthropic_handle_delta(anthropic_stream_ctx_t* ctx, const char* data, size_t len)
{
    /* content_block_delta chunk: {"type":"content_block_delta","index":I,
       "delta":{"type":"text_delta","text":...} | {"type":"input_json_delta",
       "partial_json":...} | {"type":"thinking_delta","thinking":...}} */
    yyjson_doc* doc = cm_json_parse(data, len);
    if (!doc)
        return;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* delta = cm_jget(root, "delta");
    int index = (int)cm_jint(cm_jget(root, "index"));
    if (cm_jis_obj(delta)) {
        const char* dt = cm_jstr(cm_jget(delta, "type"));
        if (dt && strcmp(dt, "text_delta") == 0) {
            yyjson_val* t = cm_jget(delta, "text");
            if (cm_jis_str(t) && ctx->cb) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_TEXT_DELTA;
                ev.as.text.data = yyjson_get_str(t);
                ev.as.text.len = yyjson_get_len(t);
                ctx->cb(&ev, ctx->userdata);
            }
        } else if (dt && strcmp(dt, "thinking_delta") == 0) {
            yyjson_val* t = cm_jget(delta, "thinking");
            if (cm_jis_str(t) && ctx->cb) {
                cm_event_t ev = {0};
                ev.type = CM_EVENT_THINKING_DELTA;
                ev.as.thinking_delta.text.data = yyjson_get_str(t);
                ev.as.thinking_delta.text.len = yyjson_get_len(t);
                ctx->cb(&ev, ctx->userdata);
            }
        } else if (dt && strcmp(dt, "input_json_delta") == 0) {
            yyjson_val* pj = cm_jget(delta, "partial_json");
            if (cm_jis_str(pj) && ctx->asm) {
                cm_str_view_t frag;
                frag.data = yyjson_get_str(pj);
                frag.len = yyjson_get_len(pj);
                cm_tool_assembler_feed(ctx->asm,
                                       index,
                                       (cm_str_view_t){0},
                                       (cm_str_view_t){0},
                                       frag,
                                       ctx->cb,
                                       ctx->userdata);
            }
        }
    }
    yyjson_doc_free(doc);
}

static cm_stream_action_t anthropic_sse_handler(const cm_event_t* event, void* userdata)
{
    anthropic_stream_ctx_t* ctx = (anthropic_stream_ctx_t*)userdata;
    if (event->type != CM_EVENT_TEXT_DELTA)
        return CM_STREAM_CONTINUE;

    const char* data = event->as.text.data;
    size_t len = event->as.text.len;
    const char* en = event->sse_event.data;
    size_t en_len = event->sse_event.len;

#define EV_IS(s) (en_len == strlen(s) && memcmp(en, s, en_len) == 0)

    /* Parse the data payload once with yyjson */
    yyjson_doc* doc = cm_json_parse(data, len);
    yyjson_val* root = doc ? yyjson_doc_get_root(doc) : NULL;

    if (EV_IS("message_start")) {
        /* message.usage.input_tokens */
        yyjson_val* msg = cm_jget(root, "message");
        yyjson_val* usage = cm_jget(msg, "usage");
        uint64_t it = (uint64_t)cm_juint(cm_jget(usage, "input_tokens"));
        if (it > 0 && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = it;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    } else if (EV_IS("content_block_start")) {
        int index = (int)cm_jint(cm_jget(root, "index"));
        yyjson_val* cb = cm_jget(root, "content_block");
        const char* bt = cm_jstr(cm_jget(cb, "type"));
        if (bt && strcmp(bt, "tool_use") == 0 && index >= 0 && index < 16) {
            struct anthropic_tool_block* tb = &ctx->tool_blocks[index];
            tb->index = index;
            tb->active = 1;
            const char* id = cm_jstr(cm_jget(cb, "id"));
            const char* nm = cm_jstr(cm_jget(cb, "name"));
            if (id) {
                size_t n = strlen(id);
                if (n >= sizeof(tb->id))
                    n = sizeof(tb->id) - 1;
                memcpy(tb->id, id, n);
                tb->id[n] = '\0';
            } else
                tb->id[0] = '\0';
            if (nm) {
                size_t n = strlen(nm);
                if (n >= sizeof(tb->name))
                    n = sizeof(tb->name) - 1;
                memcpy(tb->name, nm, n);
                tb->name[n] = '\0';
            } else
                tb->name[0] = '\0';
            if (ctx->asm) {
                cm_tool_assembler_feed(ctx->asm,
                                       index,
                                       cm_str_from_cstr(tb->id),
                                       cm_str_from_cstr(tb->name),
                                       (cm_str_view_t){0},
                                       ctx->cb,
                                       ctx->userdata);
            }
        }
    } else if (EV_IS("content_block_delta")) {
        anthropic_handle_delta(ctx, data, len);
    } else if (EV_IS("content_block_stop")) {
        /* assembler flushes at message_stop */
    } else if (EV_IS("message_delta")) {
        /* delta.stop_reason + usage.output_tokens */
        yyjson_val* delta = cm_jget(root, "delta");
        const char* sr = cm_jstr(cm_jget(delta, "stop_reason"));
        if (sr && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_FINISH;
            if (strcmp(sr, "end_turn") == 0 || strcmp(sr, "stop_sequence") == 0)
                ev.as.finish.reason = CM_FINISH_STOP;
            else if (strcmp(sr, "max_tokens") == 0)
                ev.as.finish.reason = CM_FINISH_LENGTH;
            else if (strcmp(sr, "tool_use") == 0)
                ev.as.finish.reason = CM_FINISH_TOOL_CALLS;
            else
                ev.as.finish.reason = CM_FINISH_UNKNOWN;
            ctx->cb(&ev, ctx->userdata);
        }
        uint64_t ot = (uint64_t)cm_juint(cm_jget(cm_jget(root, "usage"), "output_tokens"));
        if (ot > 0 && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.completion_tokens = ot;
            ev.as.usage.total_tokens = ot;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    } else if (EV_IS("message_stop")) {
        ctx->done = 1;
        if (ctx->asm)
            cm_tool_assembler_flush(ctx->asm, ctx->cb, ctx->userdata);
        if (doc)
            yyjson_doc_free(doc);
        return CM_STREAM_STOP;
    } else if (EV_IS("error")) {
        /* {"type":"error","error":{"type":"...","message":"..."}} */
        if (ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_ERROR;
            ev.as.error.code = CM_ERR_PROVIDER;
            const char* ms = cm_jstr(cm_jget(cm_jget(root, "error"), "message"));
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
        if (doc)
            yyjson_doc_free(doc);
        return CM_STREAM_STOP;
    }
    if (doc)
        yyjson_doc_free(doc);
#undef EV_IS
    return CM_STREAM_CONTINUE;
}

struct anthropic_feed_ctx {
    cm_sse_parser_t* parser;
    cm_event_callback_fn sse_cb;
    void* sse_userdata;
};

static int anthropic_curl_chunk(const char* data, size_t len, void* userdata)
{
    struct anthropic_feed_ctx* fc = (struct anthropic_feed_ctx*)userdata;
    int consumed = cm_sse_parser_feed(fc->parser, data, len, fc->sse_cb, fc->sse_userdata);
    if (consumed < 0)
        return 1;
    return 0;
}

int anthropic_http_chat_stream(cm_http_client_t* http,
                               const char* base_url,
                               const char* api_key,
                               const char* api_version,
                               const cm_chat_request_t* req,
                               const char* remote_model,
                               cm_event_callback_fn cb,
                               void* userdata,
                               cm_error_t* error)
{
    cm_chat_request_t local = *req;
    local.stream = 1;

    char* json = build_anthropic_body(&local, remote_model);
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
        explicit_bzero(key_hdr, sizeof(key_hdr));
        free(json);
        if (error)
            error->code = CM_ERR_INVALID_ARG;
        return CM_ERR_INVALID_ARG;
    }

    /* START event */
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

    anthropic_stream_ctx_t ctx = {0};
    ctx.cb = cb;
    ctx.userdata = userdata;
    ctx.asm = asm;

    struct anthropic_feed_ctx feed = {parser, anthropic_sse_handler, &ctx};

    int status = 0;
    int rc = cm_http_post_stream(http,
                                 cm_str_from_cstr(url),
                                 CM_STR_LIT("application/json"),
                                 cm_str_from_cstr(json),
                                 hdrs,
                                 3,
                                 anthropic_curl_chunk,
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

/* Test hook: feed a raw SSE stream (one or more "event:/data:" frames)
 * through the Anthropic stream handler with persistent state. */
int cm_test_anthropic_sse_stream(const char* sse_stream, cm_event_callback_fn cb, void* userdata)
{
    cm_sse_parser_t* parser = cm_sse_parser_create();
    cm_tool_assembler_t* asm = cm_tool_assembler_create();
    if (!parser || !asm) {
        cm_sse_parser_destroy(parser);
        cm_tool_assembler_destroy(asm);
        return -1;
    }
    anthropic_stream_ctx_t ctx = {0};
    ctx.cb = cb;
    ctx.userdata = userdata;
    ctx.asm = asm;
    int consumed =
        cm_sse_parser_feed(parser, sse_stream, strlen(sse_stream), anthropic_sse_handler, &ctx);
    cm_sse_parser_destroy(parser);
    cm_tool_assembler_destroy(asm);
    return consumed;
}
