#include "cm_adapter.h"
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <threads.h>

/* 各内置适配器通过 CMake 传入的宏决定是否注册。
 * 宏由构建系统在编译本文件时定义（见 CMakeLists.txt 中
 * target_compile_definitions(cmodel_core PRIVATE ...)）。 */

#define CM_BUILTIN_ADAPTER_SLOTS 16

static const cm_protocol_adapter_vtable_t *s_builtin_slots[CM_BUILTIN_ADAPTER_SLOTS];
static int s_builtin_slot_count = 0;
static int s_registered = 0;

/* 注册表保护锁：cm_adapter_lookup 会惰性 init，多线程首并发请求
 * 不得竞争全局状态 */
static pthread_mutex_t s_registry_lock = PTHREAD_MUTEX_INITIALIZER;

/* 各 provider 提供的注册函数（仅当对应宏开启时链接） */
#ifdef CMODEL_HAVE_OPENAI_CHAT
extern void cm_openai_chat_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_ANTHROPIC
extern void cm_anthropic_adapter_register(void);
#endif
#ifdef CMODEL_HAVE_GEMINI
extern void cm_gemini_adapter_register(void);
#endif

void cm_adapter_init_builtin(void) {
    pthread_mutex_lock(&s_registry_lock);
    if (s_registered) {
        pthread_mutex_unlock(&s_registry_lock);
        return;
    }
    s_builtin_slot_count = 0;

#ifdef CMODEL_HAVE_OPENAI_CHAT
    cm_openai_chat_adapter_register();
#endif
#ifdef CMODEL_HAVE_ANTHROPIC
    cm_anthropic_adapter_register();
#endif
#ifdef CMODEL_HAVE_GEMINI
    cm_gemini_adapter_register();
#endif

    s_registered = 1;
    pthread_mutex_unlock(&s_registry_lock);
}

void cm_adapter_register(const cm_protocol_adapter_vtable_t *vtable) {
    if (vtable == NULL) return;
    pthread_mutex_lock(&s_registry_lock);
    if (s_builtin_slot_count < CM_BUILTIN_ADAPTER_SLOTS) {
        s_builtin_slots[s_builtin_slot_count++] = vtable;
    }
    /* 超出容量：丢弃（静态注册期不应发生） */
    pthread_mutex_unlock(&s_registry_lock);
}

const cm_protocol_adapter_vtable_t *cm_adapter_lookup(cm_protocol_t protocol) {
    pthread_mutex_lock(&s_registry_lock);
    if (!s_registered) {
        /* 先解锁再 init（init 内部自己加锁，避免死锁） */
        pthread_mutex_unlock(&s_registry_lock);
        cm_adapter_init_builtin();
        pthread_mutex_lock(&s_registry_lock);
    }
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

cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len) {
    if (r == NULL || src == NULL || len == 0) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }
    const cm_allocator_t *a = (r->allocator != NULL)
        ? r->allocator : cm_default_allocator();
    if (r->str_pool_len + len + 1 > r->str_pool_cap) {
        size_t cap = r->str_pool_cap ? r->str_pool_cap * 2 : 256;
        while (cap < r->str_pool_len + len + 1) cap *= 2;
        char *nb = a->realloc_fn(a->ctx, r->str_pool, cap);
        if (nb == NULL) return (cm_str_view_t){ .data = NULL, .len = 0 };
        r->str_pool = nb;
        r->str_pool_cap = cap;
    }
    char *dst = r->str_pool + r->str_pool_len;
    memcpy(dst, src, len);
    dst[len] = '\0';
    r->str_pool_len += len + 1;
    return (cm_str_view_t){ .data = dst, .len = len };
}

void cm_result_free(cm_result_t *r) {
    if (r == NULL) return;
    const cm_allocator_t *a = (r->allocator != NULL)
        ? r->allocator : cm_default_allocator();
    a->free_fn(a->ctx, r->text_buf);
    a->free_fn(a->ctx, r->tool_calls);
    a->free_fn(a->ctx, r->str_pool);
    r->text_buf = NULL;
    r->tool_calls = NULL;
    r->str_pool = NULL;
    r->tool_call_count = 0;
}
