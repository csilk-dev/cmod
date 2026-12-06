/**
 * @file test_stress.c
 * @brief Concurrency stress test: many threads share ONE cm_client and hammer
 *        the mock server with sync chat + streaming requests concurrently.
 *
 * This exercises the transport connection pool (curl easy handles are not
 * thread-safe — the pool must hand each thread its own handle). Run under
 * TSan/ASan to catch races and leaks.
 *
 * The mock server is forked from mock_server.py (path via CMOD_MOCK_SERVER_PATH).
 */

#define _GNU_SOURCE
#include "cmod/cmod.h"
#include "cmod/cm_provider.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifndef CMOD_MOCK_SERVER_PATH
#define CMOD_MOCK_SERVER_PATH "mock_server.py"
#endif

#define NTHREADS 8
#define REQS_PER_THREAD 10

static char g_base[128];
static pid_t g_pid = -1;
static cm_client_t* g_client;
static cm_error_t g_err; /* only read after join */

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
    exit(1);
}

typedef struct {
    int id;
    int ok_sync;
    int ok_stream;
    char last_text[64];
} worker_arg_t;

static cm_stream_action_t collect_cb(const cm_event_t* ev, void* ud)
{
    worker_arg_t* w = (worker_arg_t*)ud;
    if (ev->type == CM_EVENT_TEXT_DELTA) {
        size_t off = strlen(w->last_text), n = ev->as.text.len;
        if (off + n < sizeof(w->last_text)) {
            memcpy(w->last_text + off, ev->as.text.data, n);
            w->last_text[off + n] = '\0';
        }
    }
    return CM_STREAM_CONTINUE;
}

static void* worker(void* arg)
{
    worker_arg_t* w = (worker_arg_t*)arg;
    static cm_content_part_t part; /* shared read-only after init in main */
    static cm_message_t msg;

    for (int i = 0; i < REQS_PER_THREAD; ++i) {
        cm_chat_request_t req;
        cm_chat_request_init(&req);
        req.model_id = CM_STR_LIT("mock");
        req.messages = &msg;
        req.message_count = 1;

        cm_error_t err;
        cm_error_init(&err, NULL);

        /* sync */
        cm_chat_response_t* resp = NULL;
        if (cm_chat(g_client, &req, NULL, &resp, &err) == CM_OK && resp) {
            if (strcmp(resp->choices[0].parts[0].as.text.data, "Hello world") == 0)
                w->ok_sync++;
            cm_chat_response_destroy(resp);
        }

        /* stream */
        req.stream = 1;
        w->last_text[0] = '\0';
        if (cm_chat_stream(g_client, &req, NULL, collect_cb, w, &err) == CM_OK) {
            if (strcmp(w->last_text, "Hello world") == 0)
                w->ok_stream++;
        }
        cm_error_cleanup(&err);
    }
    return NULL;
}

int main(void)
{
    start_mock();

    cm_error_init(&g_err, NULL);
    cm_client_config_t cc;
    cm_client_config_init(&cc);
    g_client = cm_client_create(&cc, &g_err);
    assert(g_client);

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = cm_str_from_cstr(g_base);
    ep.api_key = CM_STR_LIT("sk-stress");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.timeout_ms = 10000;
    assert(cm_client_add_endpoint(g_client, &ep, &g_err) == CM_OK);

    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = CM_STR_LIT("mock");
    m.endpoint_id = CM_STR_LIT("ep");
    m.remote_model = CM_STR_LIT("mock-model");
    assert(cm_client_add_model(g_client, &m, &g_err) == CM_OK);

    /* shared request template (read-only in workers) */
    static cm_content_part_t part;
    static cm_message_t msg;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("stress");
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = &part;
    msg.part_count = 1;

    pthread_t tids[NTHREADS];
    worker_arg_t args[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].id = i;
        assert(pthread_create(&tids[i], NULL, worker, &args[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; ++i)
        pthread_join(tids[i], NULL);

    int total_sync = 0, total_stream = 0;
    for (int i = 0; i < NTHREADS; ++i) {
        total_sync += args[i].ok_sync;
        total_stream += args[i].ok_stream;
    }
    printf("stress: %d/%d sync ok, %d/%d stream ok (%d threads x %d reqs)\n",
           total_sync,
           NTHREADS * REQS_PER_THREAD,
           total_stream,
           NTHREADS * REQS_PER_THREAD,
           NTHREADS,
           REQS_PER_THREAD);
    assert(total_sync == NTHREADS * REQS_PER_THREAD);
    assert(total_stream == NTHREADS * REQS_PER_THREAD);

    cm_client_destroy(g_client);
    cm_error_cleanup(&g_err);
    if (g_pid > 0) {
        kill(g_pid, SIGTERM);
        waitpid(g_pid, NULL, 0);
    }
    printf("test_stress passed.\n");
    return 0;
}
