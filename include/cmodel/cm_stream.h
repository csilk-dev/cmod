#ifndef CM_STREAM_H
#define CM_STREAM_H

#include "cm_types.h"
#include "cm_request.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 统一流式事件类型
 * ======================================================================== */

typedef enum {
    CM_EVENT_START,
    CM_EVENT_TEXT_DELTA,
    CM_EVENT_THINKING_DELTA,
    CM_EVENT_CONTENT_START,
    CM_EVENT_CONTENT_DELTA,
    CM_EVENT_CONTENT_END,
    CM_EVENT_TOOL_CALL_START,
    CM_EVENT_TOOL_CALL_DELTA,
    CM_EVENT_TOOL_CALL_READY,
    CM_EVENT_USAGE,
    CM_EVENT_FINISH,
    CM_EVENT_ERROR,
    CM_EVENT_THINKING_SIGNATURE
} cm_event_type_t;

/* ========================================================================
 * 回调动作：CM_STREAM_CONTINUE 继续，CM_STREAM_STOP 立即停止读取
 * ======================================================================== */

typedef enum {
    CM_STREAM_CONTINUE,
    CM_STREAM_STOP
} cm_stream_action_t;

/* ========================================================================
 * 统一流式事件载荷（根据 type 读取对应字段）
 * ======================================================================== */

typedef struct {
    cm_event_type_t type;
    cm_str_view_t request_id;   /* 可选，随事件携带 */
    union {
        cm_str_view_t text;             /* TEXT_DELTA / THINKING_DELTA / THINKING_SIGNATURE / CONTENT_DELTA */
        cm_tool_call_t tool_call;       /* TOOL_CALL_START / TOOL_CALL_DELTA / TOOL_CALL_READY */
        cm_usage_t usage;               /* CM_EVENT_USAGE */
        cm_finish_reason_t finish_reason; /* CM_EVENT_FINISH */
    } as;
} cm_event_t;

/* ========================================================================
 * 事件回调：用户在回调期间可读取 event，如需长期保存请自行拷贝
 * 返回 CM_STREAM_STOP 将中止流并取消传输
 * ======================================================================== */

typedef cm_stream_action_t (*cm_event_callback_fn)(
    const cm_event_t *event,
    void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* CM_STREAM_H */
