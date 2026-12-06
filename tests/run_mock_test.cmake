# Placeholder — the e2e test starts the mock server itself via fork/exec.
# This file is kept for documentation purposes.
execute_process(COMMAND ${TESTBIN} RESULT_VARIABLE RC)
if(NOT RC EQUAL 0)
    message(FATAL_ERROR "test_e2e_mock failed with ${RC}")
endif()
