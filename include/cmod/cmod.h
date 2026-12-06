/**
 * @file cmod.h
 * @brief Main include header for cmod SDK.
 *
 * Convenience header that includes all public types and functions.
 */

#ifndef CMOD_CMOD_H
#define CMOD_CMOD_H

#include "cmod/cm_types.h"
#include "cmod/cm_error.h"
#include "cmod/cm_client.h"
#include "cmod/cm_config.h"
#include "cmod/cm_metrics.h"
#include "cmod/cm_request.h"
#include "cmod/cm_response.h"
#include "cmod/cm_stream.h"
#include "cmod/cm_cancel.h"
#include "cmod/cm_tool.h"
#include "cmod/cm_transport.h"
#include "cmod/cm_provider.h"
#include "cmod/cm_embed.h"
#include "cmod/cm_async.h"
#include "cmod/cm_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Get SDK version string at runtime.
 * @return Version string "0.1.0".
 */
const char* cm_version(void);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CMOD_H */