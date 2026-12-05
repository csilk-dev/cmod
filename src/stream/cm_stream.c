#include "cmod/cm_stream.h"
#include "cmod/cm_request.h"
#include <string.h>
#include <stdlib.h>

struct cm_cancel_token {
    volatile int cancelled;
};

cm_cancel_token_t* cm_cancel_token_create(void) {
    cm_cancel_token_t* token = calloc(1, sizeof(*token));
    return token;
}

void cm_cancel_token_cancel(cm_cancel_token_t* token) {
    if (token) token->cancelled = 1;
}

bool cm_cancel_token_is_cancelled(const cm_cancel_token_t* token) {
    return token ? token->cancelled : false;
}

void cm_cancel_token_destroy(cm_cancel_token_t* token) {
    free(token);
}

cm_status_t cm_chat_stream(
    struct cm_client* client,
    const cm_chat_request_t* req,
    cm_cancel_token_t* cancel,
    cm_event_callback_fn cb,
    void* userdata,
    cm_error_t* error
) {
    (void)client; (void)req; (void)cancel; (void)error;

    /* Emit a simple event just to verify callback path */
    cm_event_t event = {0};
    event.type = CM_EVENT_START;

    if (cb) cb(&event, userdata);

    (void)error;
    return CM_OK;
}