# cmod – Universal C Language Model Adapter SDK

A lightweight, embeddable C SDK for unified access to multiple AI model providers
(OpenAI, Anthropic, Google Gemini, and any OpenAI-compatible endpoint).

## Features

- **Multi-provider** — OpenAI Chat, Anthropic Messages, Gemini generateContent
- **Unified Chat API** — single `cm_chat()` / `cm_chat_stream()` for all providers
- **Streaming (SSE)** — incremental event callbacks: `TEXT_DELTA`, `TOOL_CALL_*`, `USAGE`, `FINISH`
- **Tool calling** — unified tool definitions + streaming tool-call assembly (up to 16 parallel calls)
- **Embedding & Rerank** — `cm_embed()` / `cm_rerank()` via OpenAI-compatible endpoints
- **Async mode** — `cm_chat_async()` + `cm_client_poll()` with curl-multi for concurrent requests
- **Endpoint/Model registry** — configure multiple providers, route by model ID and protocol
- **Retry with backoff** — automatic exponential backoff on transient errors
- **Cancellation** — cooperative cancel tokens for long-running requests
- **Clean error model** — structured `cm_error_t` with HTTP status, retry hints
- **C11 compatible** — public headers work with C11 and C++ (extern "C")

## Quick Start

```c
#include <cmod/cmod.h>
#include <stdio.h>

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);

    cm_client_config_t cfg = {0};
    cm_client_config_init(&cfg);
    cm_client_t* client = cm_client_create(&cfg, &err);

    cm_endpoint_config_t ep = {0};
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");
    ep.api_key = CM_STR_LIT("sk-...");
    cm_client_add_endpoint(client, &ep, &err);

    cm_model_config_t model = {0};
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");
    cm_client_add_model(client, &model, &err);

    cm_client_start(client, &err);

    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    cm_content_part_t part = {0};
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = CM_STR_LIT("Hello!");
    msg.parts = &part;
    msg.part_count = 1;

    cm_chat_request_t req = {0};
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;

    cm_chat_response_t* resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
    if (rc == CM_OK) {
        printf("ID: %.*s\n", (int)cm_response_id(resp).len, cm_response_id(resp).data);
        cm_chat_response_destroy(resp);
    }

    cm_client_destroy(client);
    cm_error_cleanup(&err);
    return 0;
}
```

## Build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

### Options

| Option | Default | Description |
|--------|---------|-------------|
| `CMODEL_BUILD_SHARED` | ON | Build shared library (`libcmod.so`) |
| `CMODEL_BUILD_STATIC` | ON | Build static library (`libcmod.a`) |
| `CMODEL_BUILD_TESTS` | ON | Build and register tests |
| `CMODEL_BUILD_EXAMPLES` | ON | Build examples |

## Architecture

```
Application
    │
    ▼
Public API (cmod.h): cm_chat(), cm_chat_stream(), cm_chat_async(),
                     cm_embed(), cm_rerank()
    │
    ▼
Core: endpoint/model registry, retry backoff, cancel, async (curl-multi)
    │
    ▼
Provider adapters: OpenAI Chat | Anthropic Messages | Gemini generateContent
    │                     (+ embeddings, rerank, SSE tool-call assembly)
    ▼
Transport: libcurl HTTP (buffered + streaming + multi)
```

## Project Layout

```
cmod/
├─ CMakeLists.txt
├─ include/cmod/       # Public headers
├─ src/
│  ├─ core/            # client, config, error, request, response, tool, embed, async
│  ├─ providers/       # OpenAI (chat/embed), Anthropic, Gemini adapters
│  ├─ transport/       # libcurl HTTP (buffered + streaming)
│  └─ stream/          # SSE parser, cancel token, tool assembly
├─ tests/              # 13 unit tests (CTest)
├─ examples/           # basic_chat, stream_chat
└─ third_party/yyjson/ # JSON library (header + impl)
```

## Dependencies

- **libcurl** (required) — HTTP transport
- **yyjson** (vendored, header-only) — JSON parsing (optional in current build)
- C11 compiler, CMake ≥ 3.21

## License

MIT
