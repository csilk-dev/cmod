#include "cmodel.h"
#include "mock_http_server.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>

static cm_status_t cred_fn(void *ud, cm_str_view_t ep,
                           char *buf, size_t cap, size_t *out_len) {
    (void)ud; (void)ep;
    static const char k[] = "sk-live";
    if (cap < sizeof(k)) return CM_ERR_NO_MEMORY;
    memcpy(buf, k, sizeof(k) - 1);
    *out_len = sizeof(k) - 1;
    return CM_OK;
}

typedef struct {
    cm_client_t *client;
    int iterations;
    int failures;
} worker_arg_t;

static void *worker_fn(void *arg) {
    worker_arg_t *w = (worker_arg_t *)arg;
    cm_error_t err;
    cm_error_init(&err, NULL);

    for (int i = 0; i < w->iterations; i++) {
        cm_content_part_t p;
        cm_content_part_init(&p, CM_PART_TEXT);
        p.as.text = CM_STR_LIT("concurrent");
        cm_message_t m;
        cm_message_init(&m, CM_ROLE_USER);
        m.parts = &p; m.part_count = 1;
        cm_chat_request_t req;
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("gpt-ok");
        req.messages = &m; req.message_count = 1;

        cm_chat_response_t *resp = NULL;
        cm_status_t rc = cm_chat(w->client, &req, NULL, &resp, &err);
        if (rc != CM_OK || !resp) {
            w->failures++;
        } else {
            const cm_message_t *rm = cm_chat_response_get_message(resp);
            if (!rm || rm->part_count != 1 || strcmp(rm->parts[0].as.text.data, "hello ok") != 0) {
                w->failures++;
            }
            cm_chat_response_destroy(resp);
        }
        cm_error_reset(&err);
    }

    cm_error_cleanup(&err);
    return NULL;
}

int main(void) {
    cm_mock_server_t *srv = cm_mock_server_start();
    if (!srv) return 1;

    cm_client_t *c = cm_client_create(NULL, NULL);
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/v1", cm_mock_server_port(srv));

    cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("oa"); ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(url); ep.credential_provider = cred_fn;
    cm_client_add_endpoint(c, &ep, NULL);

    cm_model_config_t m; cm_model_config_init(&m);
    m.id = CM_STR_LIT("gpt-ok"); m.endpoint_id = CM_STR_LIT("oa");
    m.remote_model = CM_STR_LIT("gpt-ok");
    m.capabilities.known = CM_CAP_CHAT;
    m.capabilities.supported = CM_CAP_CHAT;
    cm_client_add_model(c, &m, NULL);
    cm_client_start(c, NULL);

    enum { NTH = 8 };
    pthread_t threads[NTH];
    worker_arg_t args[NTH];
    for (int i = 0; i < NTH; i++) {
        args[i] = (worker_arg_t){ .client = c, .iterations = 8, .failures = 0 };
        pthread_create(&threads[i], NULL, worker_fn, &args[i]);
    }
    int total_fail = 0;
    for (int i = 0; i < NTH; i++) {
        pthread_join(threads[i], NULL);
        total_fail += args[i].failures;
    }

    cm_client_destroy(c);
    cm_mock_server_stop(srv);
    if (total_fail != 0) {
        fprintf(stderr, "test_concurrency: %d failures\n", total_fail);
        return 1;
    }
    printf("test_concurrency: %d concurrent requests passed\n", NTH * 8);
    return 0;
}
