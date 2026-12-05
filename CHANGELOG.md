# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.0] - 2026-12-05

### Added

- Project foundation: CMake build system, static + shared libraries
- Core types: `cm_str_view_t`, `cm_bytes_view_t`, `CM_STR_LIT` macro
- Unified error model: `cm_error_t`, `cm_status_t`, `cm_strerror()`
- HTTP transport: `cm_http_post()` (buffered) and `cm_http_post_stream()` (chunked)
- SSE parser: `cm_sse_parser_feed()` with cross-chunk line buffering
- OpenAI Chat Completions adapter: sync (`openai_http_chat`) + streaming (`openai_http_chat_stream`)
- Client core: `cm_client_create/start/destroy`, endpoint/model registry, retry with exponential backoff
- Chat API: `cm_chat()` (sync), `cm_chat_stream()` (SSE event callbacks)
- Tool calling: `cm_tool_t` with `cm_tool_set_name/description/schema/strict`, encoded into OpenAI JSON
- Cancel token: `cm_cancel_token_create/cancel/is_cancelled/destroy`
- Examples: `basic_chat`, `stream_chat`
- Tests: 7 unit tests (error, types, provider, SSE parser, OpenAI chat, client registry, stream)
- Docs: design specification, implementation plan, README
