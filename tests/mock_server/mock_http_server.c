#define _POSIX_C_SOURCE 200809L
#include "mock_http_server.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct cm_mock_server {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
    _Atomic bool stop;
    _Atomic int req_count;
    _Atomic int retry_seq;
    _Atomic int active_workers;
};

static void send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_json(int fd, int status, const char *status_text,
                      const char *extra_hdrs, const char *body) {
    char hdr[1024];
    size_t blen = strlen(body);
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        status, status_text, blen, extra_hdrs ? extra_hdrs : "");
    send_all(fd, hdr, (size_t)hlen);
    send_all(fd, body, blen);
}

static void handle_client(cm_mock_server_t *srv, int cfd) {
    char buf[16384];
    size_t total = 0;
    struct pollfd pfd = { .fd = cfd, .events = POLLIN };
    size_t content_len = 0;
    size_t hdr_end = 0;

    while (total < sizeof(buf) - 1) {
        if (poll(&pfd, 1, 2000) <= 0) break;
        ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        if (hdr_end == 0) {
            char *e = strstr(buf, "\r\n\r\n");
            if (e) {
                hdr_end = (size_t)(e - buf) + 4;
                const char *cl = strstr(buf, "Content-Length:");
                if (!cl) cl = strstr(buf, "content-length:");
                if (cl && cl < e) content_len = (size_t)strtoul(cl + 15, NULL, 10);
            }
        }
        if (hdr_end > 0 && total >= hdr_end + content_len) break;
    }
    if (total == 0) { close(cfd); return; }

    atomic_fetch_add(&srv->req_count, 1);
    const char *body = hdr_end ? (buf + hdr_end) : "";
    bool has_auth = strstr(buf, "Authorization: Bearer sk-live") != NULL ||
                    strstr(buf, "authorization: Bearer sk-live") != NULL;

    if (strncmp(buf, "POST /v1/embeddings", 19) == 0) {
        send_json(cfd, 200, "OK", "",
                  "{\"data\":[{\"index\":0,\"embedding\":[0.25,0.75]}],"
                  "\"usage\":{\"prompt_tokens\":2,\"total_tokens\":2}}");
    } else if (strncmp(buf, "POST /api/v1/services/rerank/text-rerank/text-rerank", 52) == 0) {
        if (strstr(body, "\"query\":\"oob\"") != NULL) {
            send_json(cfd, 200, "OK", "",
                      "{\"request_id\":\"rr_oob\",\"output\":{\"results\":[{\"index\":99,\"relevance_score\":0.5}]}}");
        } else {
            send_json(cfd, 200, "OK", "",
                      "{\"request_id\":\"rr_mock\",\"output\":{\"results\":[{\"index\":1,\"relevance_score\":0.88}]}}");
        }
    } else if (strstr(body, "\"stream-mid-error\"") != NULL) {
        const char *hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
        send_all(cfd, hdr, strlen(hdr));
        const char *ev1 = "data: {\"id\":\"m1\",\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n";
        const char *ev2 = "data: {broken_json\n\n";
        send_all(cfd, ev1, strlen(ev1));
        send_all(cfd, ev2, strlen(ev2));
    } else if (strstr(body, "\"retry-429\"") != NULL) {
        int seq = atomic_fetch_add(&srv->retry_seq, 1);
        if (seq == 0) {
            send_json(cfd, 429, "Too Many Requests",
                      "Retry-After: 0\r\nX-Request-Id: req_retry_0\r\n",
                      "{\"error\":{\"message\":\"slow down\",\"code\":\"rate_limit\"}}");
        } else if (!has_auth) {
            send_json(cfd, 401, "Unauthorized", "",
                      "{\"error\":{\"message\":\"missing bearer on retry\",\"code\":\"invalid_auth\"}}");
        } else {
            send_json(cfd, 200, "OK", "",
                      "{\"id\":\"chat_retried\",\"choices\":[{\"finish_reason\":\"stop\","
                      "\"message\":{\"content\":\"recovered\"}}],"
                      "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2}}");
        }
    } else if (strstr(body, "\"stream-err-429\"") != NULL) {
        send_json(cfd, 429, "Too Many Requests",
                  "X-Request-Id: req_stream_429\r\n",
                  "{\"error\":{\"message\":\"stream rate limit\",\"code\":\"rate_limit_stream\"}}");
    } else if (strstr(body, "\"stream-slow\"") != NULL) {
        const char *hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
        send_all(cfd, hdr, strlen(hdr));
        const char *c1 = "data: {\"id\":\"slow1\",\"choices\":[{\"delta\":{\"content\":\"part1\"}}]}\n\n";
        send_all(cfd, c1, strlen(c1));
        for (int i = 0; i < 30 && !atomic_load(&srv->stop); i++) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
            nanosleep(&ts, NULL);
            const char *ping = ": keepalive\n\n";
            if (send(cfd, ping, strlen(ping), MSG_NOSIGNAL) <= 0) break;
        }
    } else if (strstr(body, "\"stream\":true") != NULL) {
        const char *hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
        send_all(cfd, hdr, strlen(hdr));
        const char *ev1 = "data: {\"id\":\"s1\",\"choices\":[{\"delta\":{\"content\":\"hi \"}}]}\n\n";
        const char *ev2 = "data: {\"id\":\"s1\",\"choices\":[{\"delta\":{\"content\":\"sse\"},\"finish_reason\":\"stop\"}]}\n\n";
        const char *ev3 = "data: [DONE]\n\n";
        send_all(cfd, ev1, strlen(ev1));
        send_all(cfd, ev2, strlen(ev2));
        send_all(cfd, ev3, strlen(ev3));
    } else {
        if (!has_auth) {
            send_json(cfd, 401, "Unauthorized", "",
                      "{\"error\":{\"message\":\"bad token\",\"code\":\"unauthorized\"}}");
        } else {
            send_json(cfd, 200, "OK", "",
                      "{\"id\":\"chat_ok\",\"choices\":[{\"finish_reason\":\"stop\","
                      "\"message\":{\"content\":\"hello ok\"}}],"
                      "\"usage\":{\"prompt_tokens\":2,\"completion_tokens\":2,\"total_tokens\":4}}");
        }
    }
    close(cfd);
}

typedef struct {
    cm_mock_server_t *srv;
    int cfd;
} conn_arg_t;

static void *conn_worker(void *arg) {
    conn_arg_t *ca = (conn_arg_t *)arg;
    handle_client(ca->srv, ca->cfd);
    atomic_fetch_sub(&ca->srv->active_workers, 1);
    free(ca);
    return NULL;
}

static void *server_main(void *arg) {
    cm_mock_server_t *srv = (cm_mock_server_t *)arg;
    while (!atomic_load(&srv->stop)) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN };
        int r = poll(&pfd, 1, 50);
        if (r > 0 && (pfd.revents & POLLIN)) {
            int cfd = accept(srv->listen_fd, NULL, NULL);
            if (cfd >= 0) {
                conn_arg_t *ca = malloc(sizeof(*ca));
                if (!ca) { close(cfd); continue; }
                ca->srv = srv;
                ca->cfd = cfd;
                atomic_fetch_add(&srv->active_workers, 1);
                pthread_t wt;
                if (pthread_create(&wt, NULL, conn_worker, ca) == 0) {
                    pthread_detach(wt);
                } else {
                    atomic_fetch_sub(&srv->active_workers, 1);
                    close(cfd);
                    free(ca);
                }
            }
        }
    }
    return NULL;
}

cm_mock_server_t *cm_mock_server_start(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 64) != 0) {
        close(fd);
        return NULL;
    }
    socklen_t alen = sizeof(addr);
    getsockname(fd, (struct sockaddr *)&addr, &alen);

    cm_mock_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv) { close(fd); return NULL; }
    srv->listen_fd = fd;
    srv->port = ntohs(addr.sin_port);
    atomic_init(&srv->stop, false);
    atomic_init(&srv->req_count, 0);
    atomic_init(&srv->retry_seq, 0);
    atomic_init(&srv->active_workers, 0);
    pthread_create(&srv->thread, NULL, server_main, srv);
    return srv;
}

uint16_t cm_mock_server_port(const cm_mock_server_t *srv) { return srv ? srv->port : 0; }
int cm_mock_server_request_count(const cm_mock_server_t *srv) {
    return srv ? atomic_load(&srv->req_count) : 0;
}
void cm_mock_server_reset_counts(cm_mock_server_t *srv) {
    if (!srv) return;
    atomic_store(&srv->req_count, 0);
    atomic_store(&srv->retry_seq, 0);
}
void cm_mock_server_stop(cm_mock_server_t *srv) {
    if (!srv) return;
    atomic_store(&srv->stop, true);
    pthread_join(srv->thread, NULL);
    while (atomic_load(&srv->active_workers) > 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
        nanosleep(&ts, NULL);
    }
    close(srv->listen_fd);
    free(srv);
}
