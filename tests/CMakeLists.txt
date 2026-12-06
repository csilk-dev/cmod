# Tests must always run with assert() enabled, even in Release builds
# (NDEBUG would disable assert and skip side-effecting calls inside it).
add_compile_options(-UNDEBUG)

add_executable(test_error test_error.c)
target_link_libraries(test_error PRIVATE cmod)
add_test(NAME test_error COMMAND test_error)

add_executable(test_types ../src/core/test_types.c)
target_link_libraries(test_types PRIVATE cmod)
add_test(NAME test_types COMMAND test_types)

add_executable(test_provider test_provider.c)
target_link_libraries(test_provider PRIVATE cmod)
add_test(NAME test_provider COMMAND test_provider)

add_executable(test_sse_parser test_sse_parser.c)
target_link_libraries(test_sse_parser PRIVATE cmod)
add_test(NAME test_sse_parser COMMAND test_sse_parser)

add_executable(test_openai_chat test_openai_chat.c)
target_link_libraries(test_openai_chat PRIVATE cmod)
add_test(NAME test_openai_chat COMMAND test_openai_chat)

add_executable(test_client_registry test_client_registry.c)
target_link_libraries(test_client_registry PRIVATE cmod)
add_test(NAME test_client_registry COMMAND test_client_registry)

add_executable(test_stream test_stream.c)
target_link_libraries(test_stream PRIVATE cmod)
add_test(NAME test_stream COMMAND test_stream)

add_executable(test_tool test_tool.c)
target_link_libraries(test_tool PRIVATE cmod)
add_test(NAME test_tool COMMAND test_tool)

add_executable(test_transport test_transport.c)
target_link_libraries(test_transport PRIVATE cmod)
add_test(NAME test_transport COMMAND test_transport)

add_executable(test_providers test_providers.c)
target_link_libraries(test_providers PRIVATE cmod)
add_test(NAME test_providers COMMAND test_providers)

add_executable(test_tool_assembly test_tool_assembly.c)
target_link_libraries(test_tool_assembly PRIVATE cmod)
target_include_directories(test_tool_assembly PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test_tool_assembly COMMAND test_tool_assembly)

add_executable(test_embed test_embed.c)
target_link_libraries(test_embed PRIVATE cmod)
add_test(NAME test_embed COMMAND test_embed)

add_executable(test_async test_async.c)
target_link_libraries(test_async PRIVATE cmod)
target_compile_definitions(test_async PRIVATE
    CMOD_MOCK_SERVER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/mock_server.py")
add_test(NAME test_async COMMAND test_async)

add_executable(test_edge_cases test_edge_cases.c)
target_link_libraries(test_edge_cases PRIVATE cmod)
add_test(NAME test_edge_cases COMMAND test_edge_cases)

# OOM fault-injection test: wrap malloc/calloc/realloc to inject failures
add_executable(test_oom test_oom.c)
target_link_libraries(test_oom PRIVATE cmod)
target_link_options(test_oom PRIVATE
    -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc)
add_test(NAME test_oom COMMAND test_oom)

# Thread-safety test (run under TSan in CI)
find_package(Threads REQUIRED)
add_executable(test_thread_safety test_thread_safety.c)
target_link_libraries(test_thread_safety PRIVATE cmod Threads::Threads)
add_test(NAME test_thread_safety COMMAND test_thread_safety)

# Benchmark (not a CTest test; run manually)
add_executable(bench_sse bench_sse.c)
target_link_libraries(bench_sse PRIVATE cmod)

# Provider streaming (Anthropic/Gemini SSE handlers with official payloads)
add_executable(test_provider_stream test_provider_stream.c)
target_link_libraries(test_provider_stream PRIVATE cmod)
add_test(NAME test_provider_stream COMMAND test_provider_stream)

# Production hardening: size cap, TLS/proxy config, Retry-After, key scrub
add_executable(test_hardening test_hardening.c)
target_include_directories(test_hardening PRIVATE
    ${CMAKE_SOURCE_DIR}/src/providers
    ${CMAKE_SOURCE_DIR}/third_party/yyjson)
target_link_libraries(test_hardening PRIVATE cmod)
add_test(NAME test_hardening COMMAND test_hardening)

# C++ header compatibility: every public header must compile as C++
if(CMAKE_CXX_COMPILER)
    add_executable(test_cpp_headers test_cpp_headers.cpp)
    target_link_libraries(test_cpp_headers PRIVATE cmod)
    add_test(NAME test_cpp_headers COMMAND test_cpp_headers)
endif()

# End-to-end against a local mock HTTP server.
# The test binary forks/execs mock_server.py itself (path via CMOD_MOCK_SERVER env
# or compile definition), so plain CTest works.
add_executable(test_e2e_mock test_e2e_mock.c)
target_link_libraries(test_e2e_mock PRIVATE cmod)
target_compile_definitions(test_e2e_mock PRIVATE
    CMOD_MOCK_SERVER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/mock_server.py")
add_test(NAME test_e2e_mock COMMAND test_e2e_mock)
# Concurrency stress: N threads share one client against the mock server
add_executable(test_stress test_stress.c)
target_link_libraries(test_stress PRIVATE cmod pthread)
target_compile_definitions(test_stress PRIVATE
    CMOD_MOCK_SERVER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/mock_server.py")
add_test(NAME test_stress COMMAND test_stress)

# HTTP benchmark: keep-alive pool vs one-shot clients (manual run, not a CTest)
add_executable(bench_http bench_http.c)
target_link_libraries(bench_http PRIVATE cmod pthread)
target_compile_definitions(bench_http PRIVATE
    CMOD_MOCK_SERVER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/mock_server.py")
