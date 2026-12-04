# Checks that `match` refuses to miss a case.
#
#     cmake -DACVM=... -DSOURCE=... -P match_exhaustive_check.cmake
#
# The rule is the reason `variant` exists: a hand-written tag can always fall out of step, and
# a `match` that silently does nothing for an unhandled case is the same defect with better
# syntax. This is a compile-time error, so the run must fail before any output.

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE)
    message(FATAL_ERROR "match_exhaustive_check.cmake needs -DACVM=<path> and -DSOURCE=<file.ax>")
endif()

execute_process(
    COMMAND "${ACVM}" run "${SOURCE}"
    OUTPUT_VARIABLE out
    ERROR_VARIABLE errors
    RESULT_VARIABLE status)

if(status EQUAL 0)
    message(FATAL_ERROR "a match missing a case must not compile; stdout was:/n${out}")
endif()

if(NOT errors MATCHES "does not handle case")
    message(FATAL_ERROR "the error must say which case is missing; stderr was:/n${errors}")
endif()

# It names the case and the type, because "unhandled case" without either is a puzzle.
if(NOT errors MATCHES "'B'")
    message(FATAL_ERROR "the missing case must be named; stderr was:/n${errors}")
endif()

if(out MATCHES "[^ \t\r\n]")
    message(FATAL_ERROR "nothing should have run; stdout was:/n${out}")
endif()
