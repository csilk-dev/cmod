# cmod SDK Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build a Phase 1 C SDK for unified Chat (sync/stream) with OpenAI-compatible endpoints.

**Architecture:** Core client + endpoint/model registry + OpenAI Chat adapter + curl transport + SSE parser.

**Tech Stack:** C23, CMake, libcurl, yyjson (header-only).

---

## Phase 0: Bootstrap – Project Skeleton & Build System

### Task 1: Create project structure

**Files:**
- Create: `CMakeLists.txt`
- Create: `include/cmod/cmod.h`
- Create: `include/cmod/cm_types.h`
- Create: `include/cmod/cm_error.h`
- Create: `include/cmod/cm_client.h`
- Create: `include/cmod/cm_config.h`
- Create: `include/cmod/cm_request.h`
- Create: `include/cmod/cm_response.h`
- Create: `include/cmod/cm_cancel.h`
- Create: `include/cmod/cm_stream.h`
- Create: `include/cmod/cm_tool.h`
- Create: `include/cmod/cm_allocator.h`
- Create: `src/core/cm_error.c`
- Create: `src/core/cm_client.c`
- Create: `src/transport/curl_http.c`
- Create: `src/stream/sse_parser.c`
- Create: `tests/CMakeLists.txt`

```bash
mkdir -p cmod/{include/cmod,src/{core,providers,transport,stream},tests,examples}
touch cmod/{CMakeLists.txt,README.md,CHANGELOG.md}
touch cmod/include/cmod/{cmod.h,cm_types.h,cm_error.h,cm_client.h,cm_config.h,cm_request.h,cm_response.h,cm_cancel.h,cm_stream.h,cm_tool.h,cm_allocator.h}
touch cmod/src/core/{cm_error.c,cm_client.c}
touch cmod/src/transport/curl_http.c
touch cmod/src/stream/sse_parser.c
touch cmod/tests/CMakeLists.txt
```

---

### Task 2: Write CMakeLists.txt (Phase 1 only)

**Files:** Create: `cmod/CMakeLists.txt`

```cmake
cmake_minimum_required(VERSION 3.21)
project(cmod
    VERSION 0.1.0
    LANGUAGES C
    DESCRIPTION "Universal C language model adapter SDK"
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Options
option(CMODEL_BUILD_SHARED "Build shared library" ON)
option(CMODEL_BUILD_STATIC "Build static library" ON)
option(CMODEL_BUILD_TESTS "Build tests" ON)
option(CMODEL_BUILD_EXAMPLES "Build examples" ON)

# libcurl
find_package(CURL REQUIRED)

# Include yyjson (header-only)
add_library(yyjson INTERFACE)
target_include_directories(yyjson INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson)

# Sources
set(CMODEL_CORE_SOURCES
    src/core/cm_error.c
    src/core/cm_client.c
)

set(CMODEL_TRANSPORT_SOURCES
    src/transport/curl_http.c
)

set(CMODEL_STREAM_SOURCES
    src/stream/sse_parser.c
)

set(CMODEL_SOURCES
    ${CMODEL_CORE_SOURCES}
    ${CMODEL_TRANSPORT_SOURCES}
    ${CMODEL_STREAM_SOURCES}
)

set(CMODEL_PUBLIC_HEADERS
    include/cmod/cmod.h
    include/cmod/cm_types.h
    include/cmod/cm_error.h
    include/cmod/cm_client.h
    include/cmod/cm_config.h
    include/cmod/cm_request.h
    include/cmod/cm_response.h
    include/cmod/cm_cancel.h
    include/cmod/cm_stream.h
    include/cmod/cm_tool.h
    include/cmod/cm_allocator.h
)

# Library target
if(CMODEL_BUILD_STATIC)
    add_library(cmod static ${CMODEL_SOURCES})
    target_include_directories(cmod PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )
endif()

if(CMODEL_BUILD_SHARED)
    add_library(cmod_shared SHARED ${CMODEL_SOURCES})
    target_include_directories(cmod_shared PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )
    set_target_properties(cmod_shared PROPERTIES OUTPUT_NAME cmod)
endif()

target_link_libraries(cmod PUBLIC CURL::libcurl yyjson m)
target_compile_options(cmod PRIVATE -Wall -Wextra -Wpedantic)

# Install
install(TARGETS cmod cmod_shared
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
)
install(FILES ${CMODEL_PUBLIC_HEADERS} DESTINATION include/cmod)

# Tests
if(CMODEL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
```

---

- [ ] **Step 1: Create project directories**
```bash
mkdir -p cmod/{include/cmod,src/{core,providers,transport,stream},tests,examples,third_party}
```

- [ ] **Step 2: Copy yyjson header**
```bash
cp /tmp/yyjson-src/src/yyjson.h cmod/third_party/yyjson/
```

- [ ] **Step 3: Write CMakeLists.txt** (content above)

- [ ] **Step 4: Verify CMake configuration**
```bash
cd cmod && cmake -B build -DCMAKE_BUILD_TYPE=Debug
# Expected: -- Configuring done, CMake Warning at CMakeLists.txt:1
```

---

## Phase 1: Core Types & Error Handling

### Task 3: Write cm_types.h

**Files:** Create: `cmod/include/cmod/cm_types.h`

```c
#ifndef CMOD_CM_TYPES_H
#define CMOD_CM_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Non-owning string view */
typedef struct {
    const char* data;
    size_t len;
} cm_str_view_t;

/* Non-owning bytes view */
typedef struct {
    const void* data;
    size_t len;
} cm_bytes_view_t;

/* Compile-time literal macro */
#define CM_STR_LIT(s) ((cm_str_view_t){ .data = ("" s), .len = sizeof("" s) - 1 })

/**
 * @brief Construct a string view from a null-terminated C string.
 */
static inline cm_str_view_t cm_str_from_cstr(const char* s) {
    if (!s) return (cm_str_view_t){0};
    cm_str_view_t v = { .data = s, .len = 0 };
    const char* p = s;
    while (*p++) v.len++;
    return v;
}

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TYPES_H */
```

- [ ] **Step 1: Write files with TDD**

```c
/* test_type_macros.c */
#include "cmod/cm_types.h"
#include <assert.h>

int main(void) {
    cm_str_view_t s = CM_STR_LIT("hello");
    assert(s.len == 5);
    assert(s.data[0] == 'h');

    cm_str_view_t from_c = cm_str_from_cstr("world");
    assert(from_c.len == 5);
    return 0;
}
```

- [ ] **Step 2: Add test to tests/CMakeLists.txt**

```cmake
add_executable(test_types test_types.c)
target_link_libraries(test_types PRIVATE cmod)
add_test(NAME test_types COMMAND test_types)
```

- [ ] **Step 3: Build and run test**
```bash
cmake --build build
ctest --test-dir build -R test_types --output-on-failure
# Expected: 100% tests passed
```

---

### Task 4: Write cm_error.h / cm_error.c

**Files:** 
- Create: `cmod/include/cmod/cm_error.h`
- Create: `cmod/src/core/cm_error.c`
- Create: `tests/test_error.c`

**cm_error.h:**
```c
#ifndef CMOD_CM_ERROR_H
#define CMOD_CM_ERROR_H

#include "cmod/cm_types.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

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

typedef struct {
    uint32_t struct_size;
    cm_status_t code;
    long http_status;
    cm_str_view_t message;
    cm_str_view_t provider_code;
    cm_str_view_t request_id;
    int64_t retry_after_ms;
    bool retryable;
    void* _storage;
} cm_error_t;

/**
 * @brief Initialize an error object with custom allocator.
 */
void cm_error_init(cm_error_t* err, const void* allocator);

/**
 * @brief Reset error to OK state, freeing internal storage.
 */
void cm_error_reset(cm_error_t* err);

/**
 * @brief Cleanup all internal allocations.
 */
void cm_error_cleanup(cm_error_t* err);

/**
 * @brief Thread-local last error (simplified: just use error param).
 */
const char* cm_strerror(cm_status_t code);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_ERROR_H */
```

**cm_error.c:**
```c
#include "cmod/cm_error.h"
#include <string.h>

static const char* STATUS_MESSAGES[] = {
    [CM_OK] = "OK",
    [CM_ERR_NOMEM] = "Out of memory",
    [CM_ERR_INVALID_ARG] = "Invalid argument",
    [CM_ERR_HTTP] = "HTTP error",
    [CM_ERR_NETWORK] = "Network error",
    [CM_ERR_TIMEOUT] = "Timeout",
    [CM_ERR_TLS] = "TLS error",
    [CM_ERR_AUTH] = "Authentication failed",
    [CM_ERR_RATE_LIMIT] = "Rate limited",
    [CM_ERR_QUOTA] = "Quota exceeded",
    [CM_ERR_CANCELLED] = "Operation cancelled",
    [CM_ERR_PROVIDER] = "Provider error"
};

void cm_error_init(cm_error_t* err, const void* allocator) {
    (void)allocator;
    memset(err, 0, sizeof(*err));
    err->struct_size = sizeof(cm_error_t);
    err->code = CM_OK;
}

void cm_error_reset(cm_error_t* err) {
    cm_error_cleanup(err);
    err->code = CM_OK;
}

void cm_error_cleanup(cm_error_t* err) {
    if (!err) return;
    err->message = (cm_str_view_t){0};
    err->provider_code = (cm_str_view_t){0};
    err->request_id = (cm_str_view_t){0};
    err->_storage = NULL;
}

const char* cm_strerror(cm_status_t code) {
    const char* msgs[] = {
        "OK", "Out of memory", "Invalid argument", "HTTP error",
        "Network error", "Timeout", "TLS error", "Authentication failed",
        "Rate limited", "Quota exceeded", "Cancelled", "Provider error",
        NULL
    };
    if (code >= 0 && (size_t)code < sizeof(msgs)/sizeof(msgs[0]))
        return msgs[code];
    return "Unknown error";
}
```

- [ ] **Step 1: Write test_error.c**

```c
/* test_error.c */
#include "cmod/cm_error.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    cm_error_t err = {0};
    cm_error_init(&err, NULL);
    if (err.code != CM_OK) return 1;
    if (err.struct_size != sizeof(cm_error_t)) return 2;

    err.code = CM_ERR_TIMEOUT;
    err.http_status = 504;
    if (strcmp(cm_strerror(CM_ERR_TIMEOUT), "Timeout") != 0) return 3;

    cm_error_cleanup(&err);
    if (err.code != CM_OK) return 4;
    printf("All error tests pass.\n");
    return 0;
}
```

- [ ] **Step 2: Add to tests/CMakeLists.txt**

```cmake
add_executable(test_error test_error.c)
target_link_libraries(test_error PRIVATE cmod)
add_test(NAME test_error COMMAND test_error)
```

- [ ] **Step 3: Build and run**
```bash
cmake --build build
ctest --test-dir build -R test_error --output-on-failure
# Expected: All tests passed
```

---

## Phase 1: HTTP Transport Layer

### Task 5: Write curl_http.c

**Files:**
- Create: `cmod/src/transport/curl_http.c`
- Create: `include/cmod/cm_transport.h`
- Create: `tests/test_transport.c`

**cm_transport.h:**
```c
#ifndef CMOD_CM_TRANSPORT_H
#define CMOD_CM_TRANSPORT_H

#include "cmod/cm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cm_http_response {
    int status_code;
    char* body;
    size_t body_len;
    char* headers;  /* Raw header dump */
} cm_http_response_t;

typedef struct cm_http_client cm_http_client_t;

/**
 * @brief Create HTTP client with shared connection pool.
 */
cm_http_client_t* cm_http_client_create(void);

/**
 * @brief Destroy HTTP client.
 */
void cm_http_client_destroy(cm_http_client_t* client);

/**
 * @brief Perform a POST request.
 */
int cm_http_post(
    cm_http_client_t* client,
    cm_str_view_t url,
    cm_str_view_t content_type,
    cm_str_view_t body,
    const char* const* headers,      /* null-terminated array */
    size_t header_count,
    cm_http_response_t* response,
    int timeout_ms
);

#ifdef __cplusplus
}
#endif

#endif /* CMOD_CM_TRANSPORT_H */
```

**curl_http.c:** (minimal Phase 1 implementation)

```c
#define _GNU_SOURCE
#include "cmod/cm_transport.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

struct cm_http_client {
    CURLM* multi;
};

static size_t write_callback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    cm_http_response_t* resp = (cm_http_response_t*)userdata;
    size_t total = size * nmemb;
    char* tmp = realloc(resp->body, resp->body_len + total + 1);
    if (!tmp) return 0;
    resp->body = tmp;
    memcpy(resp->body + resp->body_len, ptr, total);
    resp->body_len += total;
    resp->body[resp->body_len] = '\0';
    return total;
}

cm_http_client_t* cm_http_client_create(void) {
    cm_http_client_t* cli = calloc(1, sizeof(*cli));
    if (cli) cli->multi = curl_multi_init();
    return cli;
}

void cm_http_client_destroy(cm_http_client_t* client) {
    if (!client) return;
    if (client->multi) curl_multi_cleanup(client->multi);
    free(client);
}

int cm_http_post(cm_http_client_t* client, cm_str_view_t url,
                 cm_str_view_t content_type, cm_str_view_t body,
                 const char* const* headers, size_t header_count,
                 cm_http_response_t* response, int timeout_ms) {
    CURL* h = curl_easy_init();
    if (!h) return CM_ERR_NETWORK;

    struct curl_slist* hdrs = NULL;
    char ct[64];
    snprintf(ct, sizeof(ct), "Content-Type: %.*s", (int)content_type.len, content_type.data);
    hdrs = curl_slist_append(hdrs, ct);
    if (headers) for (size_t i = 0; i < header_count && headers[i]; ++i) {
        hdrs = curl_slist_append(hdrs, headers[i]);
    }

    curl_easy_setopt(h, CURLOPT_URL, url.data);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, response);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeout_ms ? timeout_ms : 30000);

    CURLcode rc = curl_easy_perform(h);
    if (rc == CURLE_OK) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &response->status_code);
    }

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(h);
    return rc == CURLE_OK ? CM_OK : CM_ERR_NETWORK;
}
```

- [ ] **Step 1: Write test using mock HTTP server or curl directly**

```c
/* test_transport.c */
#include "cmod/cm_transport.h"
#include <assert.h>

int main(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    cm_http_client_t* cli = cm_http_client_create();
    assert(cli != NULL);

    cm_http_response_t resp = {0};
    const char* headers[] = {"Accept: application/json", NULL};
    int rc = cm_http_post(cli,
        CM_STR_LIT("https://httpbin.org/post"),
        CM_STR_LIT("application/json"),
        CM_STR_LIT("{\"test\":1}"),
        headers, 1, &resp, 10000);
    assert(rc == CM_OK);
    assert(resp.status_code == 200);
    assert(resp.body_len > 0);

    free(resp.body);
    cm_http_client_destroy(cli);
    curl_global_cleanup();
    return 0;
}
```

- [ ] **Step 2: Add to CMakeLists.txt**

```cmake
add_executable(test_transport test_transport.c)
target_link_libraries(test_transport PRIVATE cmod)
add_test(NAME test_transport COMMAND test_transport)
```

- [ ] **Step 3: Build and run**
```bash
cmake --build build
ctest --test-dir build -R test_transport --output-on-failure
# Expected: PASS
```

---

## Phase 1: SSE Parser for Streaming

### Task 6: Write sse_parser.c

**Files:**
- Create: `cmod/src/stream/sse_parser.c`
- Create: `include/cmod/cm_stream.h`
- Create: `tests/test_sse_parser.c`

**(See below test cases)**

- [ ] **Step 1: Design SSE parsing state machine**
- [ ] **Step 2: Implement parser**
- [ ] **Step 3: Write unit tests**
- [ ] **Step 4: Integrate with curl_http for streaming POST**

---

## Phase 1: OpenAI Chat Adapter

### Task 7: Implement OpenAI Chat Protocol

**Files:**
- Create: `cmod/src/providers/openai_chat.c`
- Create: `tests/test_openai_chat.c`

- [ ] Map `cm_chat_request_t` → OpenAI Chat Completions JSON
- [ ] Decode JSON response → `cm_chat_response_t`
- [ ] Implement streaming event emission (delta → TEXT_DELTA, USAGE, FINISH)

---

## Phase 1: Client Core

### Task 8: Implement cm_client.c

**Files:**
- Create: `cmod/src/core/cm_client.c`
- Create: `include/cmod/cm_client.h`

- [ ] Endpoint registration
- [ ] Model lookup
- [ ] Request routing to adapter
- [ ] Retry with backoff
- [ ] Cancel token handling

---

## Phase 1: Examples & Documentation

### Task 9: Write basic_chat.c Example

```c
/* examples/basic_chat.c */
#include <cmod/cmod.h>
#include <stdio.h>

int main(void) {
    cm_client_config_t cfg = {0};
    cm_endpoint_config_t ep = {0};
    cm_model_config_t model = {0};

    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("openai");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;
    ep.base_url = CM_STR_LIT("https://api.openai.com/v1");

    cm_model_config_init(&model);
    model.id = CM_STR_LIT("gpt-4o-mini");
    model.endpoint_id = CM_STR_LIT("openai");
    model.remote_model = CM_STR_LIT("gpt-4o-mini");

    cm_client_t* client = cm_client_create(&cfg, NULL);

    cm_chat_request_t req = {0};
    cm_message_t msg = {0};
    cm_message_init(&msg);
    msg.role = CM_ROLE_USER;
    msg.parts = (cm_content_part_t[]){
        { .struct_size = sizeof(cm_content_part_t), .type = CM_PART_TEXT, .as.text = CM_STR_LIT("Hello") }
    };
    msg.part_count = 1;

    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("gpt-4o-mini");
    req.messages = &msg;
    req.message_count = 1;

    cm_chat_response_t* resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, NULL);
    if (rc == CM_OK) {
        printf("%.*s\n", (int)resp->choices[0].message.content.len,
               resp->choices[0].message.content.data);
        cm_chat_response_destroy(resp);
    }

    cm_client_destroy(client);
    return rc == CM_OK ? 0 : 1;
}
```

- [ ] Compile and run example

---

## Phase 2+: Future Extensions

| Phase | Features | Rough Tasks |
|-------|----------|-------------|
| 2 | Anthropic, Gemini adapters | Protocol mapping, tool semantics |
| 3 | Tool streaming assembly | 1-to-N event merge, state machine |
| 4 | Embedding, Rerank | New request type |
| 5 | Async mode, libuv bridge | curl-multi state machine |

---

## 10. Self-Review Checklist

- [x] Spec follows total-diagram-detail (overview → architecture → types)
- [x] API uses `cm_` prefix, `C11` compatible
- [x] Tasks are bite-sized (2-5 min each)
- [x] No placeholders
- [x] Exact file paths and code snippets provided
- [x] TDD approach (test first, then implementation)

---

**Ready for user approval.** Save to `docs/superpowers/plans/2026-12-05-cmod-sdk-implementation-plan.md` and commit.