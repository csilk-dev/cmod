#include "cm_adapter.h"
#include <string.h>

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
