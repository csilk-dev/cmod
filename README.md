# cmodel

`cmodel` 是一个面向多模型服务的通用 C23 统一适配 SDK（`v1.1.0`）：

- **公共头文件**：`include/cmodel/*.h` 严格保持 **C11 / C++11（`extern "C"`）** 兼容子集，支持 `#include <cmodel/cmodel.h>` 或 `#include "cmodel.h"`。
- **内部实现**：ISO C23（`-std=c23`，`-fvisibility=hidden` 隔离内部符号，仅导出 `CM_API` 公共符号）。
- **核心依赖**：`libcurl`、`yyjson`、`Threads`；可选独立 `cmodel_uv`（`libuv` 事件循环桥接，核心库不强依赖 `libuv`）。

---

## 1. 快速开始

### 构建与测试

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCMODEL_WITH_LIBUV=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 安装与下游接入

```bash
cmake --install build --prefix /usr/local
```

**CMake (`find_package`)**：

```cmake
find_package(cmodel REQUIRED)
target_link_libraries(your_app PRIVATE cmodel::cmodel)
# 若启用了 CMODEL_WITH_LIBUV=ON 并使用 cm_uv_attach：
# target_link_libraries(your_app PRIVATE cmodel::cmodel_uv)
```

**pkg-config**：

```bash
cc app.c $(pkg-config --cflags --libs cmodel) -o app
# 若需 libuv 桥接：
cc app.c $(pkg-config --cflags --libs cmodel-uv) -o app
```

---

## 2. CMake 构建选项

| 选项 | 默认值 | 说明 |
| :--- | :---: | :--- |
| `CMODEL_BUILD_SHARED` | `ON` | 构建共享库 `cmodel` |
| `CMODEL_BUILD_STATIC` | `ON` | 构建静态库 `cmodel_static` |
| `CMODEL_BUILD_OPENAI` | `ON` | 编译 OpenAI Chat 适配器 |
| `CMODEL_BUILD_OPENAI_RESPONSES` | `ON` | 编译 OpenAI Responses 适配器 |
| `CMODEL_BUILD_ANTHROPIC` | `ON` | 编译 Anthropic Messages 适配器 |
| `CMODEL_BUILD_GEMINI` | `ON` | 编译 Gemini GenerateContent 适配器 |
| `CMODEL_BUILD_DASHSCOPE` | `ON` | 编译 DashScope Native 适配器 |
| `CMODEL_BUILD_OLLAMA` | `ON` | 编译 Ollama Native 适配器 |
| `CMODEL_WITH_LIBUV` | `OFF` | 构建可选 `cmodel_uv` 静态桥接库 |
| `CMODEL_BUILD_TESTS` | `ON` | 构建单元 / 兼容 / 集成 / 并发 / 夹具测试 |
| `CMODEL_BUILD_EXAMPLES` | `ON` | 构建 `examples/` 示例程序 |
| `CMODEL_BUILD_BENCHMARKS` | `OFF` | 构建 `tests/benchmark/` 微基准测试 |
| `CMODEL_ENABLE_FUZZ` | `OFF` | 构建 `tests/fuzz/` libFuzzer 目标（需 Clang） |
| `CMODEL_ENABLE_ASAN` / `UBSAN` / `TSAN` | `OFF` | 启用对应 Sanitizer |

---

## 3. 协议与能力支持矩阵（v1.1.0）

| 协议枚举 (`cm_protocol_t`) | 同步/流式 Chat | 异步 Chat (`cmodel_uv`) | Embedding | Rerank | 流式帧协议 |
| :--- | :---: | :---: | :---: | :---: | :--- |
| `CM_PROTOCOL_OPENAI_CHAT` | 支持 | 支持 | 支持 | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_ANTHROPIC` | 支持 | 支持 | `CM_ERR_UNSUPPORTED` | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_GEMINI` | 支持 | 支持 | 支持 | `CM_ERR_UNSUPPORTED` | SSE |
| `CM_PROTOCOL_DASHSCOPE` | 支持 | 支持 | 支持 | 支持 | SSE |
| `CM_PROTOCOL_OLLAMA` | 支持 | 支持 | 支持 | `CM_ERR_UNSUPPORTED` | NDJSON |
| `CM_PROTOCOL_OPENAI_RESPONSES` | 支持 | 支持 | `CM_ERR_UNSUPPORTED` | `CM_ERR_UNSUPPORTED` | SSE |

> **多模态与预留能力说明**：Chat 适配器现完整覆盖 `CM_PART_TEXT`、`CM_PART_THINKING`（含 Anthropic/Gemini 多轮 `signature`）、`CM_PART_IMAGE_URL`、`CM_PART_IMAGE_DATA`，以及 OpenAI Chat / OpenAI Responses / Anthropic / Gemini 的 `CM_PART_FILE_DATA`、`CM_PART_FILE_URL`（PDF 文档）与 `CM_PART_AUDIO_DATA` / `CM_PART_AUDIO_URL` 音频输入，并受 `CM_CAP_FILE_INPUT` / `CM_CAP_AUDIO_INPUT` / `CM_CAP_VIDEO_INPUT` 能力位校验保护。`CM_CAP_AUDIO_OUTPUT`、`CM_CAP_IMAGE_GEN` 与 `CM_PART_VIDEO_FRAME` 等仍为 v1.x ABI 预留位。

---

## 4. 线程安全、内存所有权与安全契约

1. **客户端生命周期与并发模型**：
   - `cm_client_add_endpoint` / `cm_client_add_model` 必须在 `cm_client_start()` 之前完成；`start()` 后配置表只读冻结。
   - **同步接口**（`cm_chat`、`cm_chat_stream`、`cm_embeddings`、`cm_rerank`）支持多线程对同一已启动 `cm_client_t` 并发调用（连接池内部 `CURLSH` 受互斥锁回调保护）。
   - **异步接口**（`cm_chat_async`、`cm_chat_stream_async`、`cm_embeddings_async`、`cm_rerank_async`）支持两种驱动方式：
     1) **无 `libuv` 内建轮询**：不调用 `cm_uv_attach` 时，在业务循环线程调用 `cm_client_poll(client, timeout_ms, &active, &err)` 推进所有异步请求（基于 `curl_multi_poll` + `curl_multi_wakeup`）；
     2) **`libuv` 事件循环**：先调用 `cm_uv_attach` 绑定 `uv_loop_t`，并在该 loop 线程发起请求；存在活跃异步请求时 `cm_uv_detach` 返回 `CM_ERR_INVALID_ARGUMENT`。两种模式互斥。
   - `cm_request_cancel`、`cm_request_destroy` 与 `cm_cancel_token_cancel` 支持任意线程安全调用（内建轮询模式与 `libuv` 模式均可立即唤醒）。
2. **内存与视图所有权**：
   - `cm_str_view_t` / `cm_bytes_view_t` 不拥有内存，且不保证以 `'\0'` 结尾；传入视图在同步调用返回前必须保持有效（异步接口会深拷贝请求）。
   - `cm_chat_response_t`、`cm_embedding_response_t`、`cm_rerank_response_t` 均为不透明对象，只读访问器返回的指针/视图借用自响应对象，须在 `*_destroy()` 之前使用。
   - `cm_error_t` 需调用方在栈上 `cm_error_init()` 初始化、使用后 `cm_error_cleanup()` 清理。
   - 配置自定义 `cm_allocator_t` 时，全链路（含 `yyjson_alc`、Framer、HTTP 编码与响应存储）均通过该分配器分配与释放。
3. **凭证保护**：
   - 密钥通过 `cm_credential_provider_fn` 按需拉取，在请求编码注入协议位置后立即通过 `memset_explicit` 擦除；`cm_error_t.raw_error_json` 与响应元数据中不记录凭证。

---

## 5. 示例、测试与基准

- **示例程序**（`examples/`）：
  - `cm_example_sync`：同步 Chat
  - `cm_example_stream`：流式增量输出（文本 + 推理）
  - `cm_example_tools`：Tool Calling 声明与响应解析
  - `cm_example_embedding_rerank`：向量化与重排
  - `cm_example_async_uv`：`libuv` 事件循环异步 Chat（`CMODEL_WITH_LIBUV=ON`）
- **测试套件**（`tests/`）：
  - `unit/`：基础类型、错误处理、取消令牌、SSE/NDJSON Framer、transport/adapter 白盒单测
  - `compat/`：严格 C11 (`-std=c11 -Werror`) 与 C++11 (`-std=c++11 -Werror`) 头文件兼容编译测试
  - `providers/` & `fixtures/`：六大协议编解码与录制 JSON/SSE/NDJSON 夹具回放（含毒丸自定义分配器零泄漏检查）
  - `integration/` & `concurrency/`：本地 mock HTTP server 端到端重试/取消/异步 `libuv`/64 并发线程验证
- **Fuzzing 与微基准**：
  - `cmake -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMODEL_ENABLE_FUZZ=ON`
  - `cmake -B build-bench -DCMAKE_BUILD_TYPE=Release -DCMODEL_BUILD_BENCHMARKS=ON`
