# CLI exit-code smoke test helper.
# Usage: cmake -DPROGRAM=<yt2mp3> -DEXPECTED_EXIT=<n>
#            -DEXPECTED_TEXT=<substring> -P tests/cli_expect.cmake -- <args...>
# Runs the program, asserts the exit code and that the expected text
# appears in its combined output. Fails the test otherwise.
# CMake embeds literal quotes in -D values when the value contains a
# space; strip them so the substring match compares real output.
string(REGEX REPLACE "^\"(.*)\"$" "\\1" EXPECTED_TEXT "${EXPECTED_TEXT}")
set(PROGRAM_ARGS ${TEST_ARGS})
if(DEFINED TEST_ARG2)
    list(APPEND PROGRAM_ARGS ${TEST_ARG2})
endif()
if(DEFINED TEST_ARG3)
    list(APPEND PROGRAM_ARGS ${TEST_ARG3})
endif()
set(COMBINED_OUTPUT "")
execute_process(
    COMMAND ${PROGRAM} ${PROGRAM_ARGS}
    RESULT_VARIABLE EXIT_CODE
    OUTPUT_VARIABLE STDOUT_TEXT
    ERROR_VARIABLE STDERR_TEXT
)
string(APPEND COMBINED_OUTPUT "${STDOUT_TEXT}\n${STDERR_TEXT}")
if(NOT EXIT_CODE EQUAL EXPECTED_EXIT)
    message(FATAL_ERROR "expected exit ${EXPECTED_EXIT}, got ${EXIT_CODE}\noutput:\n${COMBINED_OUTPUT}")
endif()
string(FIND "${COMBINED_OUTPUT}" "${EXPECTED_TEXT}" EXPECTED_POSITION)
if(EXPECTED_POSITION EQUAL -1)
    message(FATAL_ERROR "expected output to contain '${EXPECTED_TEXT}'\noutput:\n${COMBINED_OUTPUT}")
endif()
