#ifndef CM_MOCK_HTTP_SERVER_H
#define CM_MOCK_HTTP_SERVER_H

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>

typedef struct cm_mock_server cm_mock_server_t;

cm_mock_server_t *cm_mock_server_start(void);
uint16_t cm_mock_server_port(const cm_mock_server_t *srv);
int cm_mock_server_request_count(const cm_mock_server_t *srv);
void cm_mock_server_reset_counts(cm_mock_server_t *srv);
void cm_mock_server_stop(cm_mock_server_t *srv);

#endif
