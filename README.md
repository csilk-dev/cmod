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

- **Phase 1 / 1.5 基线与加固**：公共 API（C11/C++11）、统一数据模型、可清理错误对象（块链防覆写/UAF）、取消令牌、全链路自定义分配器与 `yyjson_alc` 贯通、Stream Framer（SSE + NDJSON，O(n) 压实与 EOF 冲刷）、`CURLSH` 锁回调、响应 Header 与 `Retry-After` 解析、保守重试编排。
- **Phase 2~3 多协议适配器**：支持 OpenAI Chat、Anthropic Messages、Gemini GenerateContent、DashScope Native、Ollama Native（NDJSON）五大协议同步与流式 Chat。
- **Phase 4 Embedding & Rerank**：完整实现 `cm_embeddings` / `cm_rerank` 及响应只读访问器（支持 OpenAI / Gemini / DashScope / Ollama）。
- **Phase 5 异步与 libuv 集成**：基于 `curl_multi` + 可插拔循环驱动实现 `cm_chat_async` / `cm_chat_stream_async` / `cm_request_cancel` / `cm_request_destroy` 与 `cm_uv_attach` / `cm_uv_detach`。
