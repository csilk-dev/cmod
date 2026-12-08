#ifndef CM_TYPES_H
#define CM_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 共享库符号可见性宏（保持 C11 / C++11 兼容）
 * ======================================================================== */

#ifndef CM_API
#  if defined(_WIN32) || defined(__CYGWIN__)
#    if defined(CMODEL_BUILDING_DLL)
#      define CM_API __declspec(dllexport)
#    elif defined(CMODEL_USING_DLL)
#      define CM_API __declspec(dllimport)
#    else
#      define CM_API
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define CM_API __attribute__((visibility("default")))
#  else
#    define CM_API
#  endif
#endif

/* ========================================================================
 * 基础字符串/字节视图（不拥有内存，不保证 NUL 结尾）
 * ======================================================================== */

typedef struct {
    const char *data;
    size_t len;
} cm_str_view_t;

typedef struct {
    const void *data;
    size_t len;
} cm_bytes_view_t;

/* 编译期安全字面量宏：拒绝 char* 指针，防止静默截断 */
#ifdef __cplusplus
#define CM_STR_LIT(s) (cm_str_view_t{ ("" s), sizeof("" s) - 1 })
#else
#define CM_STR_LIT(s) ((cm_str_view_t){ .data = ("" s), .len = sizeof("" s) - 1 })
#endif

/* 从 NUL 结尾 C 字符串构造视图（运行期） */
CM_API cm_str_view_t cm_str_from_cstr(const char *s);

/* 判断两个 cm_str_view_t 是否相等 */
CM_API bool cm_str_view_eq(cm_str_view_t a, cm_str_view_t b);

/* ========================================================================
 * 状态码
 * ======================================================================== */

typedef enum {
    CM_OK = 0,
    CM_ERR_INVALID_ARGUMENT,
    CM_ERR_NO_MEMORY,
    CM_ERR_UNSUPPORTED,
    CM_ERR_NETWORK,
    CM_ERR_TIMEOUT,
    CM_ERR_TLS,
    CM_ERR_AUTH,
    CM_ERR_RATE_LIMIT,
    CM_ERR_QUOTA,
    CM_ERR_HTTP,
    CM_ERR_PROTOCOL,
    CM_ERR_CANCELLED,
    CM_ERR_PROVIDER,
    CM_ERR_INTERNAL
} cm_status_t;

/* 将 cm_status_t 转为人类可读字符串（指向静态存储，无需释放） */
CM_API const char *cm_status_str(cm_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* CM_TYPES_H */
