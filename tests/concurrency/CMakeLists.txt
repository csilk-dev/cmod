get_filename_component(CMODEL_MOCK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../mock_server ABSOLUTE)

if(CMODEL_BUILD_OPENAI)
    add_executable(cm_concurrency_tests
        test_concurrency.c
        ${CMODEL_MOCK_DIR}/mock_http_server.c)
    target_include_directories(cm_concurrency_tests PRIVATE ${CMODEL_MOCK_DIR})
    target_link_libraries(cm_concurrency_tests PRIVATE ${CMODEL_LIB_TARGET} Threads::Threads)
    add_test(NAME cm_concurrency_tests COMMAND cm_concurrency_tests)
endif()
