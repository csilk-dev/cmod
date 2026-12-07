#include "cm_adapter.h"
#include <string.h>
#include <stdlib.h>

/* 各内置适配器通过 CMake 传入的宏决定是否注册。
 * 宏由构建系统在编译本文件时定义（见 CMakeLists.txt 中
 * target_compile_definitions(cmodel_core PRIVATE ...)）。 */

#define CM_BUILTIN_ADAPTER_SLOTS 16

static const cm_protocol_adapter_vtable_t *s_builtin_slots[CM_BUILTIN_ADAPTER_SLOTS];
static int s_builtin_slot_count = 0;
static int s_registered = 0;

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
    if (s_registered) return;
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
}

void cm_adapter_register(const cm_protocol_adapter_vtable_t *vtable) {
    if (vtable == NULL) return;
    if (s_builtin_slot_count >= CM_BUILTIN_ADAPTER_SLOTS) {
        return; /* 超出容量（静态注册期不应发生） */
    }
    s_builtin_slots[s_builtin_slot_count++] = vtable;
}

const cm_protocol_adapter_vtable_t *cm_adapter_lookup(cm_protocol_t protocol) {
    if (!s_registered) {
        cm_adapter_init_builtin();
    }
    for (int i = 0; i < s_builtin_slot_count; i++) {
        if (s_builtin_slots[i]->protocol == protocol) {
            return s_builtin_slots[i];
        }
    }
    return NULL;
}

cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len) {
    if (r == NULL || src == NULL || len == 0) {
        return (cm_str_view_t){ .data = NULL, .len = 0 };
    }
    if (r->str_pool_len + len + 1 > r->str_pool_cap) {
        size_t cap = r->str_pool_cap ? r->str_pool_cap * 2 : 256;
        while (cap < r->str_pool_len + len + 1) cap *= 2;
        char *nb = realloc(r->str_pool, cap);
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
    free(r->text_buf);
    free(r->tool_calls);
    free(r->str_pool);
    r->text_buf = NULL;
    r->tool_calls = NULL;
    r->str_pool = NULL;
    r->tool_call_count = 0;
}
