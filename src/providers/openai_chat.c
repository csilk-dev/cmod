/**
 * @file openai_chat.c
 * @brief OpenAI Chat Completions protocol adapter.
 *
 * Encodes unified cm_chat_request_t to OpenAI-compatible JSON
 * and decodes responses back to cm_chat_response_t.
 */

#include "cmod/cm_types.h"
#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_transport.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>

#define OPENAI_CHAT_PATH "/chat/completions"

/* Helper to build JSON body */
char* build_json_body(const cm_chat_request_t* req) {
    yyjson_mut_doc* doc = yyjson_mut_new();
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_set_root(doc, root);

    /* model */
    yyjson_mut_set(root, "model", yyjson_mut_str(doc, req->model_id.data));

    /* messages */
    yyjson_mut_val* msgs = yyjson_mut_arr(doc);
    yyjson_mut_set(root, "messages", msgs);

    for (size_t i = 0; i < req->message_count; ++i) {
        const cm_message_t* m = &req->messages[i];
        yyjson_mut_val* item = yyjson_mut_obj(doc);
        const char* role_str = "user";
        switch (m->role) {
            case CM_ROLE_SYSTEM: role_str = "system"; break;
            case CM_ROLE_USER: role_str = "user"; break;
            case CM_ROLE_ASSISTANT: role_str = "assistant"; break;
            default: role_str = "user"; break;
        }
        yyjson_mut_set(item, "role", yyjson_mut_str(doc, role_str));

        /* Concatenate all text parts */
        char content[4096] = {0};
        size_t pos = 0;
        for (size_t j = 0; j < m->part_count && pos < sizeof(content)-1; ++j) {
            if (m->parts[j].type == CM_PART_TEXT) {
                size_t len = m->parts[j].as.text.len;
                if (pos + len < sizeof(content)) {
                    memcpy(content + pos, m->parts[j].as.text.data, len);
                    pos += len;
                }
            }
        }
        yyjson_mut_set(item, "content", yyjson_mut_str(doc, content));
        yyjson_mut_arr_push(msgs, item);
    }

    /* temperature */
    if (req->options.has_temperature) {
        yyjson_mut_set(root, "temperature", req->options.temperature);
    }

    /* stream */
    yyjson_mut_set(root, "stream", yyjson_mut_bool(doc, req->stream != 0));

    char* json = yyjson_mut_write(doc, NULL);
    yyjson_mut_free(doc);
    return json;
}

/* Encode auth header and request */
int openai_http_chat(
    cm_http_client_t* http,
    const char* api_key,
    const char* model,
    const cm_message_t* messages,
    size_t msg_count,
    cm_chat_response_t** resp,
    cm_error_t* error
) {
    cm_str_view_t model_id = cm_str_from_cstr(model);
    cm_chat_request_t req = {0};
    req.model_id = model_id;
    req.messages = (cm_message_t*)messages;
    req.message_count = msg_count;
    req.stream = 0;

    char* json = build_json_body(&req);
    if (!json) {
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    /* Build auth header */
    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);

    const char* hdrs[] = { auth, "Content-Type: application/json", NULL };

    cm_http_response_t http_resp = {0};
    int rc = cm_http_post(
        http,
        CM_STR_LIT("https://api.openai.com/v1/chat/completions"),
        CM_STR_LIT("application/json"),
        CM_STR_LIT(json),
        hdrs, 2,
        &http_resp,
        30000
    );

    free(json);

    if (rc != CM_OK) {
        error->code = rc;
        return rc;
    }

    if (http_resp.status_code != 200) {
        error->code = CM_ERR_HTTP;
        error->http_status = http_resp.status_code;
        cm_http_response_free(&http_resp);
        return CM_ERR_HTTP;
    }

    /* Decode response (simplified) */
    yyjson_read_err rerr;
    yyjson_doc* doc = yyjson_read(http_resp.body, 0, &rerr);
    if (!doc) {
        cm_http_response_free(&http_resp);
        error->code = CM_ERR_PROVIDER;
        return CM_ERR_PROVIDER;
    }

    *resp = calloc(1, sizeof(cm_chat_response_t));
    if (!*resp) {
        yyjson_doc_free(doc);
        cm_http_response_free(&http_resp);
        error->code = CM_ERR_NOMEM;
        return CM_ERR_NOMEM;
    }

    yyjson_val* root = yyjson_doc_root(doc);
    yyjson_val* id_val = yyjson_obj_get(root, "id");
    if (id_val && yyjson_is_str(id_val)) {
        (*resp)->id = strdup(yyjson_str(id_val));
    }

    yyjson_val* choices = yyjson_obj_get(root, "choices");
    if (yyjson_is_arr(choices)) {
        size_t n = yyjson_arr_size(choices);
        (*resp)->choices = calloc(n, sizeof(cm_message_t));
        (*resp)->choices_count = n;
        for (size_t i = 0; i < n; ++i) {
            yyjson_val* choice = yyjson_arr_get(choices, i);
            yyjson_val* msg = yyjson_obj_get(choice, "message");
            if (yyjson_is_obj(msg)) {
                yyjson_val* txt = yyjson_obj_get(msg, "content");
                if (yyjson_is_str(txt)) {
                    (*resp)->choices[i].content = strdup(yyjson_str(txt));
                    (*resp)->choices[i].role = CM_ROLE_ASSISTANT;
                }
            }
        }
    }

    yyjson_doc_free(doc);
    cm_http_response_free(&http_resp);
    return CM_OK;
}
