/**
 * @file cmodel.h
 * @brief Umbrella public header for the cmodel unified multi-model SDK.
 *
 * Include this header (`#include <cmodel/cmodel.h>`) to access all core
 * client, request, response, streaming, embedding, rerank, error, cancellation,
 * and allocator APIs, as well as the optional `libuv` bridge when
 * `CMOD_HAVE_LIBUV` is enabled.
 *
 * @note All public headers in `include/cmodel/` strictly conform to a
 *       C11 / C++11 (`extern "C"`) compatible subset, while internal SDK
 *       implementation uses ISO C23.
 * @note See individual module headers for detailed ownership, view lifetime,
 *       `struct_size` ABI versioning, thread-safety, and credential-scrubbing
 *       contracts.
 */

#ifndef CMODEL_H
#define CMODEL_H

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
