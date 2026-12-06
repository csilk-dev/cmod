/**
 * @file cm_tool.c
 * @brief Tool definition helpers: set fields with internal storage.
 *
 * All owned strings are packed into a single malloc'd block referenced
 * by tool->_storage, laid out as: [name\0][description\0][schema\0].
 * Each setter rebuilds the block, preserving the current field values.
 */

#include "cmod/cm_tool.h"
#include <stdlib.h>
#include <string.h>

/* Rebuild the storage block from three C strings (NULL = empty). */
static void rebuild_storage(cm_tool_t* tool, const char* name, const char* desc, const char* schema)
{
    size_t nl = name ? strlen(name) : 0;
    size_t dl = desc ? strlen(desc) : 0;
    size_t sl = schema ? strlen(schema) : 0;

    char* block = (char*)malloc(nl + 1 + dl + 1 + sl + 1);
    if (!block)
        return;
    tool->_storage = block;

    char* p = block;
    if (nl) {
        memcpy(p, name, nl);
        tool->name.data = p;
        tool->name.len = nl;
    } else
        tool->name = (cm_str_view_t){0};
    p += nl;
    *p++ = '\0';

    if (dl) {
        memcpy(p, desc, dl);
        tool->description.data = p;
        tool->description.len = dl;
    } else
        tool->description = (cm_str_view_t){0};
    p += dl;
    *p++ = '\0';

    if (sl) {
        memcpy(p, schema, sl);
        tool->parameters_json_schema.data = p;
        tool->parameters_json_schema.len = sl;
    } else
        tool->parameters_json_schema = (cm_str_view_t){0};
}

/* Extract a field's current value as a C string (or NULL if empty).
   If the field is view-only (not owned), we still copy it. */
static char* field_cstr(cm_str_view_t v)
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

void cm_tool_set_name(cm_tool_t* tool, const char* name)
{
    if (!tool)
        return;
    char* d = field_cstr(tool->description);
    char* s = field_cstr(tool->parameters_json_schema);
    free(tool->_storage);
    tool->_storage = NULL;
    rebuild_storage(tool, name, d, s);
    free(d);
    free(s);
}

void cm_tool_set_description(cm_tool_t* tool, const char* desc)
{
    if (!tool)
        return;
    char* n = field_cstr(tool->name);
    char* s = field_cstr(tool->parameters_json_schema);
    free(tool->_storage);
    tool->_storage = NULL;
    rebuild_storage(tool, n, desc, s);
    free(n);
    free(s);
}

void cm_tool_set_schema(cm_tool_t* tool, const char* schema)
{
    if (!tool)
        return;
    char* n = field_cstr(tool->name);
    char* d = field_cstr(tool->description);
    free(tool->_storage);
    tool->_storage = NULL;
    rebuild_storage(tool, n, d, schema);
    free(n);
    free(d);
}

void cm_tool_set_strict(cm_tool_t* tool, bool strict)
{
    if (tool)
        tool->strict = strict;
}
