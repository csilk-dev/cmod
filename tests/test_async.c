#define _GNU_SOURCE
#include "cmod/cmod.h"
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>

static int g_cb_count = 0;
static cm_status_t g_last_status = CM_ERR_UNKNOWN;

static void on_done(cm_status_t status, cm_chat_response_t* resp, cm_error_t* error, void* userdata)
{
    (void)error;
    int* counter = (int*)userdata;
    (*counter)++;
    g_cb_count++;
    g_last_status = status;
    if (resp)
        cm_chat_response_destroy(resp);
}

void test_async_embed_rerank(void);

int main(void)
{
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);
    assert(client);
    assert(cm_client_pending_count(client) == 0);

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1"); /* unreachable */
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("ep");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    assert(cm_client_add_model(client, &model, &err) == CM_OK);
    cm_client_start(client, &err);

    /* Build request */
    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hello async");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;

    /* --- Submit 3 async requests --- */
    int counter = 0;
    for (int i = 0; i < 3; ++i) {
        cm_status_t rc = cm_chat_async(client, &req, on_done, &counter, &err);
        assert(rc == CM_OK);
    }
    assert(cm_client_pending_count(client) == 3);

    /* --- Poll until all complete --- */
    for (int iter = 0; iter < 100 && counter < 3; ++iter) {
        cm_client_poll(client, 100);
    }
    assert(counter == 3);
    assert(cm_client_pending_count(client) == 0);
    /* All should fail with network error (unreachable host) */
    assert(g_last_status == CM_ERR_NETWORK || g_last_status == CM_ERR_TIMEOUT);

    /* --- NULL args --- */
    cm_status_t rc = cm_chat_async(NULL, &req, on_done, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    rc = cm_chat_async(client, NULL, on_done, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);
    rc = cm_chat_async(client, &req, NULL, NULL, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Unknown model --- */
    req.model_id = CM_STR_LIT("nope");
    rc = cm_chat_async(client, &req, on_done, &counter, &err);
    assert(rc == CM_ERR_INVALID_ARG);

    /* --- Poll with no pending --- */
    int n = cm_client_poll(client, 0);
    assert(n == 0);

    cm_client_destroy(client);
    cm_error_cleanup(&err);

    test_async_embed_rerank();
    printf("test_async passed.\n");
    return 0;
}

/* ---- async embed/rerank against the e2e mock server ---- */
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <signal.h>

#ifndef CMOD_MOCK_SERVER_PATH
#define CMOD_MOCK_SERVER_PATH "mock_server.py"
#endif

static char g_base[128];
static pid_t g_pid = -1;

static void start_mock(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, (struct sockaddr*)&a, sizeof(a));
    socklen_t l = sizeof(a);
    getsockname(s, (struct sockaddr*)&a, &l);
    int port = ntohs(a.sin_port);
    close(s);
    snprintf(g_base, sizeof(g_base), "http://127.0.0.1:%d", port);
    g_pid = fork();
    if (g_pid == 0) {
        char ps[16];
        snprintf(ps, sizeof(ps), "%d", port);
        execlp("python3", "python3", CMOD_MOCK_SERVER_PATH, ps, (char*)NULL);
        _exit(127);
    }
    for (int i = 0; i < 100; ++i) {
        usleep(100 * 1000);
        int c = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in b = {0};
        b.sin_family = AF_INET;
        b.sin_port = htons((unsigned short)port);
        inet_pton(AF_INET, "127.0.0.1", &b.sin_addr);
        if (connect(c, (struct sockaddr*)&b, sizeof(b)) == 0) {
            close(c);
            return;
        }
        close(c);
    }
    fprintf(stderr, "mock failed to start\n");
}

static void stop_mock(void)
{
    if (g_pid > 0) {
        kill(g_pid, SIGTERM);
        waitpid(g_pid, NULL, 0);
    }
}

typedef struct {
    int calls;
    cm_status_t status;
    cm_embed_response_t* emb;
    cm_rerank_response_t* rr;
    cm_chat_response_t* chat;
} async_acc_t;

static void emb_cb(cm_status_t st, cm_embed_response_t* r, cm_error_t* e, void* ud)
{
    (void)e;
    async_acc_t* a = (async_acc_t*)ud;
    a->calls++;
    a->status = st;
    a->emb = r; /* caller owns */
}

static void rr_cb(cm_status_t st, cm_rerank_response_t* r, cm_error_t* e, void* ud)
{
    (void)e;
    async_acc_t* a = (async_acc_t*)ud;
    a->calls++;
    a->status = st;
    a->rr = r;
}

static void chat_cb(cm_status_t st, cm_chat_response_t* r, cm_error_t* e, void* ud)
{
    (void)e;
    async_acc_t* a = (async_acc_t*)ud;
    a->calls++;
    a->status = st;
    a->chat = r;
}

void test_async_embed_rerank(void)
{
    start_mock();
    atexit(stop_mock);

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_config_t cc;
    cm_client_config_init(&cc);
    cm_client_t* client = cm_client_create(&cc, &err);
    assert(client);
    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep-async");
    ep.base_url = cm_str_from_cstr(g_base);
    ep.api_key = CM_STR_LIT("sk-async");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    assert(cm_client_add_endpoint(client, &ep, &err) == CM_OK);
    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = CM_STR_LIT("mock");
    m.endpoint_id = CM_STR_LIT("ep-async");
    m.remote_model = CM_STR_LIT("mock-model");
    assert(cm_client_add_model(client, &m, &err) == CM_OK);

    /* submit chat + embed + rerank concurrently, then poll */
    async_acc_t a = {0};

    static cm_content_part_t part;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("hi");
    static cm_message_t msg;
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = &part;
    msg.part_count = 1;
    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("mock");
    req.messages = &msg;
    req.message_count = 1;
    assert(cm_chat_async(client, &req, chat_cb, &a, &err) == CM_OK);

    cm_str_view_t inputs[2] = {CM_STR_LIT("a"), CM_STR_LIT("b")};
    cm_embed_request_t er;
    cm_embed_request_init(&er);
    er.model_id = CM_STR_LIT("mock");
    er.inputs = inputs;
    er.input_count = 2;
    assert(cm_embed_async(client, &er, emb_cb, &a, &err) == CM_OK);

    cm_str_view_t docs[2] = {CM_STR_LIT("d0"), CM_STR_LIT("d1")};
    cm_rerank_request_t rr;
    cm_rerank_request_init(&rr);
    rr.model_id = CM_STR_LIT("mock");
    rr.query = CM_STR_LIT("q");
    rr.documents = docs;
    rr.document_count = 2;
    rr.top_n = 2;
    assert(cm_rerank_async(client, &rr, rr_cb, &a, &err) == CM_OK);

    assert(cm_client_pending_count(client) == 3);

    /* poll until all 3 complete */
    for (int i = 0; i < 200 && a.calls < 3; ++i)
        cm_client_poll(client, 100);

    assert(a.calls == 3);
    assert(cm_client_pending_count(client) == 0);
    assert(a.chat && a.emb && a.rr);
    assert(strcmp(a.chat->choices[0].parts[0].as.text.data, "Hello world") == 0);
    assert(a.emb->count == 2 && a.emb->dimension == 3);
    assert(a.rr->result_count == 2 && a.rr->results[0].index == 1);

    cm_chat_response_destroy(a.chat);
    cm_embed_response_destroy(a.emb);
    cm_rerank_response_destroy(a.rr);
    cm_client_destroy(client);
    cm_error_cleanup(&err);
}
