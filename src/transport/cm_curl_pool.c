#define _POSIX_C_SOURCE 200809L
/*
 * 线程安全的 curl easy handle 池（配合带锁 CURLSH 共享 DNS 与 SSL session）。
 * 每个并发请求从池中独占借出一个 handle，归还前执行 curl_easy_reset()，
 * 杜绝多线程并发操作同一 handle，同时避免每次请求重新 TLS 握手。
 */
#include "cm_curl_pool.h"
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

struct cm_curl_pool {
    const cm_allocator_t *allocator;
    size_t max_idle;
    CURLSH *share;
    pthread_mutex_t share_locks[CURL_LOCK_DATA_LAST];
    CURL **idle;          /* 空闲 handle 数组 */
    size_t idle_count;
    size_t idle_cap;
    pthread_mutex_t lock;
};

/* 进程级 curl 全局引用计数：curl_global_init/cleanup 是模块级 API，
 * 多客户端并存时不能在第一个客户端销毁时 cleanup */
static int s_curl_global_refs = 0;
static pthread_mutex_t s_curl_global_lock = PTHREAD_MUTEX_INITIALIZER;

static void cm_curl_pool_ref_acquire(void) {
    pthread_mutex_lock(&s_curl_global_lock);
    if (s_curl_global_refs == 0) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    s_curl_global_refs++;
    pthread_mutex_unlock(&s_curl_global_lock);
}

static void cm_curl_pool_ref_release(void) {
    pthread_mutex_lock(&s_curl_global_lock);
    if (s_curl_global_refs > 0) {
        s_curl_global_refs--;
        if (s_curl_global_refs == 0) {
            curl_global_cleanup();
        }
    }
    pthread_mutex_unlock(&s_curl_global_lock);
}

static void curl_share_lock_cb(CURL *handle, curl_lock_data data,
                               curl_lock_access access, void *userptr) {
    (void)handle;
    (void)access;
    cm_curl_pool_t *p = (cm_curl_pool_t *)userptr;
    if (p != NULL && data >= 0 && data < CURL_LOCK_DATA_LAST) {
        pthread_mutex_lock(&p->share_locks[data]);
    }
}

static void curl_share_unlock_cb(CURL *handle, curl_lock_data data,
                                 void *userptr) {
    (void)handle;
    cm_curl_pool_t *p = (cm_curl_pool_t *)userptr;
    if (p != NULL && data >= 0 && data < CURL_LOCK_DATA_LAST) {
        pthread_mutex_unlock(&p->share_locks[data]);
    }
}

const cm_allocator_t *cm_curl_pool_allocator(cm_curl_pool_t *pool) {
    return pool != NULL ? pool->allocator : NULL;
}

CURLSH *cm_curl_pool_share(cm_curl_pool_t *pool) {
    return pool != NULL ? pool->share : NULL;
}

cm_curl_pool_t *cm_curl_pool_create(const cm_allocator_t *allocator,
                                    size_t max_idle,
                                    cm_error_t *error)
{
    const cm_allocator_t *a =
        (allocator != NULL && allocator->malloc_fn != NULL &&
         allocator->realloc_fn != NULL && allocator->free_fn != NULL)
            ? allocator : cm_default_allocator();

    cm_curl_pool_t *p = a->malloc_fn(a->ctx, sizeof(*p));
    if (p == NULL) {
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    memset(p, 0, sizeof(*p));
    p->allocator = a;
    p->max_idle = max_idle ? max_idle : 16;
    p->idle_cap = p->max_idle;
    p->idle = a->malloc_fn(a->ctx, sizeof(CURL *) * p->idle_cap);
    if (p->idle == NULL) {
        a->free_fn(a->ctx, p);
        if (error != NULL) error->code = CM_ERR_NO_MEMORY;
        return NULL;
    }
    pthread_mutex_init(&p->lock, NULL);
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) {
        pthread_mutex_init(&p->share_locks[i], NULL);
    }

    cm_curl_pool_ref_acquire();

    p->share = curl_share_init();
    if (p->share != NULL) {
        curl_share_setopt(p->share, CURLSHOPT_USERDATA, p);
        curl_share_setopt(p->share, CURLSHOPT_LOCKFUNC, curl_share_lock_cb);
        curl_share_setopt(p->share, CURLSHOPT_UNLOCKFUNC, curl_share_unlock_cb);
        curl_share_setopt(p->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(p->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }
    return p;
}

CURL *cm_curl_pool_borrow(cm_curl_pool_t *pool, cm_error_t *error) {
    if (pool == NULL) {
        if (error != NULL) {
            error->code = CM_ERR_INVALID_ARGUMENT;
            cm_error_set_message(error, "pool is NULL");
        }
        return NULL;
    }

    pthread_mutex_lock(&pool->lock);
    CURL *h = NULL;
    if (pool->idle_count > 0) {
        h = pool->idle[--pool->idle_count];
    }
    pthread_mutex_unlock(&pool->lock);

    if (h == NULL) {
        h = curl_easy_init();
        if (h != NULL && pool->share != NULL) {
            curl_easy_setopt(h, CURLOPT_SHARE, pool->share);
        }
    } else if (pool->share != NULL) {
        /* curl_easy_reset() 会清空 CURLOPT_SHARE，归还后重新借出须重新挂载 */
        curl_easy_setopt(h, CURLOPT_SHARE, pool->share);
    }
    if (h == NULL && error != NULL) {
        error->code = CM_ERR_NO_MEMORY;
        cm_error_set_message(error, "curl_easy_init failed");
    }
    return h;
}

void cm_curl_pool_return(cm_curl_pool_t *pool, CURL *handle) {
    if (pool == NULL || handle == NULL) return;

    curl_easy_reset(handle); /* 清空上一请求的所有 option，连接仍可复用 */

    pthread_mutex_lock(&pool->lock);
    if (pool->idle_count < pool->max_idle) {
        pool->idle[pool->idle_count++] = handle;
        pthread_mutex_unlock(&pool->lock);
    } else {
        pthread_mutex_unlock(&pool->lock);
        curl_easy_cleanup(handle);
    }
}

void cm_curl_pool_destroy(cm_curl_pool_t *pool) {
    if (pool == NULL) return;
    const cm_allocator_t *a = pool->allocator;

    pthread_mutex_lock(&pool->lock);
    for (size_t i = 0; i < pool->idle_count; i++) {
        curl_easy_cleanup(pool->idle[i]);
    }
    pool->idle_count = 0;
    pthread_mutex_unlock(&pool->lock);
    pthread_mutex_destroy(&pool->lock);

    if (pool->share != NULL) curl_share_cleanup(pool->share);
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) {
        pthread_mutex_destroy(&pool->share_locks[i]);
    }
    a->free_fn(a->ctx, pool->idle);
    a->free_fn(a->ctx, pool);

    cm_curl_pool_ref_release();
}
