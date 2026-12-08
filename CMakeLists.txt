cmake_minimum_required(VERSION 3.16)
project(cmodel
    VERSION 1.1.0
    LANGUAGES C
)

set(CMODEL_VERSION_MAJOR 1)
set(CMODEL_VERSION_MINOR 1)
set(CMODEL_VERSION_PATCH 0)

# C 标准：内部实现 C23，公共头文件保持 C11 兼容
if(NOT CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 23)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(CMODEL_BUILD_SHARED "Build shared library" ON)
option(CMODEL_BUILD_STATIC "Build static library" ON)
option(CMODEL_BUILD_OPENAI "Build OpenAI Chat adapter" ON)
option(CMODEL_BUILD_ANTHROPIC "Build Anthropic adapter" ON)
option(CMODEL_BUILD_GEMINI "Build Gemini adapter" ON)
option(CMODEL_BUILD_DASHSCOPE "Build DashScope adapter" ON)
option(CMODEL_BUILD_OLLAMA "Build Ollama adapter" ON)
option(CMODEL_WITH_LIBUV "Enable libuv integration" OFF)
option(CMODEL_BUILD_TESTS "Build tests" ON)
option(CMODEL_BUILD_EXAMPLES "Build examples" ON)
option(CMODEL_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(CMODEL_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(CMODEL_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
elseif(MSVC)
    add_compile_options(/W4)
endif()

if(CMODEL_ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()
if(CMODEL_ENABLE_UBSAN)
    add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=undefined)
endif()
if(CMODEL_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

find_package(CURL REQUIRED)
find_package(yyjson REQUIRED CONFIG)
find_package(Threads REQUIRED)

if(CMODEL_WITH_LIBUV)
    find_package(LibUV QUIET)
    if(NOT TARGET LibUV::LibUV)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(LIBUV QUIET IMPORTED_TARGET libuv)
        endif()
        if(TARGET PkgConfig::LIBUV)
            add_library(LibUV::LibUV ALIAS PkgConfig::LIBUV)
        else()
            find_path(LIBUV_INCLUDE_DIR NAMES uv.h REQUIRED)
            find_library(LIBUV_LIBRARY NAMES uv libuv REQUIRED)
            add_library(LibUV::LibUV UNKNOWN IMPORTED)
            set_target_properties(LibUV::LibUV PROPERTIES
                IMPORTED_LOCATION "${LIBUV_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${LIBUV_INCLUDE_DIR}"
            )
        endif()
    endif()
endif()

set(CMOD_HAVE_LIBUV ${CMODEL_WITH_LIBUV})

include(GNUInstallDirs)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel/cm_config.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/include/cmodel/cm_config.h"
)

# ==================== 核心库 ====================

set(CMODEL_SOURCES
    src/core/cm_client.c
    src/core/cm_client_cfg.c
    src/core/cm_async.c
    src/core/cm_orchestration.c
    src/core/cm_message.c
    src/core/cm_tools.c
    src/core/cm_request.c
    src/core/cm_response.c
    src/core/cm_embedding.c
    src/core/cm_cancel.c
    src/error/cm_error.c
    src/utils/cm_str_view.c
    src/utils/cm_allocator.c
    src/utils/cm_credential.c
    src/transport/cm_transport.c
    src/transport/cm_curl_pool.c
    src/transport/cm_multi_engine.c
    src/stream/cm_sse_parser.c
    src/stream/cm_stream_framer.c
    src/provider/cm_adapter.c
    src/providers/common/cm_provider_common.c
)

if(CMODEL_BUILD_OPENAI)
    list(APPEND CMODEL_SOURCES src/providers/openai_chat/cm_openai_chat.c)
endif()
if(CMODEL_BUILD_ANTHROPIC)
    list(APPEND CMODEL_SOURCES src/providers/anthropic/cm_anthropic.c)
endif()
if(CMODEL_BUILD_GEMINI)
    list(APPEND CMODEL_SOURCES src/providers/gemini/cm_gemini.c)
endif()
if(CMODEL_BUILD_DASHSCOPE)
    list(APPEND CMODEL_SOURCES src/providers/dashscope/cm_dashscope.c)
endif()
if(CMODEL_BUILD_OLLAMA)
    list(APPEND CMODEL_SOURCES src/providers/ollama/cm_ollama.c)
endif()

if(CMODEL_BUILD_SHARED)
    add_library(cmodel SHARED ${CMODEL_SOURCES})
    target_compile_definitions(cmodel PRIVATE CMODEL_BUILDING_DLL)
    set_target_properties(cmodel PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION ${CMODEL_VERSION_MAJOR})
endif()

if(CMODEL_BUILD_STATIC)
    add_library(cmodel_static STATIC ${CMODEL_SOURCES})
    set_target_properties(cmodel_static PROPERTIES OUTPUT_NAME cmodel)
endif()

foreach(tgt cmodel cmodel_static)
    if(TARGET ${tgt})
        target_include_directories(${tgt} PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include/cmodel>
            $<INSTALL_INTERFACE:include/cmodel>
        )
        target_include_directories(${tgt} PRIVATE
            src/core src/error src/utils src/transport src/stream src/provider src/providers/common
        )
        target_link_libraries(${tgt} PUBLIC CURL::libcurl yyjson::yyjson Threads::Threads)
        if(CMODEL_BUILD_OPENAI)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_OPENAI_CHAT=1)
            target_include_directories(${tgt} PRIVATE src/providers/openai_chat)
        endif()
        if(CMODEL_BUILD_ANTHROPIC)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_ANTHROPIC=1)
            target_include_directories(${tgt} PRIVATE src/providers/anthropic)
        endif()
        if(CMODEL_BUILD_GEMINI)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_GEMINI=1)
            target_include_directories(${tgt} PRIVATE src/providers/gemini)
        endif()
        if(CMODEL_BUILD_DASHSCOPE)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_DASHSCOPE=1)
            target_include_directories(${tgt} PRIVATE src/providers/dashscope)
        endif()
        if(CMODEL_BUILD_OLLAMA)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_OLLAMA=1)
            target_include_directories(${tgt} PRIVATE src/providers/ollama)
        endif()
        if(CMODEL_WITH_LIBUV)
            target_compile_definitions(${tgt} PRIVATE CMODEL_HAVE_LIBUV=1 CMOD_HAVE_LIBUV=1)
            target_link_libraries(${tgt} PUBLIC LibUV::LibUV)
        endif()
    endif()
endforeach()

# 测试/示例默认链接目标：优先 shared，关闭 shared 时回退 static；
# 两者都关时不构建测试与示例
if(CMODEL_BUILD_SHARED)
    set(CMODEL_LIB_TARGET cmodel)
elseif(CMODEL_BUILD_STATIC)
    set(CMODEL_LIB_TARGET cmodel_static)
endif()

# libuv 适配模块（可选独立目标）
if(CMODEL_WITH_LIBUV AND CMODEL_LIB_TARGET)
    add_library(cmodel_uv STATIC adapters/libuv/cm_uv.c)
    target_include_directories(cmodel_uv PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include/cmodel>
    )
    target_include_directories(cmodel_uv PRIVATE src/core src/transport src/error src/provider src/stream)
    target_compile_definitions(cmodel_uv PRIVATE CMODEL_HAVE_LIBUV=1 CMOD_HAVE_LIBUV=1)
    target_link_libraries(cmodel_uv PUBLIC ${CMODEL_LIB_TARGET} LibUV::LibUV)
endif()

if(CMODEL_BUILD_TESTS AND CMODEL_LIB_TARGET)
    enable_testing()
    add_subdirectory(tests/unit)
    add_subdirectory(tests/integration)
    add_subdirectory(tests/providers)
    add_subdirectory(tests/concurrency)
endif()

if(CMODEL_BUILD_EXAMPLES AND CMODEL_LIB_TARGET)
    add_subdirectory(examples)
endif()

# ==================== 安装 ====================

set(CMODEL_INSTALL_TARGETS)
if(TARGET cmodel)
    list(APPEND CMODEL_INSTALL_TARGETS cmodel)
endif()
if(TARGET cmodel_static)
    list(APPEND CMODEL_INSTALL_TARGETS cmodel_static)
endif()

install(TARGETS ${CMODEL_INSTALL_TARGETS}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cmodel
    FILES_MATCHING PATTERN "*.h" PATTERN "*.in" EXCLUDE
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/cmodel/cm_config.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cmodel
)
