get_filename_component(CMODEL_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src ABSOLUTE)

if(CMODEL_BUILD_OPENAI)
    add_executable(cm_provider_openai_tests test_openai_chat.c)
    target_link_libraries(cm_provider_openai_tests PRIVATE ${CMODEL_INTERNAL_TEST_LIBS} yyjson::yyjson)
    target_include_directories(cm_provider_openai_tests PRIVATE
        ${CMODEL_SRC_DIR}/provider
        ${CMODEL_SRC_DIR}/error
        ${CMODEL_SRC_DIR}/transport
        ${CMODEL_SRC_DIR}/stream)
    add_test(NAME cm_provider_openai_tests COMMAND cm_provider_openai_tests)
endif()

if(CMODEL_BUILD_ANTHROPIC AND CMODEL_BUILD_GEMINI AND CMODEL_BUILD_DASHSCOPE AND CMODEL_BUILD_OLLAMA AND CMODEL_BUILD_OPENAI_RESPONSES)
    add_executable(cm_provider_all_tests test_all_providers.c)
    target_link_libraries(cm_provider_all_tests PRIVATE ${CMODEL_INTERNAL_TEST_LIBS} yyjson::yyjson)
    target_include_directories(cm_provider_all_tests PRIVATE
        ${CMODEL_SRC_DIR}/provider
        ${CMODEL_SRC_DIR}/error
        ${CMODEL_SRC_DIR}/transport
        ${CMODEL_SRC_DIR}/stream)
    add_test(NAME cm_provider_all_tests COMMAND cm_provider_all_tests)

    if(CMODEL_BUILD_OPENAI)
        add_executable(cm_embedding_rerank_tests test_embedding_rerank.c)
        target_link_libraries(cm_embedding_rerank_tests PRIVATE ${CMODEL_INTERNAL_TEST_LIBS} yyjson::yyjson m)
        target_include_directories(cm_embedding_rerank_tests PRIVATE
            ${CMODEL_SRC_DIR}/provider
            ${CMODEL_SRC_DIR}/error
            ${CMODEL_SRC_DIR}/transport
            ${CMODEL_SRC_DIR}/stream)
        add_test(NAME cm_embedding_rerank_tests COMMAND cm_embedding_rerank_tests)
    endif()
endif()
