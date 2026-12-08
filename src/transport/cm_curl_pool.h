#ifndef CM_CURL_POOL_INTERNAL_H
#define CM_CURL_POOL_INTERNAL_H

#include "cm_allocator.h"
#include "cm_error.h"
#include <stddef.h>
#include <curl/curl.h>

typedef struct cm_curl_pool cm_curl_pool_t;

/* 创建连接池（内部持有带线程锁的 CURLSH 用于共享 DNS/SSL session） */
cm_curl_pool_t *cm_curl_pool_create(const cm_allocator_t *allocator,
                                    size_t max_idle,
                                    cm_error_t *error);

/* 借出一个 easy handle（独占使用，禁止多线程并发操作同一 handle） */
CURL *cm_curl_pool_borrow(cm_curl_pool_t *pool, cm_error_t *error);

/* 归还 handle：curl_easy_reset 后入池；池满则直接销毁 */
void cm_curl_pool_return(cm_curl_pool_t *pool, CURL *handle);

void cm_curl_pool_destroy(cm_curl_pool_t *pool);

/* 池所用分配器与共享句柄（供 transport / multi 引擎复用） */
const cm_allocator_t *cm_curl_pool_allocator(cm_curl_pool_t *pool);
CURLSH *cm_curl_pool_share(cm_curl_pool_t *pool);

#endif
