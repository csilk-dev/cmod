# cmod - Universal C Language Model Adapter SDK
cmake_minimum_required(VERSION 3.21)
project(cmod
    VERSION 0.1.0
    LANGUAGES C
    DESCRIPTION "Universal C language model adapter SDK"
)


set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Options
option(CMODEL_BUILD_SHARED "Build shared library" ON)
option(CMODEL_BUILD_STATIC "Build static library" ON)
option(CMODEL_BUILD_TESTS "Build tests" ON)
option(CMODEL_BUILD_EXAMPLES "Build examples" ON)
option(USE_ASAN "Enable AddressSanitizer + UBSan" OFF)
option(USE_TSAN "Enable ThreadSanitizer" OFF)
option(CMODEL_BUILD_FUZZ "Build libFuzzer targets (requires clang)" OFF)
option(CMODEL_BUILD_COVERAGE "Build with coverage instrumentation (gcov)" OFF)

# C++ is only enabled for the header-compatibility test (tests/); the library
# itself stays pure C11. Must come before add_subdirectory(tests).
if(CMODEL_BUILD_TESTS)
    enable_language(CXX)
endif()

if(USE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()
if(USE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()

if(CMODEL_BUILD_FUZZ)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "CMODEL_BUILD_FUZZ requires clang")
    endif()
    add_compile_options(-fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=fuzzer,address,undefined)
endif()

if(CMODEL_BUILD_COVERAGE)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "CMODEL_BUILD_COVERAGE requires gcc or clang")
    endif()
    add_compile_options(--coverage -O0 -g)
    add_link_options(--coverage)
endif()


# libcurl
find_package(CURL REQUIRED)

# yyjson: vendored, compiled into the library; include dir added directly
# to library targets to avoid exporting an INTERFACE target in the install set.
set(CMODEL_THIRD_PARTY_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson)

# Sources
set(CMODEL_SOURCES
    third_party/yyjson/yyjson.c
    src/core/cm_error.c
    src/core/cm_client.c
    src/core/cm_config.c
    src/core/cm_request.c
    src/core/cm_response.c
    src/core/cm_tool.c
    src/core/cm_allocator.c
    src/core/cmod.c
    src/core/cm_embed.c
    src/core/cm_async.c
    src/transport/curl_http.c
    src/stream/cm_stream.c
    src/stream/cm_cancel.c
    src/stream/sse_parser.c
    src/stream/tool_assembly.c
    src/providers/openai_chat.c
    src/providers/openai_embed.c
    src/providers/anthropic_messages.c
    src/providers/gemini_generate.c
)

set(CMODEL_PUBLIC_HEADERS
    include/cmod/cmod.h
    include/cmod/cm_types.h
    include/cmod/cm_error.h
    include/cmod/cm_client.h
    include/cmod/cm_config.h
    include/cmod/cm_request.h
    include/cmod/cm_response.h
    include/cmod/cm_stream.h
    include/cmod/cm_cancel.h
    include/cmod/cm_tool.h
    include/cmod/cm_transport.h
    include/cmod/cm_provider.h
    include/cmod/cm_embed.h
    include/cmod/cm_async.h
    include/cmod/cm_allocator.h
    include/cmod/cm_sse_parser.h
    include/cmod/cm_metrics.h
)

# Common compile settings for both library variants
set(CMODEL_PRIVATE_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/providers
    ${CMAKE_CURRENT_SOURCE_DIR}/src/stream)

# Library target
if(CMODEL_BUILD_STATIC)
    add_library(cmod STATIC ${CMODEL_SOURCES})
    add_library(cmod::cmod ALIAS cmod)
    target_include_directories(cmod PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )
    target_include_directories(cmod PRIVATE ${CMODEL_PRIVATE_INCLUDES} ${CMODEL_THIRD_PARTY_INCLUDES})
    target_link_libraries(cmod PUBLIC CURL::libcurl m)
    target_compile_options(cmod PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(cmod PROPERTIES
        OUTPUT_NAME cmod
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
        PUBLIC_HEADER "${CMODEL_PUBLIC_HEADERS}"
    )
endif()

if(CMODEL_BUILD_SHARED)
    add_library(cmod_shared SHARED ${CMODEL_SOURCES})
    add_library(cmod::cmod_shared ALIAS cmod_shared)
    target_include_directories(cmod_shared PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )
    target_include_directories(cmod_shared PRIVATE ${CMODEL_PRIVATE_INCLUDES} ${CMODEL_THIRD_PARTY_INCLUDES})
    target_link_libraries(cmod_shared PUBLIC CURL::libcurl m)
    target_compile_options(cmod_shared PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(cmod_shared PROPERTIES
        OUTPUT_NAME cmod
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
        PUBLIC_HEADER "${CMODEL_PUBLIC_HEADERS}"
    )
endif()

# ---- Install ----
include(GNUInstallDirs)

set(CMODEL_INSTALL_TARGETS)
if(CMODEL_BUILD_STATIC)
    list(APPEND CMODEL_INSTALL_TARGETS cmod)
endif()
if(CMODEL_BUILD_SHARED)
    list(APPEND CMODEL_INSTALL_TARGETS cmod_shared)
endif()

install(TARGETS ${CMODEL_INSTALL_TARGETS}
    EXPORT cmodTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cmod
)

install(FILES ${CMODEL_PUBLIC_HEADERS} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cmod)

# CMake package config
install(EXPORT cmodTargets
    FILE cmodTargets.cmake
    NAMESPACE cmod::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmod
)

include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmodConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmodConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmod
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/cmodConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/cmodConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/cmodConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmod
)

# pkg-config
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmod.pc.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmod.pc
    @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cmod.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

# Tests
if(CMODEL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Examples
if(CMODEL_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# Format check (requires clang-format)
find_program(CLANG_FORMAT clang-format)
if(CLANG_FORMAT)
    file(GLOB_RECURSE CMOD_SOURCES "src/*.c" "src/*.h" "include/*.h" "tests/*.c" "examples/*.c")
    add_custom_target(check-format
        COMMAND ${CLANG_FORMAT} --dry-run --Werror ${CMOD_SOURCES}
        COMMENT "Checking code format")
    add_custom_target(format
        COMMAND ${CLANG_FORMAT} -i ${CMOD_SOURCES}
        COMMENT "Formatting code")
endif()

# API docs (requires doxygen)
option(CMODEL_BUILD_DOCS "Build API docs with Doxygen" OFF)
if(CMODEL_BUILD_DOCS)
    find_package(Doxygen REQUIRED)
    doxygen_add_docs(docs
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/README.md
        COMMENT "Generating API docs")
endif()

# libFuzzer targets (clang only). Build with:
#   cmake -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMODEL_BUILD_FUZZ=ON \
#         -DCMODEL_BUILD_TESTS=OFF -DCMODEL_BUILD_EXAMPLES=OFF
# Run: ./build-fuzz/tests/fuzz_sse -max_total_time=60 corpus/
if(CMODEL_BUILD_FUZZ)
    add_executable(fuzz_sse tests/fuzz_sse.c src/stream/sse_parser.c)
    target_include_directories(fuzz_sse PRIVATE include third_party/yyjson)

    add_executable(fuzz_provider_sse
        tests/fuzz_provider_sse.c
        src/stream/sse_parser.c
        src/stream/tool_assembly.c
        src/providers/openai_chat.c
        src/providers/anthropic_messages.c
        src/providers/gemini_generate.c
        src/providers/openai_embed.c
        src/core/cm_error.c
        src/core/cm_allocator.c
        src/transport/curl_http.c
        third_party/yyjson/yyjson.c)
    target_include_directories(fuzz_provider_sse PRIVATE
        include third_party/yyjson src/providers src/stream)
    target_link_libraries(fuzz_provider_sse PRIVATE CURL::libcurl pthread)
endif()

# Coverage-instrumented build (gcc/gcov). Build with:
#   cmake -B build-cov -DCMAKE_BUILD_TYPE=Debug -DCMODEL_BUILD_COVERAGE=ON
# then: ctest --test-dir build-cov && gcovr -r . --html-details cov.html
