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

**Infrastructure**
- 13 unit tests (CTest), examples: `basic_chat`, `stream_chat`
- README, CHANGELOG, LICENSE (MIT), design spec + implementation plan
