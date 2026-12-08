get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)

add_executable(cm_fixture_tests test_fixtures.c)
target_link_libraries(cm_fixture_tests PRIVATE ${CMODEL_INTERNAL_TEST_LIBS} m)
target_include_directories(cm_fixture_tests PRIVATE
    ${CMODEL_SRC_DIR}/provider
    ${CMODEL_SRC_DIR}/error
    ${CMODEL_SRC_DIR}/transport
    ${CMODEL_SRC_DIR}/stream
)
target_compile_definitions(cm_fixture_tests PRIVATE
    CMODEL_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    ${CMODEL_PRIVATE_DEFS}
)
add_test(NAME cm_fixture_tests COMMAND cm_fixture_tests)
