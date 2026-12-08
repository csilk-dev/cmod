# cmodel 架构完善设计文档

> **文档状态**：Implemented / Archived（Phase 1.5~5 主体已随 commit `5d8f95a` ~ `f780ee2` 落地实施，本文档保留作为架构决策与演进追溯记录；当前能力矩阵与接入说明请参见根目录 [README.md](../../README.md)）  
> **初始基线**：RFC-0001 v1.1（commit `c2dde2b`，branch `cow-cmodel-v3-nb5qzhx1`）  
> **范围说明**：本文档聚焦系统架构、模块边界、依赖方向、关键 ADR 决策、非功能约束与分期演进路径；具体公共/内部函数签名、结构体字段明细与错误码映射表留待下游 `feature-design` 阶段定义。

---

## 1. 需求背景与架构目标 / 非目标

### 1.1 背景
`cmodel` 是一个面向多模型服务的 C23 统一适配 SDK：公共头文件严格约束在 C11 / C++11（`extern "C"`）兼容子集，内部采用 ISO C23 实现，底层依赖 `libcurl` 与 `yyjson`，并预留了可选的 `libuv` 事件循环集成。

截至当前基线，Phase 1 核心同步/流式 Chat 链路已跑通（公共数据模型、不透明响应、自定义分配器贯穿、线程安全适配器注册表、`curl` easy 连接池、`cm_sse_parser`、OpenAI Chat 适配器、保守重试编排与响应 Header `Retry-After` 解析），但系统演进仍存在四大核心缺口：
1. **多协议适配器缺失**：`CMakeLists.txt` 与 `cm_client.h` 已声明 Anthropic、Gemini、DashScope、Ollama 协议枚举与构建开关，但均无实现且未接入构建/注册链路。
2. **异步 API 仅为桩**：`cm_chat_async` 与 `cm_request_cancel`（[cm_client.c:L591-L610](src/core/cm_client.c#L591-L610)）当前仅返回 `CM_ERR_UNSUPPORTED`。
3. **libuv 事件循环集成仅为桩**：`cm_uv_attach` 与 `cm_uv_detach`（[cm_uv.c:L4-L16](adapters/libuv/cm_uv.c#L4-L16)）当前仅为桩，且存在构建目标与宏定义不一致问题。
4. **Embedding / Rerank 仅为可链接桩**：`cm_embeddings` 与 `cm_rerank`（[cm_embedding.c:L19-L63](src/core/cm_embedding.c#L19-L63)）当前仅为防符号缺失的空桩。

### 1.2 架构目标
- **统一协议扩展面**：在不破坏 Core 层零协议耦合原则的前提下，建立可同时覆盖 Chat、Embedding、Rerank 与非 SSE 流（如 Ollama NDJSON）的多适配器扩展架构。
- **非阻塞异步与可插拔事件循环**：打通基于 `curl_multi` 的非阻塞异步执行管线，使 `libuv` 集成保持“零核心强制依赖”的可选插件形态。
- **全链路工程一致性**：修复现有基线中已暴露的内存安全、凭证生命周期、自定义分配器一致性与线程安全隐患，确保 Phase 2~5 演进建立在稳固基座之上。
- **可裁剪与向后兼容**：继续支持通过 CMake 选项按协议/特性独立裁剪编译产物，公共头文件维持 ABI/API 向后兼容演进。

### 1.3 架构非目标
- **不做运行时动态插件加载（`dlopen`）**：v1.x 保持编译期静态注册表模式，不引入跨平台动态库 ABI 加载与符号版本管理复杂度。
- **不内置业务级路由/降级/Agent 循环**：`cmodel` 仅负责单次模型请求的协议适配、传输与保守重试，不承担多模型路由、负载均衡或工具自动执行闭环。
- **不自行实现 TLS / HTTP/2 / DNS 栈**：网络与协议传输完全委托 `libcurl`（easy/share/multi）。
- **不提供通用异步事件循环实现替代品**（若无外接 loop 时的行为边界见“待确认假设”）。

---

## 2. 现状架构盘点

### 2.1 模块清单与依赖方向

```mermaid
flowchart TB
    Public["Public API (include/cmodel/*.h, C11/C++11)"]
    Core["Core 编排层 (src/core/)"]
    ErrorUtils["Error & Utils (src/error/, src/utils/)"]
    ProviderIF["Provider 抽象与注册表 (src/provider/)"]
    Adapters["协议适配器 (src/providers/*)"]
    Stream["Stream Engine (src/stream/)"]
    Transport["Transport & Pool (src/transport/)"]
    UvBridge["可选 libuv 桥接 (adapters/libuv/)"]
    ExtDeps["外部依赖 (libcurl, yyjson, Threads, 可选 libuv)"]

    Public --> Core
    Public --> UvBridge
    Core --> ErrorUtils
    Core --> ProviderIF
    Core --> Stream
    Core --> Transport
    ProviderIF --> Adapters
    Adapters --> ErrorUtils
    Adapters --> ExtDeps
    Transport --> Stream
    Transport --> ErrorUtils
    Transport --> ExtDeps
    UvBridge --> Core
    UvBridge --> Transport
    UvBridge --> ExtDeps
```

现有代码仓库模块明细：

| 模块层级 | 文件路径 | 核心职责 | 实现状态 |
| :--- | :--- | :--- | :--- |
| 构建系统 | [CMakeLists.txt](CMakeLists.txt) | 控制 C23 编译、shared/static 目标、协议开关、Sanitizer、安装规则 | 已实现基础骨架；Anthropic/Gemini/DashScope/Ollama 开关未接入源码与宏 |
| 公共 API | [include/cmodel/*.h](include/cmodel/cmodel.h) | 对外暴露 C11/C++11 兼容声明、数据类型、生命周期、Chat/Stream/Embedding/Async/UV 接口 | 基本完整；Embedding/Rerank 响应访问器缺失；`CMOD_HAVE_LIBUV` 与 `CMODEL_HAVE_LIBUV` 命名不统一 |
| Core 客户端与编排 | [src/core/cm_client.c](src/core/cm_client.c), [cm_client_cfg.c](src/core/cm_client_cfg.c), [cm_orchestration.c](src/core/cm_orchestration.c) | Endpoint/Model 注册与冻结、能力校验、凭证获取与擦除、同步重试、流式调度 | 同步/流式 Chat 已实现；`cm_chat_async` / `cm_request_cancel` 为桩 |
| Core 模型与响应 | [src/core/cm_message.c](src/core/cm_message.c), [cm_request.c](src/core/cm_request.c), [cm_tools.c](src/core/cm_tools.c), [cm_response.c](src/core/cm_response.c), [cm_cancel.c](src/core/cm_cancel.c) | 结构体初始化、不透明响应存储/销毁、原子取消令牌 | 已实现；`cm_response.c` 存在浅拷贝与单 part 限制 |
| Embedding / Rerank | [src/core/cm_embedding.c](src/core/cm_embedding.c) | Embedding 与 Rerank 公共符号 | 仅可链接桩（返回 `CM_ERR_UNSUPPORTED`） |
| 错误与工具 | [src/error/cm_error.c](src/error/cm_error.c), [src/utils/cm_allocator.c](src/utils/cm_allocator.c), [cm_credential.c](src/utils/cm_credential.c), [cm_str_view.c](src/utils/cm_str_view.c) | 可清理错误存储、默认分配器、凭证回调桥接、视图比较 | 已实现；`cm_error.c` 内联缓冲存在多字段覆盖风险 |
| Provider 抽象层 | [src/provider/cm_adapter.h](src/provider/cm_adapter.h), [cm_adapter.c](src/provider/cm_adapter.c) | `cm_protocol_adapter_vtable_t`（`abi_version=2`）、线程安全静态注册表、`cm_result_t` 存储池 | 仅支持 Chat；`cm_adapter.c` 仅预留 Anthropic/Gemini 钩子，缺 DashScope/Ollama |
| OpenAI Chat 适配器 | [src/providers/openai_chat/cm_openai_chat.c](src/providers/openai_chat/cm_openai_chat.c) | OpenAI Chat Completions 编码、响应解码、流式增量与并行工具累积 | 已实现核心路径；存在若干编码与分配器细节隐患 |
| Stream Engine | [src/stream/cm_sse_parser.c](src/stream/cm_sse_parser.c) | SSE 增量分帧、EOF `flush`、O(n) 读偏移压实、尺寸限制 | 已实现；强绑定 SSE，未抽象 NDJSON 等行式流协议 |
| Transport & 连接池 | [src/transport/cm_transport.c](src/transport/cm_transport.c), [cm_curl_pool.c](src/transport/cm_curl_pool.c) | easy handle 池、`CURLSH` 共享 DNS/SSL、同步/流式执行、Header 捕获、`Retry-After`、取消钩子 | 同步 easy 已实现；缺少 `CURLSH` 锁回调与 `curl_multi` 异步引擎 |
| libuv 适配模块 | [adapters/libuv/cm_uv.c](adapters/libuv/cm_uv.c) | `cm_uv_attach` / `cm_uv_detach` | 仅可链接桩（返回 `CM_ERR_UNSUPPORTED`） |
| 示例与测试 | [examples/sync_chat.c](examples/sync_chat.c), [tests/unit/unit_main.c](tests/unit/unit_main.c) | 同步示例与 SSE/基础工具单元测试 | 集成测试、Provider 夹具测试目录仅占位 |

### 2.2 已实现 / 桩 / 缺失能力矩阵

| 能力域 | 同步 Chat | 流式 Chat | 异步 Chat | Embedding | Rerank | 当前说明 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **Core 编排与重试** | 已实现 | 已实现(无重试) | **桩** | **桩** | **桩** | 缺异步状态机与 Embedding/Rerank 统一管道 |
| **OpenAI Chat** | 已实现 | 已实现 | 缺失 | 缺失(可扩) | N/A | 缺 `tool_choice`/多模态规范编码等补全 |
| **Anthropic** | **缺失** | **缺失** | 缺失 | N/A | N/A | CMake 开关未接线；无源码 |
| **Gemini** | **缺失** | **缺失** | 缺失 | **缺失** | N/A | CMake 开关未接线；无源码 |
| **DashScope** | **缺失** | **缺失** | 缺失 | **缺失** | **缺失** | 注册表未预留；无源码 |
| **Ollama** | **缺失** | **缺失** | 缺失 | **缺失** | N/A | 流式需 NDJSON 支持；注册表未预留 |
| **libuv 事件循环** | N/A | N/A | **桩** | 缺失 | 缺失 | 缺 `curl_multi` + `uv_poll_t`/`uv_timer_t` 桥接 |

### 2.3 代码盘点发现的基线隐患（需在演进中前置/同步修复）
通过通读源码，当前 Phase 1 基线存在以下结构性隐患，若直接在其上叠加 Phase 2~5 特性将放大风险：
1. **重试循环过早擦除凭证**：[cm_client.c:L371-L385](src/core/cm_client.c#L371-L385) 在第 0 次请求后即执行 `memset_explicit(secret, ...)`，导致触发 429/5xx 重试时后续 attempt 使用全零密钥编码 `Authorization` 头。
2. **`cm_chat_response_set_tool_calls` 悬空指针（UAF）**：[cm_response.c:L151-L167](src/core/cm_response.c#L151-L167) 对 `tool_calls` 仅做视图浅拷贝（指向 `cm_result_t.str_pool`），而 [cm_client.c:L414](src/core/cm_client.c#L414) 随即调用 `cm_result_free(&result)` 释放字符串池。此外 `cm_chat` 未回填 `thinking_text` 与 `provider_metadata_json`，且 `cm_response.c` 仅支持单一 `TEXT` part。
3. **跨分配器错配**：[cm_openai_chat.c:L199, L271](src/providers/openai_chat/cm_openai_chat.c#L199) 使用默认 `yyjson_mut_doc_new(NULL)` 和 `yyjson_mut_write(doc, 0, NULL)`（走 libc `malloc`），但 [cm_openai_chat.c:L309](src/providers/openai_chat/cm_openai_chat.c#L309) 却用自定义分配器 `a->free_fn` 释放 `out->body`。
4. **OpenAI 编码若干缺陷**：[cm_openai_chat.c:L282](src/providers/openai_chat/cm_openai_chat.c#L282) 拼接 `"Authorization: Bearer "` 传入硬编码长度 `20`（实际为 `22` 字节，截断了 `"r "`）；多模态 `CM_PART_IMAGE_URL`（[L133-L140](src/providers/openai_chat/cm_openai_chat.c#L133-L140)）缺少 `"type"` 与嵌套 `image_url.url`；`cm_str_view_t` 未以 NUL 结尾时的 `yyjson_mut_obj_add_strcpy` 越界风险（[cm_types.h:L13](include/cmodel/cm_types.h#L13) 明确视图不保证 NUL 结尾）。
5. **Transport `CURLSH` 无锁与 `header_cb` 解析越界风险**：
   - [cm_curl_pool.c:L70-L74](src/transport/cm_curl_pool.c#L70-L74) 初始化 `CURLSH` 共享 DNS/SSL session，但未配置 `CURLSHOPT_LOCKFUNC` / `CURLSHOPT_UNLOCKFUNC`，多线程并发借用不同 handle 仍会在共享缓存内部发生数据竞争。
   - [cm_transport.c:L64-L86](src/transport/cm_transport.c#L64-L86) `header_cb` 将 `nmemb`（libcurl 中 `size * nmemb` 为单行字节数）误当成行数循环调用 `strlen(p)`，存在越界读取风险；[cm_transport.c:L241-L250](src/transport/cm_transport.c#L241-L250) `line2` 传给 `curl_slist_append` 后未释放导致泄漏。
6. **配置与视图悬空风险**：[cm_client.c:L147-L149, L205-L207](src/core/cm_client.c#L147-L149) 浅拷贝 `cm_endpoint_config_t` / `cm_model_config_t` 中的字符串视图；[cm_error.c:L30-L31](src/error/cm_error.c#L30-L31) `inline_buf` 未维护偏移，连续写入 `message` 与 `provider_code` 时后者会覆盖前者。
7. **宏与目标名不一致**：[cm_config.h.in:L8](include/cmodel/cm_config.h.in#L8) 定义 `CMOD_HAVE_LIBUV`，而 [CMakeLists.txt:L123](CMakeLists.txt#L123) 传递 `CMODEL_HAVE_LIBUV=1`；且 `cmodel_uv` 目标（[CMakeLists.txt:L130-L135](CMakeLists.txt#L130-L135)）硬链接 `cmodel_static`，当 `CMODEL_BUILD_STATIC=OFF` 时 CMake 构建会失败。

---

## 3. 架构红线（所有后续设计与实现必须遵守）

1. **红线 1 — 公共 API 与内部实现的语言标准严格隔离**
   - `include/cmodel/*.h` 必须保持纯正 **C11 / C++11（`extern "C"`）兼容子集**：禁止出现 C23 关键字（如 `nullptr`、`typeof`、`constexpr`、`bool` 以外的新特性）、`stdatomic.h` 头文件暴露、变长数组或编译器扩展。
   - `src/` 与 `adapters/` 内部统一采用 **ISO C23**（`-std=c23`，`CMAKE_C_EXTENSIONS OFF`），禁止引入 POSIX 非标准隐式依赖（如 `<pthread.h>` 与 `<threads.h>` 混用，应统一收敛为 C11/C23 `<threads.h>` 与 `<stdatomic.h>`，除非平台桥接层明确隔离）。
2. **红线 2 — 零核心符号耦合与编译期可裁剪性**
   - `src/core/`、`src/transport/`、`src/stream/` **严禁**直接引用任何具体厂商适配器符号（如 `cm_openai_*`、`cm_anthropic_*` 等）或任何 `uv_*` 符号。
   - 任意组合关闭 `CMODEL_BUILD_OPENAI/ANTHROPIC/GEMINI/DASHSCOPE/OLLAMA` 与 `CMODEL_WITH_LIBUV` 时，核心库与测试必须能零告警编译并正常链接。
3. **红线 3 — 分配器全链路贯穿，严禁跨分配器释放**
   - 凡配置了自定义 `cm_allocator_t` 的对象（`cm_client_t`、`cm_error_t`、`cm_cancel_token_t`、`cm_sse_parser_t`、Adapter 请求编码与响应解码、异步 `cm_request_t`、`yyjson` 文档分配器 `yyjson_alc`），其生命周期内全部内部堆内存分配与释放必须走同一分配器实例。
   - 调用第三方库（如 `curl_slist_append`、`curl_multi`）内部自管内存时，必须由第三方库对应的销毁函数释放，绝不与用户 `free_fn` 混用。
4. **红线 4 — 线程安全边界清晰，注册表冻结无锁化与引擎隔离**
   - `cm_client_start()` 之后 Endpoint/Model 配置表只读冻结；同步调用路径中每个并发请求独占借用 `CURL*` easy handle 且共享 `CURLSH` 必须受锁回调保护。
   - 异步 `curl_multi` 引擎与 `libuv` loop 保持**单事件循环线程亲和性**；跨线程只允许通过线程安全机制（如 `cm_cancel_token_t` 原子标记 + `uv_async_t` 唤醒）投递取消/通知，严禁跨线程直接操作 `CURLM*` 或 `uv_*` 句柄。
5. **红线 5 — 凭证最小暴露与强制擦除**
   - `cm_credential_provider_fn` 拉取的原始密钥仅存在于短期受控缓冲中，由 Adapter 在编码阶段注入特定协议位置（Header 或 URL query）后，必须在对应请求周期内通过 `memset_explicit` 擦除；重试期间不得保留未受保护的长期明文副本，严禁写入日志、`cm_error_t.raw_error_json` 或响应元数据。

---

## 4. 系统上下文与关键架构设计方案

### 4.1 缺口一：多适配器统一接入模式（Anthropic / Gemini / DashScope / Ollama）

#### 4.1.1 适配器扩展架构与公共/内部抽象边界
现有 [cm_adapter.h](src/provider/cm_adapter.h) 的 `cm_protocol_adapter_vtable_t`（`abi_version=2`）将输入固定为 `cm_chat_request_t`、输出固定为 `cm_result_t`、流式固定为 `cm_sse_event_t`。为同时支撑 Chat、Embedding、Rerank 与多流式帧协议，需将 Provider 抽象演进为 **v3 能力统一 Vtable**：

```mermaid
flowchart LR
    Core["Core 调度 (Chat / Stream / Embedding / Rerank)"]
    Reg["静态适配器注册表 (cm_adapter.c)"]
    Vtable["Adapter Vtable v3"]
    Common["共享 Provider 基础设施 (yyjson_alc 桥接 / URL 拼接 / 视图安全拷贝 / 错误提取)"]
    OA["OpenAI Chat"]
    AN["Anthropic Messages"]
    GM["Gemini GenerateContent"]
    DS["DashScope Native"]
    OL["Ollama Native"]

    Core --> Reg --> Vtable
    Vtable --> OA & AN & GM & DS & OL
    OA & AN & GM & DS & OL --> Common
```

各模块职责与边界设计：
1. **构建与静态注册收敛（`CMakeLists.txt` + `src/provider/cm_adapter.c`）**：
   - 将 `CMODEL_BUILD_ANTHROPIC`、`CMODEL_BUILD_GEMINI`、`CMODEL_BUILD_DASHSCOPE`、`CMODEL_BUILD_OLLAMA` 正式接入 `CMODEL_SOURCES` 与 `CMODEL_HAVE_<PROVIDER>=1` 编译宏。
   - `cm_adapter.c` 按相同条件宏模式声明并注册所有内置适配器；注册表锁从 `pthread_mutex_t` 统一迁移至 C11/C23 `mtx_t` + `call_once`（消除 `<pthread.h>`/`<threads.h>` 混用，同时避免首次并发 lookup 的先解锁再初始化竞态）。
2. **协议级输入/输出泛型信封（内部契约，不暴露于公共头文件）**：
   - 演进 `cm_operation_t`：引入操作类型枚举（`CHAT`、`EMBEDDING`、`RERANK`），以联合体承载请求指针（`chat_request` / `embedding_request` / `rerank_request`），共享 `base_url`、`remote_model`、`stream`、`allocator` 等上下文。
   - 演进解码输出模型：将 Chat 专用 `cm_result_t` 与 Embedding/Rerank 内部结果解耦（或使用统一 tagged result union），由 Adapter 直接填充对应的内部结果结构，再交 Core 组装为对外不透明响应对象。
   - **HTTP 4xx/5xx 厂商错误体解包职责下沉**：在 Vtable 中新增可选的 `decode_error` 槽位（供同步及流式非 2xx 响应体使用），使各厂商特有的错误 JSON 结构（如 Anthropic `error.type`/`error.message`、Gemini `error.status`/`error.message`、DashScope `code`/`message`、Ollama `error`）能统一映射回 `cm_error_t`（`provider_code`、`message`、`request_id`、`retryable`、`cm_status_t`）。
3. **流式分帧协议抽象（SSE 与 NDJSON 解耦）**：
   - 观察各协议真实流式格式差异：
     - **OpenAI Chat / Anthropic / Gemini (`?alt=sse`) / DashScope (`X-DashScope-SSE: enable`)**：均采用 **SSE**，其中 Anthropic 依赖 `event:` 字段区分 `message_start`、`content_block_start`/`delta`/`stop`、`message_delta`、`message_stop`、`error`；Gemini SSE 每个 `data:` 为完整或增量 `GenerateContentResponse` JSON 块。
     - **Ollama Native (`/api/chat`)**：流式默认返回 **NDJSON（换行分隔 JSON，无 `data:` 前缀，也无空行事件边界）**，每行是一个 JSON 对象，以 `"done": true` 标识结束。
   - **架构决策**：Transport 流式回调不再直接写死 `cm_sse_parser_t`，而是在 Stream 层引入轻量的**流式帧解码器抽象（Stream Framer）**，支持两种内置分帧策略：
     - `SSE` 分帧模式（复用现有 `cm_sse_parser.c`）；
     - `NDJSON` 按行分帧模式（复用相同的缓冲上限、O(n) 读偏移压实、EOF `flush` 机制，将每行完整 JSON 封装为标准帧事件喂入 Adapter 的 `decode_stream_event`）。
   - 由 Adapter Vtable 静态声明自身所需的 `stream_framing` 类型，Core 与 Transport 仅按策略装配 Framer，不感知协议语义。
4. **共享 Provider 基础层（`src/providers/common/`）**：
   - 抽取公共工具避免 5 个适配器重复造轮子：
     - `cm_allocator_t` 到 `yyjson_alc` 的适配器桥接（彻底消灭 `yyjson` 默认 `malloc` 与自定义 `free_fn` 混用问题）；
     - `cm_str_view_t` 长度安全辅助（严禁假设视图 NUL 结尾，JSON 构造统一使用 `yyjson_mut_strncpy` 或带长度拷贝）；
     - URL 安全拼接（处理 `base_url` 尾部 `/` 去重与路径拼接，支持 Gemini 将 `model` 嵌入 URL 路径以及可选 query 参数注入）；
     - `provider_options_json` 透传合并与未知字段保守处理规则。

#### 4.1.2 五大协议适配差异矩阵（架构映射约束）

| 协议 (`cm_protocol_t`) | 认证注入策略 | Chat 端点与请求体关键差异 | 流式分帧与事件映射特征 | 多模态 / Thinking / Tool 特殊约束 |
| :--- | :--- | :--- | :--- | :--- |
| **OpenAI Chat** | `Authorization: Bearer <secret>` | `POST /chat/completions`；`messages` 扁平角色序列 | SSE + `[DONE]`；`choices[0].delta` | `tool_calls` 按 `index` 并行累积；`CM_ROLE_DEVELOPER` 直映 `"developer"` |
| **Anthropic** | `x-api-key: <secret>` + 必选 `anthropic-version` 头 | `POST /v1/messages`；`system`/`developer` 需抽取为顶层 `system` 数组；**`max_tokens` 必填**（缺省时由 model 配置或适配器默认兜底策略决定） | SSE（强依赖 `event:` 类型）；`content_block_*` 显式区分 `text`、`thinking`（带 `signature`）、`tool_use`；`message_delta` 携带最终 usage 与 `stop_reason` | Tool result 需映射为 `role: "user"` 下的 `tool_result` 内容块；`CM_PART_THINKING.signature` 必须透传并在多轮回传 |
| **Gemini** | `x-goog-api-key: <secret>` 请求头（避免密钥进入 URL 日志） | `POST /v1beta/models/{remote_model}:generateContent`（流式 `:streamGenerateContent?alt=sse`）；`systemInstruction` 独立；`contents` 用 `user`/`model` 角色与 `parts` 数组 | SSE（无 `[DONE]`）；每帧 `candidates[0].content.parts` 可含 `text`、`thought: true`（含 `thoughtSignature`）、`functionCall` | Tool 调用无原生 ID 时需适配器生成确定性合成 ID 以满足统一 `cm_tool_call_t` 模型；`tool_result` 对应 `functionResponse` |
| **DashScope** | `Authorization: Bearer <secret>`；流式加 `X-DashScope-SSE: enable` | `POST /api/v1/services/aigc/text-generation/generation`；`input.messages` + `parameters`（`result_format: "message"`）；支持 `incremental_output: true` | SSE（`event: result` / `error`）；`output.choices[0].message` 与增量模式处理 | 兼容模式建议直接走 OpenAI Chat 端点；`CM_PROTOCOL_DASHSCOPE` 专注原生端点与原生 Embedding/Rerank 能力 |
| **Ollama** | 可选无凭证（允许 `credential_provider == NULL`）；若配置凭证可注入 Bearer | `POST /api/chat`；`options` 嵌套对象（`temperature`、`num_predict`、`stop` 等）；`think` 控制推理 | **NDJSON**（无 SSE 包装）；每行含 `message.content` / `message.thinking` / `message.tool_calls`；`done: true` 附带 `prompt_eval_count` / `eval_count` | 工具调用参数为 JSON 对象而非字符串，Decode 时需序列化为 `arguments_json` 保持统一模型一致 |

#### 4.1.3 关键 ADR（多适配器接入）
- **ADR-1：维持编译期静态注册表，拒绝运行时 `dlopen` 插件机制**
  - **决策**：沿用静态槽位注册表，通过 CMake 选项编译期裁剪并由 `cm_adapter_init_builtin()` 一次性注册。
  - **理由**：避免跨平台动态库搜索路径、符号导出与 ABI 漂移风险；保持静态链接单二进制分发友好；配合 `CMakeLists.txt` 条件编译实现零冗余符号。
  - **放弃方案**：基于 `dlopen`/`LoadLibrary` 的外部 `.so`/`.dll` 动态加载。
- **ADR-2：在单一 `cm_protocol_adapter_vtable_t`（升级至 `abi_version = 3`）中以可选槽位统一承载 Chat / Embedding / Rerank 与 Error 解码**
  - **决策**：扩展现有 Vtable（非能力支持的操作槽位可置 `NULL`，并在内部显式返回 `CM_ERR_UNSUPPORTED`），同时声明 `stream_framing` 类型。
  - **理由**：所有适配器均为内部实现（不对外暴露 ABI），单表结构直观、查找一次命中、无需二次子表查询；新增可选槽位对尚未支持某能力的适配器仅需置 `NULL`。
  - **放弃方案**：为 Chat、Embedding、Rerank 各自建立独立注册表（会割裂同一协议的公共上下文与能力检查）。
- **ADR-3：Stream Engine 引入轻量策略化 Framer（SSE + NDJSON），而非将 HTTP 解析逻辑下放到各 Adapter**
  - **决策**：由 Stream Engine 统一负责缓冲区管理、大小限制、O(n) 压实与 EOF `flush`，Adapter 仅消费标准帧结构。
  - **理由**：防止每个适配器重复实现易错的 TCP 分包边界处理与缓冲溢出防护逻辑，保证安全基线统一。

---

### 4.2 缺口二：异步 API 与 libuv 事件循环集成设计

#### 4.2.1 目标拓扑与依赖解耦
当前 [CMakeLists.txt:L122-L135](CMakeLists.txt#L122-L135) 中 `libuv` 既有直接链接进核心库的逻辑，又单独定义了 `cmodel_uv` 静态库；[cm_config.h.in:L8](include/cmodel/cm_config.h.in#L8) 使用 `CMOD_HAVE_LIBUV`，而代码中使用 `CMODEL_HAVE_LIBUV`。架构上必须清晰划定两者边界：

```mermaid
flowchart TB
    App["宿主应用 (持有 uv_loop_t)"]
    UvMod["cmodel_uv 模块 (adapters/libuv/cm_uv.c)"]
    CoreAsync["Core 异步请求与调度 (cm_chat_async / cm_request_t)"]
    MultiEng["Transport Multi 引擎 (CURLM* 封装)"]
    EasyPool["Transport Easy 连接池 (同步路径)"]

    App -->|"cm_uv_attach(client, loop)"| UvMod
    App -->|"cm_chat_async(...)"| CoreAsync
    UvMod -->|"注册 socket/timer 驱动回调"| MultiEng
    CoreAsync -->|"提交/取消请求"| MultiEng
    CoreAsync -.->|"同步路径隔离"| EasyPool
```

**边界原则**：
- **`cmodel` 核心库不强依赖 `libuv`**：核心层 `src/transport/` 封装对 `CURLM*`（`curl_multi`）的抽象驱动接口（接受抽象的“事件循环驱动器 vtable”：`watch_socket`、`set_timer`、`wake_loop`）。
- **`cmodel_uv` 作为可选驱动实现**（[adapters/libuv/cm_uv.c](adapters/libuv/cm_uv.c)）：实现上述内部驱动器 vtable，将 `CURLM` 的 `CURLMOPT_SOCKETFUNCTION` / `CURLMOPT_TIMERFUNCTION` 翻译为 `uv_poll_t` 与 `uv_timer_t` 操作，并提供 `uv_async_t` 跨线程唤醒能力。
- **修复构建与宏命名**：统一公共头文件与 CMake 宏名（建议统一为 `CMOD_HAVE_LIBUV` 或保留兼容别名），`cmodel_uv` 应通过公共依赖或内部驱动接口对接 `CMODEL_LIB_TARGET`（兼容 shared 或 static 构建，不再硬编码 `cmodel_static`）。

#### 4.2.2 事件驱动状态机（`curl_multi` + `libuv`）
`cm_uv_attach(client, loop, error)` 将一个未启动异步请求或已创建的 `cm_client_t` 绑定到指定 `uv_loop_t`（要求已调用 `cm_client_start()`，且同一 `client` 同时仅绑定一个 `loop`）：
1. **Engine 创建与关联**：为 `client` 创建 `cm_multi_engine_t`，内部持有 `CURLM *multi`、关联的 `CURLSH *share`（复用 `cm_curl_pool` 的 DNS/SSL 共享锁缓存），并初始化 `uv_timer_t`（服务 `curl_multi_socket_action(CURL_SOCKET_TIMEOUT)` 与异步重试退避）及 `uv_async_t`（接收跨线程 `cm_request_cancel` 唤醒）。
2. **Socket 监听闭环**：
   - `curl_multi` 通过 `CURLMOPT_SOCKETFUNCTION` 通知某 `curl_socket_t` 的监听事件变化（`CURL_POLL_IN` / `OUT` / `INOUT` / `REMOVE`）。
   - `cm_uv` 为每个活跃 socket 维护一个 `uv_poll_t` 上下文，调用 `uv_poll_start` 映射到 `UV_READABLE | UV_WRITABLE`；`CURL_POLL_REMOVE` 时通过 `uv_poll_stop` + `uv_close`（严格遵守 libuv 异步关闭协议，在 `uv_close` 回调中释放上下文内存）。
   - `uv_poll_cb` 触发时调用 `curl_multi_socket_action(multi, fd, ev_bitmask, &running_handles)`，随后排空 `curl_multi_info_read()` 处理已完成/出错的 easy handle。
3. **Timer 闭环**：
   - `CURLMOPT_TIMERFUNCTION` 传入 `timeout_ms`：`0` 表示立即调度、`> 0` 调用 `uv_timer_start`、`-1` 调用 `uv_timer_stop`。
   - 定时器到期时调用 `curl_multi_socket_action(multi, CURL_SOCKET_TIMEOUT, 0, &running_handles)` 并读取完成消息。
4. **安全分离 `cm_uv_detach(client, error)`**：
   - 若仍有在途请求（`active_requests > 0`），**拒绝隐式强杀**或明确按契约先取消并等待全部 `uv_close` 回调归零（详见“待确认假设”）；正常分离时停止并关闭引擎持有的 `uv_timer_t`、`uv_async_t` 与 `CURLM*`。
   - 若调用方在非 loop 线程直接 `cm_client_destroy`，前置契约要求必须先完成 `cm_uv_detach`。

#### 4.2.3 异步请求（`cm_request_t`）生命周期与非阻塞重试
1. **线程亲和性与跨线程取消**：
   - 正常使用下 `cm_chat_async()` 应在绑定的 `uv_loop_t` 所在线程调用；函数内部解析模型/端点/适配器，分配 `cm_request_t`（使用 `client->allocator`），完成首轮请求编码与立即擦除明文密钥。
   - `cm_request_cancel(cm_request_t *request)` 必须保证**任意线程可安全调用**：内部通过原子状态标记（`cancelled`）置位，并通过引擎持有的 `uv_async_send()` 唤醒事件循环线程；loop 线程在 `async_cb` 中统一对处于传输中的 `CURL*` 执行 `curl_multi_remove_handle`、停止重试定时器，并在安全栈帧触发 `cm_async_callback_fn(..., CM_ERR_CANCELLED, ...)`。
   - **生命周期与句柄所有权**：为防止异步回调刚完成即释放 `cm_request_t` 导致后续 `cm_request_cancel` 悬空解引用，需采用显式销毁或原子引用计数模型（当前公共头 [cm_client.h:L183-L192](include/cmodel/cm_client.h#L183-L192) 缺少 `cm_request_destroy` 与异步流式接口，见第 7 节“待确认假设”）。
2. **异步重试编排**：
   - **禁止调用阻塞 `msleep()`**（会卡死整个 `uv_loop_t`）。
   - 当 `cm_multi_engine` 收到 `CURLMSG_DONE` 且 `cm_should_retry()` 为真时，为该 `cm_request_t` 启动独立 `uv_timer_t`（超时时间为 `cm_retry_compute_delay_ms()`）；定时器到期后重新调用 `fetch_credential` + `encode_request` + `memset_explicit`，将 handle 重新加入 `CURLM*`。
   - 为支持跨重试周期重新编码而不驻留明文密钥，异步上下文中不再缓存栈上 `secret`，而是在每次重试准备发送前按需通过 `credential_provider` 拉取并立即擦除（需明确 `credential_provider` 回调在异步场景下的非阻塞与线程安全契约）。

#### 4.2.4 关键 ADR（异步与 libuv 集成）
- **ADR-4：采用 `curl_multi` + `uv_poll_t`/`uv_timer_t` 真异步事件驱动，而非“后台线程池包装同步 `curl_easy_perform`”**
  - **决策**：当 `cm_uv_attach` 绑定了 `uv_loop_t` 时，由 `curl_multi` socket/timer 接口直接驱动单线程非阻塞 I/O。
  - **理由**：高并发场景下无需为每个挂起请求/长连接占用 OS 线程与栈内存，天然与宿主 `libuv` 事件循环融合，避免回调跨线程同步负担。
  - **放弃方案**：使用 `uv_queue_work` 在线程池内跑 `curl_easy_perform`（虽实现简单，但并发数受限于线程池大小，在流式/长耗时 LLM 请求下极易耗尽 worker 线程）。
- **ADR-5：未调用 `cm_uv_attach` 时，允许通过可选内置后台事件循环线程执行异步，或在无线程模式下降级报错（需确认）**
  - **决策方向**：优先架构设计为“核心 `cm_multi_engine` 支持外部事件循环驱动器（`libuv`），同时可选择配置内部专属后台 loop 线程（`CMODEL_WITH_LIBUV` 下由独立 `uv_loop_t` 线程或纯 `curl_multi_poll` 线程驱动）作为无外部 loop 时的兜底”。具体默认策略标为“待确认假设”。

---

### 4.3 缺口三：Embedding / Rerank 完整实现路径

#### 4.3.1 公共 API 现状审视与不透明模型补全需求
检查 [cm_embedding.h](include/cmodel/cm_embedding.h)：
- 请求结构 `cm_embedding_request_t` 与 `cm_rerank_request_t` 已定义，接口 `cm_embeddings`、`cm_rerank` 及销毁函数已声明。
- 值类型 `cm_embedding_item_t`（含 `embeddings`、`embedding_count`、`dimension`、`usage`）与 `cm_rerank_result_t`（含 `document_index`、`relevance_score`）已定义。
- **架构缺口**：`cm_embedding_response_t` 与 `cm_rerank_response_t` 均为完全不透明类型，但当前 `cm_embedding.h` **尚未声明任何访问器**（调用方无法从 `cm_embedding_response_t*` 或 `cm_rerank_response_t*` 读取结果数量、向量数组或重排得分列表，也缺少 `request_id`/`provider_metadata` 访问入口）。在进入 `feature-design` 阶段时，必须参照 [cm_response.h](include/cmodel/cm_response.h) 的不透明访问器模式补齐只读访问器，保持借用生命周期语义。

#### 4.3.2 Core 复用管线与协议适配器映射
1. **Core 调度路径泛化**：
   - 将 `cm_client.c` 当前耦合在 `cm_chat_request_t` 上的 `resolve_request` 与同步执行/重试循环抽离为内部通用执行器 `execute_sync_operation`：
     - 校验客户端已启动、模型存在且具备 `CM_CAP_EMBEDDING` 或 `CM_CAP_RERANK`；
     - 调用统一的 `credential_fetch` -> `adapter->encode_request` -> `cm_transport_perform` ->（重试判定与退避，且仅在全部 attempt 结束或成功退出后擦除 `secret`）-> `adapter->decode_response` / `decode_error`。
   - 这样 Embedding 与 Rerank **零重复代码**地直接继承完整的 TLS 配置、代理、连接池复用、`Retry-After` 解析、保守重试与自定义分配器能力。
2. **向量内存与存储布局设计（内部实现规范）**：
   - Embedding 响应（如批量 128 条 × 1536~4096 维 `double`）内存占用可达数 MB。
   - `cm_embedding_response_t` 内部应由 `client->allocator` 分配**单一连续 `double` 数组**（大小为 `embedding_count * dimension`）存放向量，各条向量通过偏移索引访问（或仅在头指针暴露连续矩阵，`cm_embedding_item_t.embeddings` 当前字段名提示按连续平铺数组或单条向量访问，需在 `feature-design` 对齐语义），避免为每条输入单独 `malloc` 造成内存碎片。
   - Rerank 响应内部按得分降序（或遵循服务端返回顺序/文档索引校验 `document_index < request->document_count`）存储于连续 `cm_rerank_result_t` 数组，并严格校验 `top_n` 边界。
3. **多协议 Embedding / Rerank 支持矩阵**：

| 协议 | Embedding 支持与端点特征 | Rerank 支持与端点特征 | 不支持时的确定性行为 |
| :--- | :--- | :--- | :--- |
| **OpenAI Chat / 兼容** | `POST /embeddings`（`input` 字符串数组、`model`，可选 `dimensions`/`encoding_format`） | 不支持（标准 OpenAI 无 Rerank） | Rerank 校验 `CM_CAP_RERANK` 或 Adapter 返回 `CM_ERR_UNSUPPORTED` |
| **Anthropic** | 无原生 Embedding API | 无原生 Rerank API | `CM_ERR_UNSUPPORTED` |
| **Gemini** | 支持：`embedContent`（单条）与 `batchEmbedContents`（批量） | 不支持 | Rerank 返回 `CM_ERR_UNSUPPORTED` |
| **DashScope** | 支持：`POST /api/v1/services/embeddings/text-embedding/text-embedding` | 支持：`POST /api/v1/services/rerank/text-rerank/text-rerank` | 完整支持 Embedding 与 Rerank |
| **Ollama** | 支持：`POST /api/embed`（`input` 数组，返回 `embeddings` 二维数组） | 不支持 | Rerank 返回 `CM_ERR_UNSUPPORTED` |

#### 4.3.3 关键 ADR（Embedding / Rerank）
- **ADR-6：复用 `cm_operation_t` + 通用同步重试管线，而非为 Embedding/Rerank 另建独立传输通道**
  - **决策**：Embedding/Rerank 与同步 Chat 共享 `resolve -> encode -> transport_perform -> retry -> decode` 内核。
  - **理由**：两者同属“请求-响应”型幂等/半幂等 HTTP POST 语义，共用连接池、重试与错误映射可消除双份维护成本并确保行为一致。

---

## 5. 非功能性架构设计

### 5.1 性能与内存管理
- **全链路 `yyjson_alc` 桥接**：通过封装 `cm_allocator_t` 为 `yyjson_alc`（包含 `malloc`/`realloc`/`free` 回调），确保 JSON 构建与解析（含 `yyjson_mut_write_opts` 与 `yyjson_read_opts`）零漏出自定义分配器之外。
- **零假设 NUL 结尾与连续内存**：Adapter 与 Core 读取 `cm_str_view_t` 时严格以 `.len` 为准；SSE 与 NDJSON 解析沿用 O(n) 读偏移压实机制，并强制执行 `max_event_bytes` / `max_buffer_bytes` / `max_response_bytes` / `max_stream_bytes` 上限防 OOM 攻击。
- **响应对象深拷贝所有权**：修复 `cm_chat_response_t` 与 `cm_error_t` 的字符串所有权模型——响应或错误对象内部字符串全部拷贝至自身持有的缓冲或字符串池中，彻底切断对中间 `cm_result_t` 生命周期的隐式依赖。

### 5.2 并发与线程安全
- **`CURLSH` 锁回调补全**：在 `cm_curl_pool` 初始化 `CURLSH*` 时注册基于 `mtx_t` 的 `CURLSHOPT_LOCKFUNC` / `CURLSHOPT_UNLOCKFUNC`（按 `curl_lock_data` 分段加锁：DNS、SSL_SESSION、CONNECT），消除并发读写共享缓存的 UB/TSAN 风险。
- **并发模型边界**：
  - 同步接口（`cm_chat`、`cm_chat_stream`、`cm_embeddings`、`cm_rerank`）可在多线程对同一已 `start()` 的 `cm_client_t` 并发调用；
  - 异步接口（`cm_chat_async` + `cm_uv`）运行在绑定的 `uv_loop_t` 单线程上下文，仅 `cm_request_cancel` 与 `cm_cancel_token_cancel` 支持跨线程并发调用；
  - `cm_orchestration.c` 中的随机抖动（当前使用非线程安全的 `rand()`）应替换为线程局部 PRNG（如 C23 `thread_local` xorshift64）以通过 ThreadSanitizer 检查。

### 5.3 安全边界与凭证保护
- **凭证仅注入协议约定位置**：`cm_credential_t` 绝不经过 URL query（Gemini 亦优先走 `x-goog-api-key` 请求头），不写入 `raw_error_json` 或调试追踪。
- **重试周期密钥生命周期修正**：`secret` 栈缓冲在请求全部 retry attempts 结束后统一 `memset_explicit`，并在每次 `free_http_request` 中同步 `memset_explicit` 擦除含密钥的 `Authorization`/`x-api-key` Header 堆字符串后再 `free`。
- **TLS 与代理策略一致传递**：同步 easy 与异步 multi handle 必须复用统一的 `apply_common_opts` 逻辑，确保 `verify_tls`、`ca_bundle_path`、`proxy_url` 无遗漏。

### 5.4 可观测性与错误语义一致性
- **流式 HTTP 非 2xx 错误体捕获**：流式路径（同步 `cm_chat_stream` 与异步流）在收到 HTTP `>= 400` 响应时，不再将数据喂给 SSE/NDJSON parser，而是切换至受限错误体缓冲（如上限 64KB）并交由 Adapter `decode_error` 提取 `provider_code`、`message` 与 `request_id`。
- **`cm_error_t` 存储多字段安全**：修复 `cm_error.c` 内联缓冲覆写缺陷（使用累加偏移或统一 `inline_buf` 游标），保证 `message`、`provider_code`、`request_id`、`raw_error_json` 可同时安全共存。

### 5.5 向后兼容性
- **公共头文件兼容**：保留全部已有函数名与结构体布局；扩展配置或结果结构时保留 `struct_size` 前置校验并严格维持已有枚举值顺序（如 `cm_protocol_t`、`cm_status_t`、`cm_event_type_t` 新增项仅追加在尾部或合理兼容位，不改动已有常量数值）。

---

## 6. 跨模块影响面、风险与回归边界

### 6.1 跨模块影响面
- **CMake 构建与分发**：新增多个协议源文件及 `providers/common`、修订 `cmodel_uv` 目标依赖与 `CMOD_HAVE_LIBUV`/`CMODEL_HAVE_LIBUV` 宏统一，影响 `shared`、`static` 与下游 CMake `find_package`/链接方式。
- **`cm_adapter.h` 内部契约变更**：`abi_version` 升级（v2 -> v3）将同步影响 `cm_client.c`、`cm_openai_chat.c` 以及后续全部新适配器，以及白盒单元测试 `tests/unit/unit_main.c`。
- **`cm_transport.c` / `cm_curl_pool.c` 重构**：抽象 `apply_common_opts`、`header_cb` 修复、流式 4xx 捕获与 `CURLSH` 锁回调会影响所有同步与异步网络请求路径。

### 6.2 风险识别与缓解措施

| 风险项 | 严重度 | 触发场景 | 缓解措施 |
| :--- | :---: | :--- | :--- |
| **libuv 异步句柄关闭后 UAF** | 高 | 请求取消或 `cm_uv_detach` 时立即释放 `uv_poll_t`/`uv_timer_t` | 严格遵循 `uv_close` 异步回调释放所有权；`uv_loop` 未推进前不直接 `free` 句柄内存 |
| **`cm_chat_async` 请求句柄与回调竞态** | 高 | 回调执行完成后，外部线程仍持有 `cm_request_t*` 调用 `cm_request_cancel` | 引入明确的引用计数或显式 `cm_request_destroy` 所有权契约（见待确认假设） |
| **OpenAI 兼容差异与 Anthropic/Gemini 字段语义漂移** | 中 | `max_tokens` 缺失、`system` 多条合并、tool call ID 缺失、thinking signature 丢失 | 在 `tests/providers/` 建立基于录制 HTTP/SSE/NDJSON 夹具的离线协议回归测试集 |
| **自定义分配器遗漏造成测试下隐蔽泄漏/崩溃** | 中 | 引入 `yyjson`、多适配器或 libuv 上下文时混用系统 `malloc`/`free` | 在单元测试中注入“计数/毒丸测试分配器”（严禁回退 libc），配合 ASan/UBSan/TSan 全量验证 |
| **非 NUL 结尾 `cm_str_view_t` 引发越界读** | 中 | 调用方传入切片子串（`len < strlen` 或无 `\0`） | 公共工具层与所有适配器禁止对 `cm_str_view_t.data` 调用 `strlen`/`strcpy` |

### 6.3 回归边界
- **必须保持不变的基线行为**：
  1. `-DCMODEL_BUILD_OPENAI=OFF` 及各适配器独立开关组合构建下，核心库无未定义或多余适配器符号泄漏。
  2. 已有的 `unit_main.c`（`str_view`、`error`、`cancel_token`、SSE 分块/flush/溢出/限长、HTTP 状态映射）100% 持续通过。
  3. 同步 `cm_chat` 与 `cm_chat_stream` 在默认配置下的调用方式、参数校验与重试语义保持向后兼容。

---

## 7. 待确认假设（需在 `feature-design` 前或期间对齐）

1. **[假设 A — `cm_embedding.h` 访问器补充授权]**：当前 `cm_embedding.h` 仅声明了不透明类型 `cm_embedding_response_t` / `cm_rerank_response_t` 与 `cm_embedding_item_t` / `cm_rerank_result_t`，**缺少读取向量数组与重排结果的公共访问器函数**。本架构假定允许在 `feature-design` 阶段在 `cm_embedding.h` 补充对应的只读访问器（与 `cm_response.h` 风格一致）。
2. **[假设 B — `cm_request_t` 所有权与异步流式范围]**：当前 `cm_client.h` 声明了 `cm_chat_async`（返回 `cm_request_t **`）与 `cm_request_cancel`，但**缺少 `cm_request_destroy(cm_request_t *)` 与 `cm_chat_stream_async(...)`**。本架构假定：
   - Phase 5 需要明确 `cm_request_t` 的释放责任（由调用方显式 `destroy` 以保证跨线程 `cm_request_cancel` 无 UAF，还是回调后自动销毁且仅支持 `cm_cancel_token_t` 跨线程取消）；
   - 是否同步在 Phase 5 补齐异步流式（`cm_chat_stream_async`）与异步 Embedding/Rerank，需在 `feature-design` 确认范围。
3. **[假设 C — 未 `cm_uv_attach` 时调用 `cm_chat_async` 的行为]**：假定在未绑定外部 `uv_loop_t` 时，`cm_chat_async` 首选策略为**返回明确错误（如 `CM_ERR_INVALID_ARGUMENT`）要求先 `cm_uv_attach`**，还是由 SDK 自动拉起内部专属工作线程运行事件循环；两种选择不影响 `cm_multi_engine` 核心抽象，但决定 `cm_client_start` 与 `cm_client_destroy` 的线程管理复杂度。
4. **[假设 D — `cm_uv_detach` 在存在活跃请求时的语义]**：假定存在未完成异步请求时，`cm_uv_detach` 应直接返回 `CM_ERR_INVALID_ARGUMENT`（拒绝在请求运行期分离，与 [cm_uv.h:L14](include/cmodel/cm_uv.h#L14) 注释一致），由调用方先取消并等待回调收敛后再分离。
5. **[假设 E — 凭证回调的线程/重入约束]**：假定异步重试路径下允许再次调用 `credential_provider`，且该回调在异步模式下必须是非阻塞或快速完成的内存读取，不能执行长时间阻塞 I/O 卡住事件循环。

---

## 8. 分期实施建议（Phase 划分与验收标准）

### Phase 1.5：基线加固与抽象升级（前置地基）
- **目标**：消除现存内存/线程/凭证隐患，统一 `yyjson_alc`、流式 Framer 与 Adapter Vtable v3 契约，为多适配器与后续阶段扫清障碍。
- **核心工作**：
  - 修复 `cm_client.c` 重试擦除密钥时机、`cm_response.c` `tool_calls` 悬空拷贝与多 part 支持、`cm_error.c` 内联缓冲覆盖、`cm_transport.c` `header_cb`/header 泄漏、`cm_curl_pool.c` `CURLSH` 锁回调、`cm_orchestration.c` 线程安全抖动。
  - 修复 `cm_openai_chat.c` Bearer 长度、多模态编码、非 NUL 视图、`yyjson_alc` 贯通。
  - 升级 Adapter Vtable（v3：通用 `cm_operation_t`、支持 `decode_error`、`stream_framing` 策略）并抽象 `providers/common` 与 NDJSON Framer；统一 `CMakeLists.txt` `LIBUV` 宏命名与 `cmodel_uv` 目标依赖。
- **验收标准**：ASan + UBSan + TSan 构建下全量单测与新增“毒丸自定义分配器”测试、OpenAI 夹具测试、`-DCMODEL_BUILD_OPENAI=OFF` 构建均 100% 通过。

### Phase 2~3：多协议适配器接入（Anthropic / Gemini / DashScope / Ollama）
- **目标**：实现 4 大协议的同步 Chat 与流式 Chat，完善 `CMakeLists.txt` 与 `cm_adapter.c` 条件编排。
- **核心工作**：
  - 分批并行实现 `src/providers/anthropic/`、`gemini/`、`dashscope/`、`ollama/`（均复用 `providers/common`）；
  - 打通 Anthropic `thinking` + `signature` 与 `tool_result`、Gemini `thoughtSignature` 与合成 tool ID、DashScope 原生 SSE、Ollama NDJSON 流与无凭证支持。
- **验收标准**：各协议离线请求编码/响应解码/分包流式夹具测试覆盖正常文本、并行工具调用、思考链、4xx/5xx 错误体解包，支持各协议开关独立开关编译验证。

### Phase 4：Embedding & Rerank 完整实现
- **目标**：打通 `cm_embeddings` 与 `cm_rerank` 端到端链路（替换 [cm_embedding.c](src/core/cm_embedding.c) 桩实现）。
- **核心工作**：
  - 按 `feature-design` 补充 `cm_embedding.h` 响应访问器与 `cm_embedding.c` 内部不透明存储；
  - Core 泛化同步执行/重试管道；
  - 实现 OpenAI `/embeddings`、Gemini `embedContent`/`batchEmbedContents`、DashScope `text-embedding`/`text-rerank`、Ollama `/api/embed` 适配器槽位。
- **验收标准**：Embedding/Rerank 夹具测试（含大批量多维向量内存释放、ASan 零泄漏、不支持协议返回 `CM_ERR_UNSUPPORTED`）全部通过。

### Phase 5：异步 API 与 libuv 事件循环集成
- **目标**：实现 `curl_multi` 异步传输引擎、`cm_uv_attach`/`cm_uv_detach` 与 `cm_chat_async`/`cm_request_cancel`。
- **核心工作**：
  - 实现 `cm_multi_engine`（`CURLM*` socket/timer 驱动抽象与异步重试定时器）；
  - 实现 `adapters/libuv/cm_uv.c`（`uv_poll_t`/`uv_timer_t`/`uv_async_t` 桥接与安全关闭生命周期）；
  - 实现 `cm_chat_async` / `cm_request_cancel`（含跨线程取消与凭证按次擦除）。
- **验收标准**：基于真实 `uv_loop_t` 与本地 mock HTTP/SSE 服务器的异步集成测试（并发多请求、跨线程取消、异步 429/5xx 退避重试、中途 `CM_ERR_TIMEOUT`、detach 安全校验），在 ASan/TSan 下零竞争零泄漏通过。

---

## 9. 给下游"功能设计"与"任务拆分"的架构红线

1. **禁止跨阶段破坏头文件语言与 ABI 兼容性**：下游 `feature-design` 补充 `cm_embedding.h` 访问器或异步请求接口时，必须严格遵守 C11/C++11（`extern "C"`）兼容子集、保持已有公开结构体二进制布局与枚举数值不变，新增结构继续采用 `struct_size` 与 `*_init()` 模式。
2. **禁止 Core 层绕过 Vtable 感知任何协议差异**：无论是 Chat、Embedding、Rerank 还是厂商错误解析与流式分帧（SSE/NDJSON），`src/core/` 与 `src/transport/` 一律只通过 `cm_protocol_adapter_vtable_t` 交互；任何协议分支判断（`if (protocol == ...)`）不得出现在 Core 或 Transport 中。
3. **禁止绕过自定义分配器与零拷贝视图边界**：所有新增/改造模块（包括 `yyjson` 内部、`providers/common`、NDJSON Framer、Embedding/Rerank 响应、异步 `cm_request_t` 与 `cm_uv` 上下文）必须全链路贯通 `cm_allocator_t`，且严禁将 `cm_str_view_t.data` 当作 NUL 结尾 C 字符串使用。
4. **严格分离异步引擎与 `libuv` 依赖边界**：`curl_multi` 异步调度抽象归属 `src/transport/`（不引用 `uv.h`），`uv_poll_t`/`uv_timer_t`/`uv_async_t` 桥接严格隔离在 `adapters/libuv/cm_uv.c`，确保 `CMODEL_WITH_LIBUV=OFF` 时核心库零 libuv 符号依赖与告警。
5. **同批开发任务必须按文件与目录所有权互斥切分**：下游 `task-split` 拆分开发 Batch 时，Phase 1.5 需先落地公共抽象（`cm_adapter.h` v3、`providers/common`、Stream Framer、Transport/Core 修复），再将 Anthropic、Gemini、DashScope、Ollama 四个独立目录分配给同批并发子任务，避免多个任务同时修改 `cm_adapter.c`、`CMakeLists.txt` 或 `cm_client.c`。
