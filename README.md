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

Phase 0/1 骨架：公共 API、统一数据模型、错误/取消/分配器、SSE Parser、
OpenAI Chat 适配器、静态适配器注册表。Transport（curl easy 池）为下一批。
