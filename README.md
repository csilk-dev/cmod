# cmodel

`cmodel` is a general-purpose C23 unified adapter SDK (`v0.1.0`) for multi-model LLM inference, embedding, and rerank services:

- **Public Headers**: `include/cmodel/*.h` strictly conforms to a **C11 / C++11 (`extern "C"`)** compatible subset (`#include <cmodel/cmodel.h>` or `#include "cmodel.h"`).
- **Internal Implementation**: ISO C23 (`-std=c23`), built with `-fvisibility=hidden` so only `CM_API` symbols are exported.
- **Core Dependencies**: `libcurl`, `yyjson`, and `Threads`; optional `cmodel_uv` static bridge for `libuv` event loops (the core library has zero dependency on `libuv`).

---

## 1. Quick Start

### Build and Test

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCMODEL_WITH_LIBUV=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Install and Downstream Integration

```bash
cmake --install build --prefix /usr/local
```

**CMake (`find_package`)**:

```cmake
find_package(cmodel REQUIRED)
target_link_libraries(your_app PRIVATE cmodel::cmodel)
# If CMODEL_WITH_LIBUV=ON and using cm_uv_attach:
# target_link_libraries(your_app PRIVATE cmodel::cmodel_uv)
```

**pkg-config**:

```bash
cc app.c $(pkg-config --cflags --libs cmodel) -o app
# If using the libuv bridge:
cc app.c $(pkg-config --cflags --libs cmodel-uv) -o app
```

---

## 2. CMake Build Options

| Option | Default | Description |
| :--- | :---: | :--- |
| `CMODEL_BUILD_SHARED` | `ON` | Build shared library `cmodel` |
| `CMODEL_BUILD_STATIC` | `ON` | Build static library `cmodel_static` |
| `CMODEL_BUILD_OPENAI` | `ON` | Build OpenAI Chat adapter |
| `CMODEL_BUILD_OPENAI_RESPONSES` | `ON` | Build OpenAI Responses adapter |
| `CMODEL_BUILD_ANTHROPIC` | `ON` | Build Anthropic Messages adapter |
| `CMODEL_BUILD_GEMINI` | `ON` | Build Gemini GenerateContent adapter |
| `CMODEL_BUILD_DASHSCOPE` | `ON` | Build DashScope Native adapter |
| `CMODEL_BUILD_OLLAMA` | `ON` | Build Ollama Native adapter |
| `CMODEL_WITH_LIBUV` | `OFF` | Build optional `cmodel_uv` static bridge library |
| `CMODEL_BUILD_TESTS` | `ON` | Build unit / compat / integration / concurrency / fixture tests |
| `CMODEL_BUILD_EXAMPLES` | `ON` | Build `examples/` sample programs |
| `CMODEL_BUILD_BENCHMARKS` | `OFF` | Build `tests/benchmark/` micro-benchmarks |
| `CMODEL_ENABLE_FUZZ` | `OFF` | Build `tests/fuzz/` libFuzzer targets (Clang required) |
| `CMODEL_ENABLE_ASAN` / `UBSAN` / `TSAN` | `OFF` | Enable the corresponding sanitizer |

---

## 3. Protocol and Capability Matrix (v0.1.0)

| Protocol (`cm_protocol_t`) | Sync / Stream Chat | Async (`poll` / `cmodel_uv`) | Embedding (Sync / Async) | Rerank (Sync / Async) | Stream Framing |
| :--- | :---: | :---: | :---: | :---: | :--- |
| `CM_PROTOCOL_OPENAI_CHAT` | Supported | Supported | Supported | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_ANTHROPIC` | Supported | Supported | `CM_ERR_UNSUPPORTED` | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_GEMINI` | Supported | Supported | Supported | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_DASHSCOPE` | Supported | Supported | Supported | Supported | SSE |
| `CM_PROTOCOL_OLLAMA` | Supported | Supported | Supported | `CM_ERR_UNSUPPORTED` | NDJSON |
| `CM_PROTOCOL_OPENAI_RESPONSES` | Supported | Supported | `CM_ERR_UNSUPPORTED` | `CM_ERR_UNSUPPORTED` | SSE |

> **Multimodal & Reserved Capabilities**: Chat adapters cover `CM_PART_TEXT`, `CM_PART_THINKING` (including Anthropic/Gemini multi-turn `signature`), `CM_PART_IMAGE_URL`, `CM_PART_IMAGE_DATA`, as well as `CM_PART_FILE_DATA`, `CM_PART_FILE_URL` (PDF documents), and `CM_PART_AUDIO_DATA` / `CM_PART_AUDIO_URL` inputs across OpenAI Chat, OpenAI Responses, Anthropic, and Gemini, guarded by `CM_CAP_FILE_INPUT` / `CM_CAP_AUDIO_INPUT` / `CM_CAP_VIDEO_INPUT` capability checks. `CM_CAP_AUDIO_OUTPUT`, `CM_CAP_IMAGE_GEN`, and `CM_PART_VIDEO_FRAME` remain reserved future ABI placeholders.

---

## 4. Thread Safety, Ownership, and Security Contracts

1. **Client Lifecycle & Concurrency Model**:
   - `cm_client_add_endpoint` and `cm_client_add_model` must be called before `cm_client_start()`; endpoint and model tables are dynamically sized and frozen read-only after `start()`.
   - **Synchronous APIs** (`cm_chat`, `cm_chat_stream`, `cm_embeddings`, `cm_rerank`) are thread-safe across concurrent threads on a started `cm_client_t` (`CURLSH` connection pool callbacks are mutex-protected).
   - **Asynchronous APIs** (`cm_chat_async`, `cm_chat_stream_async`, `cm_embeddings_async`, `cm_rerank_async`) support two mutually exclusive drivers:
     1) **Standalone built-in polling (no `libuv`)**: without calling `cm_uv_attach`, invoke `cm_client_poll(client, timeout_ms, &active, &err)` from your driver thread (backed by `curl_multi_poll` + `curl_multi_wakeup`);
     2) **`libuv` event loop**: call `cm_uv_attach` to bind a `uv_loop_t` and submit requests on that loop thread; `cm_uv_detach` returns `CM_ERR_INVALID_ARGUMENT` while async requests remain active.
   - `cm_request_cancel`, `cm_request_destroy`, and `cm_cancel_token_cancel` are safe to call from any thread and immediately wake up both built-in polling and `libuv` loops.
2. **Memory & View Ownership**:
   - `cm_str_view_t` and `cm_bytes_view_t` are non-owning and not guaranteed to be NUL-terminated; caller-provided views must stay valid until a synchronous call returns (async APIs deep-copy requests internally).
   - `cm_chat_response_t`, `cm_embedding_response_t`, and `cm_rerank_response_t` are opaque handles; views/pointers returned by getters borrow from the response handle and remain valid until `*_destroy()`.
   - `cm_error_t` should be initialized on the stack with `cm_error_init()` and released with `cm_error_cleanup()`.
   - When a custom `cm_allocator_t` is configured, all internal allocations (including `yyjson_alc`, framers, request encoding, and response storage) flow exclusively through that allocator.
3. **Credential Hygiene & Transport Hardening**:
   - Secrets are fetched on demand via `cm_credential_provider_fn` and immediately scrubbed via cross-platform `cm_secure_zero()` (`memset_explicit` / `memset_s` / `explicit_bzero` / `SecureZeroMemory` / volatile fallback) after protocol header/URL injection, as well as when freeing libcurl request header lists; credentials are never persisted in `cm_error_t.raw_error_json` or provider response metadata.
   - Transport handles configure `CURLOPT_NOSIGNAL`, restrict protocols and redirect targets to `http`/`https`, disable HTTP 3xx redirect following by default (`cm_endpoint_config_t.follow_redirects = false` to avoid cross-origin header leakage and POST-to-GET downgrades), and enable automatic response decompression (`CURLOPT_ACCEPT_ENCODING = ""`) for non-streaming calls.

---

## 5. Examples, Tests, and Benchmarks

- **Examples** (`examples/`):
  - `cm_example_sync`: Synchronous chat completion
  - `cm_example_stream`: Streaming chat deltas (text + thinking)
  - `cm_example_tools`: Tool declarations and tool-call response handling
  - `cm_example_embedding_rerank`: Text embedding and reranking
  - `cm_example_async_poll`: Standalone `cm_client_poll` async streaming chat, embedding, and rerank (zero `libuv` dependency)
  - `cm_example_async_uv`: `libuv` async chat (`CMODEL_WITH_LIBUV=ON`)
- **Test Suites** (`tests/`):
  - `unit/`: Core types, error handling, cancel tokens, SSE/NDJSON framers, transport/adapter white-box tests, and dynamic table / retry budget tests
  - `compat/`: Strict C11 (`-std=c11 -Werror`) and C++11 (`-std=c++11 -Werror`) public header compilation checks
  - `providers/` & `fixtures/`: Request/response encoding and recorded JSON/SSE/NDJSON fixture replay across all 6 protocols (verified leak-free under poison custom allocators)
  - `integration/` & `concurrency/`: Local mock HTTP server E2E tests covering retries, HTTP-date/budget limits, cross-thread cancellation, standalone `cm_client_poll`, `libuv` async, and 64-thread concurrency
- **Fuzzing & Micro-Benchmarks**:
  - `cmake -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMODEL_ENABLE_FUZZ=ON`
  - `cmake -B build-bench -DCMAKE_BUILD_TYPE=Release -DCMODEL_BUILD_BENCHMARKS=ON`
