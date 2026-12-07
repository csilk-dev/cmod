add_executable(cm_example_sync sync_chat.c)
target_link_libraries(cm_example_sync PRIVATE ${CMODEL_LIB_TARGET})
