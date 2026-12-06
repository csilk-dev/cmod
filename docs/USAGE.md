# cmod Usage Guide

cmod is a universal C11 SDK for LLM APIs (OpenAI-compatible, Anthropic
Messages, Google Gemini) plus embeddings and reranking. Single JSON engine
(vendored yyjson), spec-compliant SSE parser, retry with `Retry-After`,
curl-multi async, sanitizers and fuzzing in CI.

## Build & install

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # 19 tests incl. e2e vs mock server
sudo cmake --install build                   # or use the build tree directly
```

Consume from CMake:

```cmake
find_package(cmod REQUIRED)
target_link_libraries(your_app PRIVATE cmod::cmod)
```

or via pkg-config: `pkg-config --cflags --libs cmod`.

Build variants: `-DUSE_ASAN=ON` / `-DUSE_TSAN=ON` (sanitizers),
`-DCMODEL_BUILD_FUZZ=ON` (libFuzzer targets, clang),
`-DCMODEL_BUILD_COVERAGE=ON` (gcov), `-DCMODEL_BUILD_DOCS=ON` (Doxygen).

## 30-second quickstart

```c
#include <cmod/cmod.h>

cm_error_t err; cm_error_init(&err, NULL);
cm_client_config_t cfg; cm_client_config_init(&cfg);
cm_client_t* client = cm_client_create(&cfg, &err);

cm_endpoint_config_t ep; cm_endpoint_config_init(&ep);
ep.id          = CM_STR_LIT("openai");
ep.base_url    = CM_STR_LIT("https://api.openai.com/v1");
ep.api_key     = CM_STR_LIT("sk-...");
ep.protocol    = CM_PROTOCOL_OPENAI_CHAT;
cm_client_add_endpoint(client, &ep, &err);

cm_model_config_t m; cm_model_config_init(&m);
m.id = CM_STR_LIT("gpt4o"); m.endpoint_id = CM_STR_LIT("openai");
m.remote_model = CM_STR_LIT("gpt-4o");
cm_client_add_model(client, &m, &err);

cm_content_part_t part; cm_content_part_init(&part);
part.type = CM_PART_TEXT; part.as.text = CM_STR_LIT("Hello!");
cm_message_t msg; cm_message_init(&msg);
msg.role = CM_ROLE_USER; msg.parts = &part; msg.part_count = 1;

cm_chat_request_t req; cm_chat_request_init(&req);
req.model_id = CM_STR_LIT("gpt4o"); req.messages = &msg; req.message_count = 1;

cm_chat_response_t* resp = NULL;
if (cm_chat(client, &req, NULL, &resp, &err) == CM_OK) {
    printf("%.*s\n", (int)resp->choices[0].parts[0].as.text.len,
           resp->choices[0].parts[0].as.text.data);
    cm_chat_response_destroy(resp);
}
cm_client_destroy(client);
```

See `examples/` for `basic_chat.c`, `stream_chat.c`, `tool_loop.c`
(agentic function-calling loop), `embed_demo.c`, `async_demo.c`.

## Providers

| Protocol | Enum | Notes |
|---|---|---|
| OpenAI Chat Completions | `CM_PROTOCOL_OPENAI_CHAT` | o-series: set `options.has_max_completion_tokens` + `has_reasoning_effort` |
| Anthropic Messages | `CM_PROTOCOL_ANTHROPIC_MESSAGES` | set `ep.api_version` (default `2023-06-01`) |
| Gemini generateContent | `CM_PROTOCOL_GEMINI_GENERATE` | API key sent as `x-goog-api-key`; streaming via `:streamGenerateContent?alt=sse` |

All three support sync `cm_chat()` and streaming `cm_chat_stream()`.
Embeddings (`cm_embed`) and rerank (`cm_rerank`) use OpenAI-compatible
endpoints (Cohere-style rerank schema supported).

## Streaming

```c
cm_stream_action_t on_event(const cm_event_t* ev, void* ud) {
    if (ev->type == CM_EVENT_TEXT_DELTA)
        fwrite(ev->as.text.data, 1, ev->as.text.len, stdout);
    if (ev->type == CM_EVENT_FINISH) /* ev->as.finish.reason */
    if (ev->type == CM_EVENT_TOOL_CALL_READY) /* assembled tool call */
    if (ev->type == CM_EVENT_USAGE) /* ev->as.usage */
    return CM_STREAM_CONTINUE; /* or CM_STREAM_STOP to abort */
}
req.stream = 1;
cm_chat_stream(client, &req, NULL, on_event, NULL, &err);
```

`cm_event_t.sse_event` carries the SSE `event:` field (Anthropic named events).

## Error handling

`cm_error_t` gives you: `code` (CM_ERR_*), `http_status`, `message`,
`provider_code` (e.g. `rate_limit_exceeded`), `request_id`,
`retry_after_ms`, `retryable`. Retries (default 3) happen automatically on
408/429/5xx/network/timeout, honoring `Retry-After`, with exponential
backoff capped at 30 s.

## Reliability: retry, Retry-After, failover

- Every sync API (`cm_chat`, `cm_embed`, `cm_rerank`) retries transient
  failures (408/429/5xx/network/timeout) with exponential backoff, honoring
  the server's `Retry-After` header (capped at 5 min; backoff itself capped
  at 30 s). Default `max_retries = 3`, configurable per client.
- **Endpoint failover** (default on, `cfg.failover`): if the model's
  endpoint fails, the call automatically fails over to other registered
  endpoints with the same protocol, in registration order. Disable with
  `cfg.failover = false`.
- **Streaming** retries/fails over only when the failure happened *before
  the first event* was delivered — once partial output reached your
  callback, retrying would duplicate content, so the error is returned
  immediately instead.

## C++ compatibility

All public headers are `extern "C"`-guarded and compile as C++ (verified by
`test_cpp_headers`, built when tests are enabled). Link against `cmod::cmod`
from a C++ CMake target as usual.

## Observability

```c
cfg.log_fn = my_log;          /* cm_log_fn: DEBUG/INFO/WARN/ERROR */
cfg.metrics_fn = my_metrics;  /* once per API call: op, attempts,
                                 duration_ms, http_status, status */
```

## Transport: connection pool, HTTP/2, limits

The HTTP client keeps a **pool of 4 reusable curl easy handles** guarded by a
mutex — concurrent threads each get their own handle (curl easy handles are
not thread-safe), and idle handles keep their TCP/TLS connection alive
(keep-alive). Measured against the local mock server: **~2.5x higher
throughput** than one-shot connections (696 vs 280 req/s, 300 requests).
`TCP_NODELAY` is set to avoid Nagle stalls; HTTP/2 is negotiated via ALPN on
HTTPS (`prefer_http2`, default on). Limits: `max_request_bytes` (default
32 MB) and `max_response_bytes` (default 64 MB) both abort with
`CM_ERR_TOO_LARGE`.

## Transport hardening

`cm_http_client_create_ex(&cfg)` accepts TLS verify on/off, CA path,
proxy, redirect following, user agent, timeouts, and a response size cap
(default 64 MB → `CM_ERR_TOO_LARGE`). Connections are reused (keep-alive).
API keys are `explicit_bzero`'d on client destroy.

## Async

`cm_chat_async` / `cm_embed_async` / `cm_rerank_async` queue on a curl-multi
handle; drive with `cm_client_poll(client, timeout_ms)`; check
`cm_client_pending_count()`. Cancel sync/streaming calls with a
`cm_cancel_token_t` (C11 atomics, thread-safe).

## Testing

19 CTest tests including an end-to-end suite (`test_e2e_mock`) that forks a
local Python mock server (`tests/mock_server.py`) and exercises real HTTP:
auth headers, SSE streaming for all 3 providers, tool-call assembly, embed,
rerank, 429+Retry-After, size cap, timeout. Fuzz targets: `fuzz_sse`,
`fuzz_provider_sse` (libFuzzer). CI runs 6 build/sanitizer combos,
cppcheck, fuzz, coverage (gcovr), and package-install smoke tests.
