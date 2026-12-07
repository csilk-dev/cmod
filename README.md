# cmodel

C23 通用多模型统一适配 SDK（RFC-0001 v1.1 基线）。

- 公共头文件：include/cmodel/*.h，严格保持 C11 / C++11（extern "C"）兼容子集
- 内部实现：ISO C23
- 核心依赖：libcurl、yyjson；可选 libuv

## 构建

    cmake -B build -DCMAKE_BUILD_TYPE=Debug
    cmake --build build
    ctest --test-dir build

## 状态

Phase 1 核心链路完整：公共 API、统一数据模型、错误/取消/分配器、
SSE Parser（EOF 冲刷 + O(n) 读偏移压实 + 尺寸限制）、OpenAI Chat
适配器、线程安全静态适配器注册表、curl easy 池（DNS/SSL session
共享 + 进程级全局引用计数）与同步/流式传输、响应 Header 捕获与
Retry-After 解析、保守重试编排。分配器贯穿 encode/decode/transport
全链路。Embedding/Rerank 已有可链接桩实现（Phase 4）。

进行中：Anthropic/Gemini/DashScope/Ollama 适配器、异步 API
（Phase 5，cm_chat_async 仅桩）、libuv 集成（桩）。
