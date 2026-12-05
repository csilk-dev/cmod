add_executable(basic_chat basic_chat.c)
target_link_libraries(basic_chat PRIVATE cmod)

add_executable(stream_chat stream_chat.c)
target_link_libraries(stream_chat PRIVATE cmod)
