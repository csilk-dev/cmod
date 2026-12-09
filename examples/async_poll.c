/* Standalone built-in async polling example (no libuv dependency):
 * concurrently drives cm_chat_stream_async(), cm_embeddings_async(),
 * and optional cm_rerank_async() via cm_client_poll(). */
#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t env_cred_by_name(void *ud, cm_str_view_t ep_id,
                                    char *out_buf, size_t cap, size_t *out_len) {
    (void)ep_id;
    const char *key = getenv((const char *)ud);
    if (!key || !key[0]) return CM_ERR_AUTH;
    size_t n = strlen(key);
    if (n >= cap) return CM_ERR_NO_MEMORY;
    memcpy(out_buf, key, n);
    *out_len = n;
    return CM_OK;
}

typedef struct {
    int *pending;
    bool printed_thinking;
} stream_ctx_t;

static cm_stream_action_t on_stream_event(const cm_event_t *event, void *userdata) {
    stream_ctx_t *ctx = (stream_ctx_t *)userdata;
    switch (event->type) {
        case CM_EVENT_START:
            printf("[stream] started\n");
            break;
        case CM_EVENT_THINKING_DELTA:
            if (!ctx->printed_thinking) {
                printf("[thinking] ");
                ctx->printed_thinking = true;
            }
            printf("%.*s", (int)event->as.text.len,
                   event->as.text.data ? event->as.text.data : "");
            fflush(stdout);
            break;
        case CM_EVENT_TEXT_DELTA:
            if (ctx->printed_thinking) {
                printf("\n");
                ctx->printed_thinking = false;
            }
            printf("%.*s", (int)event->as.text.len,
                   event->as.text.data ? event->as.text.data : "");
            fflush(stdout);
            break;
        case CM_EVENT_FINISH:
            printf("\n[stream] finish_reason=%d\n", (int)event->as.finish_reason);
            break;
        default:
            break;
    }
    return CM_STREAM_CONTINUE;
}

static void on_stream_done(cm_request_t *request,
                           cm_status_t status,
                           const cm_chat_response_t *response,
                           const cm_error_t *error,
                           void *userdata) {
    (void)response;
    stream_ctx_t *ctx = (stream_ctx_t *)userdata;
    (*ctx->pending)--;
    if (status != CM_OK) {
        fprintf(stderr, "[stream] failed (%s): %.*s\n", cm_status_str(status),
                error && error->message.data ? (int)error->message.len : 0,
                error && error->message.data ? error->message.data : "");
    }
    cm_request_destroy(request);
}

static void on_embedding_done(cm_request_t *request,
                              cm_status_t status,
                              const cm_embedding_response_t *response,
                              const cm_error_t *error,
                              void *userdata) {
    int *pending = (int *)userdata;
    (*pending)--;
    if (status == CM_OK && response) {
        size_t count = cm_embedding_response_get_count(response);
        size_t dim = cm_embedding_response_get_dimension(response);
        const double *v0 = count > 0 ? cm_embedding_response_get_vector(response, 0) : NULL;
        printf("[embedding] count=%zu dim=%zu v0[0]=%f\n",
               count, dim, (v0 && dim > 0) ? v0[0] : 0.0);
    } else {
        fprintf(stderr, "[embedding] failed (%s): %.*s\n", cm_status_str(status),
                error && error->message.data ? (int)error->message.len : 0,
                error && error->message.data ? error->message.data : "");
    }
    cm_request_destroy(request);
}

static void on_rerank_done(cm_request_t *request,
                           cm_status_t status,
                           const cm_rerank_response_t *response,
                           const cm_error_t *error,
                           void *userdata) {
    int *pending = (int *)userdata;
    (*pending)--;
    if (status == CM_OK && response) {
        size_t count = cm_rerank_response_get_count(response);
        for (size_t i = 0; i < count; i++) {
            const cm_rerank_result_t *r = cm_rerank_response_get_result(response, i);
            printf("[rerank %zu] doc=%zu score=%.4f\n",
                   i, r->document_index, r->relevance_score);
        }
    } else {
        fprintf(stderr, "[rerank] failed (%s): %.*s\n", cm_status_str(status),
                error && error->message.data ? (int)error->message.len : 0,
                error && error->message.data ? error->message.data : "");
    }
    cm_request_destroy(request);
}

int main(void) {
    const char *openai_key = getenv("OPENAI_API_KEY");
    if (!openai_key || !openai_key[0]) {
        fprintf(stderr,
                "Usage: OPENAI_API_KEY=... [OPENAI_BASE_URL=...] [OPENAI_MODEL=...] "
                "[OPENAI_EMBED_MODEL=...] [DASHSCOPE_API_KEY=...] cm_example_async_poll\n");
        return EXIT_SUCCESS;
    }

    const char *base_url = getenv("OPENAI_BASE_URL");
    if (!base_url || !base_url[0]) base_url = "https://api.openai.com/v1";
    const char *chat_model = getenv("OPENAI_MODEL");
    if (!chat_model || !chat_model[0]) chat_model = "gpt-4o-mini";
    const char *embed_model = getenv("OPENAI_EMBED_MODEL");
    if (!embed_model || !embed_model[0]) embed_model = "text-embedding-3-small";
    const char *dash_key = getenv("DASHSCOPE_API_KEY");

    cm_error_t err;
    cm_error_init(&err, NULL);
    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) {
        cm_error_cleanup(&err);
        return EXIT_FAILURE;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("oa");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = cm_str_from_cstr(base_url);
    ep.credential_provider = env_cred_by_name;
    ep.credential_userdata = (void *)"OPENAI_API_KEY";

    cm_model_config_t m_chat;
    cm_model_config_init(&m_chat);
    m_chat.id = CM_STR_LIT("chat");
    m_chat.endpoint_id = CM_STR_LIT("oa");
    m_chat.remote_model = cm_str_from_cstr(chat_model);
    m_chat.capabilities.known = CM_CAP_CHAT | CM_CAP_STREAM;
    m_chat.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM;

    cm_model_config_t m_emb;
    cm_model_config_init(&m_emb);
    m_emb.id = CM_STR_LIT("emb");
    m_emb.endpoint_id = CM_STR_LIT("oa");
    m_emb.remote_model = cm_str_from_cstr(embed_model);
    m_emb.capabilities.known = CM_CAP_EMBEDDING;
    m_emb.capabilities.supported = CM_CAP_EMBEDDING;

    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK ||
        cm_client_add_model(client, &m_chat, &err) != CM_OK ||
        cm_client_add_model(client, &m_emb, &err) != CM_OK) {
        fprintf(stderr, "config failed: %s\n", cm_status_str(err.code));
        cm_error_cleanup(&err);
        cm_client_destroy(client);
        return EXIT_FAILURE;
    }

    bool use_dash = (dash_key && dash_key[0]);
    if (use_dash) {
        cm_endpoint_config_t ep_ds;
        cm_endpoint_config_init(&ep_ds);
        ep_ds.id = CM_STR_LIT("ds");
        ep_ds.protocol = CM_PROTOCOL_DASHSCOPE;
        ep_ds.base_url = CM_STR_LIT("https://dashscope.aliyuncs.com");
        ep_ds.credential_provider = env_cred_by_name;
        ep_ds.credential_userdata = (void *)"DASHSCOPE_API_KEY";

        cm_model_config_t m_rr;
        cm_model_config_init(&m_rr);
        m_rr.id = CM_STR_LIT("rerank");
        m_rr.endpoint_id = CM_STR_LIT("ds");
        m_rr.remote_model = CM_STR_LIT("gte-rerank");
        m_rr.capabilities.known = CM_CAP_RERANK;
        m_rr.capabilities.supported = CM_CAP_RERANK;

        if (cm_client_add_endpoint(client, &ep_ds, &err) != CM_OK ||
            cm_client_add_model(client, &m_rr, &err) != CM_OK) {
            fprintf(stderr, "dashscope config failed: %s\n", cm_status_str(err.code));
            cm_error_cleanup(&err);
            cm_client_destroy(client);
            return EXIT_FAILURE;
        }
    }

    if (cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "start failed: %s\n", cm_status_str(err.code));
        cm_error_cleanup(&err);
        cm_client_destroy(client);
        return EXIT_FAILURE;
    }

    int pending = 0;
    stream_ctx_t sctx = { .pending = &pending, .printed_thinking = false };

    cm_content_part_t part;
    cm_content_part_init(&part, CM_PART_TEXT);
    part.as.text = CM_STR_LIT("Explain event-driven non-blocking I/O in two sentences.");
    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = &part;
    msg.part_count = 1;
    cm_chat_request_t creq;
    cm_chat_request_init(&creq);
    creq.model_id = CM_STR_LIT("chat");
    creq.messages = &msg;
    creq.message_count = 1;

    cm_request_t *h_stream = NULL;
    if (cm_chat_stream_async(client, &creq, on_stream_event, on_stream_done,
                             &sctx, &h_stream, &err) == CM_OK) {
        pending++;
    } else {
        fprintf(stderr, "cm_chat_stream_async failed: %s\n", cm_status_str(err.code));
    }

    const char *emb_inputs[] = { "cmodel SDK", "standalone cm_client_poll" };
    cm_embedding_request_t ereq;
    cm_embedding_request_init(&ereq);
    ereq.model_id = CM_STR_LIT("emb");
    ereq.inputs = emb_inputs;
    ereq.input_count = 2;

    cm_request_t *h_emb = NULL;
    if (cm_embeddings_async(client, &ereq, on_embedding_done, &pending, &h_emb, &err) == CM_OK) {
        pending++;
    } else {
        fprintf(stderr, "cm_embeddings_async failed: %s\n", cm_status_str(err.code));
    }

    if (use_dash) {
        const char *docs[] = { "C23 unified LLM adapter SDK", "Unrelated cooking recipe" };
        cm_rerank_request_t rreq;
        cm_rerank_request_init(&rreq);
        rreq.model_id = CM_STR_LIT("rerank");
        rreq.query = CM_STR_LIT("C language model SDK");
        rreq.documents = docs;
        rreq.document_count = 2;
        rreq.top_n = 2;

        cm_request_t *h_rr = NULL;
        if (cm_rerank_async(client, &rreq, on_rerank_done, &pending, &h_rr, &err) == CM_OK) {
            pending++;
        } else {
            fprintf(stderr, "cm_rerank_async failed: %s\n", cm_status_str(err.code));
        }
    }

    while (pending > 0) {
        int active = 0;
        if (cm_client_poll(client, 1000, &active, &err) != CM_OK) {
            fprintf(stderr, "cm_client_poll failed: %s\n", cm_status_str(err.code));
            break;
        }
        if (active == 0 && pending > 0) {
            break;
        }
    }

    cm_error_cleanup(&err);
    cm_client_destroy(client);
    return EXIT_SUCCESS;
}
