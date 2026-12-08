add_executable(cm_unit_tests unit_main.c)
target_link_libraries(cm_unit_tests PRIVATE ${CMODEL_INTERNAL_TEST_LIBS})
# 单元测试白盒：允许包含内部头文件
get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)
target_include_directories(cm_unit_tests PRIVATE
    ${CMODEL_SRC_DIR}/core
    ${CMODEL_SRC_DIR}/error
    ${CMODEL_SRC_DIR}/stream
    ${CMODEL_SRC_DIR}/transport
    ${CMODEL_SRC_DIR}/provider
    ${CMODEL_SRC_DIR}/utils)
add_test(NAME cm_unit_tests COMMAND cm_unit_tests)
