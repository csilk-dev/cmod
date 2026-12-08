add_executable(cm_header_c11_test header_c11_test.c)
set_target_properties(cm_header_c11_test PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(cm_header_c11_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
target_link_libraries(cm_header_c11_test PRIVATE ${CMODEL_LIB_TARGET})
add_test(NAME cm_header_c11_test COMMAND cm_header_c11_test)

include(CheckLanguage)
check_language(CXX)
if(CMAKE_CXX_COMPILER)
    enable_language(CXX)
    add_executable(cm_header_cxx11_test header_cxx11_test.cpp)
    set_target_properties(cm_header_cxx11_test PROPERTIES
        CXX_STANDARD 11
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(cm_header_cxx11_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    target_link_libraries(cm_header_cxx11_test PRIVATE ${CMODEL_LIB_TARGET})
    add_test(NAME cm_header_cxx11_test COMMAND cm_header_cxx11_test)
endif()
