/**
 * @file test_thread_safety.c
 * @brief Thread-safety test: one thread cancels a token while the main
 *        thread polls it. Run under TSan to detect data races.
 */

#define _GNU_SOURCE
#include "cmod/cm_cancel.h"
#include <stdio.h>
#include <assert.h>
#include <pthread.h>
#include <unistd.h>

static cm_cancel_token_t* g_token;

static void* canceller_thread(void* arg)
{
    (void)arg;
    usleep(1000); /* 1ms */
    cm_cancel_token_cancel(g_token);
    return NULL;
}

int main(void)
{
    g_token = cm_cancel_token_create();
    assert(g_token != NULL);
    assert(!cm_cancel_token_is_cancelled(g_token));

    pthread_t tid;
    int prc = pthread_create(&tid, NULL, canceller_thread, NULL);
    assert(prc == 0);
    (void)prc;

    /* Poll until cancelled (or timeout) */
    int cancelled = 0;
    for (int i = 0; i < 1000; ++i) {
        if (cm_cancel_token_is_cancelled(g_token)) {
            cancelled = 1;
            break;
        }
        usleep(100);
    }
    pthread_join(tid, NULL);
    assert(cancelled);

    cm_cancel_token_destroy(g_token);

    printf("test_thread_safety passed.\n");
    return 0;
}
