/**
 * @file cm_adapter.h
 * @brief Internal protocol adapter vtable contract, HTTP/operation structs,
 *        decoded result storage, and static adapter registry.
 */

#ifndef CM_ADAPTER_INTERNAL_H
#define CM_ADAPTER_INTERNAL_H

#include "cm_client.h"
#include "cm_embedding.h"
#include "cm_error.h"
#include "cm_cancel.h"
#include "cm_allocator.h"
#include "cm_stream.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Credential Passing Structure
 * (Opaque to Transport; forwarded to Adapter for protocol header injection)
 * ======================================================================== */

/**
 * @brief Ephemeral credential slice passed into protocol adapters.
 *
 * The transport layer does not inspect or log this secret. Core scrubs the
 * backing memory immediately after @c encode_request returns.
 */
typedef struct {
    const char *raw_secret; /**< Raw API secret valid only during encode_request. */
    size_t raw_secret_len;  /**< Byte length of @c raw_secret (excluding NUL). */
} cm_credential_t;

/* ========================================================================
 * Internal HTTP Abstraction
 * (Contract between Transport and Adapter; not exposed in public API)
 * ======================================================================== */

/**
 * @brief Encoded HTTP request produced by an adapter's @c encode_request.
 *
 * Ownership of @c url, @c headers (and each header string), and @c body
 * transfers to the caller/transport until released via @c free_http_request.
 */
typedef struct {
    char *method;           /**< HTTP verb such as "GET" or "POST" (static literal or adapter-owned). */
    char *url;              /**< Full request URL (heap-allocated via @c allocator). */
    char **headers;         /**< Array of "Key: Value" header lines; length is @c header_count. */
    size_t header_count;    /**< Number of entries in @c headers. */
    char *body;             /**< Serialized request payload (heap-allocated via @c allocator). */
    size_t body_len;        /**< Byte length of @c body. */
    /** Allocator owning the heap buffers above (set by encode_request; NULL uses default). */
    const cm_allocator_t *allocator;
} cm_http_request_t;

/**
 * @brief Raw HTTP response passed by Transport into @c decode_response or @c decode_error.
 *
 * All pointers are borrowed from the transport layer for the duration of the call.
 */
typedef struct {
    long http_status;       /**< HTTP status code (e.g., 200, 400, 500). */
    char **headers;         /**< Borrowed array of "Key: Value" response header lines. */
    size_t header_count;    /**< Number of entries in @c headers. */
    const char *body;       /**< Borrowed response body bytes (not guaranteed NUL-terminated). */
    size_t body_len;        /**< Byte length of @c body. */
} cm_http_response_t;

/* ========================================================================
 * Operation Type and Stream Framing Policy
 * ======================================================================== */

/** @brief High-level operation dispatched through a protocol adapter. */
typedef enum {
    CM_OP_CHAT = 0,
    CM_OP_EMBEDDING = 1,
    CM_OP_RERANK = 2
} cm_op_type_t;

/** @brief Wire framing format expected by an adapter for streaming responses. */
typedef enum {
    CM_STREAM_FRAMING_SSE = 0,
    CM_STREAM_FRAMING_NDJSON = 1
} cm_stream_framing_t;

/* ========================================================================
 * Internal Operation Representation (Input to Adapter)
 * ======================================================================== */

/**
 * @brief Normalized operation descriptor passed by Core to @c encode_request.
 *
 * Contains the typed public request pointer alongside endpoint/model settings
 * resolved by Core.
 */
typedef struct {
    cm_op_type_t op_type;                         /**< Discriminator selecting the active request pointer. */
    const cm_chat_request_t *chat_request;        /**< Non-NULL when @c op_type == CM_OP_CHAT. */
    const cm_embedding_request_t *embedding_request; /**< Non-NULL when @c op_type == CM_OP_EMBEDDING. */
    const cm_rerank_request_t *rerank_request;    /**< Non-NULL when @c op_type == CM_OP_RERANK. */
    cm_cancel_token_t *cancel_token;              /**< Optional cancellation token for the operation. */
    cm_str_view_t base_url;                       /**< Resolved endpoint base URL. */
    cm_str_view_t remote_model;                   /**< Resolved provider model identifier. */
    int64_t model_max_output_tokens;              /**< Model-level fallback max output tokens (0 if unset). */
    cm_str_view_t model_provider_options_json;    /**< Model-level provider-specific JSON options. */
    bool stream;                                  /**< True when requesting a streamed response. */
    const cm_allocator_t *allocator;              /**< Client allocator injected by Core (NULL uses default). */
} cm_operation_t;

/* ========================================================================
 * SSE / NDJSON Frame Event (Produced by Stream Framer, Decoded by Adapter)
 * ======================================================================== */

/**
 * @brief Single framed stream event delivered to @c decode_stream_event.
 */
typedef struct {
    char *event;    /**< Optional SSE event name (always NULL under NDJSON framing). */
    char *data;     /**< Event payload string or single NDJSON line. */
    char *id;       /**< Optional SSE event ID. */
    int retry;      /**< Optional SSE retry delay in milliseconds. */
    bool has_retry; /**< True when @c retry was present on the frame. */
} cm_sse_event_t;

/* ========================================================================
 * Stable String Chunk Node (Never realloc'd so stored views stay valid)
 * ======================================================================== */

/**
 * @brief Linked-list arena chunk backing @c cm_str_view_t values in @c cm_result_t.
 */
typedef struct cm_result_chunk {
    struct cm_result_chunk *next;
    size_t used;
    size_t cap;
    char data[];
} cm_result_chunk_t;

/* ========================================================================
 * Decoded Non-Streaming Result
 * Strings and arrays point into internal buffers owned by cm_result_t and
 * are released by cm_result_free().
 * ======================================================================== */

/**
 * @brief Unified decoded output for non-streaming chat, embedding, or rerank calls.
 *
 * All view pointers reference either @c text_buf, @c request_id_buf, or
 * @c str_chunks inside this struct. Callers must call @c cm_result_free() to
 * release all associated heap memory.
 */
typedef struct {
    cm_op_type_t op_type;                 /**< Operation type that produced this result. */
    /* Chat */
    cm_str_view_t message_text;           /**< Assistant text (backed by @c text_buf or @c str_chunks). */
    cm_str_view_t thinking_text;          /**< Optional reasoning text (backed by @c str_chunks). */
    cm_str_view_t thinking_signature;     /**< Optional opaque reasoning signature (backed by @c str_chunks). */
    cm_str_view_t refusal_text;           /**< Optional model refusal text (backed by @c str_chunks). */
    cm_tool_call_t *tool_calls;           /**< Heap-allocated array of decoded tool calls. */
    size_t tool_call_count;               /**< Number of elements in @c tool_calls. */
    cm_finish_reason_t finish_reason;     /**< Normalized completion stop reason. */
    cm_usage_t usage;                     /**< Token usage statistics. */
    cm_str_view_t request_id;             /**< Provider request ID (backed by @c request_id_buf). */
    cm_str_view_t provider_metadata_json; /**< Compact JSON of provider metadata (backed by @c str_chunks). */
    /* Embedding (Phase 4) */
    double *embeddings;                   /**< Contiguous embedding matrix (count * dimension). */
    size_t embedding_count;               /**< Number of embedding vectors. */
    size_t embedding_dimension;           /**< Vector dimensionality. */
    /* Rerank (Phase 4) */
    cm_rerank_result_t *rerank_results;   /**< Heap-allocated array of rerank results. */
    size_t rerank_count;                  /**< Number of elements in @c rerank_results. */
    /* Internal storage */
    char *text_buf;                       /**< Heap buffer for primary assistant text. */
    char request_id_buf[256];             /**< Inline buffer for @c request_id. */
    cm_result_chunk_t *str_chunks;        /**< Linked list of stable string pool chunks. */
    const cm_allocator_t *allocator;      /**< Allocator owning the heap buffers (set during decode). */
} cm_result_t;

/**
 * @brief Release all heap buffers owned by a decoded result and zero the struct.
 *
 * @param r Result instance to free (safe to pass NULL).
 */
void cm_result_free(cm_result_t *r);

/* ========================================================================
 * Event Emission Callback: Adapter dispatches 0..N cm_event_t to caller
 * ======================================================================== */

/**
 * @brief Callback invoked by a streaming adapter to emit normalized events.
 *
 * @param event    Normalized event payload (borrowed for the duration of the call).
 * @param emit_ctx Opaque context supplied by the stream runner.
 * @return @c CM_STREAM_CONTINUE to keep streaming or @c CM_STREAM_STOP to abort.
 */
typedef cm_stream_action_t (*cm_event_emit_fn)(
    const cm_event_t *event,
    void *emit_ctx);

/* ========================================================================
 * Adapter Vtable v3
 * Supports Chat, Embedding, Rerank, Error Decoding, and Multi-Framing Streams
 * ======================================================================== */

/**
 * @brief Protocol adapter virtual function table (ABI v3).
 *
 * Each provider backend implements this vtable and registers it via
 * @c cm_adapter_register(). All callbacks receive @c adapter_ctx (currently NULL
 * for stateless static adapters).
 */
typedef struct cm_protocol_adapter_vtable {
    uint32_t abi_version;               /**< Vtable ABI version (must be 3). */
    cm_str_view_t name;                 /**< Human-readable adapter identifier (e.g. "openai-chat"). */
    cm_protocol_t protocol;             /**< Protocol enum handled by this adapter. */
    cm_stream_framing_t stream_framing; /**< Stream framing format (SSE or NDJSON). */

    /**
     * @brief Encode an internal operation and credential into an HTTP request.
     *
     * @param adapter_ctx Adapter instance context.
     * @param operation   Normalized operation descriptor.
     * @param credential  Ephemeral credential for auth header injection (may be NULL).
     * @param out         Output HTTP request; caller frees via @c free_http_request.
     * @param error       Optional error sink populated on failure.
     * @return @c CM_OK on success or an error status code.
     */
    cm_status_t (*encode_request)(
        void *adapter_ctx,
        const cm_operation_t *operation,
        const cm_credential_t *credential,
        cm_http_request_t *out,
        cm_error_t *error);

    /**
     * @brief Decode a successful non-streaming HTTP response into @c cm_result_t.
     *
     * @param adapter_ctx Adapter instance context.
     * @param http        Raw HTTP response from transport.
     * @param out         Output result; caller must later call @c cm_result_free().
     * @param allocator   Allocator used for @c out buffers (NULL uses default).
     * @param error       Optional error sink populated on protocol/provider error.
     * @return @c CM_OK on success or an error status code.
     */
    cm_status_t (*decode_response)(
        void *adapter_ctx,
        const cm_http_response_t *http,
        cm_result_t *out,
        const cm_allocator_t *allocator,
        cm_error_t *error);

    /**
     * @brief Optional hook to parse provider-specific HTTP 4xx/5xx error payloads.
     *
     * @param adapter_ctx Adapter instance context.
     * @param http        Raw HTTP error response.
     * @param error       Error object to populate with status, provider code, and message.
     * @return Mapped @c cm_status_t corresponding to the HTTP/provider error.
     */
    cm_status_t (*decode_error)(
        void *adapter_ctx,
        const cm_http_response_t *http,
        cm_error_t *error);

    /**
     * @brief Scrub sensitive headers and release heap memory in @p req.
     *
     * @param adapter_ctx Adapter instance context.
     * @param req         HTTP request previously populated by @c encode_request.
     */
    void (*free_http_request)(void *adapter_ctx, cm_http_request_t *req);

    /**
     * @brief Allocate and initialize per-stream adapter state.
     *
     * @param adapter_ctx      Adapter instance context.
     * @param allocator        Allocator for stream state and scratch buffers.
     * @param out_stream_state Receives the newly allocated state pointer.
     * @param error            Optional error sink on allocation failure.
     * @return @c CM_OK on success or @c CM_ERR_NO_MEMORY.
     */
    cm_status_t (*stream_state_create)(
        void *adapter_ctx,
        const cm_allocator_t *allocator,
        void **out_stream_state,
        cm_error_t *error);

    /**
     * @brief Decode a single framed SSE/NDJSON event and emit 0..N stream events.
     *
     * @param adapter_ctx  Adapter instance context.
     * @param stream_state State created by @c stream_state_create.
     * @param sse          Parsed frame event from the stream framer.
     * @param emit         Callback used to emit normalized @c cm_event_t events.
     * @param emit_ctx     Opaque context passed to @p emit.
     * @param error        Optional error sink on parse or mid-stream provider error.
     * @return @c CM_OK, @c CM_ERR_CANCELLED (if @p emit returns STOP), or error code.
     */
    cm_status_t (*decode_stream_event)(
        void *adapter_ctx,
        void *stream_state,
        const cm_sse_event_t *sse,
        cm_event_emit_fn emit,
        void *emit_ctx,
        cm_error_t *error);

    /**
     * @brief Flush any buffered end-of-stream events (e.g., pending tool calls).
     *
     * @param adapter_ctx  Adapter instance context.
     * @param stream_state State created by @c stream_state_create.
     * @param emit         Callback used to emit final @c cm_event_t events.
     * @param emit_ctx     Opaque context passed to @p emit.
     * @param error        Optional error sink.
     * @return @c CM_OK on success or @c CM_ERR_CANCELLED if stopped by caller.
     */
    cm_status_t (*stream_state_finish)(
        void *adapter_ctx,
        void *stream_state,
        cm_event_emit_fn emit,
        void *emit_ctx,
        cm_error_t *error);

    /**
     * @brief Destroy per-stream state allocated by @c stream_state_create.
     *
     * @param adapter_ctx  Adapter instance context.
     * @param stream_state Stream state pointer (safe to pass NULL).
     */
    void (*stream_state_destroy)(void *adapter_ctx, void *stream_state);

    /**
     * @brief Optional teardown hook for stateful adapter contexts.
     *
     * @param adapter_ctx Adapter instance context.
     */
    void (*destroy)(void *adapter_ctx);
} cm_protocol_adapter_vtable_t;

/* ========================================================================
 * Static Registry: Compile-time / once-initialized protocol adapter lookup
 * ======================================================================== */

/**
 * @brief Register or replace a protocol adapter vtable in the global registry.
 *
 * @param vtable Static adapter vtable to register (must remain valid for process lifetime).
 */
void cm_adapter_register(const cm_protocol_adapter_vtable_t *vtable);

/**
 * @brief Look up a registered adapter vtable by protocol enum.
 *
 * Lazily initializes built-in adapters via @c cm_adapter_init_builtin() on first call.
 *
 * @param protocol Protocol identifier to resolve.
 * @return Matching vtable pointer, or NULL if no adapter is registered.
 */
const cm_protocol_adapter_vtable_t *cm_adapter_lookup(cm_protocol_t protocol);

/**
 * @brief Ensure all compile-time enabled built-in adapters are registered once.
 */
void cm_adapter_init_builtin(void);

/**
 * @brief Append a string to @p r's stable chunk pool and return a NUL-terminated view.
 *
 * @param r   Target result owning the chunk pool.
 * @param src Source bytes to copy.
 * @param len Byte length of @p src.
 * @return View pointing inside @p r's chunk pool (valid until @c cm_result_free),
 *         or an empty view on invalid input or allocation failure.
 */
cm_str_view_t cm_result_store_str(cm_result_t *r, const char *src, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CM_ADAPTER_INTERNAL_H */
