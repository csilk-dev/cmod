# cmod — Universal C Language Model Adapter SDK

Lightweight, embeddable C SDK for unified access to multiple AI model providers (OpenAI Chat, Anthropic Messages, Google Gemini, OpenAI-compatible endpoints). Public API is C11 / C++ compatible (`extern "C"`).

## Facts

- Language: C11 (`-std=c11 -Wall -Wextra -Wpedantic`); CMake ≥ 3.21
- Version: `0.1.0`
- Required: libcurl (`find_package(CURL REQUIRED)`)
- Vendored: `third_party/yyjson/` (yyjson `.c` + `.h`, MIT, upstream ibireme/yyjson)
- Outputs: `libcmod.a` + `libcmod.so` (both on by default)
- Tests: CTest; `assert()` always enabled (`-UNDEBUG`)
- Sanitizers: `-DUSE_ASAN=ON` / `-DUSE_TSAN=ON`
- Format: clang-format (`check-format` / `format`)
- Package: `find_package(cmod)` + `cmod.pc`

## Layout

```
include/cmod/   # public headers (cmod.h umbrella, cm_*.h)
src/core/       # client, config, error, request, response, tool, allocator, async, embed
src/providers/  # openai, anthropic, gemini adapters + json_writer.h (yyjson wrappers)
src/transport/  # curl_http.c (libcurl buffered + streaming)
src/stream/     # SSE parser, cancel token, tool-call assembly
tests/          # CTest suite + bench_sse (manual)
examples/       # basic_chat, stream_chat, embed_demo, async_demo
```

## Build & test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

| CMake option | Default | Description |
|---|---|---|
| `CMODEL_BUILD_SHARED` | ON | Build shared lib |
| `CMODEL_BUILD_STATIC` | ON | Build static lib |
| `CMODEL_BUILD_TESTS` | ON | Build & register CTest |
| `CMODEL_BUILD_EXAMPLES` | ON | Build examples |

Consume: `find_package(cmod REQUIRED)` → `target_link_libraries(myapp PRIVATE cmod::cmod)`

## Coding conventions

1. **Strings:** public APIs use `cm_str_view_t` (non-owning). Literals via `CM_STR_LIT("...")`, C strings via `cm_str_from_cstr()`.
2. **Versioning:** every config/request/response struct starts with `uint32_t struct_size`; `*_init()` sets it to `sizeof(...)`; validate at entry points.
3. **Errors:** all functions return `cm_status_t` (`CM_OK = 0`) or `NULL` on failure; pass `cm_error_t* error` for details; `cm_error_init()` / `cm_error_cleanup()`.
4. **Ownership:** view data must outlive the call; internally stored strings are `strdup`'d and freed by destroy functions (`cm_client_destroy`, `cm_chat_response_destroy`, `cm_tool_cleanup`).
5. **Opaque handles:** `cm_client_t`, `cm_http_client_t`, `cm_cancel_token_t`, `cm_sse_parser_t` — create/destroy via provided functions.
6. **Headers:** guard `CMOD_CM_<NAME>_H`, wrap in `extern "C"`, never `#include "yyjson.h"` in public headers.
7. **Tests:** register each with `add_test(...)`; OOM tests use `-Wl,--wrap=malloc/calloc/realloc`; thread tests link `Threads::Threads`.

## Key entry points

- `cm_client_create()` / `cm_client_destroy()`, `cm_client_add_endpoint()`, `cm_client_add_model()`, `cm_client_start()`
- `cm_chat()` (sync) → `cm_chat_response_t`; `cm_chat_stream()` (SSE) → `cm_event_t` callback
- `cm_chat_async()` / `cm_client_poll()` (curl-multi)
- `cm_embed()` / `cm_rerank()`
- `cm_http_post()` / `cm_http_post_stream()`
- `cm_cancel_token_*()`, `cm_error_*()`

## Adding a provider

1. Add `include/cmod/cm_<provider>.h` (adapter declarations).
2. Add `src/providers/<provider>_<op>.c` using yyjson via `json_writer.h`.
3. Add source to `CMODEL_SOURCES` in `CMakeLists.txt`; add test in `tests/CMakeLists.txt`.

## Commit conventions

Conventional Commits: `<type>(<scope>): <short summary>` — imperative, lowercase, under 72 chars, no trailing period.

Types: `feat`, `fix`, `docs`, `refactor`, `perf`, `test`, `build`/`ci`, `chore`.
Scopes (examples): `core`, `transport`, `stream`, `providers`, `openai`, `anthropic`, `gemini`, `build`, `tests`, `examples`.

Never commit `build/` (gitignored); never vendor generated files.
