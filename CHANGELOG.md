# Changelog

All notable changes to `cmodel` will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.0] - 2026-12-09

### Added
- Unified C11/C++11 public API (`include/cmodel/*.h`) with ISO C23 internal implementation and strict `-fvisibility=hidden` symbol hygiene (`cm_*` only).
- Synchronous, streaming (SSE/NDJSON), and asynchronous (`cm_client_poll()` standalone polling and optional `libuv` bridge `cmodel_uv`) inference APIs for Chat, Embeddings, and Rerank.
- Protocol adapters for **OpenAI Chat Completions**, **OpenAI Responses**, **Anthropic Messages**, **Google Gemini**, **Alibaba DashScope Native**, and **Ollama Native**.
- Full custom allocator propagation (`cm_allocator_t` + `yyjson_alc`), request deep-copy isolation for async execution, and atomic cancellation tokens (`cm_cancel_token_t` / `cm_request_cancel()`).
- Cross-platform `cm_secure_zero()` credential and header scrubbing wrapper (`memset_explicit` / `explicit_bzero` / `memset_s` / `SecureZeroMemory` / volatile fallback).
- Resilient retry orchestration respecting `Retry-After` (delta-seconds & IMF-fixdate), total retry budget (`retry_total_budget_ms`), pre-emit streaming retry safety, quota non-retry (`CM_ERR_QUOTA`), Anthropic HTTP 529 retry, and cancellable sync backoff.
- Hardened libcurl transport (`CURLOPT_NOSIGNAL`, `http,https` protocol allowlist, opt-in redirects defaulting to disabled, non-streaming gzip/deflate/br/zstd decompression, shared mutex-locked `CURLSH` DNS/TLS cache).
- Six runnable examples (`examples/`), CI matrix (Debug/Release/ASAN/UBSAN/TSAN/trimmed/static/shared), and 9 unit/compat/provider/fixture/integration/concurrency test suites.
