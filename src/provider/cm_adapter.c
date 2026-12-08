#define _POSIX_C_SOURCE 200809L
#include "cm_adapter.h"
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#define CM_BUILTIN_ADAPTER_SLOTS 16
#define CM_RESULT_CHUNK_DEFAULT  1024u

static const cm_protocol_adapter_vtable_t *s_builtin_slots[CM_BUILTIN_ADAPTER_SLOTS];
static int s_builtin_slot_count = 0;

static pthread_once_t s_builtin_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_registry_lock = PTHREAD_MUTEX_INITIALIZER;

/* 各 provider 提供的注册函数（仅当对应宏开启时链接） */
#ifdef CMODEL_HAVE_OPENAI_CHAT
extern void cm_openai_chat_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_OPENAI_RESPONSES
extern void cm_openai_responses_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_ANTHROPIC
extern void cm_anthropic_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_GEMINI
extern void cm_gemini_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_DASHSCOPE
extern void cm_dashscope_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_OLLAMA
extern void cm_ollama_adapter_register(void);
#endif

static void register_builtin_once(void) {
#ifdef CMODEL_HAVE_OPENAI_CHAT
    cm_openai_chat_adapter_register();
#endif
#ifdef CMODEL_HAVE_OPENAI_RESPONSES
    cm_openai_responses_adapter_register();
#endif
#ifdef CMODEL_HAVE_ANTHROPIC
    cm_anthropic_adapter_register();
#endif
#ifdef CMODEL_HAVE_GEMINI
    cm_gemini_adapter_register();
#endif
#ifdef CMODEL_HAVE_DASHSCOPE
    cm_dashscope_adapter_register();
#endif
#ifdef CMODEL_HAVE_OLLAMA
    cm_ollama_adapter_register();
#endif
}

void cm_adapter_init_builtin(void) {
    pthread_once(&s_builtin_once, register_builtin_once);
}

void cm_adapter_register(const cm_protocol_adapter_vtable_t *vtable) {
    if (vtable == NULL) return;
    pthread_mutex_lock(&s_registry_lock);
    for (int i = 0; i < s_builtin_slot_count; i++) {
        if (s_builtin_slots[i]->protocol == vtable->protocol) {
            s_builtin_slots[i] = vtable;
            pthread_mutex_unlock(&s_registry_lock);
            return;
        }
    }
    if (s_builtin_slot_count < CM_BUILTIN_ADAPTER_SLOTS) {
        s_builtin_slots[s_builtin_slot_count++] = vtable;
    }
    pthread_mutex_unlock(&s_registry_lock);
}

const cm_protocol_adapter_vtable_t *cm_adapter_lookup(cm_protocol_t protocol) {
    cm_adapter_init_builtin();
    pthread_mutex_lock(&s_registry_lock);
    const cm_protocol_adapter_vtable_t *found = NULL;
    for (int i = 0; i < s_builtin_slot_count; i++) {
        if (s_builtin_slots[i]->protocol == protocol) {
            found = s_builtin_slots[i];
            break;
        }
    }
    pthread_mutex_unlock(&s_registry_lock);
    return found;
}

static const cm_allocator_t *result_alloc(const cm_result_t *r) {
    return (r->allocator != NULL && r->allocator->malloc_fn != NULL &&
            r->allocator->realloc_fn != NULL && r->allocator->free_fn != NULL)
        ? r->allocator : cm_default_allocator();
}

cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len) {
    if (r == NULL || src == NULL || len == 0) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }
    const cm_allocator_t *a = result_alloc(r);
    size_t need = len + 1;

    cm_result_chunk_t *chunk = r->str_chunks;
    if (chunk == NULL || (chunk->cap - chunk->used) < need) {
        size_t cap = need > CM_RESULT_CHUNK_DEFAULT ? need : CM_RESULT_CHUNK_DEFAULT;
        chunk = a->malloc_fn(a->ctx, sizeof(cm_result_chunk_t) + cap);
        if (chunk == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
        chunk->used = 0;
        chunk->cap = cap;
        chunk->next = r->str_chunks;
        r->str_chunks = chunk;
    }

    char *dst = chunk->data + chunk->used;
    memcpy(dst, src, len);
    dst[len] = '\0';
    chunk->used += need;
    return (cm_str_view_t){ .data = dst, .len = len };
}

void cm_result_free(cm_result_t *r) {
    if (r == NULL) return;
    const cm_allocator_t *a = result_alloc(r);
    if (r->text_buf) a->free_fn(a->ctx, r->text_buf);
    if (r->tool_calls) a->free_fn(a->ctx, r->tool_calls);
    if (r->embeddings) a->free_fn(a->ctx, r->embeddings);
    if (r->rerank_results) a->free_fn(a->ctx, r->rerank_results);

    cm_result_chunk_t *c = r->str_chunks;
    while (c != NULL) {
        cm_result_chunk_t *next = c->next;
        a->free_fn(a->ctx, c);
        c = next;
    }
    memset(r, 0, sizeof(*r));
}
