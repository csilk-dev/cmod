/**
 * @file bench_http.c
 * @brief Benchmark: connection reuse (pooled keep-alive handles) vs
 *        one-shot clients, against the local mock server.
 *
 *   python3 tests/mock_server.py 18080 &
 *   ./build/tests/bench_http 18080 [requests]
 *
 * Prints req/s and mean latency for both modes. Not a CTest (manual run).
 */

#define _GNU_SOURCE
#include "cmod/cmod.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <signal.h>

#ifndef CMOD_MOCK_SERVER_PATH
#define CMOD_MOCK_SERVER_PATH "mock_server.py"
#endif

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static pid_t start_mock(int* port_out)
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
    *port_out = port;
    pid_t pid = fork();
    if (pid == 0) {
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
            return pid;
        }
        close(c);
    }
    return -1;
}

static cm_client_t* make_client(const char* base)
{
    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_config_t cc;
    cm_client_config_init(&cc);
    cm_client_t* c = cm_client_create(&cc, &err);
    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("e");
    ep.base_url = cm_str_from_cstr(base);
    ep.api_key = CM_STR_LIT("k");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.timeout_ms = 5000;
    cm_client_add_endpoint(c, &ep, &err);
    cm_model_config_t m;
    cm_model_config_init(&m);
    m.id = CM_STR_LIT("m");
    m.endpoint_id = CM_STR_LIT("e");
    m.remote_model = CM_STR_LIT("mock-model");
    cm_client_add_model(c, &m, &err);
    return c;
}

int main(int argc, char** argv)
{
    int port;
    pid_t pid = start_mock(&port);
    if (pid < 0) {
        fprintf(stderr, "mock failed\n");
        return 1;
    }
    int n = argc > 2 ? atoi(argv[2]) : 300;
    char base[128];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", port);

    static cm_content_part_t part;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("bench");
    static cm_message_t msg;
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = &part;
    msg.part_count = 1;
    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m");
    req.messages = &msg;
    req.message_count = 1;

    cm_error_t err;
    cm_error_init(&err, NULL);

    /* Mode 1: one shared client (pooled keep-alive) */
    {
        cm_client_t* c = make_client(base);
        double t0 = now_s();
        int ok = 0;
        for (int i = 0; i < n; ++i) {
            cm_chat_response_t* r = NULL;
            if (cm_chat(c, &req, NULL, &r, &err) == CM_OK) {
                ok++;
                cm_chat_response_destroy(r);
            }
        }
        double dt = now_s() - t0;
        printf(
            "reused client : %d/%d ok, %.1f req/s, %.2f ms/req\n", ok, n, ok / dt, dt * 1000 / n);
        cm_client_destroy(c);
    }

    /* Mode 2: fresh client per request (no reuse) */
    {
        double t0 = now_s();
        int ok = 0;
        for (int i = 0; i < n; ++i) {
            cm_client_t* c = make_client(base);
            cm_chat_response_t* r = NULL;
            if (cm_chat(c, &req, NULL, &r, &err) == CM_OK) {
                ok++;
                cm_chat_response_destroy(r);
            }
            cm_client_destroy(c);
        }
        double dt = now_s() - t0;
        printf(
            "fresh client  : %d/%d ok, %.1f req/s, %.2f ms/req\n", ok, n, ok / dt, dt * 1000 / n);
    }

    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    cm_error_cleanup(&err);
    return 0;
}
