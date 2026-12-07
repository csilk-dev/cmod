add_executable(cm_unit_tests unit_main.c)
target_link_libraries(cm_unit_tests PRIVATE cmodel)
add_test(NAME cm_unit_tests COMMAND cm_unit_tests)
