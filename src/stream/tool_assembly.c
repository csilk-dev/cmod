/**
 * @file tool_assembly.c
 * @brief Streaming tool-call assembly: 1-to-N event merge state machine.
 *
 * OpenAI streaming sends tool calls as multiple chunks per call:
 *   chunk 1: {"index":0,"id":"call_x","function":{"name":"f","arguments":""}}
 *   chunk 2: {"index":0,"function":{"arguments":"{\"a\":"}}
 *   chunk 3: {"index":0,"function":{"arguments":"1}"}}
 *
 * This assembler accumulates by index and emits:
 *   TOOL_CALL_START  (first chunk with id+name)
 *   TOOL_CALL_DELTA  (each arguments fragment)
 *   TOOL_CALL_READY  (on flush: complete accumulated call)
 */

#include "tool_assembly.h"
#include <stdlib.h>
#include <string.h>

#define MAX_TOOL_CALLS 16

typedef struct {
    int active;
    char* id;   /* owned */
    char* name; /* owned */
    char* args; /* owned, accumulated */
    size_t args_len;
    size_t args_cap;
} tool_slot_t;

struct cm_tool_assembler {
    tool_slot_t slots[MAX_TOOL_CALLS];
};

cm_tool_assembler_t* cm_tool_assembler_create(void)
{
    return (cm_tool_assembler_t*)calloc(1, sizeof(cm_tool_assembler_t));
}

void cm_tool_assembler_destroy(cm_tool_assembler_t* a)
{
    if (!a)
        return;
    for (int i = 0; i < MAX_TOOL_CALLS; ++i) {
        free(a->slots[i].id);
        free(a->slots[i].name);
        free(a->slots[i].args);
    }
    free(a);
}

static tool_slot_t* get_slot(cm_tool_assembler_t* a, int index)
{
    if (index < 0 || index >= MAX_TOOL_CALLS)
        return NULL;
    return &a->slots[index];
}

static char* dup_view(cm_str_view_t v)
{
    if (!v.data || v.len == 0)
        return NULL;
    char* s = (char*)malloc(v.len + 1);
    if (!s)
        return NULL;
    memcpy(s, v.data, v.len);
    s[v.len] = '\0';
    return s;
}

static int append_args(tool_slot_t* slot, cm_str_view_t frag)
{
    if (!frag.data || frag.len == 0)
        return 0;
    if (slot->args_len + frag.len + 1 > slot->args_cap) {
        size_t new_cap = slot->args_cap ? slot->args_cap * 2 : 256;
        while (new_cap < slot->args_len + frag.len + 1)
            new_cap *= 2;
        char* tmp = (char*)realloc(slot->args, new_cap);
        if (!tmp)
            return -1;
        slot->args = tmp;
        slot->args_cap = new_cap;
    }
    memcpy(slot->args + slot->args_len, frag.data, frag.len);
    slot->args_len += frag.len;
    slot->args[slot->args_len] = '\0';
    return 0;
}

int cm_tool_assembler_feed(cm_tool_assembler_t* a,
                           int index,
                           cm_str_view_t id,
                           cm_str_view_t name,
                           cm_str_view_t args_fragment,
                           cm_event_callback_fn cb,
                           void* userdata)
{
    tool_slot_t* slot = get_slot(a, index);
    if (!slot)
        return -1;

    if (!slot->active) {
        /* Free any stale data from a previous call on this slot */
        free(slot->id);
        slot->id = NULL;
        free(slot->name);
        slot->name = NULL;
        free(slot->args);
        slot->args = NULL;
        slot->args_len = 0;
        slot->args_cap = 0;
        slot->active = 1;
        slot->id = dup_view(id);
        slot->name = dup_view(name);

        /* Emit TOOL_CALL_START */
        if (cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_TOOL_CALL_START;
            ev.as.tool_call_delta.struct_size = sizeof(cm_tool_call_delta_t);
            ev.as.tool_call_delta.index = index;
            ev.as.tool_call_delta.id.data = slot->id;
            ev.as.tool_call_delta.id.len = slot->id ? strlen(slot->id) : 0;
            ev.as.tool_call_delta.function_name.data = slot->name;
            ev.as.tool_call_delta.function_name.len = slot->name ? strlen(slot->name) : 0;
            cb(&ev, userdata);
        }
    } else {
        /* Update id/name if provided on later chunks */
        if (id.data && id.len && !slot->id)
            slot->id = dup_view(id);
        if (name.data && name.len && !slot->name)
            slot->name = dup_view(name);
    }

    /* Append arguments fragment and emit DELTA */
    if (args_fragment.data && args_fragment.len > 0) {
        if (append_args(slot, args_fragment) < 0)
            return -1;
        if (cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_TOOL_CALL_DELTA;
            ev.as.tool_call_delta.struct_size = sizeof(cm_tool_call_delta_t);
            ev.as.tool_call_delta.index = index;
            ev.as.tool_call_delta.arguments_json.data = args_fragment.data;
            ev.as.tool_call_delta.arguments_json.len = args_fragment.len;
            cb(&ev, userdata);
        }
    }
    return 0;
}

int cm_tool_assembler_flush(cm_tool_assembler_t* a, cm_event_callback_fn cb, void* userdata)
{
    for (int i = 0; i < MAX_TOOL_CALLS; ++i) {
        tool_slot_t* slot = &a->slots[i];
        if (!slot->active)
            continue;
        if (cb) {
            cm_event_t ev = {0};
            ev.type = CM_EVENT_TOOL_CALL_READY;
            ev.as.tool_call.struct_size = sizeof(cm_tool_call_t);
            ev.as.tool_call.id.data = slot->id;
            ev.as.tool_call.id.len = slot->id ? strlen(slot->id) : 0;
            ev.as.tool_call.function_name.data = slot->name;
            ev.as.tool_call.function_name.len = slot->name ? strlen(slot->name) : 0;
            ev.as.tool_call.arguments_json.data = slot->args;
            ev.as.tool_call.arguments_json.len = slot->args_len;
            cb(&ev, userdata);
        }
        /* Keep accumulated data for potential inspection, but mark inactive.
           Data is freed on next feed() to this slot or on destroy(). */
        slot->active = 0;
    }
    return 0;
}
