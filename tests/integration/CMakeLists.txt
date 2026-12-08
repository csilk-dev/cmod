get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)
get_filename_component(CMODEL_MOCK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../mock_server ABSOLUTE)

if(CMODEL_BUILD_OPENAI AND CMODEL_BUILD_DASHSCOPE)
    add_executable(cm_integration_tests
        test_integration.c
        ${CMODEL_MOCK_DIR}/mock_http_server.c)
    target_include_directories(cm_integration_tests PRIVATE ${CMODEL_MOCK_DIR})
    target_compile_definitions(cm_integration_tests PRIVATE ${CMODEL_PRIVATE_DEFS})
    if(CMODEL_WITH_LIBUV)
        target_link_libraries(cm_integration_tests PRIVATE cmodel_uv ${CMODEL_LIB_TARGET} Threads::Threads m)
    else()
        target_link_libraries(cm_integration_tests PRIVATE ${CMODEL_LIB_TARGET} Threads::Threads m)
    endif()
    add_test(NAME cm_integration_tests COMMAND cm_integration_tests)
endif()
