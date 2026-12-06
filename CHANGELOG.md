# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- Transport hardening: response size cap (`CM_ERR_TOO_LARGE`, default 64 MB),
  `CURLOPT_NOSIGNAL`, `cm_http_client_create_ex()` with TLS verify/CA/proxy/
  redirects/user-agent/timeouts, `cm_http_response_header()`, connection reuse
- `Retry-After` (delta-seconds or HTTP-date) parsed by all adapters into
  `error->retry_after_ms`; client retry loop honors it before backoff
- API keys `explicit_bzero`'d on registry cleanup
- Observability: `cm_log_fn` + `cm_metrics_fn` on `cm_client_config_t`
  (`cm_request_metrics_t`: op, attempts, duration_ms, http_status, status)
- Async embed/rerank: `cm_embed_async()` / `cm_rerank_async()`; async decoding
  reuses the exact sync provider decoders (`cm_openai_decode_*_body`)
- OpenAI o-series: `max_completion_tokens` + `reasoning_effort` generation options
- Structured provider errors: `error->provider_code` and `error->request_id`
  populated by all adapters via `cm_fill_error_details()`
- `cm_test_openai_sse_stream()` hook; `examples/tool_loop.c` agentic
  function-calling loop; `docs/USAGE.md`
- Tests: `test_hardening`, `test_e2e_mock` (local Python mock server, real HTTP
  for all 3 providers + embed/rerank + 429 + size cap + timeout), 19 total
- CI: libFuzzer job (`fuzz_sse`, `fuzz_provider_sse`), gcov coverage job,
  package-install smoke

### Added (round 3)
- Transport connection pool: 4 reusable curl easy handles + mutex/cond
  (fixes a data race when one cm_client is shared across threads — curl easy
  handles are not thread-safe); TCP_NODELAY set; HTTP/2 via ALPN on HTTPS
  (prefer_http2, default on); request body cap max_request_bytes (32 MB)
- e2e edge cases: pre-cancelled stream returns CM_ERR_CANCELLED without
  events; 40MB request body rejected by the 32MB cap (CM_ERR_TOO_LARGE);
  empty message list handled gracefully
- CI runs bench_http (60 reqs vs mock) as a smoke benchmark
- test_stress: 8 threads x 10 sync + 10 stream requests against one shared
  client + mock server (21 tests total); bench_http quantifies keep-alive
  reuse (~2.5x throughput vs one-shot clients)

### Added (round 2)
- Endpoint failover: `cm_client_config_t.failover` (default true) — when the
  model's endpoint fails, calls automatically try other registered endpoints
  of the same protocol (registration order); `collect_endpoints()` helper
- `cm_chat_stream` now supports pre-first-event retry + failover via a
  guard callback (never retries after partial output was delivered)
- C++ header compatibility test (`test_cpp_headers.cpp`, 20 tests total)
- Doxygen: all public structs documented; `CMODEL_BUILD_DOCS=ON` builds clean
  HTML API docs

### Fixed
- OpenAI `[DONE]` no longer emits a duplicate FINISH when the stream already
  carried `finish_reason`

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

**Provider conformance (official API docs)**
- OpenAI Chat: content parts (text/image_url/data-URL), tool_calls round-trip,
  tool_choice named, frequency/presence penalty, stream_options.include_usage,
  error body {error:{message}}, finish_reason + tool_calls decode
- Anthropic Messages: system→top-level, content blocks (text/image/tool_use/
  tool_result), tools input_schema, tool_choice auto/any/tool, stop_sequences,
  stop_reason + input/output_tokens; streaming via named SSE events
- Gemini generateContent: x-goog-api-key header, parts (text/inlineData/
  fileData/functionCall/functionResponse), functionDeclarations + toolConfig mode,
  generationConfig camelCase, usageMetadata/thoughtsTokenCount;
  streaming via :streamGenerateContent?alt=sse
- Cohere Rerank: return_documents, results[]{index,relevance_score},
  meta.billed_units
- cm_chat_stream routes all 3 protocols (was OpenAI-only)
- SSE parser exposes event: field as cm_event_t.sse_event
- 17/17 tests incl. test_provider_stream with official doc payloads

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
