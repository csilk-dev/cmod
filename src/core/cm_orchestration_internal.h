#ifndef CM_ORCHESTRATION_INTERNAL_H
#define CM_ORCHESTRATION_INTERNAL_H

#include "cm_types.h"
#include "cm_client.h"
#include "cm_error.h"

typedef struct {
    int64_t base_delay_ms;
    int64_t max_delay_ms;
    int max_attempts;
    int64_t total_budget_ms;
} cm_retry_policy_t;

/* 单调时钟（毫秒） */
int64_t cm_monotonic_ms(void);

/* 重试策略：计算延迟、判断是否应重试、能力校验 */
int64_t cm_retry_compute_delay_ms(int attempt, int64_t retry_after_ms,
                                  const cm_retry_policy_t *policy);
bool cm_should_retry(cm_status_t code, long http_status, bool sent, bool streamed);
bool cm_capabilities_supported(const cm_capabilities_t *caps,
                               cm_capability_bits_t required);

#endif /* CM_ORCHESTRATION_INTERNAL_H */
