#ifndef CM_PROVIDER_COMMON_INTERNAL_H
#define CM_PROVIDER_COMMON_INTERNAL_H

#include "cm_adapter.h"
#include "cm_error.h"
#include <yyjson.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 解析有效分配器（malloc/realloc/free 齐全时才采用自定义分配器） */
const cm_allocator_t *cm_resolve_allocator(const cm_allocator_t *a);

/* 桥接 cm_allocator_t 到 yyjson_alc */
yyjson_alc cm_yyjson_alc_from(const cm_allocator_t *a);

/* 分配并拷贝长度为 n 的字符串（保证 NUL 结尾） */
char *cm_str_dup_n(const cm_allocator_t *a, const char *s, size_t n);

/* 拼接两段带长度字节序列（保证 NUL 结尾） */
char *cm_str_cat_n(const cm_allocator_t *a,
                   const char *s1, size_t l1,
                   const char *s2, size_t l2);

/* 追加字符串到动态缓冲（用指定分配器 realloc） */
bool cm_str_append_n(const cm_allocator_t *a, char **buf, size_t *len,
                     const char *add, size_t add_len);

/* 安全拼接 base_url 与 path（去重斜杠） */
char *cm_url_join(const cm_allocator_t *a, cm_str_view_t base, const char *path);

/* 长度安全地向 yyjson 对象写入 cm_str_view_t（不假设 NUL 结尾） */
bool cm_yy_add_view(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                    const char *key, cm_str_view_t v);

/* 长度安全地向 yyjson 数组添加 cm_str_view_t */
bool cm_yy_arr_add_view(yyjson_mut_doc *doc, yyjson_mut_val *arr, cm_str_view_t v);

/* 长度安全解析 JSON 视图（使用给定 yyjson_alc） */
yyjson_doc *cm_yy_read_view(cm_str_view_t v, const yyjson_alc *alc);

/* 将 JSON 对象字符串解析并合并进 target（支持命名空间键 ns_key） */
void cm_yy_merge_provider_options(yyjson_mut_doc *doc,
                                  yyjson_mut_val *target,
                                  cm_str_view_t options_json,
                                  const char *ns_key,
                                  const yyjson_alc *alc);

/* 将二进制字节编码为 Base64（使用指定分配器分配，NUL 结尾） */
char *cm_base64_encode(const cm_allocator_t *a, const void *data, size_t len, size_t *out_len);

/* 擦除敏感 HTTP Header 并释放 cm_http_request_t */
void cm_http_request_free_common(cm_http_request_t *req);

/* 从 HTTP 响应头中大小写不敏感查找指定 Header 值（返回内部指针，无则 NULL） */
const char *cm_http_find_header(const cm_http_response_t *http,
                                const char *name, size_t *out_len);

/* 通用错误提取辅助：填充 http_status / request_id / raw_error_json / message / provider_code */
void cm_populate_error_common(cm_error_t *error,
                              const cm_http_response_t *http,
                              cm_status_t code,
                              const char *provider_code, size_t provider_code_len,
                              const char *message, size_t message_len,
                              const char *req_id_override, size_t req_id_len);

/* 将 cm_role_t 映射为标准角色名 */
const char *cm_role_name(cm_role_t role);

/* 从 yyjson 数字数组拷贝到连续 double* 行 */
bool cm_yy_copy_f64_row(yyjson_val *arr, double *dst, size_t dim);

/* 拼接消息中所有 CM_PART_TEXT 块（使用指定分配器分配，NUL 结尾） */
char *cm_msg_concat_text(const cm_allocator_t *a, const cm_message_t *m, size_t *out_len);

/* 构造 data:<mime>;base64,<data> URI 字符串（fallback_mime 为空时使用 image/png） */
char *cm_build_media_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md,
                              cm_str_view_t fallback_mime,
                              size_t *out_len);

/* 构造图片 data URI（委托给 cm_build_media_data_uri） */
char *cm_build_image_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md, size_t *out_len);

/* 从音频 MIME 映射 OpenAI input_audio.format（"mp3" 或 "wav"） */
const char *cm_audio_format_from_mime(cm_str_view_t mime);

/* 解析 response_format_json 提取 JSON Schema（若仅 json_object 模式则置 *out_is_json_mode=true 并返回 NULL） */
yyjson_mut_val *cm_extract_json_schema(cm_str_view_t response_format_json,
                                       yyjson_mut_doc *dst_doc,
                                       const yyjson_alc *alc,
                                       bool *out_is_json_mode);

/* 从响应根对象中提取指定白名单字段序列化为紧凑 JSON 并存入 cm_result_t 字符串池 */
cm_str_view_t cm_result_build_metadata_json(cm_result_t *out,
                                            yyjson_val *root,
                                            const char *const *keys,
                                            size_t key_count,
                                            const yyjson_alc *alc);

#ifdef __cplusplus
}
#endif

#endif /* CM_PROVIDER_COMMON_INTERNAL_H */
