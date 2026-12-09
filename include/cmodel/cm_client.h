/**
 * @file cm_client.h
 * @brief Client lifecycle, endpoint/model registry, sync/stream/async chat, and polling.
 *
 * Lifecycle & Thread-Safety Contracts:
 * - Register endpoints (`cm_client_add_endpoint()`) and models
 *   (`cm_client_add_model()`) before `cm_client_start()`. After `start()`,
 *   the endpoint/model tables are frozen read-only for lock-free lookups.
 * - Synchronous APIs (`cm_chat()`, `cm_chat_stream()`) are thread-safe across
 *   concurrent threads on a started `cm_client_t` (`CURLSH` pool callbacks
 *   are mutex-protected).
 * - Asynchronous APIs (`cm_chat_async()`, `cm_chat_stream_async()`) deep-copy
 *   request graphs on submission and support two mutually exclusive drivers:
 *   1) Built-in `cm_client_poll()` from the caller's driver thread;
 *   2) External `libuv` event loop via `cm_uv_attach()` on that loop thread.
 * - `cm_request_cancel()` and `cm_request_destroy()` are thread-safe via
 *   atomic reference counting and immediately wake the active poll/uv loop.
 * - Credentials are fetched on demand per attempt via `cm_credential_provider_fn`
 *   and scrubbed immediately with `cm_secure_zero` / `memset_explicit` after request encoding.
 *
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_CLIENT_H
#define CM_CLIENT_H

#include "cm_types.h"
#include "cm_allocator.h"
#include "cm_cancel.h"
#include "cm_error.h"
#include "cm_message.h"
#include "cm_request.h"
#include "cm_response.h"
#include "cm_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Opaque handles
 * ======================================================================== */

/**
 * @brief Opaque SDK client owning endpoint/model registries, allocator, and pools.
 */
typedef struct cm_client cm_client_t;

/**
 * @brief Opaque reference-counted handle for an in-flight async request.
 *
 * Safe to cancel (`cm_request_cancel()`) or release (`cm_request_destroy()`)
 * from any thread.
 */
typedef struct cm_request cm_request_t;

/* ========================================================================
 * Protocol types
 * ======================================================================== */

/**
 * @brief Wire protocol adapter selected for an endpoint.
 */
typedef enum {
    CM_PROTOCOL_OPENAI_CHAT,        /**< OpenAI Chat Completions compatible (SSE streaming). */
    CM_PROTOCOL_OPENAI_RESPONSES,   /**< OpenAI Responses API (SSE streaming). */
    CM_PROTOCOL_ANTHROPIC,          /**< Anthropic Messages API (SSE streaming). */
    CM_PROTOCOL_GEMINI,             /**< Google Gemini GenerateContent API (SSE streaming). */
    CM_PROTOCOL_DASHSCOPE,          /**< Alibaba DashScope Native API (SSE streaming). */
    CM_PROTOCOL_OLLAMA,             /**< Ollama Native API (NDJSON streaming). */
    CM_PROTOCOL_UNKNOWN             /**< Sentinel invalid/uninitialized protocol value. */
} cm_protocol_t;

/* ========================================================================
 * Capability bitmask
 * ======================================================================== */

/**
 * @brief 64-bit bitmask of `CM_CAP_*` flags describing model capabilities.
 */
typedef uint64_t cm_capability_bits_t;

/**
 * @brief Capability flag bits used in `cm_capabilities_t`.
 *
 * @note `CM_CAP_AUDIO_OUTPUT` and `CM_CAP_IMAGE_GEN` are reserved future ABI
 *       placeholders.
 */
enum {
    CM_CAP_CHAT          = 1ULL << 0,  /**< Supports synchronous chat completion. */
    CM_CAP_STREAM        = 1ULL << 1,  /**< Supports streaming chat output. */
    CM_CAP_TOOL_CALL     = 1ULL << 2,  /**< Supports function/tool calling. */
    CM_CAP_PARALLEL_TOOL = 1ULL << 3,  /**< Supports multiple tool calls in one turn. */
    CM_CAP_JSON_MODE     = 1ULL << 4,  /**< Supports raw JSON object response mode. */
    CM_CAP_JSON_SCHEMA   = 1ULL << 5,  /**< Supports JSON Schema constrained output. */
    CM_CAP_VISION        = 1ULL << 6,  /**< Supports image URL/data inputs. */
    CM_CAP_AUDIO_INPUT   = 1ULL << 7,  /**< Supports audio URL/data inputs. */
    CM_CAP_AUDIO_OUTPUT  = 1ULL << 8,  /**< Reserved future ABI placeholder for audio output. */
    CM_CAP_VIDEO_INPUT   = 1ULL << 9,  /**< Supports video URL inputs. */
    CM_CAP_FILE_INPUT    = 1ULL << 10, /**< Supports file/PDF URL/data inputs. */
    CM_CAP_REASONING     = 1ULL << 11, /**< Supports reasoning/thinking tokens and signatures. */
    CM_CAP_EMBEDDING     = 1ULL << 12, /**< Supports vector embedding generation. */
    CM_CAP_RERANK        = 1ULL << 13, /**< Supports document relevance reranking. */
    CM_CAP_IMAGE_GEN     = 1ULL << 14  /**< Reserved future ABI placeholder for image generation. */
};

/**
 * @brief Two-bit-plane model capability declaration (`known` vs `supported`).
 *
 * Separates "capability status unknown" (`known` bit clear) from "explicitly
 * unsupported" (`known` bit set, `supported` bit clear).
 *
 * @invariant `supported` MUST be a subset of `known`
 *            (`(supported & ~known) == 0`); `cm_client_add_model()` rejects
 *            configs that violate this invariant with `CM_ERR_INVALID_ARGUMENT`.
 */
typedef struct {
    cm_capability_bits_t known;     /**< Mask of capabilities whose support status is known. */
    cm_capability_bits_t supported; /**< Mask of capabilities confirmed supported (subset of `known`). */
} cm_capabilities_t;

/* ========================================================================
 * Client configuration
 * ======================================================================== */

/**
 * @brief Global client configuration passed to `cm_client_create()`.
 *
 * @note Initialize with `cm_client_config_init()` to populate `struct_size`
 *       and defaults. Propagates `allocator` to client-owned objects.
 */
typedef struct {
    uint32_t struct_size;          /**< ABI size guard; set to `sizeof(cm_client_config_t)` by `cm_client_config_init()`. */
    cm_allocator_t allocator;      /**< Optional custom allocator; zero-initialized struct selects `cm_default_allocator()`. */
    size_t max_response_bytes;     /**< Maximum buffered non-streaming HTTP body in bytes (`0` uses SDK default). */
    size_t max_idle_connections;   /**< Maximum idle pooled sync easy handles (defaults to `16`). */
    int retry_max_attempts;        /**< Total attempts including initial request (`0` uses default `3`). */
    int64_t retry_base_delay_ms;   /**< Base exponential backoff delay in ms (`0` uses default `500`). */
    int64_t retry_max_delay_ms;    /**< Maximum backoff delay cap in ms (`0` uses default `30000`). */
    int64_t retry_total_budget_ms; /**< Total retry time budget across attempts in ms (`0` uses default `60000`). */
} cm_client_config_t;

/**
 * @brief Initializes a `cm_client_config_t` with default values.
 *
 * Zeroes the struct, sets `struct_size` to `sizeof(cm_client_config_t)`, and
 * sets `max_idle_connections` to `16`.
 *
 * @param config Client configuration struct to initialize; safe no-op if `NULL`.
 */
CM_API void cm_client_config_init(cm_client_config_t *config);

/* ========================================================================
 * Endpoint configuration: on-demand credential callback and protocol injection
 * ======================================================================== */

/**
 * @brief Callback invoked on demand to supply the raw secret for an endpoint.
 *
 * Called before encoding each request (including async retries). The SDK
 * writes the returned secret into an ephemeral stack buffer, injects it into
 * the protocol-appropriate HTTP header or URL, and scrubs the buffer securely
 * (`cm_secure_zero` / `memset_explicit`) immediately afterward.
 *
 * @param userdata    Opaque pointer from `cm_endpoint_config_t.credential_userdata`.
 * @param endpoint_id Identifier of the endpoint requesting credentials.
 * @param out_buf     Caller-owned destination buffer for the secret bytes (do not rely on NUL termination).
 * @param buf_cap     Capacity of @p out_buf in bytes.
 * @param out_len     Output parameter receiving the number of bytes written to @p out_buf.
 * @return `CM_OK` on success, or an error status (e.g., `CM_ERR_AUTH`) on failure.
 * @note Implementations must be thread-safe when the client is used from multiple threads.
 */
typedef cm_status_t (*cm_credential_provider_fn)(
    void *userdata,
    cm_str_view_t endpoint_id,
    char *out_buf,
    size_t buf_cap,
    size_t *out_len);

/**
 * @brief Transport and authentication configuration for a provider endpoint.
 *
 * @note Initialize with `cm_endpoint_config_init()` to set `struct_size` and
 *       default timeouts/TLS verification. String views are deep-copied by
 *       `cm_client_add_endpoint()`.
 */
typedef struct {
    uint32_t struct_size;                       /**< ABI size guard; set to `sizeof(cm_endpoint_config_t)` by `cm_endpoint_config_init()`. */
    cm_str_view_t id;                           /**< Unique SDK endpoint identifier (non-empty). */
    cm_protocol_t protocol;                     /**< Wire protocol used by this endpoint (must not be `CM_PROTOCOL_UNKNOWN`). */
    cm_str_view_t base_url;                     /**< Base HTTP(S) URL (e.g., `"https://api.openai.com/v1"`). */
    cm_credential_provider_fn credential_provider; /**< Optional callback supplying API key/bearer token on demand. */
    void *credential_userdata;                  /**< Opaque context passed to `credential_provider`. */
    int64_t connect_timeout_ms;                 /**< TCP/TLS connect timeout in ms (defaults to `5000`). */
    int64_t request_timeout_ms;                 /**< Total request timeout in ms (defaults to `120000`). */
    int64_t stream_idle_timeout_ms;             /**< Streaming inactivity timeout in ms (defaults to `45000`). */
    bool verify_tls;                            /**< Verify TLS server certificates (defaults to `true`). */
    cm_str_view_t ca_bundle_path;               /**< Optional filesystem path to custom CA certificate bundle. */
    cm_str_view_t proxy_url;                    /**< Optional HTTP/SOCKS proxy URL. */
    cm_str_view_t extra_headers_json;           /**< Optional JSON object of extra HTTP headers (`{"Header": "Value"}`). */
    bool follow_redirects;                      /**< Follow HTTP 3xx redirects (defaults to `false` to prevent cross-origin credential header leakage and POST-to-GET downgrades). */
} cm_endpoint_config_t;

/**
 * @brief Initializes a `cm_endpoint_config_t` with safe defaults.
 *
 * Sets `struct_size` to `sizeof(cm_endpoint_config_t)`, `protocol` to
 * `CM_PROTOCOL_OPENAI_CHAT`, `connect_timeout_ms` to `5000`,
 * `request_timeout_ms` to `120000`, `stream_idle_timeout_ms` to `45000`,
 * `verify_tls` to `true`, and `follow_redirects` to `false`.
 *
 * @param config Endpoint configuration struct to initialize; safe no-op if `NULL`.
 */
CM_API void cm_endpoint_config_init(cm_endpoint_config_t *config);

/* ========================================================================
 * Model configuration
 * ======================================================================== */

/**
 * @brief Logical model registration binding a local ID to an endpoint and caps.
 *
 * @note Initialize with `cm_model_config_init()` to populate `struct_size`.
 *       String views are deep-copied by `cm_client_add_model()`.
 */
typedef struct {
    uint32_t struct_size;                /**< ABI size guard; set to `sizeof(cm_model_config_t)` by `cm_model_config_init()`. */
    cm_str_view_t id;                    /**< Unique SDK-internal model identifier referenced by requests. */
    cm_str_view_t endpoint_id;           /**< Identifier of a previously registered endpoint. */
    cm_str_view_t remote_model;          /**< Model name sent on the wire to the provider API. */
    cm_capabilities_t capabilities;      /**< Capability flags (`supported` must be a subset of `known`). */
    int64_t context_window;              /**< Context window size in tokens, or `0` if unconfigured/unknown. */
    int64_t max_output_tokens;           /**< Default max output tokens for this model, or `0` if unconfigured/unknown. */
    cm_str_view_t provider_options_json; /**< Optional namespaced provider defaults JSON (must not contain credentials). */
} cm_model_config_t;

/**
 * @brief Initializes a `cm_model_config_t` with zeroed capabilities and limits.
 *
 * Zeroes the struct and sets `struct_size` to `sizeof(cm_model_config_t)`.
 *
 * @param config Model configuration struct to initialize; safe no-op if `NULL`.
 */
CM_API void cm_model_config_init(cm_model_config_t *config);

/* ========================================================================
 * Client lifecycle
 * ======================================================================== */

/**
 * @brief Creates a new `cm_client_t` instance.
 *
 * Copies @p config (respecting `struct_size`) and binds its `allocator`
 * (or `cm_default_allocator()` if @p config is `NULL` or its allocator is
 * zero-initialized).
 *
 * @param config Optional client configuration; pass `NULL` for defaults.
 * @param error  Optional initialized `cm_error_t` to receive error details.
 * @return Newly allocated client handle, or `NULL` on allocation failure.
 *         Must be destroyed via `cm_client_destroy()`.
 */
CM_API cm_client_t *cm_client_create(
    const cm_client_config_t *config,
    cm_error_t *error);

/**
 * @brief Registers an endpoint on an unstarted client.
 *
 * Deep-copies all string views from @p config into client-owned storage.
 *
 * @param client Unstarted client handle.
 * @param config Endpoint configuration (`id`, `base_url`, and valid `protocol` required).
 * @param error  Optional initialized `cm_error_t` for diagnostic details.
 * @return `CM_OK` on success, `CM_ERR_INVALID_ARGUMENT` if @p client is
 *         already started, invalid, or duplicate `id`, or `CM_ERR_NO_MEMORY`.
 * @warning Must be called before `cm_client_start()`; not thread-safe with
 *          concurrent registration calls.
 */
CM_API cm_status_t cm_client_add_endpoint(
    cm_client_t *client,
    const cm_endpoint_config_t *config,
    cm_error_t *error);

/**
 * @brief Registers a model on an unstarted client.
 *
 * Validates that `config->endpoint_id` exists and `capabilities.supported` is
 * a subset of `capabilities.known`, then deep-copies all string views.
 *
 * @param client Unstarted client handle.
 * @param config Model configuration.
 * @param error  Optional initialized `cm_error_t` for diagnostic details.
 * @return `CM_OK` on success, `CM_ERR_INVALID_ARGUMENT` on invalid/duplicate
 *         config, missing endpoint, or already-started client, or `CM_ERR_NO_MEMORY`.
 * @warning Must be called before `cm_client_start()`.
 */
CM_API cm_status_t cm_client_add_model(
    cm_client_t *client,
    const cm_model_config_t *config,
    cm_error_t *error);

/**
 * @brief Freezes endpoint/model registries and initializes connection pools.
 *
 * After `cm_client_start()` succeeds, endpoints and models become read-only
 * and lock-free for concurrent inference calls. Calling `cm_client_start()`
 * on an already-started client is an idempotent `CM_OK` no-op.
 *
 * @param client Client handle to start.
 * @param error  Optional initialized `cm_error_t` for diagnostic details.
 * @return `CM_OK` on success, or an error status if @p client is `NULL` or
 *         pool creation fails.
 */
CM_API cm_status_t cm_client_start(cm_client_t *client, cm_error_t *error);

/**
 * @brief Destroys a `cm_client_t` and releases all owned resources.
 *
 * Detaches/cleans up any attached event-loop bridge (`libuv` or built-in
 * poll engine), destroys connection pools, frees registry tables, and frees
 * the client via its configured allocator.
 *
 * @param client Client handle to destroy, or `NULL` (safe no-op).
 * @warning Caller must ensure no synchronous calls or active async operations
 *          remain in flight on other threads before destroying @p client.
 */
CM_API void cm_client_destroy(cm_client_t *client);

/* ========================================================================
 * Core operations: synchronous chat completion
 * ======================================================================== */

/**
 * @brief Executes a synchronous, non-streaming chat completion request.
 *
 * Thread-safe on a started @p client. Validates model capabilities, fetches
 * credentials on demand, applies conservative retries within the configured
 * retry budget, and scrubs secret buffers after encoding.
 *
 * @param client       Started client handle.
 * @param request      Chat request; caller-supplied views and arrays must
 *                     remain valid until this function returns.
 * @param cancel_token Optional cancellation token, or `NULL`.
 * @param response     Output pointer receiving an opaque `cm_chat_response_t *`
 *                     on `CM_OK` (set to `NULL` initially and on error). Caller
 *                     must destroy it with `cm_chat_response_destroy()`. May be `NULL`.
 * @param error        Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on success, or a `cm_status_t` error code.
 */
CM_API cm_status_t cm_chat(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_chat_response_t **response,
    cm_error_t *error);

/* ========================================================================
 * Core operations: streaming chat completion (SSE / NDJSON)
 * ======================================================================== */

/**
 * @brief Executes a synchronous streaming chat completion request.
 *
 * Emits `CM_EVENT_START` before the first attempt, then normalizes provider
 * SSE or NDJSON frames into `cm_event_t` callbacks. Thread-safe on a started
 * @p client. Retries only occur before any payload event is emitted.
 *
 * @param client       Started client handle.
 * @param request      Chat request; caller-supplied views and arrays must
 *                     remain valid until this function returns.
 * @param cancel_token Optional cancellation token, or `NULL`.
 * @param callback     Required event callback (`CM_STREAM_CONTINUE` / `CM_STREAM_STOP`).
 * @param userdata     Opaque context pointer forwarded to @p callback.
 * @param error        Optional initialized `cm_error_t` populated on failure.
 * @return `CM_OK` on completion, `CM_ERR_CANCELLED` if cancelled or stopped by
 *         @p callback, or another `cm_status_t` error code.
 */
CM_API cm_status_t cm_chat_stream(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_cancel_token_t *cancel_token,
    cm_event_callback_fn callback,
    void *userdata,
    cm_error_t *error);

/* ========================================================================
 * Asynchronous API
 * ======================================================================== */

/**
 * @brief Completion callback invoked when an async chat request finishes.
 *
 * @param request  Request handle for the completed operation (valid during callback).
 * @param status   Final operation status (`CM_OK` on success).
 * @param response Borrowed response handle when `status == CM_OK` and non-streaming,
 *                 or `NULL` for streaming/failed requests. Valid ONLY during
 *                 this callback; destroyed immediately after return.
 * @param error    Borrowed error object when `status != CM_OK`, or `NULL` on
 *                 `CM_OK`. Valid ONLY during this callback.
 * @param userdata Opaque context pointer supplied at submission time.
 */
typedef void (*cm_async_callback_fn)(
    cm_request_t *request,
    cm_status_t status,
    const cm_chat_response_t *response,
    const cm_error_t *error,
    void *userdata);

/**
 * @brief Submits a non-streaming chat completion request asynchronously.
 *
 * Deep-copies @p request internally so caller stack frames need not outlive
 * submission. Drive completion via `cm_client_poll()` or an attached `libuv`
 * loop (`cm_uv_attach()`).
 *
 * @param client      Started client handle.
 * @param request     Chat request to deep-copy and enqueue.
 * @param callback    Optional completion callback invoked on the driver/loop thread.
 * @param userdata    Opaque context pointer forwarded to @p callback.
 * @param out_request Optional output handle receiving a caller-owned reference
 *                    to the `cm_request_t *`. If non-NULL, caller must release it
 *                    with `cm_request_destroy()`. If `NULL`, the SDK owns and
 *                    releases the request handle automatically upon completion.
 * @param error       Optional initialized `cm_error_t` for synchronous submission errors.
 * @return `CM_OK` once queued, or a `cm_status_t` error if validation or
 *         submission fails (in which case @p callback is NOT invoked).
 * @note Must be called from the loop/driver thread when using `cm_uv_attach()` or
 *       `cm_client_poll()`.
 */
CM_API cm_status_t cm_chat_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_async_callback_fn callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

/**
 * @brief Submits a streaming chat completion request asynchronously.
 *
 * Deep-copies @p request internally and emits `CM_EVENT_START` before enqueueing
 * the transfer. Subsequent events arrive on `stream_callback`, followed by a
 * single terminal `done_callback`.
 *
 * @param client          Started client handle.
 * @param request         Chat request to deep-copy and enqueue.
 * @param stream_callback Required per-event callback (`CM_STREAM_CONTINUE` / `CM_STREAM_STOP`).
 * @param done_callback   Optional terminal completion callback (`response` is `NULL`).
 * @param userdata        Opaque context pointer forwarded to both callbacks.
 * @param out_request     Optional output handle receiving a caller-owned reference;
 *                        must be freed with `cm_request_destroy()` if non-NULL.
 * @param error           Optional initialized `cm_error_t` for synchronous submission errors.
 * @return `CM_OK` once queued, or a `cm_status_t` error if validation,
 *         submission, or `CM_EVENT_START` stop occurs.
 */
CM_API cm_status_t cm_chat_stream_async(
    cm_client_t *client,
    const cm_chat_request_t *request,
    cm_event_callback_fn stream_callback,
    cm_async_callback_fn done_callback,
    void *userdata,
    cm_request_t **out_request,
    cm_error_t *error);

/**
 * @brief Cancels an in-flight asynchronous request from any thread.
 *
 * Thread-safe and idempotent; returns `CM_OK` if the request has already
 * completed. Immediately wakes both built-in `cm_client_poll()` and `libuv`
 * event loops.
 *
 * @param request Async request handle to cancel.
 * @return `CM_OK` on success (or if already completed), or `CM_ERR_INVALID_ARGUMENT`
 *         if @p request is `NULL`.
 */
CM_API cm_status_t cm_request_cancel(cm_request_t *request);

/**
 * @brief Releases the caller's reference to an async `cm_request_t` handle.
 *
 * Thread-safe via atomic reference counting. Underlying request storage is
 * freed once both the caller reference and the SDK's internal in-flight
 * reference have been released.
 *
 * @param request Request handle returned via `out_request`, or `NULL` (safe no-op).
 */
CM_API void cm_request_destroy(cm_request_t *request);

/**
 * @brief Polls the built-in non-libuv async engine to advance active requests.
 *
 * Drives `curl_multi` socket I/O, retry timers, and cross-thread wakeups.
 *
 * @param client     Started client handle (must NOT be attached via `cm_uv_attach()`).
 * @param timeout_ms Wait behavior: `0` returns immediately; `< 0` waits until
 *                   the next event or cross-thread wakeup; `> 0` waits at most
 *                   @p timeout_ms milliseconds.
 * @param out_active Optional output receiving the number of active transfers/timers
 *                   remaining after polling (set to `0` on entry/error).
 * @param error      Optional initialized `cm_error_t` populated on error.
 * @return `CM_OK` on success, or `CM_ERR_INVALID_ARGUMENT` if @p client is not
 *         started or is currently attached to an external event loop (`cm_uv_attach`).
 */
CM_API cm_status_t cm_client_poll(
    cm_client_t *client,
    int timeout_ms,
    int *out_active,
    cm_error_t *error);

#ifdef __cplusplus
}
#endif

#endif /* CM_CLIENT_H */
