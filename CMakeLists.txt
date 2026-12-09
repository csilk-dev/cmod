cmake_minimum_required(VERSION 3.16)
project(cmodel
    VERSION 0.1.0
    LANGUAGES C
)

set(CMODEL_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(CMODEL_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(CMODEL_VERSION_PATCH ${PROJECT_VERSION_PATCH})

# C 标准：内部实现 C23，公共头文件保持 C11/C++11 兼容
if(NOT CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 23)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(CMODEL_BUILD_SHARED "Build shared library" ON)
option(CMODEL_BUILD_STATIC "Build static library" ON)
option(CMODEL_BUILD_OPENAI "Build OpenAI Chat adapter" ON)
option(CMODEL_BUILD_OPENAI_RESPONSES "Build OpenAI Responses adapter" ON)
option(CMODEL_BUILD_ANTHROPIC "Build Anthropic adapter" ON)
option(CMODEL_BUILD_GEMINI "Build Gemini adapter" ON)
option(CMODEL_BUILD_DASHSCOPE "Build DashScope adapter" ON)
option(CMODEL_BUILD_OLLAMA "Build Ollama adapter" ON)
option(CMODEL_WITH_LIBUV "Enable libuv integration" OFF)
option(CMODEL_BUILD_TESTS "Build tests" ON)
option(CMODEL_BUILD_EXAMPLES "Build examples" ON)
option(CMODEL_BUILD_BENCHMARKS "Build micro-benchmarks" OFF)
option(CMODEL_ENABLE_FUZZ "Build libFuzzer harnesses (requires Clang)" OFF)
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

include(CheckSymbolExists)
set(_cm_saved_req_flags "${CMAKE_REQUIRED_FLAGS}")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -std=c23")
endif()
check_symbol_exists(memset_explicit "string.h" CMODEL_HAVE_MEMSET_EXPLICIT)
check_symbol_exists(explicit_bzero "string.h" CMODEL_HAVE_EXPLICIT_BZERO)
set(CMAKE_REQUIRED_FLAGS "${_cm_saved_req_flags}")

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
            add_library(LibUV::LibUV INTERFACE IMPORTED)
            set_target_properties(LibUV::LibUV PROPERTIES
                INTERFACE_LINK_LIBRARIES PkgConfig::LIBUV
            )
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
include(CMakePackageConfigHelpers)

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
if(CMODEL_BUILD_OPENAI_RESPONSES)
    list(APPEND CMODEL_SOURCES src/providers/openai_responses/cm_openai_responses.c)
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

set(CMODEL_PRIVATE_DEFS)
if(CMODEL_HAVE_MEMSET_EXPLICIT)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_MEMSET_EXPLICIT=1)
endif()
if(CMODEL_HAVE_EXPLICIT_BZERO)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_EXPLICIT_BZERO=1)
endif()
set(CMODEL_PRIVATE_INCLUDES
    src/core src/error src/utils src/transport src/stream src/provider src/providers/common
)
if(CMODEL_BUILD_OPENAI)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_OPENAI_CHAT=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/openai_chat)
endif()
if(CMODEL_BUILD_OPENAI_RESPONSES)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_OPENAI_RESPONSES=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/openai_responses)
endif()
if(CMODEL_BUILD_ANTHROPIC)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_ANTHROPIC=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/anthropic)
endif()
if(CMODEL_BUILD_GEMINI)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_GEMINI=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/gemini)
endif()
if(CMODEL_BUILD_DASHSCOPE)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_DASHSCOPE=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/dashscope)
endif()
if(CMODEL_BUILD_OLLAMA)
    list(APPEND CMODEL_PRIVATE_DEFS CMODEL_HAVE_OLLAMA=1)
    list(APPEND CMODEL_PRIVATE_INCLUDES src/providers/ollama)
endif()

if(CMODEL_BUILD_SHARED OR CMODEL_BUILD_STATIC)
    add_library(cmodel_objs OBJECT ${CMODEL_SOURCES})
    set_target_properties(cmodel_objs PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_include_directories(cmodel_objs
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include/cmodel>
        PRIVATE
            ${CMODEL_PRIVATE_INCLUDES}
    )
    target_compile_definitions(cmodel_objs PRIVATE ${CMODEL_PRIVATE_DEFS})
    target_link_libraries(cmodel_objs PUBLIC CURL::libcurl yyjson::yyjson Threads::Threads)
endif()

if(CMODEL_BUILD_SHARED)
    add_library(cmodel SHARED $<TARGET_OBJECTS:cmodel_objs>)
    target_compile_definitions(cmodel PRIVATE CMODEL_BUILDING_DLL)
    set_target_properties(cmodel PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION ${CMODEL_VERSION_MAJOR}
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
endif()

if(CMODEL_BUILD_STATIC)
    add_library(cmodel_static STATIC $<TARGET_OBJECTS:cmodel_objs>)
    set_target_properties(cmodel_static PROPERTIES OUTPUT_NAME cmodel)
endif()

foreach(tgt cmodel cmodel_static)
    if(TARGET ${tgt})
        target_include_directories(${tgt} PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include/cmodel>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/cmodel>
        )
        target_link_libraries(${tgt} PUBLIC CURL::libcurl yyjson::yyjson Threads::Threads)
    endif()
endforeach()

# 测试/示例默认链接目标：优先 shared，关闭 shared 时回退 static；
# 两者都关时不构建测试与示例
if(TARGET cmodel)
    set(CMODEL_LIB_TARGET cmodel)
elseif(TARGET cmodel_static)
    set(CMODEL_LIB_TARGET cmodel_static)
endif()

# 白盒单元测试需要访问非导出内部符号，优先链接 static 或直接使用对象库
if(TARGET cmodel_static)
    set(CMODEL_INTERNAL_TEST_LIBS cmodel_static)
elseif(TARGET cmodel_objs)
    set(CMODEL_INTERNAL_TEST_LIBS cmodel_objs)
endif()

# libuv 适配模块（可选独立目标，核心库不链接 LibUV）
if(CMODEL_WITH_LIBUV AND CMODEL_LIB_TARGET)
    add_library(cmodel_uv STATIC adapters/libuv/cm_uv.c)
    set_target_properties(cmodel_uv PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_include_directories(cmodel_uv PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/cmodel>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include/cmodel>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/cmodel>
    )
    target_include_directories(cmodel_uv PRIVATE src/core src/transport src/error src/provider src/stream)
    target_compile_definitions(cmodel_uv PRIVATE CMOD_HAVE_LIBUV=1)
    target_link_libraries(cmodel_uv PUBLIC ${CMODEL_LIB_TARGET} LibUV::LibUV)
endif()

if(CMODEL_BUILD_TESTS AND CMODEL_LIB_TARGET)
    enable_testing()
    add_subdirectory(tests/unit)
    add_subdirectory(tests/compat)
    add_subdirectory(tests/integration)
    add_subdirectory(tests/providers)
    add_subdirectory(tests/concurrency)
    add_subdirectory(tests/fixtures)
endif()

if(CMODEL_BUILD_BENCHMARKS AND CMODEL_LIB_TARGET)
    add_subdirectory(tests/benchmark)
endif()

if(CMODEL_ENABLE_FUZZ AND CMODEL_LIB_TARGET)
    add_subdirectory(tests/fuzz)
endif()

if(CMODEL_BUILD_EXAMPLES AND CMODEL_LIB_TARGET)
    add_subdirectory(examples)
endif()

# ==================== 安装与包导出 ====================

set(CMODEL_INSTALL_TARGETS)
if(TARGET cmodel)
    list(APPEND CMODEL_INSTALL_TARGETS cmodel)
endif()
if(TARGET cmodel_static)
    list(APPEND CMODEL_INSTALL_TARGETS cmodel_static)
endif()
if(TARGET cmodel_uv)
    list(APPEND CMODEL_INSTALL_TARGETS cmodel_uv)
endif()

if(CMODEL_INSTALL_TARGETS)
    install(TARGETS ${CMODEL_INSTALL_TARGETS}
        EXPORT cmodelTargets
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

    install(EXPORT cmodelTargets
        FILE cmodelTargets.cmake
        NAMESPACE cmodel::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodel
    )

    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmodelConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/cmodelConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodel
    )
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/cmodelConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/cmodelConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/cmodelConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodel
    )

    set(_yyjson_loc "")
    foreach(_prop IMPORTED_LOCATION_RELEASE IMPORTED_LOCATION_RELWITHDEBINFO IMPORTED_LOCATION_DEBUG IMPORTED_LOCATION)
        get_target_property(_cand yyjson::yyjson ${_prop})
        if(_cand)
            set(_yyjson_loc "${_cand}")
            break()
        endif()
    endforeach()
    if(_yyjson_loc)
        get_filename_component(_yyjson_dir "${_yyjson_loc}" DIRECTORY)
        if(_yyjson_dir STREQUAL "/usr/lib" OR _yyjson_dir STREQUAL "/usr/lib64" OR _yyjson_dir STREQUAL "/lib" OR _yyjson_dir STREQUAL "/lib64")
            set(CMODEL_PC_YYJSON_LIBS "-lyyjson")
        else()
            set(CMODEL_PC_YYJSON_LIBS "-L${_yyjson_dir} -lyyjson")
        endif()
    else()
        set(CMODEL_PC_YYJSON_LIBS "-lyyjson")
    endif()

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmodel.pc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/cmodel.pc"
        @ONLY
    )
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/cmodel.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    )

    if(TARGET cmodel_uv)
        configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmodel-uv.pc.in"
            "${CMAKE_CURRENT_BINARY_DIR}/cmodel-uv.pc"
            @ONLY
        )
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/cmodel-uv.pc"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
        )
    endif()
endif()
