# Ollama 真实场景测试（手动运行）

本目录下的 C 测试程序用于在**真实本地 ollama 部署**上验证 cmodel SDK 的 Ollama 原生协议适配层（`src/providers/ollama/cm_ollama.c`）。

## 设计原则

- **不加入自动构建/测试**：未在任何 `CMakeLists.txt` 中 `add_subdirectory` 或 `add_executable`，不会被 `ctest` 自动拾取，也不会影响 CI。
- **仅用于真实场景验证**：需要本地 ollama 服务运行（默认 `http://localhost:11434`），并已拉取相应模型。
- 每次修改后，如需验证，请手动编译运行（见下文）。

## 文件清单

| 文件 | 用途 | 所需模型 |
|------|------|---------|
| `ollama_adapter_test.c` | 综合集成测试：同步非流式聊天、流式聊天（NDJSON）、工具/函数调用、嵌入向量 | `qwen4:latest` + `nomic-embed-text:latest` |
| `ollama_tool_embed_test.c` | 工具调用 + 嵌入向量独立验证 | `qwen4:latest` + `nomic-embed-text:latest` |
| `ollama_vision_test.c` | 图片理解（`CM_PART_IMAGE_DATA` 内联二进制） | `qwen4:latest`（capabilities 含 `vision`） |

## 手动编译与运行

在项目根目录（已 `cmake --build` 过，`build/lib` 中有 `libcmodel`）执行：

```bash
# 以 ollama_adapter_test.c 为例，其他文件同理
gcc -std=c23 \
  -I include -I build/include -I build/include/cmodel \
  -I src/core -I src/error -I src/utils -I src/transport \
  -I src/stream -I src/provider -I src/providers/common -I src/providers/ollama \
  -I /tmp/csilk-ai-verify-prefix/include \
  tests/manual/ollama_adapter_test.c \
  -L build/lib -L /tmp/csilk-ai-verify-prefix/lib \
  -lcmodel -lyyjson -lcurl -lpthread \
  -o build/bin/ollama_adapter_test \
  -Wl,-rpath,$PWD/build/lib

./build/bin/ollama_adapter_test
```

> 注意：`-I /tmp/csilk-ai-verify-prefix/include` 和 `-L /tmp/csilk-ai-verify-prefix/lib` 是本机 yyjson 安装路径，请根据你的实际环境替换为系统 yyjson 的头文件/库路径。

## 前提条件

1. **ollama 服务运行中**：
   ```bash
   curl http://localhost:11434/api/tags
   ```
2. **已拉取模型**（以本机为例）：
   ```bash
   ollama pull qwen4
   ollama pull nomic-embed-text
   ```
3. **凭据**：本地 ollama 通常不需要 `Authorization: Bearer`，测试程序中 credential provider 返回 `CM_OK` 但不填充 secret，适配层会相应省略认证头。

## 已验证通过

在本机（Manjaro Linux，ollama 0.40.21，qwen4:latest 56.4B，nomic-embed-text:latest）上全部通过：

- 同步非流式聊天（含 thinking 块）
- 流式聊天 NDJSON（流式文本 + finish 事件）
- 工具/函数调用（`get_weather`，参数 `{"city":"上海"}`）
- 嵌入向量（2 个向量，768 维）
- 图片理解（`CM_PART_IMAGE_DATA`，识别图片中的 "Hello Image" 文字）
