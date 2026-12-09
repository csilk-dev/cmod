/**
 * @file cm_provider_common.h
 * @brief Shared helper utilities for protocol adapters: allocator bridging,
 *        string/URL builders, yyjson helpers, Base64, media data URIs,
 *        HTTP header lookup/scrubbing, and error/metadata population.
 */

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

/**
 * @brief Resolve a usable allocator, falling back to @c cm_default_allocator().
 *
 * Custom allocators are accepted only when @c malloc_fn, @c realloc_fn, and
 * @c free_fn are all non-NULL.
 *
 * @param a Candidate allocator pointer (may be NULL or partial).
 * @return Non-NULL pointer to a complete @c cm_allocator_t.
 */
const cm_allocator_t *cm_resolve_allocator(const cm_allocator_t *a);

/**
 * @brief Bridge a @c cm_allocator_t into a @c yyjson_alc structure.
 *
 * @param a Allocator to wrap (resolved via @c cm_resolve_allocator()).
 * @return Value-initialized @c yyjson_alc whose @c ctx points to the resolved allocator.
 */
yyjson_alc cm_yyjson_alc_from(const cm_allocator_t *a);

/**
 * @brief Duplicate @p n bytes into a newly allocated, NUL-terminated buffer.
 *
 * @param a Allocator to use (NULL selects default).
 * @param s Source byte pointer (may be NULL when @p n == 0).
 * @param n Number of bytes to copy.
 * @return Heap-allocated NUL-terminated string owned by caller, or NULL on OOM.
 */
char *cm_str_dup_n(const cm_allocator_t *a, const char *s, size_t n);

/**
 * @brief Concatenate two length-delimited byte slices into a NUL-terminated string.
 *
 * @param a  Allocator to use (NULL selects default).
 * @param s1 First byte slice (may be NULL when @p l1 == 0).
 * @param l1 Byte length of @p s1.
 * @param s2 Second byte slice (may be NULL when @p l2 == 0).
 * @param l2 Byte length of @p s2.
 * @return Heap-allocated string owned by caller, or NULL on OOM.
 */
char *cm_str_cat_n(const cm_allocator_t *a,
                   const char *s1, size_t l1,
                   const char *s2, size_t l2);

/**
 * @brief Append @p add_len bytes to a dynamically reallocated buffer.
 *
 * @param a       Allocator used to @c realloc_fn @p *buf.
 * @param buf     In/out pointer to heap buffer (may initially be NULL).
 * @param len     In/out current byte length excluding NUL terminator.
 * @param add     Bytes to append (no-op if NULL or @p add_len == 0).
 * @param add_len Number of bytes to append.
 * @return True on success, false on allocation failure (@p *buf left intact).
 */
bool cm_str_append_n(const cm_allocator_t *a, char **buf, size_t *len,
                     const char *add, size_t add_len);

/**
 * @brief Join a base URL view and a relative path, normalizing the separator slash.
 *
 * Trailing slashes on @p base are stripped before joining with @p path.
 *
 * @param a    Allocator to use for the returned string.
 * @param base Base URL view.
 * @param path Endpoint path (with or without leading '/').
 * @return Newly allocated NUL-terminated URL owned by caller, or NULL on OOM.
 */
char *cm_url_join(const cm_allocator_t *a, cm_str_view_t base, const char *path);

/**
 * @brief Add a length-delimited string view property to a mutable yyjson object.
 *
 * Does not assume @p v.data is NUL-terminated; copies @p v.len bytes.
 *
 * @param doc Target mutable JSON document.
 * @param obj Target mutable JSON object.
 * @param key Property name (NUL-terminated string literal).
 * @param v   String view value (no-op returning true when @c v.data is NULL).
 * @return True on success, false on allocation failure.
 */
bool cm_yy_add_view(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                    const char *key, cm_str_view_t v);

/**
 * @brief Append a length-delimited string view to a mutable yyjson array.
 *
 * @param doc Target mutable JSON document.
 * @param arr Target mutable JSON array.
 * @param v   String view value (no-op returning true when @c v.data is NULL).
 * @return True on success, false on allocation failure.
 */
bool cm_yy_arr_add_view(yyjson_mut_doc *doc, yyjson_mut_val *arr, cm_str_view_t v);

/**
 * @brief Parse a length-delimited JSON string view using @p alc.
 *
 * @param v   JSON text view (not required to be NUL-terminated).
 * @param alc yyjson allocator to use for parsing.
 * @return Parsed @c yyjson_doc owned by caller (free via @c yyjson_doc_free()),
 *         or NULL if empty or invalid JSON.
 */
yyjson_doc *cm_yy_read_view(cm_str_view_t v, const yyjson_alc *alc);

/**
 * @brief Parse @p options_json and merge keys under @p ns_key into @p target.
 *
 * Existing keys in @p target are preserved so provider options never overwrite
 * explicitly encoded core request fields.
 *
 * @param doc          Mutable document owning @p target.
 * @param target       Mutable JSON object to augment.
 * @param options_json JSON string containing namespaced provider option objects.
 * @param ns_key       Namespace key to extract (e.g., "openai", "openai_responses").
 * @param alc          yyjson allocator used for temporary parsing.
 */
void cm_yy_merge_provider_options(yyjson_mut_doc *doc,
                                  yyjson_mut_val *target,
                                  cm_str_view_t options_json,
                                  const char *ns_key,
                                  const yyjson_alc *alc);

/**
 * @brief Base64-encode binary data into a NUL-terminated heap string.
 *
 * @param a       Allocator used for the output buffer.
 * @param data    Input binary buffer.
 * @param len     Input byte length.
 * @param out_len Optional output receiving encoded byte length (excluding NUL).
 * @return Heap-allocated Base64 string owned by caller, or NULL on OOM.
 */
char *cm_base64_encode(const cm_allocator_t *a, const void *data, size_t len, size_t *out_len);

/**
 * @brief Scrub sensitive authorization headers and free all memory in @p req.
 *
 * Zeroes sensitive header values via @c cm_secure_zero before freeing.
 * Requires every entry in @c req->headers to be heap-allocated via @c req->allocator.
 *
 * @param req HTTP request to release (safe to pass NULL).
 */
void cm_http_request_free_common(cm_http_request_t *req);

/**
 * @brief Find a response header value case-insensitively.
 *
 * @param http    HTTP response containing borrowed header lines.
 * @param name    Header name without trailing colon (case-insensitive).
 * @param out_len Optional output receiving trimmed value byte length.
 * @return Borrowed pointer inside @c http->headers skipping leading OWS, or NULL.
 */
const char *cm_http_find_header(const cm_http_response_t *http,
                                const char *name, size_t *out_len);

/**
 * @brief Populate common @c cm_error_t fields from an HTTP error response.
 *
 * Sets status, HTTP code, up to 4096 bytes of @c raw_error_json, provider code,
 * message, and request ID (falling back to @c x-request-id / @c request-id headers).
 *
 * @param error             Target error struct (no-op if NULL).
 * @param http              Optional HTTP response supplying status, body, and headers.
 * @param code              Mapped @c cm_status_t error code.
 * @param provider_code     Optional provider-specific error code string.
 * @param provider_code_len Byte length of @p provider_code.
 * @param message           Optional human-readable error message.
 * @param message_len       Byte length of @p message.
 * @param req_id_override   Optional request ID extracted from response JSON.
 * @param req_id_len        Byte length of @p req_id_override.
 */
void cm_populate_error_common(cm_error_t *error,
                              const cm_http_response_t *http,
                              cm_status_t code,
                              const char *provider_code, size_t provider_code_len,
                              const char *message, size_t message_len,
                              const char *req_id_override, size_t req_id_len);

/**
 * @brief Map @c cm_role_t to its lowercase wire role string.
 *
 * @param role Internal message role enum.
 * @return Static literal role name ("system", "developer", "user", "assistant", or "tool").
 */
const char *cm_role_name(cm_role_t role);

/**
 * @brief Parse a base64-encoded `data:[<mime>];base64,<payload>` URI (zero-copy).
 *
 * Rejects non-data URIs, non-base64 data URIs, and empty payloads.
 *
 * @param uri      Candidate URI view.
 * @param out_mime Optional output receiving the MIME slice (empty if omitted in URI).
 * @param out_b64  Optional output receiving the non-empty base64 payload slice.
 * @return true if @p uri is a valid base64 data URI, false otherwise.
 */
bool cm_parse_base64_data_uri(cm_str_view_t uri,
                              cm_str_view_t *out_mime,
                              cm_str_view_t *out_b64);

/**
 * @brief Validate, overflow-check, allocate, and zero an embedding matrix (@p count * @p dim).
 *
 * @param a     Allocator (falls back to default if incomplete/NULL).
 * @param count Number of embedding vectors (must be > 0).
 * @param dim   Vector dimensionality (must be > 0).
 * @param error Optional error sink populated with CM_ERR_PROTOCOL or CM_ERR_NO_MEMORY.
 * @return Newly allocated zeroed matrix, or NULL on validation failure or OOM.
 */
double *cm_alloc_embedding_matrix(const cm_allocator_t *a,
                                  size_t count, size_t dim,
                                  cm_error_t *error);

/**
 * @brief Copy a JSON array of numbers into a contiguous @c double buffer.
 *
 * Rejects arrays of mismatched length or any non-numeric element.
 *
 * @param arr Parsed yyjson array value.
 * @param dst Destination buffer of length @p dim.
 * @param dim Expected vector dimension.
 * @return True if @p arr is an array of size @p dim containing only numbers.
 */
bool cm_yy_copy_f64_row(yyjson_val *arr, double *dst, size_t dim);

/**
 * @brief Concatenate all @c CM_PART_TEXT and @c CM_PART_JSON parts of a message.
 *
 * @param a       Allocator used for the output buffer.
 * @param m       Message whose text/JSON parts are concatenated.
 * @param out_len Optional output receiving byte length (excluding NUL).
 * @return Heap-allocated NUL-terminated string owned by caller, or NULL on OOM.
 */
char *cm_msg_concat_text(const cm_allocator_t *a, const cm_message_t *m, size_t *out_len);

/**
 * @brief Encode binary media bytes as a `data:<mime>;base64,<data>` URI.
 *
 * Uses @p fallback_mime (or @c "image/png" if empty) when @c md->mime_type is unset.
 *
 * @param a             Allocator used for the output string.
 * @param md            Media data part containing bytes and optional MIME type.
 * @param fallback_mime Fallback MIME type view when @c md->mime_type is empty.
 * @param out_len       Optional output receiving URI byte length (excluding NUL).
 * @return Heap-allocated data URI owned by caller, or NULL on invalid input or OOM.
 */
char *cm_build_media_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md,
                              cm_str_view_t fallback_mime,
                              size_t *out_len);

/**
 * @brief Encode an image data part as a Base64 @c data: URI defaulting to @c image/png.
 *
 * @param a       Allocator used for the output string.
 * @param md      Image media data part.
 * @param out_len Optional output receiving URI byte length (excluding NUL).
 * @return Heap-allocated data URI owned by caller, or NULL on invalid input or OOM.
 */
char *cm_build_image_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md, size_t *out_len);

/**
 * @brief Infer OpenAI @c input_audio.format ("mp3" or "wav") from an audio MIME type.
 *
 * @param mime Audio MIME type view (e.g., "audio/mp3", "audio/mpeg", "audio/wav").
 * @return Static literal "mp3" if @p mime contains "mp3"/"mpeg", otherwise "wav".
 */
const char *cm_audio_format_from_mime(cm_str_view_t mime);

/**
 * @brief Parse @p response_format_json and extract a mutable JSON Schema subtree.
 *
 * Supports @c {"type":"json_object"} (sets @p *out_is_json_mode=true, returns NULL),
 * @c {"type":"json_schema","json_schema":{"schema":{...}}}, and bare JSON Schema
 * objects containing @c properties, @c $schema, or @c "type":"object".
 *
 * @param response_format_json Serialized response format specification.
 * @param dst_doc              Mutable destination document for the copied schema.
 * @param alc                  yyjson allocator used for temporary parsing.
 * @param out_is_json_mode     Optional output set to true when JSON output is requested.
 * @return Mutable schema value owned by @p dst_doc, or NULL if absent or json_object mode.
 */
yyjson_mut_val *cm_extract_json_schema(cm_str_view_t response_format_json,
                                       yyjson_mut_doc *dst_doc,
                                       const yyjson_alc *alc,
                                       bool *out_is_json_mode);

/**
 * @brief Extract whitelisted top-level fields from @p root into compact metadata JSON.
 *
 * Serializes non-null matching fields and stores the resulting JSON in @p out's
 * stable string chunk pool.
 *
 * @param out       Target result whose string pool will hold the metadata JSON.
 * @param root      Parsed provider response root object.
 * @param keys      Array of whitelisted top-level property names.
 * @param key_count Number of entries in @p keys.
 * @param alc       yyjson allocator for building and serializing the metadata document.
 * @return View pointing inside @p out's pool, or empty view if no keys matched.
 */
/**
 * @brief Return a default filename matching a document MIME type (for file uploads).
 *
 * @param mime IANA media type view (empty defaults to @c "document.pdf").
 * @return Static literal filename string.
 */
const char *cm_default_filename_for_mime(cm_str_view_t mime);

/**
 * @brief Resolve the tool/function name for a @c CM_ROLE_TOOL message by matching @p tool_call_id
 *        against preceding @c CM_ROLE_ASSISTANT tool calls.
 *
 * @param req          Chat request containing conversation history.
 * @param before_idx   Index of the current @c CM_ROLE_TOOL message.
 * @param tool_call_id Correlating tool call ID to match.
 * @return Non-owning view of the matched tool name, or empty view if not found.
 */
cm_str_view_t cm_resolve_tool_name(const cm_chat_request_t *req,
                                   size_t before_idx,
                                   cm_str_view_t tool_call_id);

/**
 * @brief Extract optional @c json_schema.name and @c json_schema.strict metadata
 *        from @p response_format_json.
 */
void cm_extract_response_format_meta(cm_str_view_t response_format_json,
                                     const yyjson_alc *alc,
                                     char *out_name, size_t name_cap,
                                     bool *out_has_strict, bool *out_strict);

cm_str_view_t cm_result_build_metadata_json(cm_result_t *out,
                                            yyjson_val *root,
                                            const char *const *keys,
                                            size_t key_count,
                                            const yyjson_alc *alc);

#ifdef __cplusplus
}
#endif

#endif /* CM_PROVIDER_COMMON_INTERNAL_H */
