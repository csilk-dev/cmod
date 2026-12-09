add_executable(cm_example_sync sync_chat.c)
target_link_libraries(cm_example_sync PRIVATE ${CMODEL_LIB_TARGET})

add_executable(cm_example_stream stream_chat.c)
target_link_libraries(cm_example_stream PRIVATE ${CMODEL_LIB_TARGET})

add_executable(cm_example_tools tool_calling.c)
target_link_libraries(cm_example_tools PRIVATE ${CMODEL_LIB_TARGET})

add_executable(cm_example_embedding_rerank embedding_rerank.c)
target_link_libraries(cm_example_embedding_rerank PRIVATE ${CMODEL_LIB_TARGET})

add_executable(cm_example_async_poll async_poll.c)
target_link_libraries(cm_example_async_poll PRIVATE ${CMODEL_LIB_TARGET})

if(CMODEL_WITH_LIBUV AND TARGET cmodel_uv)
    add_executable(cm_example_async_uv async_libuv.c)
    target_link_libraries(cm_example_async_uv PRIVATE cmodel_uv)
endif()
