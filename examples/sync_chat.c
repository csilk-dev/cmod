/* 同步 Chat 示例（需要真实 endpoint，默认不运行） */
#include "cmodel.h"
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    cm_error_t error;
    cm_error_init(&error, NULL);

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    cm_client_t *client = cm_client_create(&cfg, &error);
    if (client == NULL) {
        fprintf(stderr, "create failed: %.*s\n",
                (int)error.message.len, error.message.data);
        cm_error_cleanup(&error);
        return EXIT_FAILURE;
    }

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("Hello");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("demo");
    req.messages = &msg;
    req.message_count = 1;

    cm_chat_response_t *resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &error);
    if (rc == CM_OK) {
        cm_chat_response_destroy(resp);
    } else {
        fprintf(stderr, "chat failed: %s\n", cm_status_str(rc));
    }

    cm_error_cleanup(&error);
    cm_client_destroy(client);
    return rc == CM_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
