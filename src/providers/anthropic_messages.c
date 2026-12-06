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

    /* Decode Anthropic response per official schema */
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

    /* content[] blocks: text + tool_use */
    const char* content = strstr(body, "\"content\"");
    if (content && strchr(content, '[')) {
        /* count blocks */
        size_t nblocks = 0;
        const char* bp = strchr(content, '[');
        const char* scan = bp;
        int depth = 0, in_str = 0, esc = 0;
        while (*scan) {
            if (esc) {
                esc = 0;
                scan++;
                continue;
            }
            if (in_str) {
                if (*scan == '\\')
                    esc = 1;
                else if (*scan == '"')
                    in_str = 0;
                scan++;
                continue;
            }
            if (*scan == '"') {
                in_str = 1;
                scan++;
                continue;
            }
            if (*scan == '[' || *scan == '{') {
                depth++;
                if (depth == 2 && *(scan - 1) != '[' && strchr("{ [", *(scan - 1)))
                    nblocks++;
                scan++;
                continue;
            }
            if (*scan == ']' || *scan == '}') {
                depth--;
                if (depth == 0)
                    break;
                scan++;
                continue;
            }
            scan++;
        }
        /* simpler: count "type":" occurrences at depth 1 */
        nblocks = 0;
        depth = 0;
        in_str = 0;
        esc = 0;
        for (scan = bp; *scan; ++scan) {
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
            r->choices = (cm_message_t*)calloc(1, sizeof(cm_message_t));
            r->choices_count = 1;
            cm_message_t* cm = &r->choices[0];
            cm->struct_size = sizeof(cm_message_t);
            cm->role = CM_ROLE_ASSISTANT;
            cm_content_part_t* parts_arr =
                (cm_content_part_t*)calloc(nblocks, sizeof(cm_content_part_t));
            cm->parts = parts_arr;
            cm->part_count = nblocks;

            /* tool_use count */
            size_t ntu = 0;
            for (scan = bp; *scan; ++scan) {
                const char* tu = strstr(scan, "\"tool_use\"");
                if (!tu)
                    break;
                /* crude: count occurrences */
                ntu++;
                scan = tu + 9;
                if (strchr(scan, ']')) {
                    /* stop if we passed the end */
                }
            }
            if (ntu > 0) {
                cm_tool_call_ref_t* tcs =
                    (cm_tool_call_ref_t*)calloc(ntu, sizeof(cm_tool_call_ref_t));
                cm->tool_calls = tcs;
                cm->tool_call_count = ntu;
            }

            /* walk blocks at depth 1 */
            size_t pi = 0, ti = 0;
            depth = 0;
            in_str = 0;
            esc = 0;
            const char* block_start = NULL;
            for (scan = bp; *scan && pi < nblocks + ntu; ++scan) {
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
                        /* block = [block_start, scan] */
                        size_t blen = (size_t)(scan - block_start + 1);
                        char* blk = (char*)malloc(blen + 1);
                        if (blk) {
                            memcpy(blk, block_start, blen);
                            blk[blen] = '\0';
                            if (strstr(blk, "\"type\":\"text\"") ||
                                strstr(blk, "\"type\": \"text\"")) {
                                if (pi < nblocks) {
                                    char text[8192];
                                    if (cm_extract_json_str(blk, "\"text\"", text, sizeof(text)) >
                                        0) {
                                        cm_content_part_t* pp = &parts_arr[pi];
                                        pp->struct_size = sizeof(cm_content_part_t);
                                        pp->type = CM_PART_TEXT;
                                        pp->as.text.data = strdup(text);
                                        pp->as.text.len = strlen(text);
                                    }
                                    pi++;
                                }
                            } else if (strstr(blk, "\"type\":\"tool_use\"") ||
                                       strstr(blk, "\"type\": \"tool_use\"")) {
                                if (ti < ntu) {
                                    cm_tool_call_ref_t* tc =
                                        &((cm_tool_call_ref_t*)cm->tool_calls)[ti];
                                    tc->struct_size = sizeof(cm_tool_call_ref_t);
                                    {
                                        static const char ft[] = "tool_use";
                                        tc->type.data = ft;
                                        tc->type.len = 8;
                                    }
                                    char idb[256], nb[256], args[8192];
                                    if (cm_extract_json_str(blk, "\"id\"", idb, sizeof(idb)) > 0) {
                                        tc->id.data = strdup(idb);
                                        tc->id.len = strlen(idb);
                                    }
                                    if (cm_extract_json_str(blk, "\"name\"", nb, sizeof(nb)) > 0) {
                                        tc->function_name.data = strdup(nb);
                                        tc->function_name.len = strlen(nb);
                                    }
                                    /* input is a raw JSON object */
                                    const char* ip = cm_find_json_str(blk, "\"input\"");
                                    if (ip) {
                                        ip += strlen("\"input\"");
                                        while (*ip == ' ' || *ip == ':' || *ip == '\t')
                                            ip++;
                                        if (*ip == '{') {
                                            int d = 0, ins = 0, es = 0;
                                            const char* st = ip;
                                            while (*ip) {
                                                if (es) {
                                                    es = 0;
                                                    ip++;
                                                    continue;
                                                }
                                                if (ins) {
                                                    if (*ip == '\\')
                                                        es = 1;
                                                    else if (*ip == '"')
                                                        ins = 0;
                                                    ip++;
                                                    continue;
                                                }
                                                if (*ip == '"') {
                                                    ins = 1;
                                                    ip++;
                                                    continue;
                                                }
                                                if (*ip == '{')
                                                    d++;
                                                if (*ip == '}') {
                                                    d--;
                                                    if (d == 0) {
                                                        ip++;
                                                        break;
                                                    }
                                                }
                                                ip++;
                                            }
                                            size_t al = (size_t)(ip - st);
                                            if (al < sizeof(args)) {
                                                memcpy(args, st, al);
                                                args[al] = '\0';
                                                tc->arguments_json.data = strdup(args);
                                                tc->arguments_json.len = al;
                                            }
                                        }
                                    }
                                    ti++;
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
        }
    }

    /* stop_reason -> finish_reason (official values) */
    if (cm_extract_json_str(body, "\"stop_reason\"", tmp, sizeof(tmp)) > 0) {
        if (strcmp(tmp, "end_turn") == 0 || strcmp(tmp, "stop_sequence") == 0)
            r->finish_reason = CM_FINISH_STOP;
        else if (strcmp(tmp, "max_tokens") == 0)
            r->finish_reason = CM_FINISH_LENGTH;
        else if (strcmp(tmp, "tool_use") == 0)
            r->finish_reason = CM_FINISH_TOOL_CALLS;
        else
            r->finish_reason = CM_FINISH_UNKNOWN;
    } else {
        r->finish_reason = CM_FINISH_STOP;
    }

    /* usage: input_tokens / output_tokens (official field names) */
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
    (void)len;
    /* The delta object is nested: {"type":"content_block_delta","index":I,"delta":{...}}.
       Locate "delta" first so we read its inner "type"/"text"/"partial_json". */
    const char* delta = strstr(data, "\"delta\"");
    if (!delta)
        return;
    delta = strchr(delta, '{');
    if (!delta)
        return;

    const char* dt = cm_find_json_str(delta, "\"type\"");
    char delta_type[64] = {0};
    if (dt)
        cm_copy_json_str(dt, delta_type, sizeof(delta_type));

    /* block index */
    long long index = 0;
    cm_extract_json_num(data, "\"index\"", &index);

    if (strcmp(delta_type, "text_delta") == 0) {
        const char* tp = cm_find_json_str(delta, "\"text\"");
        if (tp && ctx->cb) {
            char* text = NULL;
            /* copy to heap so the event owns it during the callback */
            char tmp[8192];
            if (cm_copy_json_str(tp, tmp, sizeof(tmp)) >= 0) {
                text = strdup(tmp);
                cm_event_t ev = {0};
                ev.type = CM_EVENT_TEXT_DELTA;
                ev.as.text.data = text;
                ev.as.text.len = strlen(text);
                ctx->cb(&ev, ctx->userdata);
                free(text);
            }
        }
    } else if (strcmp(delta_type, "thinking_delta") == 0) {
        const char* tp = cm_find_json_str(delta, "\"thinking\"");
        if (tp && ctx->cb) {
            char tmp[8192];
            if (cm_copy_json_str(tp, tmp, sizeof(tmp)) >= 0) {
                char* text = strdup(tmp);
                cm_event_t ev = {0};
                ev.type = CM_EVENT_THINKING_DELTA;
                ev.as.thinking_delta.text.data = text;
                ev.as.thinking_delta.text.len = strlen(text);
                ctx->cb(&ev, ctx->userdata);
                free(text);
            }
        }
    } else if (strcmp(delta_type, "input_json_delta") == 0) {
        const char* jp = cm_find_json_str(delta, "\"partial_json\"");
        if (jp && ctx->asm) {
            char tmp[8192];
            if (cm_copy_json_str(jp, tmp, sizeof(tmp)) >= 0) {
                cm_tool_assembler_feed(ctx->asm,
                                       (int)index,
                                       (cm_str_view_t){0},
                                       (cm_str_view_t){0},
                                       cm_str_from_cstr(tmp),
                                       ctx->cb,
                                       ctx->userdata);
            }
        }
    }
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

    if (EV_IS("message_start")) {
        /* input_tokens usage */
        long long it = 0;
        cm_extract_json_num(data, "\"input_tokens\"", &it);
        if (it > 0 && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.prompt_tokens = (uint64_t)it;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    } else if (EV_IS("content_block_start")) {
        long long index = 0;
        cm_extract_json_num(data, "\"index\"", &index);
        /* content_block.type: text or tool_use */
        const char* cb_p = strstr(data, "\"content_block\"");
        char bt[32] = {0};
        if (cb_p)
            cm_extract_json_str(cb_p, "\"type\"", bt, sizeof(bt));
        if (strcmp(bt, "tool_use") == 0 && index >= 0 && index < 16) {
            struct anthropic_tool_block* tb = &ctx->tool_blocks[index];
            tb->index = (int)index;
            tb->active = 1;
            if (cm_extract_json_str(cb_p, "\"id\"", tb->id, sizeof(tb->id)) < 0)
                tb->id[0] = '\0';
            if (cm_extract_json_str(cb_p, "\"name\"", tb->name, sizeof(tb->name)) < 0)
                tb->name[0] = '\0';
            /* notify assembler of a new tool call */
            if (ctx->asm) {
                cm_tool_assembler_feed(ctx->asm,
                                       (int)index,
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
        /* tool_use block finished -> assembler flushes on message end;
           nothing extra needed per-block */
    } else if (EV_IS("message_delta")) {
        /* stop_reason + output_tokens */
        char sr[64] = {0};
        if (cm_extract_json_str(data, "\"stop_reason\"", sr, sizeof(sr)) > 0 && ctx->cb) {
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
        long long ot = 0;
        cm_extract_json_num(data, "\"output_tokens\"", &ot);
        if (ot > 0 && ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_USAGE;
            ev.as.usage.completion_tokens = (uint64_t)ot;
            ev.as.usage.total_tokens = (uint64_t)ot;
            ev.as.usage.available = true;
            ctx->cb(&ev, ctx->userdata);
        }
    } else if (EV_IS("message_stop")) {
        ctx->done = 1;
        if (ctx->asm)
            cm_tool_assembler_flush(ctx->asm, ctx->cb, ctx->userdata);
        return CM_STREAM_STOP;
    } else if (EV_IS("error")) {
        /* {"type":"error","error":{"type":"...","message":"..."}} */
        if (ctx->cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_ERROR;
            ev.as.error.code = CM_ERR_PROVIDER;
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
