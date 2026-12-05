# cmod SDK Design Specification

**Project:** cmod – A Universal C Language Model Adapter SDK  
**Date:** 2026-12-05  
**Status:** Draft  
**Language Standard:** ISO C23 for implementation; public headers keep C11/C++11 (extern `"C"`) ABI compatibility  

---

## 1. Project Overview

### 1.1 Goal
Build a lightweight, embeddable C SDK for unified access to multiple AI model providers (OpenAI, Anthropic, Google Gemini, Aliyun DashScope, DeepSeek, Ollama, vLLM).  
Provide a single request/response model with protocol adapters for each provider, while preserving native capabilities that cannot be losslessly mapped.

### 1.2 Scope (Phase 1)
- OpenAI Chat Completions & OpenAI-compatible endpoints (NewAPI, DeepSeek, GLM, Kimi, vLLM, Ollama via OpenAI bridge)
- Streaming (SSE) support with 1-to-N event emission
- Tool calling, JSON schema, cancellation token
- Cleanable error model, easy handle connection pool
- Transport layer: libcurl (no OpenSSL direct linkage)

### 1.3 Non-Goals (Phase 1)
- OpenAI Responses API, Anthropic, Gemini, DashScope native protocols (defer to Phase 2)
- Audio, video, image generation
- Asynchronous curl-multi mode, libuv integration (Phase 5)
- Dynamic plugin ABI

---

## 2. Architecture

```mermaid
graph TB
    subgraph "APP[Application]"
        A1[User Code]
    end
    
    subgraph "SDK[Public API Layer]\ncm_client_t, cm_chat(), cm_chat_stream()"
        A2[cm_client_create()]
        A3[cm_chat(), cm_chat_stream()]
    end
    
    subgraph "CORE[Core & Orchestration]\ncanonical data model, retries, lifecycle"
        B1[cm_chat_request_t]
        B2[cm_chat_response_t]
        B3[Endpoint/Model registry]
        B4[cm_error_t, cm_cancel_token_t]
    end
    
    subgraph "PROV[Provider Adapters]\nprotocol encode/decode, auth injection"
        C1[OpenAI Chat Adapter]
        C2[SSE Parser]
        C3[Response Decoder]
    end
    
    subgraph "TRANSPORT[HTTP/TCP]\ncurl easy pool, TLS, timeouts"
        D1[curl_easy_perform()]
        D2[connection reuse]
    end
    
    A1 --> A2 --> A3 --> B1
    A1 --> A2 --> A3 --> B2
    B1 --> C1
    B2 --> C3
    C1 --> D1
    C3 --> D1
    B4 --> A3
    B3 --> C1
    subgraph "STREAM[Stream Engine]\nSSE parsing, event emission"
        E1[cm_event_t stream]
        C2 --> E1
    end
    D1 --> A1
```

---

## 3. Core Types (C11-Compatible Public API)

### 3.1 Error Handling

```c
/**
 * @brief Unified status code returned by all SDK functions.
 */
typedef enum {
    CM_OK = 0,
    CM_ERR_NOMEM = 1,
    CM_ERR_INVALID_ARG = 2,
    CM_ERR_HTTP = 3,
    CM_ERR_NETWORK = 4,
    CM_ERR_TIMEOUT = 5,
    CM_ERR_TLS = 6,
    CM_ERR_AUTH = 7,
    CM_ERR_RATE_LIMIT = 8,
    CM_ERR_QUOTA = 9,
    CM_ERR_CANCELLED = 10,
    CM_ERR_PROVIDER = 11,
    CM_ERR_UNKNOWN = 100
} cm_status_t;

/**
 * @brief Thread-local error context with clear ownership.
 * Use cm_error_init() / cm_error_cleanup() for manual stacks.
 */
typedef struct {
    uint32_t struct_size;      /**< Must be sizeof(cm_error_t) */
    cm_status_t code;
    long http_status;          /**< HTTP status or -1 */
    cm_str_view_t message;     /**< UTF-8 message, owned by error */
    cm_str_view_t provider_code; /**< Provider-specific error code */
    cm_str_view_t request_id;  /**< Optional request ID */
    int64_t retry_after_ms;    /**< 0 if no retry delay */
    bool retryable;            /**< Whether retry may succeed */
    void* _storage;            /**< Opaque allocation for deep fields */
} cm_error_t;
```

### 3.2 String View (Non-owning)

```c
/**
 * @brief Non-owning string view.
 * Valid after cm_error_cleanup() for all fields inside cm_error_t.
 */
typedef struct {
    const char* data;
    size_t len;
} cm_str_view_t;
```

### 3.3 Capability Bits

```c
typedef uint64_t cm_capability_bits_t;

enum {
    CM_CAP_CHAT         = 1ULL << 0,
    CM_CAP_STREAM       = 1ULL << 1,
    CM_CAP_TOOL_CALL    = 1ULL << 2,
    CM_CAP_PARALLEL_TOOL = 1ULL << 3,
    CM_CAP_JSON_MODE    = 1ULL << 4,
    CM_CAP_JSON_SCHEMA  = 1ULL << 5,
    CM_CAP_VISION       = 1ULL << 6,
    CM_CAP_REASONING    = 1ULL << 11,
    CM_CAP_EMBEDDING    = 1ULL << 12,
    CM_CAP_RERANK       = 1ULL << 13
};

typedef struct {
    cm_capability_bits_t known;      /**< This capability is known */
    cm_capability_bits_t supported;  /**< Subset of known: supported */
} cm_capabilities_t;
```

### 3.4 Message & Content Part (Tagged Union)

```c
typedef enum {
    CM_ROLE_SYSTEM,
    CM_ROLE_DEVELOPER,
    CM_ROLE_USER,
    CM_ROLE_ASSISTANT,
    CM_ROLE_TOOL
} cm_role_t;

typedef enum {
    CM_PART_TEXT,
    CM_PART_IMAGE_URL,
    CM_PART_IMAGE_DATA,
    CM_PART_AUDIO_URL,
    CM_PART_AUDIO_DATA,
    CM_PART_VIDEO_URL,
    CM_PART_VIDEO_FRAME,
    CM_PART_FILE_URL,
    CM_PART_FILE_DATA,
    CM_PART_THINKING,
    CM_PART_REFUSAL,
    CM_PART_JSON
} cm_part_type_t;

typedef struct {
    cm_str_view_t url;
    cm_str_view_t detail;   /* auto / low / high */
} cm_media_url_part_t;

typedef struct {
    cm_str_view_t mime_type;
    cm_bytes_view_t bytes;
} cm_media_data_part_t;

typedef struct {
    cm_str_view_t text;
    cm_str_view_t signature;   /* Required for Anthropic/Gemini multi-turn */
} cm_thinking_part_t;

typedef struct {
    uint32_t struct_size;
    cm_part_type_t type;
    union {
        cm_str_view_t text;           /* TEXT, REFUSAL, JSON */
        cm_media_url_part_t media_url;
        cm_media_data_part_t media_data;
        cm_thinking_part_t thinking;
    } as;
} cm_content_part_t;

typedef struct {
    uint32_t struct_size;
    cm_role_t role;
    cm_str_view_t name;
    const cm_content_part_t* parts;
    size_t part_count;
} cm_message_t;
```

### 3.5 Request & Options

```c
typedef struct {
    uint32_t struct_size;
    cm_str_view_t name;
    cm_str_view_t description;
    cm_str_view_t parameters_json_schema;
    bool strict;
} cm_tool_t;

typedef enum {
    CM_TOOL_CHOICE_AUTO = 0,
    CM_TOOL_CHOICE_NONE = 1,
    CM_TOOL_CHOICE_REQUIRED = 2,
    CM_TOOL_CHOICE_NAMED = 3
} cm_tool_choice_type_t;

typedef struct {
    uint32_t struct_size;
    bool has_temperature;
    double temperature;
    bool has_top_p;
    double top_p;
    bool has_max_output_tokens;
    int64_t max_output_tokens;
    bool has_frequency_penalty;
    double frequency_penalty;
    bool has_presence_penalty;
    double presence_penalty;
    bool has_seed;
    uint64_t seed;
    const cm_str_view_t* stop_sequences;
    size_t stop_sequence_count;
} cm_generation_options_t;

typedef struct {
    uint32_t struct_size;
    cm_str_view_t model_id;
    const cm_message_t* messages;
    size_t message_count;
    const cm_tool_t* tools;
    size_t tool_count;
    cm_tool_choice_type_t tool_choice;
    cm_generation_options_t options;
    cm_str_view_t response_format_json;
    cm_str_view_t provider_options_json; /* namespaced: openai.*, anthropic.* */
} cm_chat_request_t;
```

### 3.6 Response

```c
typedef enum {
    CM_FINISH_STOP,
    CM_FINISH_LENGTH,
    CM_FINISH_TOOL_CALL,
    CM_FINISH_CONTENT_FILTER,
    CM_FINISH_ERROR,
    CM_FINISH_UNKNOWN
} cm_finish_reason_t;

typedef struct {
    uint64_t prompt_tokens;
    uint64_t completion_tokens;
    uint64_t total_tokens;
    uint64_t reasoning_tokens;
    uint64_t cached_tokens;
    bool available;
} cm_usage_t;

typedef struct {
    char* id;
    char* object;
    int created;
    char* model;
    cm_message_t* choices;
    size_t choices_count;
    cm_usage_t usage;
} cm_chat_response_t;
```

---

## 4. Endpoint & Provider Model

### 4.1 Endpoint Configuration

```c
typedef struct {
    uint32_t struct_size;
    cm_str_view_t id;           /* Unique within client */
    cm_str_view_t base_url;     /* e.g. https://api.openai.com/v1 */
    cm_protocol_t protocol;
    cm_str_view_t (*credential_provider)(void* userdata);
    void* credential_userdata;
    int64_t connect_timeout_ms;
    int64_t request_timeout_ms;
    int64_t stream_idle_timeout_ms;
    bool verify_tls;
    bool has_proxy;
    cm_str_view_t proxy_url;
} cm_endpoint_config_t;
```

### 4.2 Model Configuration

```c
typedef struct {
    uint32_t struct_size;
    cm_str_view_t id;           /* SDK-internal model ID */
    cm_str_view_t endpoint_id;
    cm_str_view_t remote_model; /* Actual model name at provider */
    cm_capabilities_t capabilities;
    int64_t context_window;
    int64_t max_output_tokens;
} cm_model_config_t;
```

---

## 5. Public API (Stable C ABI)

### 5.1 Client Lifecycle

```c
typedef struct cm_client cm_client_t;

/**
 * @brief Create a client. Zero-configuration is allowed.
 */
cm_client_t* cm_client_create(const cm_client_config_t* cfg, cm_error_t* error);

/**
 * @brief Start the client (freeze endpoint/model registry).
 */
cm_status_t cm_client_start(cm_client_t* client, cm_error_t* error);

/**
 * @brief Destroy the client and all associated resources.
 */
void cm_client_destroy(cm_client_t* client);
```

### 5.2 Chat (Sync & Stream)

```c
cm_status_t cm_chat(cm_client_t* client,
                    const cm_chat_request_t* req,
                    cm_cancel_token_t* cancel,
                    cm_chat_response_t** response,
                    cm_error_t* error);

cm_status_t cm_chat_stream(cm_client_t* client,
                           const cm_chat_request_t* req,
                           cm_cancel_token_t* cancel,
                           cm_event_callback_fn cb,
                           void* userdata,
                           cm_error_t* error);
```

### 5.3 Streaming Events (1-to-N Emission)

```c
typedef enum {
    CM_EVENT_START,
    CM_EVENT_TEXT_DELTA,
    CM_EVENT_THINKING_DELTA,
    CM_EVENT_TOOL_CALL_START,
    CM_EVENT_TOOL_CALL_DELTA,
    CM_EVENT_TOOL_CALL_READY,
    CM_EVENT_USAGE,
    CM_EVENT_FINISH,
    CM_EVENT_ERROR
} cm_event_type_t;

typedef struct {
    cm_event_type_t type;
    union {
        cm_str_view_t text;              /* CM_EVENT_TEXT_DELTA */
        cm_tool_call_t tool_call_delta;  /* CM_EVENT_TOOL_CALL_DELTA */
        int64_t usage_tokens;            /* CM_EVENT_USAGE */
        struct { cm_finish_reason_t reason; } finish;
        cm_error_t error;                /* CM_EVENT_ERROR */
    } as;
} cm_event_t;

typedef cm_stream_action_t (*cm_event_callback_fn)(const cm_event_t* event, void* userdata);
```

---

## 6. Error Strategy & Retry Policy

### 6.1 Error Classification

| Code | Meaning | Retry? |
|------|---------|--------|
| 400 | Invalid argument | No |
| 401/403 | Auth failure | Refresh or fix |
| 404 | Model/endpoint not found | No |
| 408 | Connect timeout | Yes (if not sent) |
| 429 | Rate limit | Yes (exponential backoff, max 30s) |
| 500/502/503/504 | Server error | Yes (with jitter) |
| TLS error | Cert validation | No |

### 6.2 Retry Rules

- Only retry **send-before** failures (DNS, TCP, TLS).
- Never retry after partial streaming output.
- Backoff: `delay = min(100ms * 2^attempt + jitter, 30s)`.
- Default max attempts: 3, max total time: 60s.

### 6.3 Security

- API keys zeroed via `memset_explicit()` after header construction.
- TLS verification enabled by default.
- No sensitive data in logs or error messages.

---

## 7. Memory Ownership

| Object | Allocated by | Freed by | Lifetime |
|--------|--------------|----------|----------|
| `cm_client_t` | `cm_client_create()` | `cm_client_destroy()` | Entire SDK lifecycle |
| `cm_chat_request_t` | Caller | SDK copies what it needs | May be freed after call/completion |
| `cm_chat_response_t` | SDK | `cm_chat_response_destroy()` | After consumer done |
| `cm_error_t` | Call stack | `cm_error_cleanup()` | Per call |
| `cm_event_t.as` variants | SDK transient | Not owned | Callback only |
| `cancel_token_t` | `cm_cancel_token_create()` | `cm_cancel_token_destroy()` | Caller controlled |

---

## 8. Project Layout

```
cmod/
├─ CMakeLists.txt
├─ README.md
├─ LICENSE
├─ include/cmod/
│  ├─ cmod.h           # Convenience umbrella
│  ├─ cm_types.h       # Common typedefs
│  ├─ cm_error.h       # Error handling
│  ├─ cm_client.h      # Client lifecycle
│  ├─ cm_config.h      # Endpoint/Model config
│  ├─ cm_request.h     # Request struct
│  ├─ cm_response.h    # Response struct
│  ├─ cm_cancel.h      # Cancellation token
│  ├─ cm_stream.h      # Streaming events
│  ├─ cm_tool.h        # Tool calling
│  └─ cm_allocator.h   # Optional custom allocator
├─ src/
│  ├─ core/
│  │  ├─ cm_client.c
│  │  ├─ cm_error.c
│  │  └─ cm_config.c
│  ├─ providers/
│  │  └─ openai_chat.c
│  ├─ transport/
│  │  └─ curl_http.c
│  └─ stream/
│     └─ sse_parser.c
├─ third_party/
│  └─ yyjson/
├─ examples/
│  └─ basic_chat.c
├─ tests/
│  └─ ...
└─ docs/superpowers/specs/...
```

---

## 9. Implementation Plan Summary

| Phase | Features | Exit Criteria |
|-------|----------|---------------|
| 0 | Design freeze, doc review | RFC consensus |
| 1 | OpenAI-compatible Chat, SSE, tools, cancel, error | Pass unit+integration tests |
| 2 | Anthropic, Gemini adapters | Protocol mapping validated |
| 3 | Tool streaming assembly | Multi-tool output correct |
| 4 | Embedding, Rerank, Audio | All core tasks covered |
| 5 | Async mode, libuv bridge | High-concurrency benchmark |

---

## 10. Build Options

```cmake
option(CMODEL_BUILD_SHARED "Build shared library" ON)
option(CMODEL_BUILD_STATIC "Build static library" ON)
option(CMODEL_BUILD_TESTS "Build tests" ON)
option(CMODEL_BUILD_EXAMPLES "Build examples" ON)
```

---

## 11. References

- OpenAI API: https://platform.openai.com/docs/api-reference
- Anthropic Messages: https://docs.anthropic.com/en/api/messages
- Gemini API: https://ai.google.dev/api/generate-content
- libcurl: https://curl.se/libcurl/
- yyjson: https://github.com/ibireme/yyjson