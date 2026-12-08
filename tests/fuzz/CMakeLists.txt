get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "CMODEL_ENABLE_FUZZ requires Clang with libFuzzer")
endif()

foreach(fuzz_name cm_fuzz_framer cm_fuzz_decoders)
    if(fuzz_name STREQUAL "cm_fuzz_framer")
        add_executable(${fuzz_name} fuzz_framer.c)
    else()
        add_executable(${fuzz_name} fuzz_decoders.c)
    endif()
    target_link_libraries(${fuzz_name} PRIVATE ${CMODEL_INTERNAL_TEST_LIBS})
    target_include_directories(${fuzz_name} PRIVATE
        ${CMODEL_SRC_DIR}/provider
        ${CMODEL_SRC_DIR}/error
        ${CMODEL_SRC_DIR}/transport
        ${CMODEL_SRC_DIR}/stream
    )
    target_compile_options(${fuzz_name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(${fuzz_name} PRIVATE -fsanitize=fuzzer,address,undefined)
endforeach()
