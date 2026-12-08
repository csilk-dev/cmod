#define _POSIX_C_SOURCE 200809L
#include "cm_client.h"
#include "cm_orchestration_internal.h"
#include "cm_error.h"
#include "cm_allocator.h"
#include <math.h>
#include <stdlib.h>
#include <time.h>

int64_t cm_monotonic_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    timespec_get(&ts, TIME_UTC);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static uint64_t cm_thread_rand_u64(void) {
    static thread_local uint64_t state = 0;
    if (state == 0) {
        struct timespec ts = {0};
        timespec_get(&ts, TIME_UTC);
        uintptr_t addr = (uintptr_t)&state;
        state = ((uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)addr) | 1ULL;
    }
    uint64_t x = state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* ========================================================================
 * 重试策略编排（Core 层统一协调）
 *
 * 规则（RFC-0001 11.3）：
 *   - 请求尚未发送（DNS/TCP/TLS 失败）：可按预算重试
 *   - 收到明确 429 或临时 5xx：按 Retry-After 和预算退避重试
 *   - 请求已发送但响应未知（读超时、中途断连）：默认不重试
 *   - 流式已输出内容后：不自动从头重试
 *   - delay = min(base_delay × 2^attempt, max_delay) + jitter
 * ======================================================================== */

static const cm_retry_policy_t default_retry_policy = {
    .base_delay_ms = 500,
    .max_delay_ms = 30000,
    .max_attempts = 3,
    .total_budget_ms = 60000,
};

/* 判断 HTTP 状态码是否可重试 */
static bool cm_is_retryable_http(long http_status) {
    switch (http_status) {
        case 408: /* Request Timeout */
        case 429: /* Too Many Requests */
        case 500:
        case 502:
        case 503:
        case 504:
            return true;
        default:
            return false;
    }
}

/* 计算第 attempt 次重试的延迟（指数退避 + 抖动，毫秒） */
int64_t cm_retry_compute_delay_ms(int attempt, int64_t retry_after_ms,
                                  const cm_retry_policy_t *policy)
{
    cm_retry_policy_t eff = default_retry_policy;
    if (policy != NULL) {
        if (policy->base_delay_ms > 0) eff.base_delay_ms = policy->base_delay_ms;
        if (policy->max_delay_ms > 0) eff.max_delay_ms = policy->max_delay_ms;
        if (policy->max_attempts > 0) eff.max_attempts = policy->max_attempts;
        if (policy->total_budget_ms > 0) eff.total_budget_ms = policy->total_budget_ms;
    }

    int64_t exp = eff.base_delay_ms;
    for (int i = 0; i < attempt; i++) {
        if (exp > eff.max_delay_ms / 2) {
            exp = eff.max_delay_ms;
            break;
        }
        exp *= 2;
        if (exp >= eff.max_delay_ms) {
            exp = eff.max_delay_ms;
            break;
        }
    }

    /* 优先使用服务端 Retry-After */
    if (retry_after_ms > 0) {
        return retry_after_ms;
    }

    /* 抖动：[0, exp] 范围内随机（线程局部 PRNG，无数据竞争） */
    int64_t jitter = (int64_t)(cm_thread_rand_u64() % (uint64_t)(exp + 1));
    int64_t delay = exp + jitter;
    if (delay > eff.max_delay_ms) {
        delay = eff.max_delay_ms;
    }
    return delay;
}

/* 判断错误是否应触发自动重试（仅供 Core 调度层使用） */
bool cm_should_retry(cm_status_t code, long http_status, bool sent, bool streamed) {
    /* 流式已输出内容后，不重放 */
    if (streamed) return false;

    /* 请求尚未发送：网络/TLS 失败可重试 */
    if (!sent) {
        switch (code) {
            case CM_ERR_NETWORK:
            case CM_ERR_TLS:
            case CM_ERR_TIMEOUT: /* 连接阶段超时，视为未发送 */
                return true;
            default:
                return false;
        }
    }

    /* 已发送：仅明确 429 或临时 5xx 可重试 */
    if (cm_is_retryable_http(http_status)) {
        return true;
    }

    switch (code) {
        case CM_ERR_RATE_LIMIT:
        case CM_ERR_QUOTA:
            return true;
        default:
            return false;
    }
}

/* ========================================================================
 * 能力约束校验
 * ======================================================================== */

/* 检查请求所需的能力是否在模型的 supported 位图中 */
bool cm_capabilities_supported(const cm_capabilities_t *caps,
                               cm_capability_bits_t required)
{
    if (caps == NULL) return false;
    /* supported 必须是 known 的子集 */
    if ((caps->supported & ~caps->known) != 0) {
        return false; /* 配置不一致，保守拒绝 */
    }
    return (caps->supported & required) == required;
}
