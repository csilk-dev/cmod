#include "cm_sse_parser.h"
#include "cm_error.h"
#include <string.h>
#include <limits.h>
#include <stdlib.h>

#define CM_SSE_DEFAULT_EVENT_MAX  (64u * 1024u)
#define CM_SSE_DEFAULT_BUFFER_MAX  (4u * 1024u * 1024u)

struct cm_sse_parser {
    cm_sse_parser_config_t config;

    /* 待处理字节缓冲（保留未形成完整行的尾部） */
    char *buf;
    size_t buf_read;
    size_t buf_len;
    size_t buf_cap;

    /* 当前事件累积字段 */
    char *ev_field;   size_t ev_len;
    char *data_field; size_t data_len;
    char *id_field;   size_t id_len;
    int   retry_val;  bool has_retry;

    const cm_allocator_t *allocator;
};

void cm_sse_parser_config_init(cm_sse_parser_config_t *config) {
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    config->struct_size = (uint32_t)sizeof(cm_sse_parser_config_t);
    config->max_event_bytes = 0;
    config->max_buffer_bytes = 0;
    config->allocator = NULL;
}

static bool sse_grow_buf(cm_sse_parser_t *p, size_t add_len) {
    if (p->buf_read > 0) {
        size_t kept = p->buf_len - p->buf_read;
        if (kept > 0) memmove(p->buf, p->buf + p->buf_read, kept);
        p->buf_len = kept;
        p->buf_read = 0;
    }
    size_t needed = p->buf_len + add_len;
    if (needed <= p->buf_cap) return true;
    size_t cap = p->buf_cap ? p->buf_cap : 256;
    while (cap < needed) cap *= 2;
    if (p->config.max_buffer_bytes > 0 && cap > p->config.max_buffer_bytes) {
        cap = p->config.max_buffer_bytes;
        if (cap < needed) return false;
    }
    char *nb = p->allocator->realloc_fn(p->allocator->ctx, p->buf, cap);
    if (nb == NULL) return false;
    p->buf = nb;
    p->buf_cap = cap;
    return true;
}

static cm_sse_parser_t *sse_new_storage(const cm_sse_parser_config_t *config,
                                        cm_error_t *error) {
    const cm_allocator_t *alloc =
        (config && config->allocator != NULL &&
         config->allocator->malloc_fn != NULL &&
         config->allocator->realloc_fn != NULL &&
         config->allocator->free_fn != NULL)
            ? config->allocator : cm_default_allocator();

    cm_sse_parser_t *p = alloc->malloc_fn(alloc->ctx, sizeof(cm_sse_parser_t));
    if (p == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_NO_MEMORY;
            cm_error_set_message(error, "failed to allocate sse parser");
        }
        return NULL;
    }
    memset(p, 0, sizeof(*p));
    p->config = config ? *config : (cm_sse_parser_config_t){0};
    p->allocator = alloc;

    if (p->config.max_event_bytes == 0) p->config.max_event_bytes = CM_SSE_DEFAULT_EVENT_MAX;
    if (p->config.max_buffer_bytes == 0) p->config.max_buffer_bytes = CM_SSE_DEFAULT_BUFFER_MAX;
    return p;
}

cm_sse_parser_t *cm_sse_parser_create(const cm_sse_parser_config_t *config,
                                      cm_error_t *error) {
    /* error 由调用方 cm_error_init() 初始化；库内不再 re-init */
    cm_sse_parser_t *p = sse_new_storage(config, error);
    if (p == NULL) return NULL;
    if (error != NULL) error->code = CM_OK;
    return p;
}

void cm_sse_parser_destroy(cm_sse_parser_t *parser) {
    if (parser == NULL) return;
    const cm_allocator_t *a = parser->allocator;
    if (a && a->free_fn) {
        if (parser->buf) a->free_fn(a->ctx, parser->buf);
        if (parser->ev_field) a->free_fn(a->ctx, parser->ev_field);
        if (parser->data_field) a->free_fn(a->ctx, parser->data_field);
        if (parser->id_field) a->free_fn(a->ctx, parser->id_field);
        a->free_fn(a->ctx, parser);
    }
}

/* 确保字段缓冲可容纳 total 字节（返回起始指针） */
static char *sse_field_grow(cm_sse_parser_t *p, char **field, size_t total) {
    char *f = p->allocator->realloc_fn(p->allocator->ctx, *field, total + 1);
    if (f == NULL) return NULL;
    *field = f;
    return f;
}

/* 处理一条非空、非注释行（field:value），累积到当前事件字段 */
static bool sse_process_field(cm_sse_parser_t *p, const char *line, size_t len) {
    const char *colon = memchr(line, ':', len);
    const char *value;
    size_t value_len;
    const char *field;
    size_t field_len;

    if (colon != NULL) {
        field = line;
        field_len = (size_t)(colon - line);
        value = colon + 1;
        value_len = len - field_len - 1;
        if (value_len > 0 && value[0] == ' ') { /* 去除 value 开头单个空格 */
            value++;
            value_len--;
        }
    } else {
        field = line;
        field_len = len;
        value = "";
        value_len = 0;
    }

    if (field_len == 4 && memcmp(field, "data", 4) == 0) {
        size_t sep = (p->data_len > 0) ? 1 : 0; /* 多行 data 用 '\n' 拼接 */
        size_t total = p->data_len + sep + value_len;
        if (p->config.max_event_bytes > 0 && total > p->config.max_event_bytes) {
            return false; /* 单事件 data 超限 */
        }
        char *f = sse_field_grow(p, &p->data_field, total);
        if (f == NULL) return false;
        if (sep) f[p->data_len] = '\n';
        if (value_len > 0) memcpy(f + p->data_len + sep, value, value_len);
        f[total] = '\0';
        p->data_len = total;
    } else if (field_len == 5 && memcmp(field, "event", 5) == 0) {
        char *f = sse_field_grow(p, &p->ev_field, value_len);
        if (f == NULL) return false;
        if (value_len > 0) memcpy(f, value, value_len);
        f[value_len] = '\0';
        p->ev_len = value_len;
    } else if (field_len == 2 && memcmp(field, "id", 2) == 0) {
        char *f = sse_field_grow(p, &p->id_field, value_len);
        if (f == NULL) return false;
        if (value_len > 0) memcpy(f, value, value_len);
        f[value_len] = '\0';
        p->id_len = value_len;
    } else if (field_len == 5 && memcmp(field, "retry", 5) == 0) {
        int v = 0;
        bool overflow = false;
        for (size_t i = 0; i < value_len; i++) {
            if (value[i] < '0' || value[i] > '9') break;
            if (v > (INT_MAX - 9) / 10) { overflow = true; break; }
            v = v * 10 + (value[i] - '0');
        }
        p->retry_val = overflow ? 0 : v; /* 溢出视为无效（0ms） */
        p->has_retry = !overflow;
    }
    /* 未知字段忽略 */
    return true;
}

/* 派发当前累积事件，随后重置 data/event/retry（保留 id） */
static cm_status_t sse_dispatch(cm_sse_parser_t *p,
                                cm_sse_callback_fn callback, void *userdata) {
    if (p->data_len == 0 && p->ev_len == 0) {
        return CM_OK; /* 无内容，不派发 */
    }

    cm_sse_event_t evt = {0};
    evt.data  = (p->data_len > 0) ? p->data_field  : NULL;
    evt.event = (p->ev_len > 0)   ? p->ev_field    : NULL;
    evt.id    = (p->id_len > 0)   ? p->id_field    : NULL;
    evt.retry = p->retry_val;
    evt.has_retry = p->has_retry;

    cm_status_t rc = CM_OK;
    if (callback != NULL) {
        rc = callback(&evt, userdata);
    }

    /* 无论成功与否都重置字段（保留 last-event-id） */
    if (p->ev_field) p->allocator->free_fn(p->allocator->ctx, p->ev_field);
    p->ev_field = NULL; p->ev_len = 0;
    if (p->data_field) p->allocator->free_fn(p->allocator->ctx, p->data_field);
    p->data_field = NULL; p->data_len = 0;
    p->retry_val = 0; p->has_retry = false;
    return rc;
}

/* 在 buf 中查找下一行：返回 line 长度（不含尾）与行尾长度。
 * 若 at_eof 为 false 且 '\r' 位于缓冲末尾，等待下一字节以防止拆分 "\r\n" 产生伪空行。 */
static bool sse_scan_line(const char *buf, size_t buf_len, bool at_eof,
                          size_t *line_len, size_t *term_len) {
    for (size_t i = 0; i < buf_len; i++) {
        if (buf[i] == '\n') {
            *line_len = i; *term_len = 1; return true;
        }
        if (buf[i] == '\r') {
            if (i + 1 < buf_len) {
                *line_len = i;
                *term_len = (buf[i + 1] == '\n') ? 2 : 1;
                return true;
            }
            if (!at_eof) return false;
            *line_len = i; *term_len = 1; return true;
        }
    }
    return false;
}

/* 处理一条非空、非注释行（field:value），累积到当前事件字段。
 * 返回 false 表示事件超限或 OOM，调用方统一按 CM_ERR_PROTOCOL 处理 */
static bool sse_consume_line(cm_sse_parser_t *p, const char *line, size_t line_len) {
    char line_storage[512];
    char *copy = line_storage;
    bool on_stack = true;
    if (line_len > sizeof(line_storage) - 1) {
        copy = p->allocator->malloc_fn(p->allocator->ctx, line_len + 1);
        if (copy == NULL) return false; /* OOM */
        on_stack = false;
    }
    memcpy(copy, line, line_len);
    copy[line_len] = '\0';

    bool ok = true;
    if (copy[0] == ':') {
        /* 注释 / heartbeat，忽略 */
    } else {
        ok = sse_process_field(p, copy, line_len);
    }
    if (!on_stack) {
        p->allocator->free_fn(p->allocator->ctx, copy);
    }
    return ok;
}

cm_status_t cm_sse_parser_feed(cm_sse_parser_t *parser,
                               const void *data, size_t len,
                               cm_sse_callback_fn callback, void *userdata) {
    if (parser == NULL) return CM_ERR_INVALID_ARGUMENT;
    if (data == NULL && len > 0) return CM_ERR_INVALID_ARGUMENT;

    if (len > 0) {
        if (!sse_grow_buf(parser, len)) {
            return CM_ERR_NO_MEMORY;
        }
        memcpy(parser->buf + parser->buf_len, data, len);
        parser->buf_len += len;
    }

    /* 逐行消费；每遇到空行（事件边界）即派发。
     * 用持久化 buf_read 代替每行 memmove（摊销 O(n)，避免跨包重复扫描） */
    while (parser->buf_read < parser->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (!sse_scan_line(parser->buf + parser->buf_read,
                           parser->buf_len - parser->buf_read, false,
                           &line_len, &term_len)) {
            break; /* 尾部不完整行，等待更多数据 */
        }

        if (line_len == 0) {
            /* 空行：事件边界，派发当前事件 */
            cm_status_t rc = sse_dispatch(parser, callback, userdata);
            parser->buf_read += line_len + term_len;
            if (rc != CM_OK) return rc;
        } else {
            bool ok = sse_consume_line(parser, parser->buf + parser->buf_read, line_len);
            parser->buf_read += line_len + term_len;
            if (!ok) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL; /* 事件超限 */
            }
        }

        if (parser->buf_read >= parser->buf_len / 2) {
            size_t kept = parser->buf_len - parser->buf_read;
            if (kept > 0) memmove(parser->buf, parser->buf + parser->buf_read, kept);
            parser->buf_len = kept;
            parser->buf_read = 0;
        }
    }

    return CM_OK;
}

cm_status_t cm_sse_parser_flush(cm_sse_parser_t *parser,
                                cm_sse_callback_fn callback, void *userdata) {
    if (parser == NULL) return CM_ERR_INVALID_ARGUMENT;
    /* 先消费剩余未终止的行（EOF 时最后一条行无换行也算完整），
     * 再将空余事件作为最终事件边界派发 */
    while (parser->buf_read < parser->buf_len) {
        size_t line_len = 0, term_len = 0;
        if (sse_scan_line(parser->buf + parser->buf_read,
                          parser->buf_len - parser->buf_read, true,
                          &line_len, &term_len)) {
            if (line_len == 0) {
                cm_status_t drc = sse_dispatch(parser, callback, userdata);
                parser->buf_read += line_len + term_len;
                if (drc != CM_OK) return drc;
                continue;
            }
            bool ok = sse_consume_line(parser, parser->buf + parser->buf_read, line_len);
            parser->buf_read += line_len + term_len;
            if (!ok) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL;
            }
        } else {
            /* 最后一行（无行尾）：视为完整行 */
            line_len = parser->buf_len - parser->buf_read;
            if (line_len > 0 && !sse_consume_line(parser, parser->buf + parser->buf_read, line_len)) {
                parser->buf_read = 0;
                parser->buf_len = 0;
                return CM_ERR_PROTOCOL;
            }
            parser->buf_read = parser->buf_len;
            break;
        }
    }
    parser->buf_read = 0;
    parser->buf_len = 0;
    return sse_dispatch(parser, callback, userdata);
}
