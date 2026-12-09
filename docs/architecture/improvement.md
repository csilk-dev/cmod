# cmodel 架构状态与改进计划

> **文档状态**：Current / Maintained（与代码库当前状态同步）  
> **当前版本**：v0.1.0  
> **语言标准**：公共头文件 C11 / C++11 (`extern "C"`)；内部实现 ISO C23  
> **核心依赖**：libcurl、yyjson、Threads；可选 libuv（零核心强制依赖）

本文档反映 `cmodel` 当前的架构状态、已实现能力、已修复的基线隐患，以及剩余的改进项。具体的公共/内部函数签名、结构体字段与错误码映射请参见源码注释及根目录 `README.md`。

---

## 1. 当前架构状态（v0.1.0）

### 1.1 模块分层与依赖方向

```mermaid
flowchart TB
    Public["Public API (include/cmodel/*.h, C11/C++11)"]
    Core["Core 编排层 (src/core/)"]
    ErrorUtils["Error & Utils (src/error/, src/utils/)"]
    ProviderIF["Provider 抽象与注册表 (src/provider/)"]
    Adapters["协议适配器 (src/providers/*)"]
    Common["适配器共享基础 (src/providers/common/)"]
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
    Core --> Common
    ProviderIF --> Adapters
    Adapters --> Common
    Adapters --> ErrorUtils
    Adapters --> ExtDeps
    Common --> ErrorUtils
    Common --> ExtDeps
    Stream --> ErrorUtils
    Stream --> ExtDeps
    Transport --> Stream
    Transport --> ErrorUtils
    Transport --> ExtDeps
    UvBridge --> Core
    UvBridge --> Transport
    UvBridge --> ExtDeps
```

### 1.2 模块清单与实现状态

| 模块层级 | 文件路径 | 核心职责 | 实现状态 |
|:---|:---|:---|:---|
| 构建系统 | `CMakeLists.txt` | C23 编译、shared/static 目标、协议开关、Sanitizer、安装规则 | 已完整 |
| 公共 API | `include/cmodel/*.h` | C11/C++11 兼容声明、数据类型、生命周期、Chat/Stream/Embedding/Async/UV 接口 | 已完整 |
| Core 客户端与编排 | `src/core/cm_client.c`, `cm_client_cfg.c`, `cm_orchestration.c` | 端点/模型注册与冻结、能力校验、凭证获取与擦除、同步重试、流式调度 | 已完整 |
| Core 模型与响应 | `cm_message.c`, `cm_request.c`, `cm_tools.c`, `cm_response.c`, `cm_cancel.c` | 结构体初始化、不透明响应存储/销毁、原子取消令牌 | 已完整 |
| Embedding / Rerank | `src/core/cm_embedding.c` | 同步与异步 Embedding/Rerank API、统一重试管线、响应访问器 | 已完整 |
| 异步 API | `src/core/cm_async.c` | 异步 Chat/Stream/Embedding/Rerank 生命周期、深拷贝隔离、引用计数、非阻塞重试、跨线程取消 | 已完整 |
| 错误与工具 | `src/error/cm_error.c`, `src/utils/cm_allocator.c`, `cm_credential.c`, `cm_str_view.c` | 可清理错误存储、默认分配器、凭证回调桥接、跨平台 `cm_secure_zero()` 擦除、视图比较 | 已完整 |
| Provider 抽象层 | `src/provider/cm_adapter.h`, `cm_adapter.c` | `cm_protocol_adapter_vtable_t`（abi v3）、线程安全静态注册表、`cm_result_t` 存储池 | 已完整 |
| OpenAI Chat 适配器 | `src/providers/openai_chat/cm_openai_chat.c` | OpenAI Chat Completions 编码/解码、流式增量、并行工具累积、思考模型识别 | 已完整 |
| OpenAI Responses 适配器 | `src/providers/openai_responses/cm_openai_responses.c` | OpenAI Responses API 编码/解码、SSE 流式 | 已完整 |
| Anthropic 适配器 | `src/providers/anthropic/cm_anthropic.c` | Anthropic Messages API、content_block 事件、thinking.signature、tool_result | 已完整 |
| Gemini 适配器 | `src/providers/gemini/cm_gemini.c` | Gemini GenerateContent、thoughtSignature、合成 tool ID、functionCall/Response | 已完整 |
| DashScope 适配器 | `src/providers/dashscope/cm_dashscope.c` | DashScope 原生端点、SSE 流式、Embedding/Rerank | 已完整 |
| Ollama 适配器 | `src/providers/ollama/cm_ollama.c` | Ollama NDJSON 流式、无凭证选项、done: true 结束标识 | 已完整 |
| 适配器共享层 | `src/providers/common/cm_provider_common.c/.h` | yyjson_alc 桥接、URL 安全拼接、视图长度安全拷贝、provider_options 合并 | 已完整 |
| Stream Engine | `src/stream/cm_sse_parser.c`, `cm_stream_framer.c` | SSE/NDJSON 分帧、EOF flush、O(n) 读偏移压实、尺寸限制 | 已完整 |
| Transport & 连接池 | `src/transport/cm_transport.c`, `cm_curl_pool.c`, `cm_multi_engine.c` | easy/multi handle 池、CURLSH 锁回调、`CURLOPT_NOSIGNAL`/协议白名单/重定向默认关闭与按需开启、非流式自动压缩、Retry-After 解析、异步引擎 | 已完整 |
| libuv 适配模块 | `adapters/libuv/cm_uv.c` | uv_poll_t/uv_timer_t/uv_async_t 桥接、curl_multi socket/timer 翻译 | 已完整 |
| 示例与测试 | `examples/`, `tests/` | 6 个示例（含独立 `cm_client_poll` 异步流式/Embedding/Rerank 示例）、单元/兼容/提供商/集成/并发/基准/模糊测试 | 已完整 |

### 1.3 已实现能力矩阵

| 能力域 | OpenAI Chat | OpenAI Responses | Anthropic | Gemini | DashScope | Ollama |
|:---|:---:|:---:|:---:|:---:|:---:|:---:|
| 同步 Chat | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| 流式 Chat (SSE/NDJSON) | ✅ (SSE) | ✅ (SSE) | ✅ (SSE) | ✅ (SSE) | ✅ (SSE) | ✅ (NDJSON) |
| 异步 Chat | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Embedding | ✅ (/embeddings) | ❌ | ❌ | ✅ (embedContent) | ✅ (text-embedding) | ✅ (/api/embed) |
| Rerank | ❌ | ❌ | ❌ | ❌ | ✅ (text-rerank) | ❌ |
| 工具调用 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| 多模态 (图像/音频/文件) | ✅ | ✅ | ✅ | ✅ | ✅ | ⚠️ |
| 思考/推理链 | ✅ (o1/o3/o4/gpt-5) | ✅ (reasoning summary/signature) | ✅ (thinking.signature) | ✅ (thoughtSignature) | ⚠️ | ✅ (thinking) |
| 流式分帧 | SSE | SSE | SSE (event:) | SSE | SSE | NDJSON |
| 认证策略 | Bearer | Bearer | x-api-key | x-goog-api-key | Bearer | 可选 Bearer |

---

## 2. 已修复的基线隐患（Phase 1.5 加固）

架构文档早期版本（commit `c2dde2b` 基线）中列出的以下隐患，在当前代码中均已修复：

| # | 隐患 | 修复位置 | 修复措施 |
|:---|:---|:---|:---|
| 1 | 重试循环过早擦除凭证，导致 429/5xx 重试使用全零密钥 | `src/core/cm_client.c` (`cm_client_exec_sync`) | `memset_explicit(secret, ...)` 移至所有重试结束后统一执行 |
| 2 | `cm_chat_response_set_tool_calls` 悬空指针（UAF），tool_calls 浅拷贝视图指向 `cm_result_t.str_pool` | `src/core/cm_response.c` | 改为深拷贝 `id`/`name`/`arguments_json` 到响应自有缓冲 |
| 3 | 跨分配器错配：`yyjson_mut_doc_new(NULL)` 走 libc malloc，却用自定义 `free_fn` 释放 `out->body` | `src/providers/openai_chat/cm_openai_chat.c`, `src/providers/common/` | 统一通过 `cm_yyjson_alc_from(a)` 将 `cm_allocator_t` 桥接为 `yyjson_alc` |
| 4 | OpenAI Bearer 前缀长度硬编码 20 字节（实际 22，截断 `"r "`） | `src/providers/openai_chat/cm_openai_chat.c` | 使用 `sizeof(bearer_prefix) - 1` 计算真实长度 |
| 5 | OpenAI 多模态编码缺少 `"type"` 与嵌套 `image_url.url` | `src/providers/openai_chat/cm_openai_chat.c` (`encode_message`) | 已正确实现 `image_url`、`input_audio`、`file` 的类型嵌套结构 |
| 6 | 非 NUL 结尾 `cm_str_view_t` 越界风险（`strlen`/`strcpy`） | 所有适配器 + `src/providers/common/` | 统一使用 `cm_yy_add_view` / `cm_yy_arr_add_view` 等长度安全拷贝，禁止假设 NUL 结尾 |
| 7 | Transport `CURLSH` 无锁回调，多线程共享 DNS/SSL 缓存存在数据竞争 | `src/transport/cm_curl_pool.c` | 实现 `curl_share_lock_cb` / `curl_share_unlock_cb`，按 `curl_lock_data` 分段加锁 |
| 8 | `header_cb` 将 `nmemb` 误当行数循环，越界读取风险 | `src/transport/cm_transport.c` | 已按单行 header 处理，无越界 |
| 9 | 配置与视图悬空风险（浅拷贝字符串视图） | `src/core/cm_client.c` (`client_dup_view`) | 启动前深拷贝所有字符串视图到客户端自有 arena |
| 10 | `cm_error.c` 内联缓冲多字段覆盖风险 | `src/error/cm_error.c` | 使用累加偏移游标，确保 `message`/`provider_code`/`request_id`/`raw_error_json` 可同时安全共存 |
| 11 | 宏与目标名不一致：`CMOD_HAVE_LIBUV` vs `CMODEL_HAVE_LIBUV` | `include/cmodel/cm_config.h.in`, `CMakeLists.txt` | 统一为 `CMOD_HAVE_LIBUV`（`cm_config.h.in`、`cmodel.h`、测试文件均使用此名） |

---

## 3. 架构红线（所有后续设计与实现必须遵守）

1. **红线 1 — 公共 API 与内部实现的语言标准严格隔离**  
   公共头文件保持纯正 C11 / C++11 (`extern "C"`)；内部统一 ISO C23。禁止在公共头中出现 C23 关键字、`stdatomic.h` 暴露、变长数组等。

2. **红线 2 — 零核心符号耦合与编译期可裁剪性**  
   `src/core/`、`src/transport/`、`src/stream/` 严禁直接引用具体厂商适配器符号或 `uv_*` 符号。任意组合关闭协议开关与 `CMODEL_WITH_LIBUV=OFF` 时，核心库与测试必须零告警编译并正常链接。

3. **红线 3 — 分配器全链路贯穿，严禁跨分配器释放**  
   所有配置自定义 `cm_allocator_t` 的对象，其生命周期内全部堆内存必须走同一分配器实例。`yyjson` 通过 `yyjson_alc` 桥接。第三方库自管内存（`curl_slist`、`curl_multi` 等）由对应销毁函数释放。

4. **红线 4 — 线程安全边界清晰，注册表冻结无锁化与引擎隔离**  
   `cm_client_start()` 后端点/模型表只读冻结，无锁查找。同步接口多线程并发安全；异步引擎单事件循环线程亲和性；跨线程仅通过原子标记 + 唤醒机制投递取消。

5. **红线 5 — 凭证最小暴露与强制擦除**  
   原始密钥仅存在于短期栈缓冲，编码及释放请求头后立即通过跨平台 `cm_secure_zero()` 擦除。重试期间不保留长期明文副本，严禁写入日志、`cm_error_t.raw_error_json` 或响应元数据。

6. **红线 6 — 禁止 Core/Transport 绕过 Vtable 感知协议差异**  
   所有协议差异（Chat/Embedding/Rerank、错误解析、流式分帧 SSE/NDJSON）必须通过 `cm_protocol_adapter_vtable_t` 交互。Core/Transport 中不得出现 `if (protocol == ...)` 分支判断。

---

## 4. 剩余改进项（Backlog）

以下是当前代码库中尚未完全覆盖、可作为后续迭代的改进方向：

| 优先级 | 改进项 | 说明 | 建议文件 |
|:---|:---|:---|:---|
| 中 | **嵌入式/资源受限环境裁剪** | 提供更细粒度的构建选项（如仅嵌入 OpenAI Chat，禁用所有多模态部分），减少二进制体积 | `CMakeLists.txt` |
| 中 | **流式响应背压与速率限制** | 在 SSE/NDJSON 解析层增加可配置的背压策略，避免高速 token 输出下内存缓冲无限制增长 | `src/stream/cm_stream_framer.c` |
| 低 | **公共头访问器对齐** | `cm_embedding.h` 访问器已与 `cm_response.h` 模式对齐，可考虑补充 `get_provider_metadata` 等访问器保持一致性 | `include/cmodel/cm_embedding.h` |
| 低 | **性能基准回归** | 在 CI 中加入 `tests/benchmark/` 的性能回归检查，防止帧解码/JSON 编码性能退化 | `.github/workflows/ci.yml` |

> **v0.1.0 已完成加固项**：异步 Embedding/Rerank（`cm_embeddings_async` / `cm_rerank_async`）、独立 `cm_client_poll` 多任务示例（`examples/async_poll.c`）、跨平台 `cm_secure_zero()` 擦除封装、libcurl 传输安全加固（`CURLOPT_NOSIGNAL`、`http/https` 协议限制、默认禁用 3xx 重定向与 opt-in `follow_redirects`、非流式 `Accept-Encoding` 自动解压、`CURLOPT_POSTFIELDSIZE_LARGE`）、先解包错误再判断重试（`CM_ERR_QUOTA` 禁重试 / 529 可重试）与可取消退避休眠、libuv 跨线程唤醒互斥同步，以及 6 大厂商官方协议（流式顺序、多模态计数、Data URI、同角色合并、Prompt Caching、畸形 Embedding 拒绝）全面对齐。

---

## 5. 向后兼容性承诺

- 公共头文件保留全部已有函数名与结构体布局；扩展配置或结果结构时保留 `struct_size` 前置校验，严格维持已有枚举值顺序（新增项仅追加在尾部）。
- `cm_protocol_adapter_vtable_t` 为内部契约，不对外暴露 ABI，可在内部版本中演进。
- CMake 选项保持向后兼容，新增选项默认不改变现有构建行为。

---

## 6. 给贡献者的架构红线（下游开发须知）

1. **禁止跨阶段破坏头文件语言与 ABI 兼容性**：新增访问器或异步接口时，必须严格遵守 C11/C++11 (`extern "C"`) 兼容子集，保持已有公开结构体二进制布局与枚举数值不变。
2. **禁止 Core/Transport 层绕过 Vtable 感知任何协议差异**：任何协议分支判断不得出现在 `src/core/` 或 `src/transport/` 中。
3. **禁止绕过自定义分配器与零拷贝视图边界**：所有新增模块必须全链路贯通 `cm_allocator_t`，严禁将 `cm_str_view_t.data` 当作 NUL 结尾 C 字符串使用。
4. **严格分离异步引擎与 `libuv` 依赖边界**：`curl_multi` 异步调度抽象归属 `src/transport/`（不引用 `uv.h`），`uv_poll_t`/`uv_timer_t`/`uv_async_t` 桥接严格隔离在 `adapters/libuv/cm_uv.c`。
5. **同批开发任务必须按文件与目录所有权互斥切分**：避免多个任务同时修改 `cm_adapter.c`、`CMakeLists.txt` 或 `cm_client.c`。
