#ifndef CMODEL_H
#define CMODEL_H

/* ========================================================================
 * cmodel — C23 通用多模型统一适配 SDK
 * 公共头文件严格保持 C11 / C++11 兼容子集（extern "C"）
 * ======================================================================== */

#include "cm_config.h"
#include "cm_types.h"
#include "cm_allocator.h"
#include "cm_cancel.h"
#include "cm_error.h"
#include "cm_message.h"
#include "cm_tools.h"
#include "cm_request.h"
#include "cm_response.h"
#include "cm_stream.h"
#include "cm_client.h"
#include "cm_embedding.h"

#if defined(CMOD_HAVE_LIBUV) && CMOD_HAVE_LIBUV
#   include "cm_uv.h"
#endif

#endif /* CMODEL_H */
