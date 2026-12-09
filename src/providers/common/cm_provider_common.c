/**
 * @file cm_provider_common.c
 * @brief Shared protocol adapter utilities: allocator bridging, string/URL
 *        helpers, yyjson helpers, Base64 encoding, header scrubbing, and
 *        error/metadata builders.
 */

#include "cm_provider_common.h"
#include "cm_error_internal.h"
#include "cm_transport.h"
#include "cm_credential.h"
#include <string.h>
#include <ctype.h>
#include <stdint.h>

/** @brief Return @p a if all three allocator callbacks are present, else the default allocator. */
const cm_allocator_t *cm_resolve_allocator(const cm_allocator_t *a) {
    return (a != NULL && a->malloc_fn != NULL &&
            a->realloc_fn != NULL && a->free_fn != NULL)
        ? a : cm_default_allocator();
}

/**
 * @brief yyjson @c malloc callback forwarding to @c cm_allocator_t.
 *
 * Clamps 0-byte requests to 1 byte so custom allocators that return NULL on
 * zero size do not trigger spurious OOM failures in yyjson.
 *
 * @param ctx  Pointer to a resolved @c cm_allocator_t.
 * @param size Requested allocation size in bytes.
 * @return Allocated pointer or NULL on OOM.
 */
static void *yy_alc_malloc(void *ctx, size_t size) {
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    return a->malloc_fn(a->ctx, size ? size : 1);
}

/**
 * @brief yyjson @c realloc callback forwarding to @c cm_allocator_t.
 *
 * @param ctx      Pointer to a resolved @c cm_allocator_t.
 * @param ptr      Existing allocation pointer (may be NULL).
 * @param old_size Previous allocation size (unused by @c cm_realloc_fn).
 * @param size     New requested size in bytes.
 * @return Reallocated pointer or NULL on OOM.
 */
static void *yy_alc_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)old_size;
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    return a->realloc_fn(a->ctx, ptr, size ? size : 1);
}

/**
 * @brief yyjson @c free callback forwarding to @c cm_allocator_t.
 *
 * @param ctx Pointer to a resolved @c cm_allocator_t.
 * @param ptr Allocation pointer to release (safe to pass NULL).
 */
static void yy_alc_free(void *ctx, void *ptr) {
    const cm_allocator_t *a = (const cm_allocator_t *)ctx;
    if (ptr != NULL) a->free_fn(a->ctx, ptr);
}

/** @brief Construct a @c yyjson_alc backed by @p a (or the default allocator). */
yyjson_alc cm_yyjson_alc_from(const cm_allocator_t *a) {
    const cm_allocator_t *al = cm_resolve_allocator(a);
    return (yyjson_alc){
        .malloc = yy_alc_malloc,
        .realloc = yy_alc_realloc,
        .free = yy_alc_free,
        .ctx = (void *)al,
    };
}

/** @brief Allocate and copy @p n bytes from @p s into a NUL-terminated buffer. */
char *cm_str_dup_n(const cm_allocator_t *a, const char *s, size_t n) {
    const cm_allocator_t *al = cm_resolve_allocator(a);
    char *out = al->malloc_fn(al->ctx, n + 1);
    if (out == NULL) return NULL;
    if (n > 0 && s != NULL) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

/** @brief Concatenate two length-delimited byte slices into a NUL-terminated buffer. */
char *cm_str_cat_n(const cm_allocator_t *a,
                   const char *s1, size_t l1,
                   const char *s2, size_t l2) {
    const cm_allocator_t *al = cm_resolve_allocator(a);
    char *out = al->malloc_fn(al->ctx, l1 + l2 + 1);
    if (out == NULL) return NULL;
    if (l1 > 0 && s1 != NULL) memcpy(out, s1, l1);
    if (l2 > 0 && s2 != NULL) memcpy(out + l1, s2, l2);
    out[l1 + l2] = '\0';
    return out;
}

/** @brief Append @p add_len bytes to a heap buffer via @c realloc_fn. */
bool cm_str_append_n(const cm_allocator_t *a, char **buf, size_t *len,
                     const char *add, size_t add_len) {
    if (add == NULL || add_len == 0) return true;
    const cm_allocator_t *al = cm_resolve_allocator(a);
    size_t cur = *len;
    char *nb = al->realloc_fn(al->ctx, *buf, cur + add_len + 1);
    if (nb == NULL) return false;
    memcpy(nb + cur, add, add_len);
    nb[cur + add_len] = '\0';
    *buf = nb;
    *len = cur + add_len;
    return true;
}

/** @brief Join @p base URL and @p path while deduplicating boundary slashes. */
char *cm_url_join(const cm_allocator_t *a, cm_str_view_t base, const char *path) {
    size_t blen = base.data ? base.len : 0;
    while (blen > 0 && base.data[blen - 1] == '/') {
        blen--;
    }
    size_t plen = path ? strlen(path) : 0;
    if (plen > 0 && path[0] == '/') {
        return cm_str_cat_n(a, base.data, blen, path, plen);
    }
    if (plen == 0) {
        return cm_str_dup_n(a, base.data ? base.data : "", blen);
    }
    const cm_allocator_t *al = cm_resolve_allocator(a);
    char *out = al->malloc_fn(al->ctx, blen + 1 + plen + 1);
    if (out == NULL) return NULL;
    if (blen > 0) memcpy(out, base.data, blen);
    out[blen] = '/';
    memcpy(out + blen + 1, path, plen);
    out[blen + 1 + plen] = '\0';
    return out;
}

/** @brief Add a non-NUL-terminated string view property to a mutable JSON object. */
bool cm_yy_add_view(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                    const char *key, cm_str_view_t v) {
    if (v.data == NULL) return true;
    yyjson_mut_val *val = yyjson_mut_strncpy(doc, v.data, v.len);
    if (val == NULL) return false;
    return yyjson_mut_obj_add(obj, yyjson_mut_str(doc, key), val);
}

/** @brief Append a non-NUL-terminated string view element to a mutable JSON array. */
bool cm_yy_arr_add_view(yyjson_mut_doc *doc, yyjson_mut_val *arr, cm_str_view_t v) {
    if (v.data == NULL) return true;
    yyjson_mut_val *val = yyjson_mut_strncpy(doc, v.data, v.len);
    if (val == NULL) return false;
    return yyjson_mut_arr_add_val(arr, val);
}

/** @brief Parse a length-bounded JSON view using the supplied @c yyjson_alc. */
yyjson_doc *cm_yy_read_view(cm_str_view_t v, const yyjson_alc *alc) {
    if (v.data == NULL || v.len == 0) return NULL;
    return yyjson_read_opts((char *)(uintptr_t)v.data, v.len, 0, alc, NULL);
}

/**
 * @brief Copy key/value pairs from @p src into @p dst without overwriting existing keys.
 *
 * @param doc Mutable document owning @p dst.
 * @param dst Destination mutable JSON object.
 * @param src Source immutable JSON object.
 */
static void merge_obj_keys(yyjson_mut_doc *doc, yyjson_mut_val *dst, yyjson_val *src, int depth) {
    if (!yyjson_is_obj(src)) return;
    yyjson_obj_iter it;
    yyjson_val *k;
    if (!yyjson_obj_iter_init(src, &it)) return;
    while ((k = yyjson_obj_iter_next(&it)) != NULL) {
        yyjson_val *v = yyjson_obj_iter_get_val(k);
        const char *kstr = yyjson_get_str(k);
        size_t klen = yyjson_get_len(k);
        if (kstr == NULL || klen == 0) continue;
        yyjson_mut_val *existing = yyjson_mut_obj_getn(dst, kstr, klen);
        if (existing != NULL) {
            if (yyjson_mut_is_obj(existing) && yyjson_is_obj(v) && depth < 8) {
                merge_obj_keys(doc, existing, v, depth + 1);
            }
            continue; /* Never overwrite explicitly encoded core leaf fields. */
        }
        yyjson_mut_val *kcopy = yyjson_mut_strncpy(doc, kstr, klen);
        yyjson_mut_val *vcopy = yyjson_val_mut_copy(doc, v);
        if (kcopy && vcopy) {
            yyjson_mut_obj_add(dst, kcopy, vcopy);
        }
    }
}

/** @brief Parse @p options_json and merge keys under @p ns_key into @p target without overwriting. */
void cm_yy_merge_provider_options(yyjson_mut_doc *doc,
                                  yyjson_mut_val *target,
                                  cm_str_view_t options_json,
                                  const char *ns_key,
                                  const yyjson_alc *alc) {
    if (doc == NULL || target == NULL || options_json.data == NULL || options_json.len == 0) {
        return;
    }
    yyjson_doc *odoc = cm_yy_read_view(options_json, alc);
    if (odoc == NULL) return;
    yyjson_val *root = yyjson_doc_get_root(odoc);
    if (yyjson_is_obj(root)) {
        if (ns_key != NULL) {
            yyjson_val *ns = yyjson_obj_get(root, ns_key);
            if (ns != NULL && yyjson_is_obj(ns)) {
                merge_obj_keys(doc, target, ns, 0);
            }
        }
    }
    yyjson_doc_free(odoc);
}

/** @brief Encode @p len bytes of binary @p data into a standard Base64 string. */
char *cm_base64_encode(const cm_allocator_t *a, const void *data, size_t len, size_t *out_len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const cm_allocator_t *al = cm_resolve_allocator(a);
    size_t enc_len = ((len + 2) / 3) * 4;
    char *out = al->malloc_fn(al->ctx, enc_len + 1);
    if (out == NULL) return NULL;
    const uint8_t *in = (const uint8_t *)data;
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b0 = in[i];
        uint32_t b1 = (i + 1 < len) ? in[i + 1] : 0;
        uint32_t b2 = (i + 2 < len) ? in[i + 2] : 0;
        uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = (i + 1 < len) ? tbl[(triple >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < len) ? tbl[triple & 0x3F] : '=';
    }
    out[j] = '\0';
    if (out_len != NULL) *out_len = j;
    return out;
}

/**
 * @brief Check whether a serialized HTTP header line carries a secret credential.
 *
 * @param h NUL-terminated "Name: Value" header line.
 * @return True if @p h starts with @c authorization:, @c x-api-key:, or @c x-goog-api-key:.
 */
static bool is_sensitive_header(const char *h) {
    if (h == NULL) return false;
    static const char *const prefixes[] = {
        "authorization:", "x-api-key:", "x-goog-api-key:"
    };
    for (size_t p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
        size_t plen = strlen(prefixes[p]);
        bool match = true;
        for (size_t i = 0; i < plen; i++) {
            if (h[i] == '\0' || tolower((unsigned char)h[i]) != prefixes[p][i]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

/** @brief Scrub auth headers via @c cm_secure_zero and release all memory in @p req. */
void cm_http_request_free_common(cm_http_request_t *req) {
    if (req == NULL) return;
    const cm_allocator_t *a = cm_resolve_allocator(req->allocator);
    if (req->url) {
        a->free_fn(a->ctx, req->url);
        req->url = NULL;
    }
    if (req->body) {
        a->free_fn(a->ctx, req->body);
        req->body = NULL;
    }
    if (req->headers) {
        /* Contract: every entry in req->headers freed here must be heap-allocated
         * via req->allocator (never a static string literal) so scrubbing and free
         * are uniform across all headers. */
        for (size_t i = 0; i < req->header_count; i++) {
            if (req->headers[i] != NULL) {
                if (is_sensitive_header(req->headers[i])) {
                    size_t hlen = strlen(req->headers[i]);
                    cm_secure_zero(req->headers[i], hlen);
                }
                a->free_fn(a->ctx, req->headers[i]);
            }
        }
        a->free_fn(a->ctx, req->headers);
        req->headers = NULL;
    }
    req->header_count = 0;
    req->body_len = 0;
}

/** @brief Case-insensitively find a header value in @p http->headers. */
const char *cm_http_find_header(const cm_http_response_t *http,
                                const char *name, size_t *out_len) {
    if (http == NULL || http->headers == NULL || name == NULL) return NULL;
    size_t nlen = strlen(name);
    for (size_t i = 0; i < http->header_count; i++) {
        const char *line = http->headers[i];
        if (line == NULL) continue;
        const char *colon = strchr(line, ':');
        if (colon == NULL || (size_t)(colon - line) != nlen) continue;
        bool match = true;
        for (size_t j = 0; j < nlen; j++) {
            if (tolower((unsigned char)line[j]) != tolower((unsigned char)name[j])) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        const char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (out_len) *out_len = strlen(v);
        return v;
    }
    return NULL;
}

/** @brief Populate standard error fields on @p error from an HTTP error response. */
void cm_populate_error_common(cm_error_t *error,
                              const cm_http_response_t *http,
                              cm_status_t code,
                              const char *provider_code, size_t provider_code_len,
                              const char *message, size_t message_len,
                              const char *req_id_override, size_t req_id_len) {
    if (error == NULL) return;
    error->code = code;
    if (http != NULL) {
        error->http_status = http->http_status;
        if (http->body != NULL && http->body_len > 0) {
            size_t cap = http->body_len > 4096 ? 4096 : http->body_len;
            cm_error_set_raw_json_n(error, http->body, cap);
        }
    }
    if (provider_code != NULL && provider_code_len > 0) {
        cm_error_set_provider_code_n(error, provider_code, provider_code_len);
    }
    if (message != NULL && message_len > 0) {
        cm_error_set_message_n(error, message, message_len);
    }
    if (req_id_override != NULL && req_id_len > 0) {
        cm_error_set_request_id_n(error, req_id_override, req_id_len);
    } else if (http != NULL) {
        size_t rid_len = 0;
        const char *rid = cm_http_find_header(http, "x-request-id", &rid_len);
        if (rid == NULL) rid = cm_http_find_header(http, "request-id", &rid_len);
        if (rid != NULL && rid_len > 0) {
            cm_error_set_request_id_n(error, rid, rid_len);
        }
    }
}

/** @brief Map @c cm_role_t to its lowercase wire role name. */
const char *cm_role_name(cm_role_t role) {
    switch (role) {
        case CM_ROLE_SYSTEM: return "system";
        case CM_ROLE_DEVELOPER: return "developer";
        case CM_ROLE_USER: return "user";
        case CM_ROLE_ASSISTANT: return "assistant";
        case CM_ROLE_TOOL: return "tool";
    }
    return "user";
}

bool cm_parse_base64_data_uri(cm_str_view_t uri,
                              cm_str_view_t *out_mime,
                              cm_str_view_t *out_b64) {
    if (out_mime != NULL) *out_mime = (cm_str_view_t){0};
    if (out_b64 != NULL) *out_b64 = (cm_str_view_t){0};
    if (uri.data == NULL || uri.len < 13) return false;
    if ((uri.data[0] != 'd' && uri.data[0] != 'D') ||
        (uri.data[1] != 'a' && uri.data[1] != 'A') ||
        (uri.data[2] != 't' && uri.data[2] != 'T') ||
        (uri.data[3] != 'a' && uri.data[3] != 'A') ||
        uri.data[4] != ':') {
        return false;
    }
    static const char marker[] = ";base64,";
    const size_t marker_len = sizeof(marker) - 1;
    for (size_t i = 5; i + marker_len < uri.len; i++) {
        if (uri.data[i] != ';') continue;
        bool match = true;
        for (size_t j = 0; j < marker_len; j++) {
            if (tolower((unsigned char)uri.data[i + j]) != marker[j]) {
                match = false;
                break;
            }
        }
        if (match) {
            size_t b64_off = i + marker_len;
            size_t b64_len = uri.len - b64_off;
            if (b64_len == 0) return false;
            if (out_mime != NULL) {
                size_t mlen = 0;
                while (5 + mlen < i && uri.data[5 + mlen] != ';') mlen++;
                *out_mime = (mlen > 0)
                    ? (cm_str_view_t){ .data = uri.data + 5, .len = mlen }
                    : (cm_str_view_t){0};
            }
            if (out_b64 != NULL) {
                *out_b64 = (cm_str_view_t){ .data = uri.data + b64_off, .len = b64_len };
            }
            return true;
        }
    }
    return false;
}

double *cm_alloc_embedding_matrix(const cm_allocator_t *a,
                                  size_t count, size_t dim,
                                  cm_error_t *error) {
    if (count == 0 || dim == 0) {
        if (error != NULL) {
            error->code = CM_ERR_PROTOCOL;
            cm_error_set_message(error, "empty embedding response or zero dimension");
        }
        return NULL;
    }
    if (count > SIZE_MAX / dim || count * dim > SIZE_MAX / sizeof(double)) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "embedding matrix size overflow");
        }
        return NULL;
    }
    const cm_allocator_t *al = cm_resolve_allocator(a);
    size_t total = sizeof(double) * count * dim;
    double *mat = al->malloc_fn(al->ctx, total);
    if (mat == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(mat, 0, total);
    return mat;
}

/** @brief Copy a JSON numeric array into a contiguous @c double row. */
bool cm_yy_copy_f64_row(yyjson_val *arr, double *dst, size_t dim) {
    if (!arr || !yyjson_is_arr(arr) || yyjson_arr_size(arr) != dim || !dst) {
        return false;
    }
    for (size_t i = 0; i < dim; i++) {
        yyjson_val *v = yyjson_arr_get(arr, i);
        if (!yyjson_is_num(v)) return false;
        dst[i] = yyjson_get_num(v);
    }
    return true;
}

/** @brief Concatenate all @c CM_PART_TEXT and @c CM_PART_JSON parts of @p m in two passes. */
char *cm_msg_concat_text(const cm_allocator_t *a, const cm_message_t *m, size_t *out_len) {
    const cm_allocator_t *al = cm_resolve_allocator(a);
    size_t total = 0;
    if (m != NULL && m->parts != NULL) {
        for (size_t i = 0; i < m->part_count; i++) {
            cm_part_type_t tp = m->parts[i].type;
            if ((tp == CM_PART_TEXT || tp == CM_PART_JSON) &&
                m->parts[i].as.text.data != NULL) {
                total += m->parts[i].as.text.len;
            }
        }
    }
    char *buf = al->malloc_fn(al->ctx, total + 1);
    if (buf == NULL) return NULL;
    size_t off = 0;
    if (m != NULL && m->parts != NULL) {
        for (size_t i = 0; i < m->part_count; i++) {
            cm_part_type_t tp = m->parts[i].type;
            if ((tp == CM_PART_TEXT || tp == CM_PART_JSON) &&
                m->parts[i].as.text.data != NULL && m->parts[i].as.text.len > 0) {
                memcpy(buf + off, m->parts[i].as.text.data, m->parts[i].as.text.len);
                off += m->parts[i].as.text.len;
            }
        }
    }
    buf[off] = '\0';
    if (out_len != NULL) *out_len = off;
    return buf;
}

/** @brief Encode binary media bytes as a Base64 `data:<mime>;base64,<data>` URI. */
char *cm_build_media_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md,
                              cm_str_view_t fallback_mime,
                              size_t *out_len) {
    if (md == NULL || md->bytes.data == NULL) return NULL;
    const cm_allocator_t *al = cm_resolve_allocator(a);
    size_t b64_len = 0;
    char *b64 = cm_base64_encode(al, md->bytes.data, md->bytes.len, &b64_len);
    if (b64 == NULL) return NULL;
    cm_str_view_t mime = (md->mime_type.data != NULL && md->mime_type.len > 0)
        ? md->mime_type
        : ((fallback_mime.data != NULL && fallback_mime.len > 0)
               ? fallback_mime : CM_STR_LIT("image/png"));
    size_t uri_len = 5 + mime.len + 8 + b64_len;
    char *uri = al->malloc_fn(al->ctx, uri_len + 1);
    if (uri == NULL) {
        al->free_fn(al->ctx, b64);
        return NULL;
    }
    memcpy(uri, "data:", 5);
    memcpy(uri + 5, mime.data, mime.len);
    memcpy(uri + 5 + mime.len, ";base64,", 8);
    memcpy(uri + 5 + mime.len + 8, b64, b64_len);
    uri[uri_len] = '\0';
    al->free_fn(al->ctx, b64);
    if (out_len != NULL) *out_len = uri_len;
    return uri;
}

/** @brief Convenience wrapper building an image @c data: URI with @c image/png fallback. */
char *cm_build_image_data_uri(const cm_allocator_t *a,
                              const cm_media_data_part_t *md, size_t *out_len) {
    return cm_build_media_data_uri(a, md, CM_STR_LIT("image/png"), out_len);
}

/** @brief Map an audio MIME type to OpenAI @c input_audio.format ("mp3" or "wav"). */
const char *cm_audio_format_from_mime(cm_str_view_t mime) {
    if (mime.data != NULL && mime.len > 0) {
        for (size_t i = 0; i + 3 <= mime.len; i++) {
            if (memcmp(mime.data + i, "mp3", 3) == 0) return "mp3";
            if (i + 4 <= mime.len && memcmp(mime.data + i, "mpeg", 4) == 0) return "mp3";
        }
    }
    return "wav";
}

/** @brief Parse @p response_format_json and extract a mutable JSON Schema subtree. */
yyjson_mut_val *cm_extract_json_schema(cm_str_view_t response_format_json,
                                       yyjson_mut_doc *dst_doc,
                                       const yyjson_alc *alc,
                                       bool *out_is_json_mode) {
    if (out_is_json_mode != NULL) *out_is_json_mode = false;
    if (response_format_json.data == NULL || response_format_json.len == 0 || dst_doc == NULL) {
        return NULL;
    }
    yyjson_doc *doc = cm_yy_read_view(response_format_json, alc);
    if (doc == NULL) return NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_mut_val *schema = NULL;
    if (yyjson_is_obj(root)) {
        const char *tp = yyjson_get_str(yyjson_obj_get(root, "type"));
        if (tp != NULL && strcmp(tp, "json_object") == 0) {
            if (out_is_json_mode != NULL) *out_is_json_mode = true;
        } else if (tp != NULL && strcmp(tp, "json_schema") == 0) {
            if (out_is_json_mode != NULL) *out_is_json_mode = true;
            yyjson_val *js = yyjson_obj_get(root, "json_schema");
            yyjson_val *sc = js && yyjson_is_obj(js) ? yyjson_obj_get(js, "schema") : NULL;
            if (sc != NULL && yyjson_is_obj(sc)) {
                schema = yyjson_val_mut_copy(dst_doc, sc);
            }
        } else if (yyjson_obj_get(root, "properties") != NULL ||
                   yyjson_obj_get(root, "$schema") != NULL ||
                   (tp != NULL && strcmp(tp, "object") == 0)) {
            if (out_is_json_mode != NULL) *out_is_json_mode = true;
            schema = yyjson_val_mut_copy(dst_doc, root);
        }
    }
    yyjson_doc_free(doc);
    return schema;
}

const char *cm_default_filename_for_mime(cm_str_view_t mime) {
    if (mime.data == NULL || mime.len == 0) return "document.pdf";
    if (cm_str_view_eq(mime, CM_STR_LIT("application/pdf"))) return "document.pdf";
    if (cm_str_view_eq(mime, CM_STR_LIT("text/plain"))) return "document.txt";
    if (cm_str_view_eq(mime, CM_STR_LIT("text/csv"))) return "document.csv";
    if (cm_str_view_eq(mime, CM_STR_LIT("application/json"))) return "document.json";
    if (cm_str_view_eq(mime, CM_STR_LIT("text/markdown"))) return "document.md";
    if (cm_str_view_eq(mime, CM_STR_LIT("text/html"))) return "document.html";
    return "file.bin";
}

cm_str_view_t cm_resolve_tool_name(const cm_chat_request_t *req,
                                   size_t before_idx,
                                   cm_str_view_t tool_call_id) {
    if (req == NULL || req->messages == NULL ||
        tool_call_id.data == NULL || tool_call_id.len == 0) {
        return (cm_str_view_t){0};
    }
    size_t limit = before_idx < req->message_count ? before_idx : req->message_count;
    for (size_t i = limit; i > 0; i--) {
        const cm_message_t *m = &req->messages[i - 1];
        if (m->role != CM_ROLE_ASSISTANT || m->tool_calls == NULL) continue;
        for (size_t k = 0; k < m->tool_call_count; k++) {
            const cm_tool_call_t *tc = &m->tool_calls[k];
            if (cm_str_view_eq(tc->id, tool_call_id) &&
                tc->name.data != NULL && tc->name.len > 0) {
                return tc->name;
            }
        }
    }
    return (cm_str_view_t){0};
}

void cm_extract_response_format_meta(cm_str_view_t response_format_json,
                                     const yyjson_alc *alc,
                                     char *out_name, size_t name_cap,
                                     bool *out_has_strict, bool *out_strict) {
    if (out_name != NULL && name_cap > 0) out_name[0] = '\0';
    if (out_has_strict != NULL) *out_has_strict = false;
    if (out_strict != NULL) *out_strict = false;
    if (response_format_json.data == NULL || response_format_json.len == 0) return;

    yyjson_doc *doc = cm_yy_read_view(response_format_json, alc);
    if (doc == NULL) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        const char *tp = yyjson_get_str(yyjson_obj_get(root, "type"));
        if (tp != NULL && strcmp(tp, "json_schema") == 0) {
            yyjson_val *js = yyjson_obj_get(root, "json_schema");
            if (js != NULL && yyjson_is_obj(js)) {
                yyjson_val *nm = yyjson_obj_get(js, "name");
                if (out_name != NULL && name_cap > 0 && nm != NULL && yyjson_is_str(nm)) {
                    const char *s = yyjson_get_str(nm);
                    size_t slen = yyjson_get_len(nm);
                    if (s != NULL && slen > 0) {
                        size_t n = slen < name_cap - 1 ? slen : name_cap - 1;
                        memcpy(out_name, s, n);
                        out_name[n] = '\0';
                    }
                }
                yyjson_val *st = yyjson_obj_get(js, "strict");
                if (st != NULL && yyjson_is_bool(st)) {
                    if (out_has_strict != NULL) *out_has_strict = true;
                    if (out_strict != NULL) *out_strict = yyjson_get_bool(st);
                }
            }
        }
    }
    yyjson_doc_free(doc);
}

/** @brief Serialize whitelisted response fields from @p root into @p out's string pool. */
cm_str_view_t cm_result_build_metadata_json(cm_result_t *out,
                                            yyjson_val *root,
                                            const char *const *keys,
                                            size_t key_count,
                                            const yyjson_alc *alc) {
    if (out == NULL || root == NULL || !yyjson_is_obj(root) ||
        keys == NULL || key_count == 0 || alc == NULL) {
        return (cm_str_view_t){0};
    }
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(alc);
    if (mdoc == NULL) return (cm_str_view_t){0};
    yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);

    size_t added = 0;
    for (size_t i = 0; i < key_count; i++) {
        if (keys[i] == NULL) continue;
        yyjson_val *v = yyjson_obj_get(root, keys[i]);
        if (v != NULL && !yyjson_is_null(v)) {
            yyjson_mut_val *vc = yyjson_val_mut_copy(mdoc, v);
            if (vc != NULL && yyjson_mut_obj_add(mroot, yyjson_mut_str(mdoc, keys[i]), vc)) {
                added++;
            }
        }
    }
    cm_str_view_t view = {0};
    if (added > 0) {
        size_t jlen = 0;
        char *j = yyjson_mut_write_opts(mdoc, 0, alc, &jlen, NULL);
        if (j != NULL) {
            view = cm_result_store_str(out, j, jlen);
            const cm_allocator_t *a = cm_resolve_allocator(out->allocator);
            a->free_fn(a->ctx, j);
        }
    }
    yyjson_mut_doc_free(mdoc);
    return view;
}
