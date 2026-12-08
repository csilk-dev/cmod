get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)

add_executable(cm_bench_framer_decode bench_framer_decode.c)
target_link_libraries(cm_bench_framer_decode PRIVATE ${CMODEL_INTERNAL_TEST_LIBS})
target_include_directories(cm_bench_framer_decode PRIVATE
    ${CMODEL_SRC_DIR}/provider
    ${CMODEL_SRC_DIR}/error
    ${CMODEL_SRC_DIR}/transport
    ${CMODEL_SRC_DIR}/stream
)
target_compile_definitions(cm_bench_framer_decode PRIVATE ${CMODEL_PRIVATE_DEFS})
