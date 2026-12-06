# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.0] - 2026-12-05

### Added

**Phase 0-1: Foundation & OpenAI-compatible Chat**
- Project foundation: CMake build system, static + shared libraries
- Core types: `cm_str_view_t`, `cm_bytes_view_t`, `CM_STR_LIT` macro
- Unified error model: `cm_error_t`, `cm_status_t`, `cm_strerror()`
- HTTP transport: `cm_http_post()` (buffered) and `cm_http_post_stream()` (chunked)
- SSE parser: `cm_sse_parser_feed()` with cross-chunk line buffering
- OpenAI Chat Completions adapter: sync + streaming (SSE)
- Client core: endpoint/model registry, retry with exponential backoff, cancel tokens
- Chat API: `cm_chat()` (sync), `cm_chat_stream()` (SSE event callbacks)
- Tool calling: `cm_tool_t` with setters, encoded into provider JSON

**Phase 2: Multi-provider adapters**
- `cm_protocol_t`: OPENAI_CHAT, ANTHROPIC_MESSAGES, GEMINI_GENERATE
- Anthropic Messages API adapter (system field, x-api-key, max_tokens)
- Gemini generateContent API adapter (systemInstruction, generationConfig)
- Protocol-based routing in `cm_chat()`

**Phase 3: Tool streaming assembly**
- `cm_tool_assembler`: accumulates tool_call deltas by index across SSE chunks
- Events: TOOL_CALL_START / TOOL_CALL_DELTA / TOOL_CALL_READY
- Supports up to 16 parallel tool calls

**Phase 4: Embedding & Rerank**
- `cm_embed()` / `cm_rerank()` API with request/response types
- OpenAI-compatible `/embeddings` and `/rerank` endpoints

**Phase 5: Async mode**
- `cm_chat_async()` + `cm_client_poll()` using curl-multi
- Non-blocking concurrent requests with completion callbacks

**Infrastructure & hardening**
- 16 unit tests (CTest) + 1 benchmark, all passing under Debug/Release, ASan+UBSan, TSan
- Examples: `basic_chat`, `stream_chat`, `embed_demo`, `async_demo`
- Sanitizer CMake options (`USE_ASAN`, `USE_TSAN`), clang-format + `check-format` target
- CI workflow (GitHub Actions): matrix build, format check, cppcheck, ctest
- CMake package export (`find_package(cmod)`) + pkg-config (`cmod.pc`)
- OOM fault-injection tests via linker `--wrap=malloc`
- Thread-safe cancel token (C11 atomics, TSan-verified)
- Spec-compliant SSE parser (multi-line data join, event/id fields, CRLF)
- Security: `explicit_bzero()` on auth headers, NUL-safe URL/body handling
- SSE parser benchmark: ~136 MB/s (Release)
- README, CHANGELOG, LICENSE (MIT), Doxyfile, design spec + implementation plan
