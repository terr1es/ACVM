# Asserts that a void function rejects `return expr;`.
#
# A `void` function used to accept `return expr;` and silently drop the
# expression: it was neither type-checked nor evaluated, so `return flush();`
# never flushed and `return 1 + 2;` passed `check` without a word. A missing
# value in a non-void function has always been an error; this is the symmetric
# rule. The `_ok` program next to them compiles and runs, because a check that
# only asserts rejection would be satisfied by a compiler that rejects
# everything.
#
#     cmake -DACVM=<acvm> -DSOURCE_DIR=<tests/return_errors> -P check_return_errors.cmake

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "check_return_errors.cmake needs -DACVM=<path> and -DSOURCE_DIR=<path>")
endif()

function(expect_error file must_contain)
    execute_process(
        COMMAND "${ACVM}" check "${SOURCE_DIR}/${file}"
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)

    if(rc EQUAL 0)
        message(FATAL_ERROR "${file}: expected the compiler to reject it, but it succeeded")
    endif()

    set(combined "${out}\n${err}")
    string(FIND "${combined}" "${must_contain}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR
            "${file}: expected a message containing \"${must_contain}\", got:\n${combined}")
    endif()
endfunction()

expect_error(void_value.ax "returns 'void'; 'return' cannot take a value")
expect_error(void_call_value.ax "returns 'void'; 'return' cannot take a value")
expect_error(void_virtual_value.ax "returns 'void'; 'return' cannot take a value")

# `return;` in a void function is still legal, including inside a branch.
execute_process(
    COMMAND "${ACVM}" run "${SOURCE_DIR}/void_plain_ok.ax"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)

if(NOT rc EQUAL 0)
    message(FATAL_ERROR "void_plain_ok.ax: expected it to run, exit code ${rc}:\n${out}\n${err}")
endif()

string(STRIP "${out}" actual)
if(NOT actual STREQUAL "ok")
    message(FATAL_ERROR "void_plain_ok.ax: expected \"ok\", got \"${actual}\"")
endif()
