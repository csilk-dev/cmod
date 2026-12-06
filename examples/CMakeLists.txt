add_executable(basic_chat basic_chat.c)
target_link_libraries(basic_chat PRIVATE cmod)

add_executable(stream_chat stream_chat.c)
target_link_libraries(stream_chat PRIVATE cmod)

add_executable(embed_demo embed_demo.c)
target_link_libraries(embed_demo PRIVATE cmod)

add_executable(async_demo async_demo.c)
target_link_libraries(async_demo PRIVATE cmod)
add_executable(tool_loop tool_loop.c)
target_link_libraries(tool_loop PRIVATE cmod)
